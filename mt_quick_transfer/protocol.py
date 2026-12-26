"""Wire protocol codecs, constants, QR helpers, and validators for MT Quick Transfer (v5)."""

from __future__ import annotations

import dataclasses
import gzip
import hashlib
import ipaddress
import re
import socket
import struct
import unicodedata
import uuid
from typing import Iterable, List, Optional, Tuple

# Wire magic numbers (4-byte integers)
# TCP/TLS control stream uses big-endian DataInputStream/DataOutputStream:
MAGIC_FILE = 0x4D545135  # 1297371445 -> b"MTQ5"
MAGIC_TEXT = 0x4D545432  # 1297372210 -> b"MTT2"

# UDP discovery uses MT's little-endian buffer writer/reader (Ll/ܳۚ᩹; & Ll/֡ۚ᩹;):
MAGIC_UDP = 0x4D545144   # 1297371460 -> wire LE bytes b"DQTM"
UDP_VERSION = 1
UDP_TYPE_PROBE = 1
UDP_TYPE_RESPONSE = 2
UDP_PORT_BASE = 54871
UDP_PORT_COUNT = 8       # 54871..54878 inclusive
UDP_PROBE_LEN = 14
UDP_MAX_PACKET_LEN = 512

# mDNS / NSD service constants
MDNS_SERVICE_TYPE = "_mtquick._tcp.local."
MDNS_PROTOCOL_VERSION = "5"
MDNS_MULTICAST_ADDR = "224.0.0.251"
MDNS_PORT = 5353

# Parallel data transfer constants
NUM_DATA_LANES = 4
MAX_CHUNK_SIZE = 4 * 1024 * 1024        # 4 MiB hard limit enforced by sender
SMALL_FILE_THRESHOLD = 1 * 1024 * 1024  # 1 MiB
DEFAULT_CHUNK_SIZE = 1 * 1024 * 1024    # 1 MiB per pull request
MAX_PIPELINE_DEPTH = 2                  # Up to 2 in-flight requests per lane

# Protocol validation limits (exact match with MT 2.26.13)
MAX_DEVICE_NAME_CHARS = 80
MAX_DEVICE_NAME_UTF8_BYTES = 120
MAX_TITLE_CHARS = 300
MAX_TEXT_PREVIEW_CHARS = 81
MAX_PREVIEW_ITEMS = 3
MAX_THUMBNAIL_BYTES = 131072            # 128 KiB
MAX_THUMBNAIL_DIM = 128
MAX_TEXT_UTF16_LEN = 16 * 1024 * 1024   # 16,777,216 UTF-16 code units
MIN_GZIP_BYTES = 18
MAX_PATH_CHARS = 4096
MAX_TREE_DEPTH = 128
MAX_QR_LEN = 2953

FINGERPRINT_RE = re.compile(r"^[0-9a-f]{64}$")
VALID_DEVICE_TYPES = ("phone", "tablet", "unknown")


@dataclasses.dataclass
class PeerEndpoint:
    name: str
    fingerprint: str  # 64-char lowercase hex SHA-256, or "" when connecting by manual IP:port
    host: str         # IPv4/IPv6 literal
    port: int
    device_type: str = "unknown"
    source: str = "manual"  # "udp", "mdns", "qr", "manual"
    host_hash: str = ""


@dataclasses.dataclass
class FileSummary:
    top_level_count: int
    preview_names: List[str]
    thumbnail_bytes: Optional[bytes] = None


@dataclasses.dataclass
class TransferOffer:
    transfer_id: str
    is_text: bool
    sender_name: str
    sender_fingerprint: str
    sender_device_type: str
    title: str
    entry_count: int
    total_bytes: int
    verification_code: str
    remote_addr: Tuple[str, int]
    # File mode (is_text == False)
    file_summary: Optional[FileSummary] = None
    # Text mode (is_text == True)
    text_length: int = -1
    text_syntax: str = "Text"


@dataclasses.dataclass
class ManifestEntry:
    ordinal: int
    rel_path: str
    is_dir: bool
    size: int
    last_modified_ms: int
    local_path: str = ""
    completed: bool = False
    skipped: bool = False


def normalize_device_type(device_type: str) -> str:
    if device_type in ("phone", "tablet"):
        return device_type
    return "unknown"


def utf16_len(s: str) -> int:
    """Java String.length() equivalent (UTF-16 code unit count)."""
    return len(s.encode("utf-16-le")) // 2


