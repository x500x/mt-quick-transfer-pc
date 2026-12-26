"""LAN Peer Discovery for MT Quick Transfer: UDP Broadcast (54871-54878), mDNS (_mtquick._tcp.), and TLS Probe."""

from __future__ import annotations

import ipaddress
import secrets
import socket
import struct
import threading
import time
from typing import Callable, Dict, Iterable, List, Optional, Set, Tuple

from .identity import TLSConnection, TransferIdentity
from .protocol import (
    MDNS_MULTICAST_ADDR,
    MDNS_PORT,
    MDNS_PROTOCOL_VERSION,
    MDNS_SERVICE_TYPE,
    UDP_PORT_BASE,
    UDP_PORT_COUNT,
    PeerEndpoint,
    decode_udp_probe,
    decode_udp_response,
    encode_udp_probe,
    encode_udp_response,
    get_broadcast_targets,
    get_local_ipv4_addresses,
    is_allowed_lan_address,
    is_valid_fingerprint,
    normalize_device_type,
    sanitize_device_name,
)


def probe_peer_tls(
    identity: TransferIdentity,
    host: str,
    port: int,
    expected_fingerprint: str = "",
    timeout: float = 1.5,
) -> Optional[str]:
    """Perform MT Manager's discovery TLS probe (Ll/ᩴܿܰ;->ܺ(Ll/ܿܿܰ; Ll/֨ۢܰ;)):
    Connect TLSv1.2 mTLS, verify peer cert & fingerprint, immediately close cleanly.
    Returns verified peer fingerprint on success, or None on failure.
    """
    if expected_fingerprint and expected_fingerprint == identity.fingerprint:
        return None
    if not is_allowed_lan_address(host):
        return None
    raw = None
    conn = None
    try:
        raw = socket.create_connection((host, port), timeout=timeout)
        ctx = identity.create_ssl_context(server_side=False)
        conn = TLSConnection(raw, ctx, server_side=False, timeout=timeout)
        actual_fp = conn.handshake(timeout=timeout)
        if expected_fingerprint and actual_fp != expected_fingerprint:
            return None
        return actual_fp
    except Exception:
        return None
    finally:
        if conn is not None:
            conn.close()
        elif raw is not None:
            try:
                raw.close()
            except OSError:
                pass


class UdpDiscoveryResponder:
    """Listens on the first available UDP port in 54871..54878 and replies to MTQD probes."""

    def __init__(
        self,
        tcp_port: int,
        device_name: str,
        fingerprint: str,
        device_type: str = "unknown",
        host_hash: str = "",
        on_log: Optional[Callable[[str], None]] = None,
    ) -> None:
        self.tcp_port = tcp_port
        self.device_name = sanitize_device_name(device_name)
        self.fingerprint = fingerprint
        self.device_type = normalize_device_type(device_type)
        self.host_hash = host_hash
        self._on_log = on_log
        self._sock: Optional[socket.socket] = None
        self.bound_port: Optional[int] = None
        self._stop = threading.Event()
        self._thread: Optional[threading.Thread] = None

    def start(self) -> int:
        last_err: Optional[OSError] = None
        for port in range(UDP_PORT_BASE, UDP_PORT_BASE + UDP_PORT_COUNT):
            s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            try:
                s.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
                s.bind(("0.0.0.0", port))
                s.settimeout(0.5)
                self._sock = s
                self.bound_port = port
                break
            except OSError as exc:
                s.close()
                last_err = exc
        if self._sock is None or self.bound_port is None:
            raise OSError(
                f"Failed to bind any UDP discovery port in {UDP_PORT_BASE}..{UDP_PORT_BASE + UDP_PORT_COUNT - 1}"
            ) from last_err

        self._stop.clear()
        self._thread = threading.Thread(
            target=self._loop, name="MT-UDP-Responder", daemon=True
        )
        self._thread.start()
        return self.bound_port

    def _loop(self) -> None:
        assert self._sock is not None
        seen_window: Set[Tuple[str, int, int]] = set()
        window_reset = 0.0
        while not self._stop.is_set():
            try:
                data, addr = self._sock.recvfrom(513)
            except socket.timeout:
                continue
            except OSError:
                break

            nonce = decode_udp_probe(data)
            if nonce is None:
                continue
            src_ip, src_port = addr[0], addr[1]
            if not is_allowed_lan_address(src_ip):
                continue

            now = time.monotonic()
            if now >= window_reset:
                seen_window.clear()
                window_reset = now + 1.0
            if len(seen_window) >= 32:
                continue
            key = (src_ip, src_port, nonce)
            if key in seen_window:
                continue
            seen_window.add(key)

            try:
                resp = encode_udp_response(
                    nonce=nonce,
                    tcp_port=self.tcp_port,
                    device_name=self.device_name,
                    fingerprint=self.fingerprint,
                    host_hash=self.host_hash,
                    device_type=self.device_type,
                )
                self._sock.sendto(resp, addr)
            except OSError:
                pass

    def stop(self) -> None:
        self._stop.set()
        if self._sock is not None:
            try:
                self._sock.close()
            except OSError:
                pass
            self._sock = None
        if self._thread is not None:
            self._thread.join(timeout=1.5)
            self._thread = None


