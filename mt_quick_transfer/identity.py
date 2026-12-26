"""Cryptographic identity (RSA-2048 X.509 / PKCS#12) and TLSv1.2 mTLS stream wrapper."""

from __future__ import annotations

import datetime
import hashlib
import os
import secrets
import select
import socket
import struct
import time
from pathlib import Path
from typing import Optional, Tuple

from OpenSSL import SSL
from cryptography import x509
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import rsa
from cryptography.hazmat.primitives.serialization import pkcs12
from cryptography.x509.oid import NameOID

from .protocol import decode_mutf8, encode_mutf8


def _verify_mt_peer_cert(
    conn: SSL.Connection,
    x509_obj,
    errnum: int,
    depth: int,
    preverify_ok: int,
) -> bool:
    """Exact OpenSSL verify callback equivalent to MT Manager's Ll/ۢܿܰ; X509TrustManager:
    - Chain length == 1 (depth == 0; also checked post-handshake via get_peer_cert_chain)
    - RSA public key with modulus >= 2048 bits
    - Currently valid (not_valid_before <= now <= not_valid_after)
    - Valid self-signed signature
    """
    if depth != 0:
        return False
    try:
        cert = x509_obj.to_cryptography()
        pub = cert.public_key()
        if not isinstance(pub, rsa.RSAPublicKey) or pub.key_size < 2048:
            return False
        now = datetime.datetime.now(datetime.timezone.utc)
        if now < cert.not_valid_before_utc or now > cert.not_valid_after_utc:
            return False
        cert.verify_directly_issued_by(cert)
        return True
    except Exception:
        return False


class TransferIdentity:
    """Manages MT-compatible PKCS#12 RSA-2048 self-signed X.509 identity ('quick-transfer.p12')."""

    def __init__(self, private_key: rsa.RSAPrivateKey, certificate: x509.Certificate) -> None:
        self.private_key = private_key
        self.certificate = certificate
        self.cert_der: bytes = certificate.public_bytes(serialization.Encoding.DER)
        self.fingerprint: str = hashlib.sha256(self.cert_der).hexdigest()

    @classmethod
    def generate(cls) -> "TransferIdentity":
        """Generate a fresh RSA-2048 self-signed certificate matching MT Manager (Ll/ܿܿܰ;)."""
        key = rsa.generate_private_key(public_exponent=65537, key_size=2048)
        subject = x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, "MT Quick Transfer")])
        serial = secrets.randbits(128) + 1
        cert = (
            x509.CertificateBuilder()
            .subject_name(subject)
            .issuer_name(subject)
            .public_key(key.public_key())
            .serial_number(serial)
            .not_valid_before(datetime.datetime(1970, 1, 1, tzinfo=datetime.timezone.utc))
            .not_valid_after(datetime.datetime(2100, 1, 1, tzinfo=datetime.timezone.utc))
            .sign(key, hashes.SHA256())
        )
        return cls(key, cert)

    @classmethod
    def load_or_create(cls, p12_path: str | os.PathLike[str]) -> "TransferIdentity":
        """Load identity from PKCS#12 file (empty password, alias 'identity') or create & persist."""
        path = Path(p12_path)
        if path.is_file():
            raw = path.read_bytes()
            key, cert, _ = pkcs12.load_key_and_certificates(raw, password=b"")
            if key is None or cert is None:
                # Fallback if stored with None password
                key, cert, _ = pkcs12.load_key_and_certificates(raw, password=None)
            if not isinstance(key, rsa.RSAPrivateKey) or cert is None:
                raise ValueError(f"Invalid RSA identity in {path}")
            return cls(key, cert)

        ident = cls.generate()
        ident.save(path)
        return ident

    def save(self, p12_path: str | os.PathLike[str]) -> None:
        path = Path(p12_path)
        path.parent.mkdir(parents=True, exist_ok=True)
        p12_bytes = pkcs12.serialize_key_and_certificates(
            name=b"identity",
            key=self.private_key,
            cert=self.certificate,
            cas=None,
            encryption_algorithm=serialization.NoEncryption(),
        )
        tmp = path.with_suffix(path.suffix + ".tmp")
        tmp.write_bytes(p12_bytes)
        tmp.replace(path)

    def create_ssl_context(self, server_side: bool = False) -> SSL.Context:
        """Create a TLSv1.2-only mTLS OpenSSL Context matching MT Manager."""
        ctx = SSL.Context(SSL.TLS_METHOD)
        ctx.set_min_proto_version(SSL.TLS1_2_VERSION)
        ctx.set_max_proto_version(SSL.TLS1_2_VERSION)
        ctx.use_privatekey(self.private_key)
        ctx.use_certificate(self.certificate)
        # Empty client CA list (matches getAcceptedIssuers() returning X509Certificate[0])
        ctx.set_verify(SSL.VERIFY_PEER | SSL.VERIFY_FAIL_IF_NO_PEER_CERT, _verify_mt_peer_cert)
        # Ensure broad TLS 1.2 cipher compatibility with Android Conscrypt / BoringSSL / Java
        try:
            ctx.set_cipher_list(b"DEFAULT:@SECLEVEL=1")
        except SSL.Error:
            pass
        return ctx