def sanitize_device_name(name: str) -> str:
    """Truncate device name to <= 80 UTF-16 chars and <= 120 UTF-8 bytes (matches Ll/ᩴܿܰ;->ܿ())."""
    s = name.strip() or "Python-PC"
    while utf16_len(s) > MAX_DEVICE_NAME_CHARS or len(s.encode("utf-8")) > MAX_DEVICE_NAME_UTF8_BYTES:
        s = s[:-1]
    return s or "Python-PC"


def compute_verification_code(sender_fingerprint: str, receiver_fingerprint: str) -> str:
    """Compute the 6-digit pairing verification code ('XXX XXX').

    Exact match with Ll/ܿܿܰ;->ܺ(String senderFp, String receiverFp):
        SHA-256(f"{sender_fp}:{receiver_fp}".encode("utf-8"))
        BigInteger(1, digest) % 1_000_000 -> "%03d %03d"
    """
    payload = f"{sender_fingerprint}:{receiver_fingerprint}".encode("utf-8")
    digest = hashlib.sha256(payload).digest()
    val = int.from_bytes(digest, "big") % 1_000_000
    return f"{val // 1000:03d} {val % 1000:03d}"


def compute_host_hash(host_id: str, fingerprint: str) -> str:
    """Compute optional host hash used by MT discovery for same-device filtering."""
    payload = f"mtquick:host:v1:{host_id}:{fingerprint}".encode("utf-8")
    return hashlib.sha256(payload).hexdigest()


def is_valid_fingerprint(fp: str) -> bool:
    return bool(FINGERPRINT_RE.match(fp))


def is_valid_uuid_canonical(value: str) -> bool:
    try:
        return str(uuid.UUID(value)) == value
    except ValueError:
        return False


# ---------------------------------------------------------------------------
# Java Modified UTF-8 (DataInputStream.readUTF / DataOutputStream.writeUTF)
# ---------------------------------------------------------------------------

def encode_mutf8(s: str) -> bytes:
    """Encode a Python str into Java Modified UTF-8 bytes (without 2-byte length prefix)."""
    # Fast path for pure ASCII without NUL
    if s.isascii() and "\x00" not in s:
        return s.encode("ascii")

    u16 = s.encode("utf-16-be")
    out = bytearray()
    for i in range(0, len(u16), 2):
        c = (u16[i] << 8) | u16[i + 1]
        if 0x0001 <= c <= 0x007F:
            out.append(c)
        elif c <= 0x07FF:
            out.append(0xC0 | ((c >> 6) & 0x1F))
            out.append(0x80 | (c & 0x3F))
        else:
            out.append(0xE0 | ((c >> 12) & 0x0F))
            out.append(0x80 | ((c >> 6) & 0x3F))
            out.append(0x80 | (c & 0x3F))
    return bytes(out)


def decode_mutf8(data: bytes) -> str:
    """Decode Java Modified UTF-8 bytes into a Python str."""
    u16 = bytearray()
    i = 0
    n = len(data)
    while i < n:
        b0 = data[i]
        if b0 < 0x80:
            c = b0
            i += 1
        elif (b0 & 0xE0) == 0xC0:
            if i + 1 >= n:
                raise ValueError("Truncated 2-byte MUTF-8 sequence")
            b1 = data[i + 1]
            if (b1 & 0xC0) != 0x80:
                raise ValueError("Malformed 2-byte MUTF-8 sequence")
            c = ((b0 & 0x1F) << 6) | (b1 & 0x3F)
            i += 2
        elif (b0 & 0xF0) == 0xE0:
            if i + 2 >= n:
                raise ValueError("Truncated 3-byte MUTF-8 sequence")
            b1 = data[i + 1]
            b2 = data[i + 2]
            if (b1 & 0xC0) != 0x80 or (b2 & 0xC0) != 0x80:
                raise ValueError("Malformed 3-byte MUTF-8 sequence")
            c = ((b0 & 0x0F) << 12) | ((b1 & 0x3F) << 6) | (b2 & 0x3F)
            i += 3
        else:
            raise ValueError(f"Invalid MUTF-8 lead byte: 0x{b0:02x}")
        u16.append((c >> 8) & 0xFF)
        u16.append(c & 0xFF)
    return u16.decode("utf-16-be", errors="surrogatepass")


# ---------------------------------------------------------------------------
# Text preview & GZIP transfer codec (exact match with Ll/ܺ۟ܰ; & Ll/ۧ۟᩶;)
# ---------------------------------------------------------------------------

_JAVA_EXTRA_WHITESPACE = frozenset((0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x1C, 0x1D, 0x1E, 0x1F))
_JAVA_SPACE_CATS = frozenset(("Zs", "Zl", "Zp"))


