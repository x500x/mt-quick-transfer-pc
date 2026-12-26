"""MT Quick Transfer Receiver (Server) — fully interoperable with MT Manager 2.26.13."""

from __future__ import annotations

import collections
import dataclasses
import os
import socket
import threading
import time
import uuid
from pathlib import Path
from typing import Callable, Deque, Dict, List, Optional, Tuple

from .discovery import MdnsDiscoveryResponder, UdpDiscoveryResponder
from .identity import BufferedDataStream, TLSConnection, TransferIdentity
from .protocol import (
    DEFAULT_CHUNK_SIZE,
    MAGIC_FILE,
    MAGIC_TEXT,
    MAX_CHUNK_SIZE,
    MAX_DEVICE_NAME_CHARS,
    MAX_PIPELINE_DEPTH,
    MAX_PREVIEW_ITEMS,
    MAX_TEXT_PREVIEW_CHARS,
    MAX_THUMBNAIL_BYTES,
    MAX_TITLE_CHARS,
    NUM_DATA_LANES,
    SMALL_FILE_THRESHOLD,
    FileSummary,
    ManifestEntry,
    TransferOffer,
    compute_verification_code,
    decompress_text_payload,
    encode_qr_payload,
    get_local_ipv4_addresses,
    is_allowed_lan_address,
    is_valid_uuid_canonical,
    normalize_device_type,
    sanitize_device_name,
    utf16_len,
    validate_compressed_text_size,
    validate_transfer_path,
)


@dataclasses.dataclass
class ReceiveResult:
    offer: TransferOffer
    accepted: bool
    saved_paths: List[str] = dataclasses.field(default_factory=list)
    received_text: Optional[str] = None
    bytes_transferred: int = 0
    skipped_count: int = 0
    elapsed_seconds: float = 0.0


_WIN_RESERVED_NAMES = frozenset(
    {"CON", "PRN", "AUX", "NUL"}
    | {f"COM{i}" for i in range(1, 10)}
    | {f"LPT{i}" for i in range(1, 10)}
)


def _sanitize_local_component(name: str) -> str:
    """Sanitize Android/POSIX path components on Windows so illegal chars & DOS names succeed."""
    if os.name != "nt":
        return name
    out = "".join("_" if (ord(c) < 0x20 or c in '<>:"/\\|?*') else c for c in name)
    out = out.rstrip(" .")
    if not out or out in (".", ".."):
        return "_unnamed"
    stem = out.split(".", 1)[0].upper()
    if stem in _WIN_RESERVED_NAMES:
        out = "_" + out
    return out


def _norm_claim_key(path: Path) -> str:
    s = str(path)
    return s.casefold() if os.name == "nt" else s


def _resolve_unique_dest_path(
    parent_dir: Path,
    safe_name: str,
    is_dir: bool,
    avoid_disk_existing: bool,
    batch_claimed: set[str],
) -> Path:
    """Resolve naming collisions ('foo.txt' -> 'foo (1).txt') across same-batch siblings & disk."""
    def is_taken(p: Path) -> bool:
        if _norm_claim_key(p) in batch_claimed:
            return True
        if avoid_disk_existing and p.exists():
            return True
        return False

    candidate = parent_dir / safe_name
    if not is_taken(candidate):
        return candidate
    dot = -1 if is_dir else safe_name.rfind(".")
    idx = 1
    while True:
        if dot <= 0:
            alt = f"{safe_name} ({idx})"
        else:
            alt = f"{safe_name[:dot]} ({idx}){safe_name[dot:]}"
        candidate = parent_dir / alt
        if not is_taken(candidate):
            return candidate
        idx += 1


