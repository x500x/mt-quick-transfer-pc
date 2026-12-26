"""MT Quick Transfer Sender (Client) — fully interoperable with MT Manager 2.26.13."""

from __future__ import annotations

import dataclasses
import io
import os
import socket
import threading
import time
import uuid
from pathlib import Path
from typing import Callable, List, Optional, Sequence, Tuple

from .identity import BufferedDataStream, TLSConnection, TransferIdentity
from .protocol import (
    MAGIC_FILE,
    MAGIC_TEXT,
    MAX_CHUNK_SIZE,
    MAX_PREVIEW_ITEMS,
    MAX_THUMBNAIL_BYTES,
    MAX_THUMBNAIL_DIM,
    MAX_TREE_DEPTH,
    NUM_DATA_LANES,
    FileSummary,
    ManifestEntry,
    PeerEndpoint,
    compress_text_payload,
    compute_verification_code,
    is_allowed_lan_address,
    normalize_device_type,
    sanitize_device_name,
    validate_transfer_path,
)

IMAGE_EXTS = frozenset((".jpg", ".jpeg", ".png", ".webp", ".bmp", ".gif"))


@dataclasses.dataclass
class SendResult:
    transfer_id: str
    peer_name: str
    peer_fingerprint: str
    peer_device_type: str
    verification_code: str
    entry_count: int
    total_bytes: int
    elapsed_seconds: float


def _dedup_top_name(name: str, is_dir: bool, seen: set[str]) -> str:
    """Match MT Manager's Ll/֨ܿܰ; top-level duplicate name resolution."""
    if name not in seen:
        seen.add(name)
        return name
    dot = -1 if is_dir else name.rfind(".")
    idx = 1
    while True:
        cand = f"{name} ({idx})" if dot <= 0 else f"{name[:dot]} ({idx}){name[dot:]}"
        if cand not in seen:
            seen.add(cand)
            return cand
        idx += 1


def _build_thumbnail_bytes(path: Path) -> Optional[bytes]:
    """Generate a <= 128x128 WebP thumbnail (<= 128 KiB) for image files if Pillow is available."""
    if not path.is_file() or path.suffix.lower() not in IMAGE_EXTS:
        return None
    try:
        from PIL import Image
    except ImportError:
        return None
    try:
        with Image.open(path) as img:
            img.thumbnail((MAX_THUMBNAIL_DIM, MAX_THUMBNAIL_DIM))
            if img.mode not in ("RGB", "RGBA"):
                img = img.convert("RGB")
            buf = io.BytesIO()
            try:
                img.save(buf, format="WEBP", quality=80)
            except Exception:
                buf = io.BytesIO()
                img.save(buf, format="PNG")
            data = buf.getvalue()
            if 0 < len(data) <= MAX_THUMBNAIL_BYTES:
                return data
    except Exception:
        return None
    return None


def collect_entries(
    paths: Sequence[str | os.PathLike[str]],
    generate_thumbnail: bool = True,
) -> Tuple[List[ManifestEntry], FileSummary, str, int]:
    """Collect files and directories into an MT-compatible manifest list & FileSummary."""
    if not paths:
        raise ValueError("At least one file or directory path is required")

    resolved = [Path(p).resolve() for p in paths]
    for p in resolved:
        if not p.exists():
            raise FileNotFoundError(f"Source does not exist: {p}")
        if not (p.is_file() or p.is_dir()):
            raise IOError(f"Unsupported source type: {p}")

    # Build summary preview names (up to 3 items; directories use "/" like Ll/֫ܿܰ;)
    preview_names: List[str] = []
    seen_types: set[str] = set()
    for p in resolved:
        if len(preview_names) >= MAX_PREVIEW_ITEMS:
            break
        if p.is_dir():
            key = "/"
            val = "/"
        else:
            key = p.suffix.lower() or p.name
            val = p.name
        if key not in seen_types:
            seen_types.add(key)
            preview_names.append(val)
    if not preview_names:
        p0 = resolved[0]
        preview_names.append("/" if p0.is_dir() else p0.name)

    thumb = _build_thumbnail_bytes(resolved[0]) if generate_thumbnail and len(resolved) == 1 else None
    summary = FileSummary(
        top_level_count=len(resolved),
        preview_names=preview_names,
        thumbnail_bytes=thumb,
    )

    entries: List[ManifestEntry] = []
    seen_top: set[str] = set()
    total_bytes = 0

    def walk_item(local: Path, rel_path: str, depth: int) -> None:
        nonlocal total_bytes
        if depth > MAX_TREE_DEPTH:
            raise IOError("Transfer tree exceeds limit")
        validate_transfer_path(rel_path)

        st = local.stat()
        is_dir = local.is_dir()
        if not is_dir and not local.is_file():
            raise IOError(f"Unsupported source type: {local}")
        size = 0 if is_dir else int(st.st_size)
        if size < 0:
            raise IOError("Invalid source size")
        mtime_ms = int(st.st_mtime * 1000)

        entries.append(
            ManifestEntry(
                ordinal=len(entries),
                rel_path=rel_path,
                is_dir=is_dir,
                size=size,
                last_modified_ms=mtime_ms,
                local_path=str(local),
            )
        )
        total_bytes += size

        if is_dir:
            children = sorted(local.iterdir(), key=lambda c: c.name)
            for child in children:
                if child.is_symlink():
                    continue
                walk_item(child, f"{rel_path}/{child.name}", depth + 1)

    for p in resolved:
        top_rel = _dedup_top_name(p.name, p.is_dir(), seen_top)
        walk_item(p, top_rel, 0)

    title = resolved[0].name
    return entries, summary, title, total_bytes


