#!/usr/bin/env python3
"""MT Manager 2.26.13 Quick Transfer — Python Sender CLI."""

from __future__ import annotations

import argparse
import socket
import sys
import time
from typing import List

from mt_quick_transfer import (
    PeerEndpoint,
    QuickTransferSender,
    TransferIdentity,
    parse_qr_payload,
    scan_peers,
)


def _fmt_size(n: int) -> str:
    units = ("B", "KiB", "MiB", "GiB", "TiB")
    val = float(n)
    for u in units:
        if val < 1024.0 or u == units[-1]:
            return f"{val:.2f} {u}" if u != "B" else f"{int(val)} B"
        val /= 1024.0
    return f"{n} B"


def _parse_host_port(spec: str, fingerprint: str = "") -> PeerEndpoint:
    if ":" not in spec:
        raise ValueError(f"Expected IP:PORT, got: {spec!r}")
    host, port_s = spec.rsplit(":", 1)
    host = host.strip("[]")
    port = int(port_s)
    if not (1 <= port <= 65535):
        raise ValueError(f"Port out of range: {port}")
    return PeerEndpoint(
        name=f"{host}:{port}",
        fingerprint=fingerprint.strip().lower(),
        host=host,
        port=port,
        source="manual",
    )


def _select_endpoints(args: argparse.Namespace, identity: TransferIdentity) -> List[PeerEndpoint]:
    if args.qr:
        qr_text = args.qr.replace("\\n", "\n")
        return parse_qr_payload(qr_text)
    if args.peer:
        return [_parse_host_port(args.peer, args.fingerprint or "")]

    print(f"Scanning LAN for MT Quick Transfer receivers ({args.scan_timeout:.1f}s)...")
    extra = ["127.0.0.1"] if args.scan_localhost else None
    peers = scan_peers(
        identity=identity,
        timeout=args.scan_timeout,
        extra_targets=extra,
        verify_tls=True,
    )
    if not peers:
        raise RuntimeError("No receivers discovered on LAN. Use --peer IP:PORT or --qr.")

    if len(peers) == 1 and args.first:
        return [peers[0]]

    print("Discovered receivers:")
    for idx, p in enumerate(peers, 1):
        print(
            f"  [{idx}] {p.name} ({p.device_type}) @ {p.host}:{p.port} "
            f"[{p.source}] fp={p.fingerprint[:12]}..."
        )
    if args.first:
        return [peers[0]]

    choice = input(f"Select receiver [1-{len(peers)}] (default 1): ").strip()
    sel = int(choice) - 1 if choice else 0
    if not (0 <= sel < len(peers)):
        raise ValueError("Selection out of range")
    return [peers[sel]]