def _is_java_ws_or_space(ch: str) -> bool:
    cp = ord(ch)
    if cp in _JAVA_EXTRA_WHITESPACE:
        return True
    return unicodedata.category(ch) in _JAVA_SPACE_CATS


def compute_text_preview(text: str) -> str:
    """Exact replica of Ll/ܺ۟ܰ;->ܺ(int start, int end, CharSequence).

    Collapses all Java whitespace/space runs into single ASCII spaces, trims
    leading/trailing whitespace, and truncates at 80 UTF-16 code units with
    an ellipsis ('…', U+2026) if any non-space codepoint would exceed 80.
    """
    out: List[str] = []
    out_u16_len = 0
    pending_space = False

    for ch in text:
        if _is_java_ws_or_space(ch):
            if out_u16_len > 0:
                pending_space = True
            continue
        ch_u16 = 2 if ord(ch) > 0xFFFF else 1
        needed = out_u16_len + (1 if pending_space else 0) + ch_u16
        if needed > 80:
            out.append("\u2026")
            return "".join(out)
        if pending_space:
            out.append(" ")
            out_u16_len += 1
            pending_space = False
        out.append(ch)
        out_u16_len += ch_u16

    return "".join(out)


def validate_compressed_text_size(text_u16_len: int, compressed_len: int) -> None:
    if text_u16_len < 1 or text_u16_len > MAX_TEXT_UTF16_LEN:
        raise ValueError(f"Invalid text UTF-16 length: {text_u16_len}")
    if compressed_len < MIN_GZIP_BYTES or compressed_len > text_u16_len * 4 + 128:
        raise ValueError(
            f"Invalid compressed text size: {compressed_len} for {text_u16_len} chars"
        )


def compress_text_payload(text: str) -> Tuple[bytes, int, str]:
    """Compress UTF-8 text with GZIP (level 1, matching MT Ll/ۘ۫ۨ;)."""
    u16_len = utf16_len(text)
    if u16_len < 1 or u16_len > MAX_TEXT_UTF16_LEN:
        raise ValueError(f"Text length out of range (1..{MAX_TEXT_UTF16_LEN} UTF-16 chars): {u16_len}")
    preview = compute_text_preview(text)
    gz_bytes = gzip.compress(text.encode("utf-8"), compresslevel=1)
    validate_compressed_text_size(u16_len, len(gz_bytes))
    return gz_bytes, u16_len, preview


def decompress_text_payload(
    gz_bytes: bytes,
    declared_u16_len: int,
    expected_preview: Optional[str] = None,
) -> str:
    """Validate and decompress a received MTT2 GZIP text payload."""
    validate_compressed_text_size(declared_u16_len, len(gz_bytes))
    raw = gzip.decompress(gz_bytes)
    text = raw.decode("utf-8", errors="strict")
    actual_u16_len = utf16_len(text)
    if actual_u16_len > declared_u16_len:
        raise ValueError("Text exceeds declared length")
    if actual_u16_len != declared_u16_len:
        raise ValueError("Incomplete text transfer")
    if expected_preview is not None:
        actual_preview = compute_text_preview(text)
        if actual_preview != expected_preview:
            raise ValueError(
                f"Text preview mismatch: expected={expected_preview!r}, actual={actual_preview!r}"
            )
    return text


# ---------------------------------------------------------------------------
# Path validation (exact match with Ll/ۛۢܰ;->ܺ(String))
# ---------------------------------------------------------------------------

def validate_transfer_path(rel_path: str) -> None:
    if not rel_path or utf16_len(rel_path) > MAX_PATH_CHARS:
        raise ValueError(f"Invalid transfer path: {rel_path!r}")
    if rel_path.startswith("/") or "\x00" in rel_path or "\\" in rel_path:
        raise ValueError(f"Invalid transfer path: {rel_path!r}")
    parts = rel_path.split("/")
    if len(parts) - 1 > MAX_TREE_DEPTH:
        raise ValueError(f"Transfer tree exceeds limit: {rel_path!r}")
    for comp in parts:
        if not comp or comp in (".", ".."):
            raise ValueError(f"Invalid transfer component {comp!r} in {rel_path!r}")


# ---------------------------------------------------------------------------
# UDP Discovery codec (LITTLE-ENDIAN! Exact match with Ll/ۖ۟ܰ;, Ll/ܳۚ᩹;, Ll/֡ۚ᩹;)
# ---------------------------------------------------------------------------

def _pack_udp_str(s: Optional[str]) -> bytes:
    if not s:
        return struct.pack("<H", 0)
    raw = s.encode("utf-8")
    if len(raw) > 65535:
        raise ValueError("UDP string too long")
    return struct.pack("<H", len(raw)) + raw