class QuickTransferSender:
    """MT Manager 2.26.13 compatible Quick Transfer sender client."""

    def __init__(
        self,
        identity: TransferIdentity,
        device_name: str = "Python-PC",
        device_type: str = "unknown",
        on_waiting_acceptance: Optional[Callable[[str, str, PeerEndpoint], None]] = None,
        on_progress: Optional[Callable[[int, int, str], None]] = None,
        on_log: Optional[Callable[[str], None]] = None,
    ) -> None:
        self.identity = identity
        self.device_name = sanitize_device_name(device_name)
        self.device_type = normalize_device_type(device_type)
        self._on_waiting_acceptance = on_waiting_acceptance
        self._on_progress = on_progress
        self._on_log = on_log
        self._ssl_ctx = self.identity.create_ssl_context(server_side=False)

    def _connect_peer(
        self, endpoints: Sequence[PeerEndpoint]
    ) -> Tuple[TLSConnection, PeerEndpoint, str]:
        if not endpoints:
            raise ValueError("No target peer endpoints provided")
        connect_timeout = 10.0 if len(endpoints) == 1 else 3.0
        last_exc: Optional[Exception] = None

        for ep in endpoints:
            if not is_allowed_lan_address(ep.host):
                last_exc = IOError(f"Invalid local transfer peer: {ep.host}")
                continue
            if ep.fingerprint and ep.fingerprint == self.identity.fingerprint:
                last_exc = IOError("Cannot transfer to local identity")
                continue

            raw: Optional[socket.socket] = None
            conn: Optional[TLSConnection] = None
            try:
                raw = socket.create_connection((ep.host, ep.port), timeout=connect_timeout)
                conn = TLSConnection(raw, self._ssl_ctx, server_side=False, timeout=connect_timeout)
                actual_fp = conn.handshake(timeout=connect_timeout)
                if ep.fingerprint and actual_fp != ep.fingerprint:
                    raise IOError("Transfer peer identity changed")
                conn.settimeout(120.0)
                return conn, ep, actual_fp
            except Exception as exc:
                last_exc = exc
                if conn is not None:
                    conn.close()
                elif raw is not None:
                    try:
                        raw.close()
                    except OSError:
                        pass
                continue

        raise ConnectionError(f"Unable to connect to transfer peer: {last_exc}") from last_exc

    def send_text(
        self,
        endpoints: Sequence[PeerEndpoint] | PeerEndpoint,
        text: str,
        syntax: str = "Text",
    ) -> SendResult:
        """Send text using MTT2 protocol (GZIP UTF-8 with preview verification)."""
        ep_list = [endpoints] if isinstance(endpoints, PeerEndpoint) else list(endpoints)
        gz_bytes, u16_len, preview = compress_text_payload(text)
        transfer_id = str(uuid.uuid4())
        t0 = time.monotonic()

        conn, chosen_ep, peer_fp = self._connect_peer(ep_list)
        try:
            stream = BufferedDataStream(conn)
            code = compute_verification_code(self.identity.fingerprint, peer_fp)

            # 1. Send MTT2 offer
            stream.write_int(MAGIC_TEXT)
            stream.write_utf(transfer_id)
            stream.write_utf(self.device_name)
            stream.write_utf(preview)
            stream.write_int(1)               # entry_count == 1
            stream.write_long(len(gz_bytes))  # total_bytes == compressed byte length
            stream.write_utf(self.device_type)
            stream.write_int(u16_len)         # text_length (UTF-16 code units)
            stream.write_utf(syntax or "Text")
            stream.flush()

            if self._on_waiting_acceptance:
                self._on_waiting_acceptance(code, peer_fp, chosen_ep)

            # 2. Wait for acceptance
            if not stream.read_bool():
                raise PermissionError("Transfer request rejected")
            peer_name = stream.read_utf()
            peer_dtype = normalize_device_type(stream.read_utf())

            # 3. Stream compressed text bytes in 8 KiB blocks
            sent = 0
            total = len(gz_bytes)
            view = memoryview(gz_bytes)
            while sent < total:
                chunk = view[sent : sent + 8192]
                stream.write_raw(chunk)
                sent += len(chunk)
                if self._on_progress:
                    self._on_progress(sent, total, preview)
            stream.flush()

            # 4. Wait for final transfer confirmation
            if not stream.read_bool():
                raise IOError("Receiver did not confirm transfer")

            return SendResult(
                transfer_id=transfer_id,
                peer_name=peer_name,
                peer_fingerprint=peer_fp,
                peer_device_type=peer_dtype,
                verification_code=code,
                entry_count=1,
                total_bytes=total,
                elapsed_seconds=time.monotonic() - t0,
            )
        finally:
            conn.close()

    def send_files(
        self,
        endpoints: Sequence[PeerEndpoint] | PeerEndpoint,
        paths: Sequence[str | os.PathLike[str]],
        generate_thumbnail: bool = True,
    ) -> SendResult:
        """Send files and/or directories using MTQ5 protocol (manifest + 4 parallel TLS lanes)."""
        ep_list = [endpoints] if isinstance(endpoints, PeerEndpoint) else list(endpoints)
        entries, summary, title, total_bytes = collect_entries(
            paths, generate_thumbnail=generate_thumbnail
        )
        transfer_id = str(uuid.uuid4())
        t0 = time.monotonic()

        conn, chosen_ep, peer_fp = self._connect_peer(ep_list)
        try:
            stream = BufferedDataStream(conn)
            code = compute_verification_code(self.identity.fingerprint, peer_fp)

            # 1. Send MTQ5 offer
            stream.write_int(MAGIC_FILE)
            stream.write_utf(transfer_id)
            stream.write_utf(self.device_name)
            stream.write_utf(title)
            stream.write_int(len(entries))
            stream.write_long(total_bytes)
            stream.write_utf(self.device_type)

            # Summary + optional thumbnail
            stream.write_int(summary.top_level_count)
            stream.write_byte(len(summary.preview_names))
            for pname in summary.preview_names:
                stream.write_utf(pname)
            thumb = summary.thumbnail_bytes
            stream.write_int(len(thumb) if thumb else 0)
            if thumb:
                stream.write_raw(thumb)
            stream.flush()

            if self._on_waiting_acceptance:
                self._on_waiting_acceptance(code, peer_fp, chosen_ep)

            # 2. Wait for acceptance
            if not stream.read_bool():
                raise PermissionError("Transfer request rejected")
            peer_name = stream.read_utf()
            peer_dtype = normalize_device_type(stream.read_utf())

            # 3. Manifest phase
            for entry in entries:
                p = Path(entry.local_path)
                if p.is_dir() != entry.is_dir:
                    raise IOError("Transfer source changed")
                if not entry.is_dir:
                    if not p.is_file() or p.stat().st_size != entry.size:
                        raise IOError("Transfer source changed")

                stream.write_utf(entry.rel_path)
                stream.write_bool(entry.is_dir)
                stream.write_long(entry.size)
                stream.write_long(entry.last_modified_ms)
                stream.flush()

                ack = stream.read_long()
                if ack != 0:
                    raise IOError(f"Invalid manifest acknowledgement: {ack}")

                if entry.is_dir or entry.size == 0:
                    entry.completed = True

            # Manifest end marker
            stream.write_int(MAGIC_FILE)
            stream.flush()

            # 4. Parallel 4-lane data transfer phase
            data_port = stream.read_int()
            data_token = stream.read_utf()
            if not (1 <= data_port <= 65535):
                raise IOError(f"Invalid transfer data port: {data_port}")

            self._serve_parallel_data(conn, stream, peer_fp, data_port, data_token, entries, total_bytes)

            # 5. Final confirmation
            if not stream.read_bool():
                raise IOError("Receiver did not confirm transfer")

            return SendResult(
                transfer_id=transfer_id,
                peer_name=peer_name,
                peer_fingerprint=peer_fp,
                peer_device_type=peer_dtype,
                verification_code=code,
                entry_count=len(entries),
                total_bytes=total_bytes,
                elapsed_seconds=time.monotonic() - t0,
            )
        finally:
            conn.close()

    def _serve_parallel_data(
        self,
        ctrl_conn: TLSConnection,
        ctrl_stream: BufferedDataStream,
        peer_fp: str,
        data_port: int,
        data_token: str,
        entries: List[ManifestEntry],
        total_bytes: int,
    ) -> None:
        peer_ip = ctrl_conn.peer_address[0]
        abort_event = threading.Event()
        first_error: List[Optional[Exception]] = [None]
        progress_lock = threading.Lock()
        bytes_sent = [0]
        open_conns: List[TLSConnection] = []
        open_conns_lock = threading.Lock()

        def set_error(exc: Exception) -> None:
            if first_error[0] is None:
                first_error[0] = exc
            abort_event.set()

        def lane_worker(lane_idx: int) -> None:
            raw: Optional[socket.socket] = None
            lane_conn: Optional[TLSConnection] = None
            open_fh = None
            open_ord = -1
            try:
                raw = socket.create_connection((peer_ip, data_port), timeout=10.0)
                lane_conn = TLSConnection(raw, self._ssl_ctx, server_side=False, timeout=10.0)
                with open_conns_lock:
                    open_conns.append(lane_conn)

                actual_fp = lane_conn.handshake(timeout=10.0)
                if actual_fp != peer_fp:
                    raise IOError("Transfer data peer identity changed")

                lane_conn.settimeout(120.0)
                lane_stream = BufferedDataStream(lane_conn)
                lane_stream.write_utf(data_token)
                lane_stream.write_int(lane_idx)
                lane_stream.flush()

                while not abort_event.is_set():
                    ordinal = lane_stream.read_int()
                    if ordinal == -1:
                        break
                    offset = lane_stream.read_long()
                    length = lane_stream.read_int()

                    if ordinal < 0 or ordinal >= len(entries):
                        raise IOError(f"Invalid transfer entry ordinal: {ordinal}")
                    entry = entries[ordinal]
                    if entry.is_dir:
                        raise IOError("Transfer source changed")
                    if offset < 0 or length <= 0 or length > MAX_CHUNK_SIZE or offset > entry.size - length:
                        raise IOError("Invalid transfer data range")

                    if open_ord != ordinal:
                        if open_fh is not None:
                            open_fh.close()
                            open_fh = None
                        p = Path(entry.local_path)
                        if not p.is_file() or p.stat().st_size != entry.size:
                            raise IOError("Transfer source changed")
                        open_fh = open(p, "rb")
                        open_ord = ordinal

                    assert open_fh is not None
                    open_fh.seek(offset)
                    rem = length
                    while rem > 0:
                        if abort_event.is_set():
                            raise IOError("Transfer canceled")
                        chunk = open_fh.read(min(65536, rem))
                        if not chunk:
                            raise IOError("Unexpected end of transfer source")
                        lane_stream.write_raw(chunk)
                        rem -= len(chunk)
                        with progress_lock:
                            bytes_sent[0] += len(chunk)
                            cur = bytes_sent[0]
                        if self._on_progress:
                            self._on_progress(cur, total_bytes, entry.rel_path)

                    if os.fstat(open_fh.fileno()).st_size != entry.size:
                        raise IOError("Transfer source changed while reading")
                    lane_stream.flush()
            except Exception as exc:
                set_error(exc)
            finally:
                if open_fh is not None:
                    try:
                        open_fh.close()
                    except OSError:
                        pass
                if lane_conn is not None:
                    lane_conn.close()
                elif raw is not None:
                    try:
                        raw.close()
                    except OSError:
                        pass

        threads = [
            threading.Thread(target=lane_worker, args=(i,), name=f"MT-SendLane-{i}", daemon=True)
            for i in range(NUM_DATA_LANES)
        ]
        for t in threads:
            t.start()

        try:
            # Read per-file completion ordinals from control socket until -1
            last_activity = time.monotonic()
            pending = bytearray()
            while True:
                if first_error[0] is not None:
                    raise first_error[0]
                try:
                    part = ctrl_stream.read_some(4 - len(pending), timeout=0.1)
                    pending.extend(part)
                    last_activity = time.monotonic()
                except TimeoutError:
                    if any(t.is_alive() for t in threads):
                        last_activity = time.monotonic()
                    elif time.monotonic() - last_activity > 120.0:
                        raise TimeoutError("Timed out waiting for transfer confirmation")
                    continue
                except EOFError as exc:
                    raise IOError("Receiver disconnected before transfer confirmation") from exc

                if len(pending) < 4:
                    continue

                confirmed_ord = int.from_bytes(pending, "big", signed=True)
                pending.clear()
                if confirmed_ord == -1:
                    break
                if confirmed_ord < 0 or confirmed_ord >= len(entries):
                    raise IOError(f"Invalid file confirmation: {confirmed_ord}")
                e = entries[confirmed_ord]
                if e.is_dir or e.completed:
                    raise IOError(f"Duplicate file confirmation: {confirmed_ord}")
                e.completed = True

            for t in threads:
                t.join(timeout=10.0)
            if first_error[0] is not None:
                raise first_error[0]
            if not all(e.completed for e in entries):
                raise IOError("Incomplete transfer files")
        except Exception:
            abort_event.set()
            with open_conns_lock:
                for c in open_conns:
                    c.close()
            for t in threads:
                t.join(timeout=3.0)
            raise