class _ActiveFileWriter:
    """Thread-safe random-access writer for a single received file across parallel lanes."""

    def __init__(self, entry: ManifestEntry) -> None:
        self.entry = entry
        self.lock = threading.Lock()
        self.fh = None
        self.bytes_written = 0

    def write_chunk(self, offset: int, data: bytes) -> bool:
        """Write chunk at exact offset; returns True if file is now completely written."""
        with self.lock:
            if self.fh is None:
                parent = Path(self.entry.local_path).parent
                parent.mkdir(parents=True, exist_ok=True)
                self.fh = open(self.entry.local_path, "w+b")
            self.fh.seek(offset)
            self.fh.write(data)
            self.bytes_written += len(data)
            if self.bytes_written >= self.entry.size:
                self.fh.flush()
                self.fh.close()
                self.fh = None
                self.entry.completed = True
                if self.entry.last_modified_ms > 0:
                    try:
                        ts = self.entry.last_modified_ms / 1000.0
                        os.utime(self.entry.local_path, (ts, ts))
                    except OSError:
                        pass
                return True
            return False

    def close(self) -> None:
        with self.lock:
            if self.fh is not None:
                try:
                    self.fh.close()
                except OSError:
                    pass
                self.fh = None


class QuickTransferReceiver:
    """MT Manager 2.26.13 compatible Quick Transfer receiver server."""

    def __init__(
        self,
        identity: TransferIdentity,
        save_dir: str | os.PathLike[str],
        device_name: str = "Python-PC",
        device_type: str = "unknown",
        port: int = 0,
        bind_host: str = "0.0.0.0",
        conflict_policy: str = "rename",
        enable_udp_discovery: bool = True,
        enable_mdns_discovery: bool = True,
        on_offer: Optional[Callable[[TransferOffer], bool]] = None,
        on_progress: Optional[Callable[[int, int, str], None]] = None,
        on_complete: Optional[Callable[[ReceiveResult], None]] = None,
        on_error: Optional[Callable[[Exception], None]] = None,
        on_log: Optional[Callable[[str], None]] = None,
    ) -> None:
        self.identity = identity
        self.save_dir = Path(save_dir).resolve()
        self.device_name = sanitize_device_name(device_name)
        self.device_type = normalize_device_type(device_type)
        if conflict_policy not in ("rename", "overwrite", "skip"):
            raise ValueError(f"Unsupported conflict_policy: {conflict_policy!r}")
        self.conflict_policy = conflict_policy
        self._requested_port = port
        self._bind_host = bind_host
        self._enable_udp = enable_udp_discovery
        self._enable_mdns = enable_mdns_discovery

        self._on_offer = on_offer
        self._on_progress = on_progress
        self._on_complete = on_complete
        self._on_error = on_error
        self._on_log = on_log

        self._server_sock: Optional[socket.socket] = None
        self._ssl_ctx = self.identity.create_ssl_context(server_side=True)
        self.listen_port: int = 0
        self.udp_port: Optional[int] = None
        self.mdns_active: bool = False

        self._udp_responder: Optional[UdpDiscoveryResponder] = None
        self._mdns_responder: Optional[MdnsDiscoveryResponder] = None
        self._stop = threading.Event()
        self._accept_thread: Optional[threading.Thread] = None
        self._busy_lock = threading.Lock()
        self._seen_transfer_ids: set[str] = set()

    def _log(self, msg: str) -> None:
        if self._on_log:
            self._on_log(msg)

    def start(self) -> int:
        self.save_dir.mkdir(parents=True, exist_ok=True)
        srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        srv.bind((self._bind_host, self._requested_port))
        srv.listen(16)
        srv.settimeout(0.5)
        self._server_sock = srv
        self.listen_port = int(srv.getsockname()[1])

        if self._enable_udp:
            try:
                self._udp_responder = UdpDiscoveryResponder(
                    tcp_port=self.listen_port,
                    device_name=self.device_name,
                    fingerprint=self.identity.fingerprint,
                    device_type=self.device_type,
                )
                self.udp_port = self._udp_responder.start()
            except OSError as exc:
                self._log(f"UDP discovery responder unavailable: {exc}")
                self._udp_responder = None

        if self._enable_mdns:
            self._mdns_responder = MdnsDiscoveryResponder(
                tcp_port=self.listen_port,
                device_name=self.device_name,
                fingerprint=self.identity.fingerprint,
                device_type=self.device_type,
            )
            self.mdns_active = self._mdns_responder.start()

        self._stop.clear()
        self._accept_thread = threading.Thread(
            target=self._accept_loop, name="MT-QuickTransfer-Listener", daemon=True
        )
        self._accept_thread.start()
        return self.listen_port

    def get_qr_payload(self, ipv4_addresses: Optional[List[str]] = None) -> Optional[str]:
        if not self.listen_port:
            return None
        ips = ipv4_addresses if ipv4_addresses is not None else get_local_ipv4_addresses()
        if not ips:
            return None
        return encode_qr_payload(
            fingerprint=self.identity.fingerprint,
            port=self.listen_port,
            ipv4_addresses=ips,
            device_name=self.device_name,
        )

    def stop(self) -> None:
        self._stop.set()
        if self._udp_responder is not None:
            self._udp_responder.stop()
            self._udp_responder = None
        if self._mdns_responder is not None:
            self._mdns_responder.stop()
            self._mdns_responder = None
        if self._server_sock is not None:
            try:
                self._server_sock.close()
            except OSError:
                pass
            self._server_sock = None
        if self._accept_thread is not None:
            self._accept_thread.join(timeout=2.0)
            self._accept_thread = None

    def _accept_loop(self) -> None:
        assert self._server_sock is not None
        while not self._stop.is_set():
            try:
                raw, addr = self._server_sock.accept()
            except socket.timeout:
                continue
            except OSError:
                break

            peer_ip = addr[0]
            if not is_allowed_lan_address(peer_ip):
                raw.close()
                continue

            # Handle TLS handshake & initial 4-byte magic in a short worker thread
            # so a slow discovery TLS probe doesn't block other incoming connections.
            threading.Thread(
                target=self._handle_connection,
                args=(raw, addr),
                name=f"MT-Conn-{peer_ip}",
                daemon=True,
            ).start()

    def _handle_connection(self, raw: socket.socket, addr: Tuple[str, int]) -> None:
        conn: Optional[TLSConnection] = None
        acquired = False
        try:
            conn = TLSConnection(raw, self._ssl_ctx, server_side=True, timeout=10.0)
            sender_fp = conn.handshake(timeout=10.0)
            stream = BufferedDataStream(conn)

            try:
                magic = stream.read_int(timeout=10.0)
            except EOFError:
                # Normal discovery TLS liveness/identity probe from MT Manager!
                return

            if magic == MAGIC_FILE:
                is_text = False
            elif magic == MAGIC_TEXT:
                is_text = True
            else:
                raise IOError(f"Unsupported transfer protocol magic: 0x{magic & 0xFFFFFFFF:08x}")

            if not self._busy_lock.acquire(blocking=False):
                self._log(f"Rejecting concurrent connection from {addr[0]}:{addr[1]} (busy)")
                return
            acquired = True

            conn.settimeout(120.0)
            result = self._handle_transfer(conn, stream, sender_fp, is_text, addr)
            if self._on_complete:
                self._on_complete(result)
        except Exception as exc:
            if self._on_error:
                self._on_error(exc)
            else:
                self._log(f"Transfer error from {addr[0]}:{addr[1]}: {exc}")
        finally:
            if acquired:
                self._busy_lock.release()
            if conn is not None:
                conn.close()
            else:
                try:
                    raw.close()
                except OSError:
                    pass

    def _handle_transfer(
        self,
        conn: TLSConnection,
        stream: BufferedDataStream,
        sender_fp: str,
        is_text: bool,
        addr: Tuple[str, int],
    ) -> ReceiveResult:
        t0 = time.monotonic()

        # 1. Read offer (exact match with Ll/ۧ۟᩶;->run())
        transfer_id = stream.read_utf()
        if not is_valid_uuid_canonical(transfer_id):
            raise IOError(f"Invalid transfer id: {transfer_id!r}")
        sender_name = stream.read_utf()
        title = stream.read_utf()
        entry_count = stream.read_int()
        total_bytes = stream.read_long()

        if (
            utf16_len(sender_name) > MAX_DEVICE_NAME_CHARS
            or utf16_len(title) > MAX_TITLE_CHARS
            or entry_count < 1
            or total_bytes < 0
        ):
            raise IOError("Invalid transfer offer")
        if transfer_id in self._seen_transfer_ids:
            raise IOError("Transfer already exists")

        sender_dtype = normalize_device_type(stream.read_utf())

        file_summary: Optional[FileSummary] = None
        text_length = -1
        text_syntax = "Text"

        if is_text:
            text_length = stream.read_int()
            text_syntax = stream.read_utf()
            validate_compressed_text_size(text_length, total_bytes)
            if entry_count != 1 or utf16_len(title) > MAX_TEXT_PREVIEW_CHARS:
                raise IOError("Invalid text preview")
        else:
            top_level_count = stream.read_int()
            preview_count = stream.read_ubyte()
            if (
                top_level_count < 1
                or top_level_count > entry_count
                or preview_count < 1
                or preview_count > MAX_PREVIEW_ITEMS
                or preview_count > top_level_count
            ):
                raise IOError("Invalid transfer summary")
            preview_names: List[str] = []
            for _ in range(preview_count):
                pname = stream.read_utf()
                if not pname or utf16_len(pname) > MAX_TITLE_CHARS:
                    raise IOError("Invalid transfer preview")
                preview_names.append(pname)
            thumb_len = stream.read_int()
            if thumb_len < 0 or thumb_len > MAX_THUMBNAIL_BYTES:
                raise IOError("Invalid transfer thumbnail length")
            thumb_bytes = stream.read_exact(thumb_len) if thumb_len > 0 else None
            file_summary = FileSummary(
                top_level_count=top_level_count,
                preview_names=preview_names,
                thumbnail_bytes=thumb_bytes,
            )

        code = compute_verification_code(sender_fp, self.identity.fingerprint)
        offer = TransferOffer(
            transfer_id=transfer_id,
            is_text=is_text,
            sender_name=sender_name,
            sender_fingerprint=sender_fp,
            sender_device_type=sender_dtype,
            title=title,
            entry_count=entry_count,
            total_bytes=total_bytes,
            verification_code=code,
            remote_addr=addr,
            file_summary=file_summary,
            text_length=text_length,
            text_syntax=text_syntax,
        )

        # 2. Wait for user acceptance decision
        accepted = True if self._on_offer is None else bool(self._on_offer(offer))
        stream.write_bool(accepted)
        stream.flush()
        if not accepted:
            return ReceiveResult(
                offer=offer,
                accepted=False,
                elapsed_seconds=time.monotonic() - t0,
            )

        self._seen_transfer_ids.add(transfer_id)

        # 3. Send receiver identity metadata
        stream.write_utf(self.device_name)
        stream.write_utf(self.device_type)
        stream.flush()

        # 4. Transfer body
        if is_text:
            buf = bytearray()
            remaining = total_bytes
            while remaining > 0:
                chunk = stream.read_exact(min(8192, remaining))
                buf.extend(chunk)
                remaining -= len(chunk)
                if self._on_progress:
                    self._on_progress(len(buf), total_bytes, title)
            text = decompress_text_payload(bytes(buf), text_length, expected_preview=title)
            stream.write_bool(True)
            stream.flush()
            return ReceiveResult(
                offer=offer,
                accepted=True,
                received_text=text,
                bytes_transferred=total_bytes,
                elapsed_seconds=time.monotonic() - t0,
            )

        # File mode (MTQ5)
        entries: List[ManifestEntry] = []
        try:
            entries = self._receive_manifest_and_files(conn, stream, offer)
        except Exception:
            # Cleanup incomplete files just like MT Manager (never delete skipped pre-existing files!)
            for e in entries:
                if not e.is_dir and not e.completed and not e.skipped and e.local_path:
                    try:
                        p = Path(e.local_path)
                        if p.is_file():
                            p.unlink()
                    except OSError:
                        pass
            raise

        # 5. Final confirmation
        stream.write_bool(True)
        stream.flush()

        saved_top = [e.local_path for e in entries if "/" not in e.rel_path]
        written_bytes = sum(e.size for e in entries if not e.is_dir and not e.skipped)
        skipped_files = sum(1 for e in entries if not e.is_dir and e.skipped)
        return ReceiveResult(
            offer=offer,
            accepted=True,
            saved_paths=saved_top,
            bytes_transferred=written_bytes,
            skipped_count=skipped_files,
            elapsed_seconds=time.monotonic() - t0,
        )

    def _receive_manifest_and_files(
        self,
        ctrl_conn: TLSConnection,
        ctrl_stream: BufferedDataStream,
        offer: TransferOffer,
    ) -> List[ManifestEntry]:
        self.save_dir.mkdir(parents=True, exist_ok=True)
        policy = self.conflict_policy
        entries: List[ManifestEntry] = []
        entries_by_path: Dict[str, ManifestEntry] = {}
        batch_claimed: set[str] = set()
        accumulated_bytes = 0

        # Phase A: Manifest loop
        for ordinal in range(offer.entry_count):
            rel_path = ctrl_stream.read_utf()
            is_dir = ctrl_stream.read_bool()
            size = ctrl_stream.read_long()
            last_mod_ms = ctrl_stream.read_long()

            validate_transfer_path(rel_path)
            if size < 0 or (is_dir and size != 0) or size > offer.total_bytes - accumulated_bytes:
                raise IOError("Invalid entry size")
            if rel_path in entries_by_path:
                raise IOError("Duplicate manifest path")

            slash = rel_path.rfind("/")
            parent_skipped = False
            if slash < 0:
                parent_dir = self.save_dir
                safe_name = _sanitize_local_component(rel_path)
            else:
                parent_rel = rel_path[:slash]
                parent_entry = entries_by_path.get(parent_rel)
                if parent_entry is None or not parent_entry.is_dir or not parent_entry.completed:
                    raise IOError("Missing parent directory")
                parent_dir = Path(parent_entry.local_path)
                safe_name = _sanitize_local_component(rel_path[slash + 1 :])
                parent_skipped = parent_entry.skipped

            skipped = False
            completed = False
            if parent_skipped:
                dst = parent_dir / safe_name
                skipped = True
                completed = True
            else:
                cand = parent_dir / safe_name
                in_batch_collision = _norm_claim_key(cand) in batch_claimed
                if policy == "rename":
                    dst = _resolve_unique_dest_path(parent_dir, safe_name, is_dir, True, batch_claimed)
                elif policy == "overwrite":
                    dst = (
                        _resolve_unique_dest_path(parent_dir, safe_name, is_dir, False, batch_claimed)
                        if in_batch_collision
                        else cand
                    )
                    if dst.exists():
                        existing_is_dir = dst.is_dir()
                        if is_dir and not existing_is_dir:
                            try:
                                dst.unlink()
                            except OSError:
                                dst = _resolve_unique_dest_path(parent_dir, safe_name, True, True, batch_claimed)
                        elif not is_dir and existing_is_dir:
                            dst = _resolve_unique_dest_path(parent_dir, safe_name, False, True, batch_claimed)
                else:  # "skip"
                    dst = (
                        _resolve_unique_dest_path(parent_dir, safe_name, is_dir, False, batch_claimed)
                        if in_batch_collision
                        else cand
                    )
                    if dst.exists():
                        if is_dir and dst.is_dir():
                            pass  # Merge into existing directory; evaluate children individually
                        else:
                            skipped = True
                            completed = True
                batch_claimed.add(_norm_claim_key(dst))

            entry = ManifestEntry(
                ordinal=ordinal,
                rel_path=rel_path,
                is_dir=is_dir,
                size=size,
                last_modified_ms=last_mod_ms,
                local_path=str(dst),
                completed=completed,
                skipped=skipped,
            )

            if not entry.skipped:
                if is_dir:
                    dst.mkdir(parents=True, exist_ok=True)
                    entry.completed = True
                else:
                    should_touch_now = (size == 0) or (slash < 0 and policy == "rename")
                    if should_touch_now:
                        dst.parent.mkdir(parents=True, exist_ok=True)
                        with open(dst, "wb"):
                            pass
                    if size == 0:
                        entry.completed = True
                        if last_mod_ms > 0:
                            try:
                                ts = last_mod_ms / 1000.0
                                os.utime(dst, (ts, ts))
                            except OSError:
                                pass

            entries.append(entry)
            entries_by_path[rel_path] = entry
            accumulated_bytes += size

            # Per-entry manifest acknowledgement (must be 0L)
            ctrl_stream.write_long(0)
            ctrl_stream.flush()

        if accumulated_bytes != offer.total_bytes:
            raise IOError("Incomplete transfer manifest")

        end_magic = ctrl_stream.read_int()
        if end_magic != MAGIC_FILE:
            raise IOError("Incomplete transfer manifest")

        # Phase B: Parallel 4-lane data transfer (ALWAYS runs even if total_bytes == 0!)
        self._receive_parallel_data(ctrl_conn, ctrl_stream, offer, entries)
        return entries

    def _receive_parallel_data(
        self,
        ctrl_conn: TLSConnection,
        ctrl_stream: BufferedDataStream,
        offer: TransferOffer,
        entries: List[ManifestEntry],
    ) -> None:
        # Build work queue of (entry, offset, length) chunks for all non-empty non-skipped files
        chunk_queue: Deque[Tuple[ManifestEntry, int, int]] = collections.deque()
        writers: Dict[int, _ActiveFileWriter] = {}
        skipped_bytes = 0
        for e in entries:
            if e.is_dir or e.size == 0:
                continue
            if e.skipped:
                skipped_bytes += e.size
                continue
            writers[e.ordinal] = _ActiveFileWriter(e)
            if e.size <= SMALL_FILE_THRESHOLD:
                chunk_queue.append((e, 0, e.size))
            else:
                chunk_sz = min(MAX_CHUNK_SIZE, DEFAULT_CHUNK_SIZE if e.size <= 16 * 1024 * 1024 else MAX_CHUNK_SIZE)
                off = 0
                while off < e.size:
                    ln = min(chunk_sz, e.size - off)
                    chunk_queue.append((e, off, ln))
                    off += ln

        queue_lock = threading.Lock()
        ctrl_write_lock = threading.Lock()
        accept_lock = threading.Lock()
        seen_lanes = [False] * NUM_DATA_LANES
        seen_lanes_lock = threading.Lock()
        progress_lock = threading.Lock()
        bytes_done = [skipped_bytes]
        abort_event = threading.Event()
        first_error: List[Optional[Exception]] = [None]
        open_conns: List[TLSConnection] = []
        open_conns_lock = threading.Lock()

        def set_error(exc: Exception) -> None:
            if first_error[0] is None:
                first_error[0] = exc
            abort_event.set()

        # Bind ephemeral data TLS server socket on control socket's local IP
        local_ip = ctrl_conn.local_address[0]
        data_srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        try:
            data_srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            data_srv.bind((local_ip, 0))
            data_srv.listen(NUM_DATA_LANES)
            data_srv.settimeout(10.0)
            data_port = int(data_srv.getsockname()[1])
            data_token = str(uuid.uuid4())

            ctrl_stream.write_int(data_port)
            ctrl_stream.write_utf(data_token)
            ctrl_stream.flush()

            def lane_worker() -> None:
                lane_conn: Optional[TLSConnection] = None
                try:
                    with accept_lock:
                        if abort_event.is_set():
                            return
                        raw_lane, _ = data_srv.accept()
                    lane_conn = TLSConnection(raw_lane, self._ssl_ctx, server_side=True, timeout=10.0)
                    with open_conns_lock:
                        open_conns.append(lane_conn)

                    lane_fp = lane_conn.handshake(timeout=10.0)
                    if lane_fp != offer.sender_fingerprint:
                        raise IOError("Transfer data peer identity changed")

                    lane_stream = BufferedDataStream(lane_conn)
                    tok = lane_stream.read_utf(timeout=10.0)
                    if tok != data_token:
                        raise IOError("Invalid transfer data token")
                    lane_idx = lane_stream.read_int(timeout=10.0)
                    with seen_lanes_lock:
                        if lane_idx < 0 or lane_idx >= NUM_DATA_LANES or seen_lanes[lane_idx]:
                            raise IOError("Invalid transfer data lane")
                        seen_lanes[lane_idx] = True

                    lane_conn.settimeout(120.0)

                    # Pipelined pull loop (up to MAX_PIPELINE_DEPTH in flight per lane)
                    inflight: Deque[Tuple[ManifestEntry, int, int]] = collections.deque()

                    def enqueue_more() -> None:
                        while len(inflight) < MAX_PIPELINE_DEPTH:
                            with queue_lock:
                                if not chunk_queue:
                                    break
                                item = chunk_queue.popleft()
                            inflight.append(item)
                            e_obj, off, ln = item
                            lane_stream.write_int(e_obj.ordinal)
                            lane_stream.write_long(off)
                            lane_stream.write_int(ln)

                    while not abort_event.is_set():
                        enqueue_more()
                        if not inflight:
                            lane_stream.write_int(-1)
                            lane_stream.flush()
                            break
                        lane_stream.flush()

                        e_obj, off, ln = inflight.popleft()
                        buf = bytearray()
                        rem = ln
                        while rem > 0:
                            if abort_event.is_set():
                                raise IOError("Transfer canceled")
                            part = lane_stream.read_some(min(65536, rem))
                            buf.extend(part)
                            rem -= len(part)
                            with progress_lock:
                                bytes_done[0] += len(part)
                                cur = bytes_done[0]
                            if self._on_progress:
                                self._on_progress(cur, offer.total_bytes, e_obj.rel_path)

                        finished = writers[e_obj.ordinal].write_chunk(off, bytes(buf))
                        if finished:
                            with ctrl_write_lock:
                                ctrl_stream.write_int(e_obj.ordinal)
                                ctrl_stream.flush()
                except Exception as exc:
                    set_error(exc)
                finally:
                    if lane_conn is not None:
                        lane_conn.close()

            threads = [
                threading.Thread(target=lane_worker, name=f"MT-RecvLane-{i}", daemon=True)
                for i in range(NUM_DATA_LANES)
            ]
            for t in threads:
                t.start()

            while any(t.is_alive() for t in threads):
                if abort_event.is_set():
                    break
                # Periodically check control channel for unexpected data or sender disconnect
                try:
                    ctrl_stream.check_idle_or_eof(timeout=0.05)
                except Exception as exc:
                    set_error(exc)
                    break
                for t in threads:
                    t.join(timeout=0.05)

            if abort_event.is_set():
                try:
                    data_srv.close()
                except OSError:
                    pass
                with open_conns_lock:
                    for c in open_conns:
                        c.close()

            for t in threads:
                t.join(timeout=5.0)

            if first_error[0] is not None:
                raise first_error[0]

            if not all(e.completed for e in entries):
                raise IOError("Incomplete transfer files")

            # Confirm skipped non-empty files so MT Manager / Python / C++ senders mark them complete cleanly
            for e in entries:
                if not e.is_dir and e.size > 0 and e.skipped:
                    ctrl_stream.write_int(e.ordinal)

            # All files received/skipped & confirmed -> write -1 sentinel on control channel
            ctrl_stream.write_int(-1)
            ctrl_stream.flush()
        finally:
            try:
                data_srv.close()
            except OSError:
                pass
            for w in writers.values():
                w.close()