# ---------------------------------------------------------------------------
# Lightweight pure-Python mDNS (_mtquick._tcp.local.) responder & browser
# ---------------------------------------------------------------------------

def _dns_encode_name(name: str) -> bytes:
    out = bytearray()
    for label in name.strip(".").split("."):
        b = label.encode("utf-8")
        out.append(len(b))
        out.extend(b)
    out.append(0)
    return bytes(out)


def _dns_decode_name(packet: bytes, offset: int) -> Tuple[str, int]:
    labels: List[str] = []
    jumped = False
    orig_next = offset
    seen_offsets: Set[int] = set()
    while offset < len(packet):
        if offset in seen_offsets:
            raise ValueError("DNS name pointer loop")
        seen_offsets.add(offset)
        length = packet[offset]
        if length == 0:
            offset += 1
            if not jumped:
                orig_next = offset
            break
        if (length & 0xC0) == 0xC0:
            if offset + 1 >= len(packet):
                raise ValueError("Truncated DNS pointer")
            ptr = ((length & 0x3F) << 8) | packet[offset + 1]
            if not jumped:
                orig_next = offset + 2
                jumped = True
            offset = ptr
            continue
        offset += 1
        if offset + length > len(packet):
            raise ValueError("Truncated DNS label")
        labels.append(packet[offset : offset + length].decode("utf-8", errors="replace"))
        offset += length
        if not jumped:
            orig_next = offset
    return ".".join(labels) + ".", orig_next


def _dns_build_txt(kv: Dict[str, str]) -> bytes:
    out = bytearray()
    for k, v in kv.items():
        item = f"{k}={v}".encode("utf-8")
        if len(item) <= 255:
            out.append(len(item))
            out.extend(item)
    return bytes(out)


def _dns_parse_txt(rdata: bytes) -> Dict[str, str]:
    result: Dict[str, str] = {}
    i = 0
    while i < len(rdata):
        ln = rdata[i]
        i += 1
        if i + ln > len(rdata):
            break
        entry = rdata[i : i + ln].decode("utf-8", errors="replace")
        i += ln
        if "=" in entry:
            k, v = entry.split("=", 1)
            result[k] = v
    return result