def main() -> int:
    parser = argparse.ArgumentParser(
        description="MT Manager 2.26.13 Quick Transfer (文件快传) — Python Sender"
    )
    parser.add_argument(
        "-n", "--name",
        default=socket.gethostname() or "Python-PC",
        help="Sender display name",
    )
    parser.add_argument(
        "--device-type",
        choices=("phone", "tablet", "unknown"),
        default="unknown",
        help="Sender device type (default: unknown)",
    )
    parser.add_argument(
        "--identity",
        default="./quick-transfer-sender.p12",
        help="Path to persistent PKCS#12 identity file (default: ./quick-transfer-sender.p12)",
    )

    sub = parser.add_subparsers(dest="command", required=True)

    # scan
    p_scan = sub.add_parser("scan", help="Scan LAN for MT Quick Transfer receivers")
    p_scan.add_argument("-t", "--timeout", type=float, default=2.5, help="Scan timeout seconds")
    p_scan.add_argument("--localhost", action="store_true", help="Also probe 127.0.0.1")
    p_scan.add_argument("--no-tls-probe", action="store_true", help="Skip TLS verification probe")

    # Common target options for send-files / send-text
    def add_target_args(sp: argparse.ArgumentParser) -> None:
        sp.add_argument("--peer", help="Target IP:PORT (manual connect)")
        sp.add_argument("--fingerprint", help="Optional expected 64-hex SHA-256 peer fingerprint")
        sp.add_argument("--qr", help="MT Quick Transfer QR code string (mtquick:1\\n...)")
        sp.add_argument("--scan-timeout", type=float, default=2.5, help="LAN scan timeout seconds")
        sp.add_argument("--scan-localhost", action="store_true", help="Include 127.0.0.1 in LAN scan")
        sp.add_argument("--first", action="store_true", help="Automatically select first discovered peer")

    # send-files
    p_files = sub.add_parser("send-files", help="Send files and/or directories (MTQ5)")
    add_target_args(p_files)
    p_files.add_argument("--no-thumb", action="store_true", help="Disable image thumbnail generation")
    p_files.add_argument("paths", nargs="+", help="Files or directories to send")

    # send-text
    p_text = sub.add_parser("send-text", help="Send text snippet (MTT2)")
    add_target_args(p_text)
    p_text.add_argument("--syntax", default="Text", help="Syntax label for MT editor (default: Text)")
    p_text.add_argument("--from-file", help="Read UTF-8 text to send from a file")
    p_text.add_argument("text", nargs="?", help="Text content to send (or read from stdin if omitted)")

    args = parser.parse_args()
    identity = TransferIdentity.load_or_create(args.identity)

    if args.command == "scan":
        extra = ["127.0.0.1"] if args.localhost else None
        peers = scan_peers(
            identity=identity,
            timeout=args.timeout,
            extra_targets=extra,
            verify_tls=not args.no_tls_probe,
        )
        if not peers:
            print("No MT Quick Transfer receivers found.")
            return 0
        for p in peers:
            print(
                f"{p.name} ({p.device_type})  {p.host}:{p.port}  "
                f"[{p.source}]  fp={p.fingerprint}"
            )
        return 0

    last_ts = [0.0]

    def on_waiting(code: str, peer_fp: str, ep: PeerEndpoint) -> None:
        print(f"Connected to {ep.host}:{ep.port} (fp={peer_fp[:16]}...)")
        print(f"  Verification Code: [{code}]")
        print("  Waiting for receiver to accept...")

    def on_progress(done: int, total: int, item: str) -> None:
        now = time.monotonic()
        if done < total and now - last_ts[0] < 0.25:
            return
        last_ts[0] = now
        pct = (done * 100.0 / total) if total > 0 else 100.0
        sys.stdout.write(f"\r  Progress: {pct:5.1f}% ({_fmt_size(done)} / {_fmt_size(total)}) {item[:40]:40s}")
        sys.stdout.flush()

    sender = QuickTransferSender(
        identity=identity,
        device_name=args.name,
        device_type=args.device_type,
        on_waiting_acceptance=on_waiting,
        on_progress=on_progress,
    )

    endpoints = _select_endpoints(args, identity)

    if args.command == "send-files":
        res = sender.send_files(
            endpoints,
            args.paths,
            generate_thumbnail=not args.no_thumb,
        )
        print()
        speed = (res.total_bytes / res.elapsed_seconds) if res.elapsed_seconds > 0 else 0.0
        print(
            f"[Done] Sent {res.entry_count} entries ({_fmt_size(res.total_bytes)}) "
            f"to {res.peer_name} in {res.elapsed_seconds:.2f}s ({_fmt_size(int(speed))}/s)"
        )
        return 0

    if args.command == "send-text":
        if args.from_file:
            with open(args.from_file, "r", encoding="utf-8") as fp:
                content = fp.read()
        elif args.text is not None:
            content = args.text
        else:
            content = sys.stdin.read()
        res = sender.send_text(endpoints, content, syntax=args.syntax)
        print()
        print(
            f"[Done] Sent text ({res.total_bytes} compressed bytes) "
            f"to {res.peer_name} in {res.elapsed_seconds:.2f}s"
        )
        return 0

    return 1


if __name__ == "__main__":
    raise SystemExit(main())