def _unpack_udp_str(buf: bytes, offset: int) -> Tuple[str, int]:
    if offset + 2 > len(buf):
        raise ValueError("Truncated UDP string length")
    (length,) = struct.unpack_from("<H", buf, offset)
    offset += 2
    if offset + length > len(buf):
        raise ValueError("Truncated UDP string payload")
    s = buf[offset : offset + length].decode("utf-8")
    return s, offset + length


def encode_udp_probe(nonce: int) -> bytes:
    """Build 14-byte MTQD v1 discovery probe (little-endian)."""
    return struct.pack("<IBBQ", MAGIC_UDP, UDP_VERSION, UDP_TYPE_PROBE, nonce & 0xFFFFFFFFFFFFFFFF)


def decode_udp_probe(data: bytes) -> Optional[int]:
    """Parse 14-byte MTQD v1 discovery probe; returns uint64 nonce or None."""
    if len(data) != UDP_PROBE_LEN:
        return None
    magic, ver, ptype, nonce = struct.unpack("<IBBQ", data)
    if magic != MAGIC_UDP or ver != UDP_VERSION or ptype != UDP_TYPE_PROBE:
        return None
    return nonce


def encode_udp_response(
    nonce: int,
    tcp_port: int,
    device_name: str,
    fingerprint: str,
    host_hash: str = "",
    device_type: str = "unknown",
) -> bytes:
    """Build MTQD v1 discovery response (little-endian, <= 512 bytes)."""
    if not (1 <= tcp_port <= 65535):
        raise ValueError(f"Invalid tcp_port: {tcp_port}")
    if not is_valid_fingerprint(fingerprint):
        raise ValueError(f"Invalid fingerprint: {fingerprint!r}")
    name = sanitize_device_name(device_name)
    dtype = normalize_device_type(device_type)
    pkt = (
        struct.pack("<IBBQH", MAGIC_UDP, UDP_VERSION, UDP_TYPE_RESPONSE, nonce & 0xFFFFFFFFFFFFFFFF, tcp_port)
        + _pack_udp_str(name)
        + _pack_udp_str(fingerprint)
        + _pack_udp_str(host_hash)
        + _pack_udp_str(dtype)
    )
    if len(pkt) > UDP_MAX_PACKET_LEN:
        raise ValueError(f"UDP response exceeds {UDP_MAX_PACKET_LEN} bytes ({len(pkt)})")
    return pkt


def decode_udp_response(data: bytes, source_ip: str, expected_nonce: Optional[int] = None) -> Optional[PeerEndpoint]:
    """Parse MTQD v1 discovery response; returns PeerEndpoint or None if invalid."""
    if not (UDP_PROBE_LEN <= len(data) <= UDP_MAX_PACKET_LEN):
        return None
    if len(data) < 16:
        return None
    magic, ver, ptype, nonce, tcp_port = struct.unpack_from("<IBBQH", data, 0)
    if magic != MAGIC_UDP or ver != UDP_VERSION or ptype != UDP_TYPE_RESPONSE:
        return None
    if expected_nonce is not None and nonce != (expected_nonce & 0xFFFFFFFFFFFFFFFF):
        return None
    if tcp_port == 0:
        return None
    try:
        offset = 16
        name, offset = _unpack_udp_str(data, offset)
        fingerprint, offset = _unpack_udp_str(data, offset)
        host_hash, offset = _unpack_udp_str(data, offset)
        dtype_raw, offset = _unpack_udp_str(data, offset)
    except (ValueError, UnicodeDecodeError):
        return None
    if offset != len(data):
        return None
    if len(name.encode("utf-8")) > MAX_DEVICE_NAME_UTF8_BYTES:
        return None
    if not is_valid_fingerprint(fingerprint):
        return None
    return PeerEndpoint(
        name=name,
        fingerprint=fingerprint,
        host=source_ip,
        port=tcp_port,
        device_type=normalize_device_type(dtype_raw),
        source="udp",
        host_hash=host_hash,
    )


# ---------------------------------------------------------------------------
# QR Code payload codec (exact match with Ll/᩺ܿܰ;)
# ---------------------------------------------------------------------------