def _build_mdns_announcement(
    tcp_port: int,
    device_name: str,
    fingerprint: str,
    device_type: str,
    ipv4_list: List[str],
    ttl: int = 120,
) -> bytes:
    """Build an mDNS response packet advertising MT-<fp[:20]>._mtquick._tcp.local."""
    service_instance = f"MT-{fingerprint[:20]}.{MDNS_SERVICE_TYPE}"
    host_name = f"mt-{fingerprint[:12]}.local."
    txt_rdata = _dns_build_txt({
        "name": sanitize_device_name(device_name),
        "id": fingerprint,
        "type": normalize_device_type(device_type),
        "protocol": MDNS_PROTOCOL_VERSION,
    })

    answers: List[bytes] = []
    # PTR: _mtquick._tcp.local. -> MT-<fp[:20]>._mtquick._tcp.local.
    ptr_rdata = _dns_encode_name(service_instance)
    answers.append(
        _dns_encode_name(MDNS_SERVICE_TYPE)
        + struct.pack("!HHIH", 12, 1, ttl, len(ptr_rdata))
        + ptr_rdata
    )
    # SRV: instance -> port + host_name
    srv_rdata = struct.pack("!HHH", 0, 0, tcp_port) + _dns_encode_name(host_name)
    answers.append(
        _dns_encode_name(service_instance)
        + struct.pack("!HHIH", 33, 0x8001, ttl, len(srv_rdata))
        + srv_rdata
    )
    # TXT: instance -> attributes
    answers.append(
        _dns_encode_name(service_instance)
        + struct.pack("!HHIH", 16, 0x8001, ttl, len(txt_rdata))
        + txt_rdata
    )
    # A records
    for ip_str in ipv4_list:
        try:
            a_rdata = socket.inet_aton(ip_str)
            answers.append(
                _dns_encode_name(host_name)
                + struct.pack("!HHIH", 1, 0x8001, ttl, 4)
                + a_rdata
            )
        except OSError:
            pass

    header = struct.pack("!HHHHHH", 0, 0x8400, 0, len(answers), 0, 0)
    return header + b"".join(answers)


def _build_mdns_ptr_query() -> bytes:
    header = struct.pack("!HHHHHH", 0, 0x0000, 1, 0, 0, 0)
    question = _dns_encode_name(MDNS_SERVICE_TYPE) + struct.pack("!HH", 12, 1)
    return header + question


def _parse_mdns_response(packet: bytes, source_ip: str) -> List[PeerEndpoint]:
    """Extract any _mtquick._tcp.local. peers from an mDNS response packet."""
    if len(packet) < 12:
        return []
    _, flags, qdcount, ancount, nscount, arcount = struct.unpack_from("!HHHHHH", packet, 0)
    if not (flags & 0x8000):  # Must be a response
        return []
    offset = 12
    try:
        for _ in range(qdcount):
            _, offset = _dns_decode_name(packet, offset)
            offset += 4
        srv_map: Dict[str, Tuple[int, str]] = {}
        txt_map: Dict[str, Dict[str, str]] = {}
        a_map: Dict[str, List[str]] = {}
        total_rr = ancount + nscount + arcount
        for _ in range(total_rr):
            if offset >= len(packet):
                break
            name, offset = _dns_decode_name(packet, offset)
            if offset + 10 > len(packet):
                break
            rtype, _rclass, _ttl, rdlen = struct.unpack_from("!HHIH", packet, offset)
            offset += 10
            if offset + rdlen > len(packet):
                break
            rdata_start = offset
            rdata = packet[offset : offset + rdlen]
            offset += rdlen
            lname = name.lower()
            if rtype == 33 and rdlen >= 6:  # SRV
                _, _, port = struct.unpack_from("!HHH", rdata, 0)
                target, _ = _dns_decode_name(packet, rdata_start + 6)
                if lname.endswith("." + MDNS_SERVICE_TYPE):
                    srv_map[lname] = (port, target.lower())
            elif rtype == 16:  # TXT
                if lname.endswith("." + MDNS_SERVICE_TYPE):
                    txt_map[lname] = _dns_parse_txt(rdata)
            elif rtype == 1 and rdlen == 4:  # A
                a_map.setdefault(lname, []).append(socket.inet_ntoa(rdata))
    except Exception:
        return []

    peers: List[PeerEndpoint] = []
    for inst, (port, target) in srv_map.items():
        txt = txt_map.get(inst)
        if not txt or port <= 0:
            continue
        fp = txt.get("id", "")
        name = txt.get("name", "")
        if not is_valid_fingerprint(fp) or not name:
            continue
        ips = a_map.get(target) or [source_ip]
        dtype = normalize_device_type(txt.get("type", "unknown"))
        for ip_s in ips:
            peers.append(
                PeerEndpoint(
                    name=name,
                    fingerprint=fp,
                    host=ip_s,
                    port=port,
                    device_type=dtype,
                    source="mdns",
                    host_hash=txt.get("host", ""),
                )
            )
    return peers