class TLSConnection:
    """Blocking TLSv1.2 mTLS connection wrapper over pyOpenSSL with reliable timeouts."""

    def __init__(
        self,
        raw_sock: socket.socket,
        ssl_ctx: SSL.Context,
        server_side: bool,
        timeout: float = 10.0,
    ) -> None:
        self._raw = raw_sock
        self._server_side = server_side
        self._timeout = timeout
        self._closed = False
        try:
            self._raw.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        except OSError:
            pass
        # Put underlying socket in non-blocking mode and drive timeouts via select()
        self._raw.setblocking(False)
        self._conn = SSL.Connection(ssl_ctx, self._raw)
        if server_side:
            self._conn.set_accept_state()
        else:
            self._conn.set_connect_state()
        self._peer_fp: Optional[str] = None

    @property
    def peer_address(self) -> Tuple[str, int]:
        try:
            addr = self._raw.getpeername()
            return (addr[0], int(addr[1]))
        except OSError:
            return ("", 0)

    @property
    def local_address(self) -> Tuple[str, int]:
        addr = self._raw.getsockname()
        return (addr[0], int(addr[1]))

    def settimeout(self, timeout: float) -> None:
        self._timeout = timeout

    def gettimeout(self) -> float:
        return self._timeout

    def _wait(self, want_write: bool, deadline: float) -> None:
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise TimeoutError("TLS socket operation timed out")
        rlist = [] if want_write else [self._raw]
        wlist = [self._raw] if want_write else []
        r, w, _ = select.select(rlist, wlist, [], remaining)
        if not r and not w:
            raise TimeoutError("TLS socket operation timed out")

    def handshake(self, timeout: Optional[float] = None) -> str:
        """Complete TLSv1.2 mTLS handshake and return peer's 64-char hex SHA-256 fingerprint."""
        t = self._timeout if timeout is None else timeout
        deadline = time.monotonic() + t
        while True:
            try:
                self._conn.do_handshake()
                break
            except SSL.WantReadError:
                self._wait(False, deadline)
            except SSL.WantWriteError:
                self._wait(True, deadline)
            except SSL.ZeroReturnError as exc:
                raise EOFError("Peer closed connection during TLS handshake") from exc
            except SSL.SysCallError as exc:
                raise ConnectionError(f"TLS handshake syscall error: {exc}") from exc
            except SSL.Error as exc:
                raise ConnectionError(f"TLS handshake failed: {exc}") from exc

        peer_cert = self._conn.get_peer_certificate()
        if peer_cert is None:
            raise ConnectionError("Missing peer certificate")
        raw_chain = self._conn.get_peer_cert_chain() or []
        expected_chain_len = 0 if self._server_side else 1
        if len(raw_chain) != expected_chain_len:
            raise ConnectionError("Invalid transfer certificate chain")
        verified_chain = self._conn.get_verified_chain()
        if not verified_chain or len(verified_chain) != 1:
            raise ConnectionError("Invalid transfer certificate chain")
        der = peer_cert.to_cryptography().public_bytes(serialization.Encoding.DER)
        self._peer_fp = hashlib.sha256(der).hexdigest()
        return self._peer_fp

    @property
    def peer_fingerprint(self) -> str:
        if self._peer_fp is None:
            raise RuntimeError("TLS handshake not completed yet")
        return self._peer_fp

    def recv(self, size: int, timeout: Optional[float] = None) -> bytes:
        """Read up to `size` bytes. Returns b'' on clean EOF, raises TimeoutError on timeout."""
        t = self._timeout if timeout is None else timeout
        deadline = time.monotonic() + t
        while True:
            try:
                return self._conn.recv(size)
            except SSL.WantReadError:
                self._wait(False, deadline)
            except SSL.WantWriteError:
                self._wait(True, deadline)
            except SSL.ZeroReturnError:
                return b""
            except SSL.SysCallError as exc:
                err_code = exc.args[0] if exc.args else None
                if err_code in (-1, 0):
                    return b""
                raise ConnectionError(f"TLS read error: {exc}") from exc
            except SSL.Error as exc:
                raise ConnectionError(f"TLS read error: {exc}") from exc

    def send_all(self, data: bytes | memoryview, timeout: Optional[float] = None) -> None:
        """Send all bytes over TLS."""
        view = memoryview(data)
        total = len(view)
        sent = 0
        t = self._timeout if timeout is None else timeout
        deadline = time.monotonic() + t
        while sent < total:
            try:
                # pyOpenSSL accepts bytes or memoryview
                n = self._conn.send(view[sent : sent + 65536])
                if n <= 0:
                    raise ConnectionError("TLS connection closed while writing")
                sent += n
            except SSL.WantReadError:
                self._wait(False, deadline)
            except SSL.WantWriteError:
                self._wait(True, deadline)
            except SSL.ZeroReturnError as exc:
                raise ConnectionError("Peer closed TLS connection while writing") from exc
            except SSL.SysCallError as exc:
                raise ConnectionError(f"TLS write error: {exc}") from exc
            except SSL.Error as exc:
                raise ConnectionError(f"TLS write error: {exc}") from exc

    def check_unexpected_data_or_eof(self, timeout: float = 0.005) -> None:
        """Non-blocking probe matching Ll/ۘ۫ܰ;->᩹() / Ll/۠ܿܰ;->__():
        Raises EOFError if peer disconnected, or IOError if unexpected bytes arrived.
        Returns normally if idle (timed out).
        """
        try:
            data = self.recv(1, timeout=timeout)
        except TimeoutError:
            return
        if not data:
            raise EOFError("Peer disconnected")
        raise IOError("Unexpected data received on control channel")

    def close(self) -> None:
        if self._closed:
            return
        self._closed = True
        try:
            self._conn.shutdown()
        except Exception:
            pass
        try:
            self._conn.close()
        except Exception:
            pass
        try:
            self._raw.close()
        except Exception:
            pass

    def __enter__(self) -> "TLSConnection":
        return self

    def __exit__(self, *args) -> None:
        self.close()