def encode_qr_payload(
    fingerprint: str,
    port: int,
    ipv4_addresses: Iterable[str],
    device_name: str,
) -> str:
    """Format MT Quick Transfer QR code string:
    mtquick:1\n<fingerprint>\n<port>\n<ip1,ip2,...>\n<device_name>
    """
    if not is_valid_fingerprint(fingerprint):
        raise ValueError(f"Invalid fingerprint: {fingerprint!r}")
    if not (1 <= port <= 65535):
        raise ValueError(f"Invalid port: {port}")
    ips = []
    for ip_str in ipv4_addresses:
        addr = ipaddress.IPv4Address(ip_str)
        if addr.is_unspecified or addr.is_loopback or addr.is_multicast:
            continue
        if str(addr) not in ips:
            ips.append(str(addr))
    if not ips:
        raise ValueError("No valid non-loopback IPv4 addresses for QR payload")
    name = sanitize_device_name(device_name)
    payload = f"mtquick:1\n{fingerprint}\n{port}\n{','.join(ips)}\n{name}"
    if len(payload) > MAX_QR_LEN:
        raise ValueError("QR payload exceeds 2953 characters")
    return payload


def parse_qr_payload(qr_text: str) -> List[PeerEndpoint]:
    """Parse MT Quick Transfer QR payload into candidate PeerEndpoints."""
    if len(qr_text) > MAX_QR_LEN or not qr_text.startswith("mtquick:1\n"):
        raise ValueError("Invalid quick transfer QR code")
    parts = qr_text.split("\n", 4)
    if len(parts) != 5:
        raise ValueError("Invalid quick transfer QR identity")
    _, fp, port_str, ips_str, name = parts
    if not is_valid_fingerprint(fp):
        raise ValueError("Invalid quick transfer QR identity")
    try:
        port = int(port_str)
    except ValueError as exc:
        raise ValueError("Invalid quick transfer QR endpoint") from exc
    if not (1 <= port <= 65535) or not name:
        raise ValueError("Invalid quick transfer QR endpoint")
    seen = []
    for raw_ip in ips_str.split(","):
        try:
            addr = ipaddress.IPv4Address(raw_ip.strip())
        except ValueError as exc:
            raise ValueError(f"Invalid quick transfer QR address: {raw_ip!r}") from exc
        if addr.is_unspecified or addr.is_loopback or addr.is_multicast:
            raise ValueError(f"Invalid quick transfer QR address: {raw_ip!r}")
        s_ip = str(addr)
        if s_ip not in seen:
            seen.append(s_ip)
    return [
        PeerEndpoint(name=name, fingerprint=fp, host=ip_s, port=port, source="qr")
        for ip_s in seen
    ]


# ---------------------------------------------------------------------------
# Local LAN IP / subnet broadcast helpers
# ---------------------------------------------------------------------------

def is_allowed_lan_address(ip_str: str) -> bool:
    """Equivalent to Ll/ܶܿܰ;->ܺ(InetAddress): allows loopback, RFC1918/ULA, link-local."""
    try:
        addr = ipaddress.ip_address(ip_str)
    except ValueError:
        return False
    if addr.is_unspecified or addr.is_multicast:
        return False
    if addr.is_loopback or addr.is_private or addr.is_link_local:
        return True
    # Also allow CGNAT 100.64.0.0/10 or same-subnet addresses if needed
    return False


_FAKE_IP_NET = ipaddress.IPv4Network("198.18.0.0/15")


def get_local_ipv4_addresses() -> List[str]:
    """Return usable non-loopback local IPv4 addresses (prioritizing primary route, excluding Clash/Mihomo TUN)."""
    ips: List[str] = []

    # Primary outbound interface IP (no actual packet sent for UDP connect)
    for target in ("192.168.1.1", "10.0.0.1", "8.8.8.8"):
        try:
            with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
                s.connect((target, 80))
                ip = s.getsockname()[0]
                addr = ipaddress.IPv4Address(ip)
                if not (addr.is_unspecified or addr.is_loopback or addr.is_multicast or addr in _FAKE_IP_NET):
                    if ip not in ips:
                        ips.append(ip)
        except OSError:
            pass

    # Enumerate host interface addresses
    try:
        for info in socket.getaddrinfo(socket.gethostname(), None, socket.AF_INET):
            ip = info[4][0]
            addr = ipaddress.IPv4Address(ip)
            if not (addr.is_unspecified or addr.is_loopback or addr.is_multicast or addr in _FAKE_IP_NET):
                if ip not in ips:
                    ips.append(ip)
    except OSError:
        pass

    return ips


def get_broadcast_targets() -> List[str]:
    """Return IPv4 broadcast targets for UDP discovery scanning."""
    targets: List[str] = ["255.255.255.255"]
    for ip in get_local_ipv4_addresses():
        # Common /24 directed broadcast heuristic (works across Windows/Linux without psutil)
        parts = ip.split(".")
        if len(parts) == 4:
            bcast24 = f"{parts[0]}.{parts[1]}.{parts[2]}.255"
            if bcast24 not in targets:
                targets.append(bcast24)
    return targets