class MdnsDiscoveryResponder:
    """Best-effort pure-Python mDNS responder for `_mtquick._tcp.local.` (224.0.0.251:5353)."""

    def __init__(
        self,
        tcp_port: int,
        device_name: str,
        fingerprint: str,
        device_type: str = "unknown",
    ) -> None:
        self.tcp_port = tcp_port
        self.device_name = sanitize_device_name(device_name)
        self.fingerprint = fingerprint
        self.device_type = normalize_device_type(device_type)
        self._sock: Optional[socket.socket] = None
        self._stop = threading.Event()
        self._thread: Optional[threading.Thread] = None

    def start(self) -> bool:
        try:
            s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM, socket.IPPROTO_UDP)
            s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            try:
                s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEPORT, 1)  # type: ignore[attr-defined]
            except (AttributeError, OSError):
                pass
            s.bind(("", MDNS_PORT))
            mreq = struct.pack("4s4s", socket.inet_aton(MDNS_MULTICAST_ADDR), socket.inet_aton("0.0.0.0"))
            s.setsockopt(socket.IPPROTO_IP, socket.IP_ADD_MEMBERSHIP, mreq)
            s.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_TTL, 255)
            s.settimeout(0.5)
            self._sock = s
        except OSError:
            return False

        self._stop.clear()
        self._thread = threading.Thread(
            target=self._loop, name="MT-mDNS-Responder", daemon=True
        )
        self._thread.start()
        return True

    def _send_announce(self, ttl: int = 120, unicast_addr: Optional[Tuple[str, int]] = None) -> None:
        if self._sock is None:
            return
        ips = get_local_ipv4_addresses()
        if not ips:
            return
        pkt = _build_mdns_announcement(
            tcp_port=self.tcp_port,
            device_name=self.device_name,
            fingerprint=self.fingerprint,
            device_type=self.device_type,
            ipv4_list=ips,
            ttl=ttl,
        )
        try:
            self._sock.sendto(pkt, (MDNS_MULTICAST_ADDR, MDNS_PORT))
        except OSError:
            pass
        if unicast_addr is not None and ttl > 0:
            try:
                self._sock.sendto(pkt, unicast_addr)
            except OSError:
                pass

    def _loop(self) -> None:
        assert self._sock is not None
        host_lower = f"mt-{self.fingerprint[:12]}.local."
        self._send_announce(ttl=120)
        next_announce = time.monotonic() + 0.4
        startup_stage = 0
        last_reply = 0.0
        while not self._stop.is_set():
            now = time.monotonic()
            if now >= next_announce:
                self._send_announce(ttl=120)
                if startup_stage == 0:
                    startup_stage = 1
                    next_announce = now + 0.8
                else:
                    startup_stage = 2
                    next_announce = now + 4.0
            try:
                data, addr = self._sock.recvfrom(4096)
            except socket.timeout:
                continue
            except OSError:
                break
            if len(data) < 12:
                continue
            _, flags, qdcount, _, _, _ = struct.unpack_from("!HHHHHH", data, 0)
            if flags & 0x8000:  # Ignore responses
                continue
            offset = 12
            matched = False
            try:
                for _ in range(qdcount):
                    qname, offset = _dns_decode_name(data, offset)
                    offset += 4
                    lq = qname.lower()
                    if (
                        lq == MDNS_SERVICE_TYPE
                        or lq == "_services._dns-sd._udp.local."
                        or lq == host_lower
                        or lq.endswith("." + MDNS_SERVICE_TYPE)
                    ):
                        matched = True
                        break
            except Exception:
                continue
            if matched and (time.monotonic() - last_reply) >= 0.2:
                last_reply = time.monotonic()
                ucast = addr if is_allowed_lan_address(addr[0]) else None
                self._send_announce(ttl=120, unicast_addr=ucast)

    def stop(self) -> None:
        self._stop.set()
        try:
            self._send_announce(ttl=0)  # Goodbye packet
        except Exception:
            pass
        if self._sock is not None:
            try:
                self._sock.close()
            except OSError:
                pass
            self._sock = None
        if self._thread is not None:
            self._thread.join(timeout=1.5)
            self._thread = None