class BufferedDataStream:
    """Java DataInputStream + DataOutputStream (big-endian) over a TLSConnection."""

    def __init__(self, conn: TLSConnection, buf_size: int = 65536) -> None:
        self.conn = conn
        self._rbuf = bytearray()
        self._rpos = 0
        self._wbuf = bytearray()
        self._buf_size = buf_size

    def _fill(self, needed: int, timeout: Optional[float] = None) -> None:
        avail = len(self._rbuf) - self._rpos
        if avail >= needed:
            return
        if self._rpos > 0:
            del self._rbuf[: self._rpos]
            self._rpos = 0
        while len(self._rbuf) < needed:
            chunk = self.conn.recv(max(self._buf_size, needed - len(self._rbuf)), timeout=timeout)
            if not chunk:
                raise EOFError("Unexpected EOF on TLS stream")
            self._rbuf.extend(chunk)

    def read_exact(self, n: int, timeout: Optional[float] = None) -> bytes:
        if n == 0:
            return b""
        self._fill(n, timeout=timeout)
        start = self._rpos
        end = start + n
        out = bytes(self._rbuf[start:end])
        self._rpos = end
        if self._rpos == len(self._rbuf):
            self._rbuf.clear()
            self._rpos = 0
        return out

    def read_some(self, max_len: int, timeout: Optional[float] = None) -> bytes:
        avail = len(self._rbuf) - self._rpos
        if avail > 0:
            take = min(avail, max_len)
            start = self._rpos
            self._rpos += take
            out = bytes(self._rbuf[start : start + take])
            if self._rpos == len(self._rbuf):
                self._rbuf.clear()
                self._rpos = 0
            return out
        chunk = self.conn.recv(max_len, timeout=timeout)
        if not chunk:
            raise EOFError("Unexpected EOF on TLS stream")
        return chunk

    def read_bool(self, timeout: Optional[float] = None) -> bool:
        return self.read_exact(1, timeout=timeout)[0] != 0

    def read_ubyte(self, timeout: Optional[float] = None) -> int:
        return self.read_exact(1, timeout=timeout)[0]

    def read_int(self, timeout: Optional[float] = None) -> int:
        return struct.unpack(">i", self.read_exact(4, timeout=timeout))[0]

    def read_long(self, timeout: Optional[float] = None) -> int:
        return struct.unpack(">q", self.read_exact(8, timeout=timeout))[0]

    def read_utf(self, timeout: Optional[float] = None) -> str:
        (byte_len,) = struct.unpack(">H", self.read_exact(2, timeout=timeout))
        raw = self.read_exact(byte_len, timeout=timeout)
        return decode_mutf8(raw)

    def write_raw(self, data: bytes | memoryview) -> None:
        if len(data) >= self._buf_size:
            self.flush()
            self.conn.send_all(data)
            return
        self._wbuf.extend(data)
        if len(self._wbuf) >= self._buf_size:
            self.flush()

    def write_bool(self, value: bool) -> None:
        self._wbuf.append(1 if value else 0)

    def write_byte(self, value: int) -> None:
        self._wbuf.append(value & 0xFF)

    def write_int(self, value: int) -> None:
        self._wbuf.extend(struct.pack(">i", value))

    def write_long(self, value: int) -> None:
        self._wbuf.extend(struct.pack(">q", value))

    def write_utf(self, s: str) -> None:
        raw = encode_mutf8(s)
        if len(raw) > 65535:
            raise ValueError(f"MUTF-8 string too long ({len(raw)} bytes > 65535)")
        self._wbuf.extend(struct.pack(">H", len(raw)))
        self._wbuf.extend(raw)

    def flush(self) -> None:
        if self._wbuf:
            self.conn.send_all(self._wbuf)
            self._wbuf.clear()

    def check_idle_or_eof(self, timeout: float = 0.005) -> None:
        if len(self._rbuf) - self._rpos > 0:
            raise IOError("Unexpected data buffered on control channel")
        self.conn.check_unexpected_data_or_eof(timeout=timeout)