# ---------------------------------------------------------------------------
# Unified LAN Scanner (UDP Broadcast + optional mDNS + optional TLS probe)
# ---------------------------------------------------------------------------

def scan_peers(
    identity: TransferIdentity,
    timeout: float = 2.5,
    extra_targets: Optional[Iterable[str]] = None,
    verify_tls: bool = True,
    use_mdns: bool = True,
) -> List[PeerEndpoint]:
    """Discover nearby MT Quick Transfer receivers over UDP (54871-54878) and mDNS."""
    found: Dict[Tuple[str, str, int], PeerEndpoint] = {}

    # 1. UDP Broadcast Discovery (MTQD v1)
    nonce = secrets.randbits(64)
    probe = encode_udp_probe(nonce)
    targets = list(get_broadcast_targets())
    if extra_targets:
        for t in extra_targets:
            if t not in targets:
                targets.append(t)

    udp_sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        udp_sock.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
        udp_sock.bind(("0.0.0.0", 0))
        udp_sock.settimeout(0.2)

        def send_probes() -> None:
            for ip_target in targets:
                for port in range(UDP_PORT_BASE, UDP_PORT_BASE + UDP_PORT_COUNT):
                    try:
                        udp_sock.sendto(probe, (ip_target, port))
                    except OSError:
                        pass

        # Optional mDNS listener in parallel
        mdns_sock: Optional[socket.socket] = None
        if use_mdns:
            try:
                ms = socket.socket(socket.AF_INET, socket.SOCK_DGRAM, socket.IPPROTO_UDP)
                ms.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
                ms.bind(("", 0))
                ms.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_TTL, 255)
                ms.settimeout(0.05)
                ms.sendto(_build_mdns_ptr_query(), (MDNS_MULTICAST_ADDR, MDNS_PORT))
                mdns_sock = ms
            except OSError:
                mdns_sock = None

        send_probes()
        deadline = time.monotonic() + timeout
        second_burst_at = time.monotonic() + min(0.8, timeout / 2.0)
        sent_second = False

        while time.monotonic() < deadline:
            if not sent_second and time.monotonic() >= second_burst_at:
                sent_second = True
                send_probes()
                if mdns_sock is not None:
                    try:
                        mdns_sock.sendto(_build_mdns_ptr_query(), (MDNS_MULTICAST_ADDR, MDNS_PORT))
                    except OSError:
                        pass

            # Drain UDP discovery responses
            try:
                data, addr = udp_sock.recvfrom(513)
                src_ip, src_port = addr[0], addr[1]
                if UDP_PORT_BASE <= src_port < UDP_PORT_BASE + UDP_PORT_COUNT:
                    peer = decode_udp_response(data, src_ip, expected_nonce=nonce)
                    if peer is not None and peer.fingerprint != identity.fingerprint:
                        found[(peer.fingerprint, peer.host, peer.port)] = peer
            except socket.timeout:
                pass
            except OSError:
                break

            # Drain mDNS responses (if any unicast responses come back)
            if mdns_sock is not None:
                try:
                    mdata, maddr = mdns_sock.recvfrom(4096)
                    for peer in _parse_mdns_response(mdata, maddr[0]):
                        if peer.fingerprint != identity.fingerprint:
                            found.setdefault((peer.fingerprint, peer.host, peer.port), peer)
                except (socket.timeout, OSError):
                    pass

        if mdns_sock is not None:
            try:
                mdns_sock.close()
            except OSError:
                pass
    finally:
        udp_sock.close()

    # Deduplicate by fingerprint (keeping first/verified endpoint per fingerprint)
    candidates = list(found.values())
    if not verify_tls:
        dedup: Dict[str, PeerEndpoint] = {}
        for p in candidates:
            dedup.setdefault(p.fingerprint, p)
        return list(dedup.values())

    verified: Dict[str, PeerEndpoint] = {}
    for p in candidates:
        if p.fingerprint in verified:
            continue
        fp = probe_peer_tls(identity, p.host, p.port, expected_fingerprint=p.fingerprint, timeout=1.5)
        if fp == p.fingerprint:
            verified[fp] = p
    return list(verified.values())
