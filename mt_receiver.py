#!/usr/bin/env python3
"""MT Manager 2.26.13 Quick Transfer — Python Receiver CLI."""

from __future__ import annotations

import argparse
import os
import socket
import sys
import time
from pathlib import Path

from mt_quick_transfer import (
    QuickTransferReceiver,
    ReceiveResult,
    TransferIdentity,
    TransferOffer,
)
from mt_quick_transfer.protocol import get_local_ipv4_addresses


def _fmt_size(n: int) -> str:
    units = ("B", "KiB", "MiB", "GiB", "TiB")
    val = float(n)
    for u in units:
        if val < 1024.0 or u == units[-1]:
            return f"{val:.2f} {u}" if u != "B" else f"{int(val)} B"
        val /= 1024.0
    return f"{n} B"


def _print_qr(payload: str) -> None:
    try:
        import qrcode  # type: ignore

        qr = qrcode.QRCode(border=1)
        qr.add_data(payload)
        qr.make(fit=True)
        qr.print_ascii(invert=True)
    except Exception:
        print("(Install 'qrcode' to render ASCII QR code in terminal)")


def main() -> int:
    parser = argparse.ArgumentParser(
        description="MT Manager 2.26.13 Quick Transfer (文件快传) — Python Receiver"
    )
    parser.add_argument(
        "-d", "--save-dir",
        default="./received",
        help="Directory to save received files (default: ./received)",
    )
    parser.add_argument(
        "-n", "--name",
        default=socket.gethostname() or "Python-PC",
        help="Device display name advertised to MT Manager",
    )
    parser.add_argument(
        "-p", "--port",
        type=int,
        default=0,
        help="TCP TLS listen port (default: 0 = ephemeral)",
    )
    parser.add_argument(
        "--device-type",
        choices=("phone", "tablet", "unknown"),
        default="unknown",
        help="Device type advertised in discovery & handshake (default: unknown)",
    )
    parser.add_argument(
        "--identity",
        default="./quick-transfer-receiver.p12",
        help="Path to persistent PKCS#12 identity file (default: ./quick-transfer-receiver.p12)",
    )
    parser.add_argument(
        "-y", "--auto-accept",
        action="store_true",
        help="Automatically accept all incoming transfers without prompting",
    )
    parser.add_argument(
        "--no-qr",
        action="store_true",
        help="Do not print ASCII QR code on startup",
    )
    parser.add_argument(
        "--no-mdns",
        action="store_true",
        help="Disable mDNS responder (_mtquick._tcp.local.)",
    )
    parser.add_argument(
        "--conflict",
        choices=("rename", "overwrite", "skip"),
        default="rename",
        help="Duplicate filename policy: rename (default), overwrite, or skip",
    )
    parser.add_argument(
        "--save-text",
        action="store_true",
        help="Also save received text transfers as .txt files in save-dir",
    )
    args = parser.parse_args()

    identity = TransferIdentity.load_or_create(args.identity)
    last_progress_ts = [0.0]

    def on_offer(offer: TransferOffer) -> bool:
        kind = "TEXT" if offer.is_text else "FILES"
        print("\n" + "=" * 60)
        print(f"Incoming {kind} transfer from: {offer.sender_name} ({offer.sender_device_type})")
        print(f"  Remote address   : {offer.remote_addr[0]}:{offer.remote_addr[1]}")
        print(f"  Sender SHA-256   : {offer.sender_fingerprint[:16]}...{offer.sender_fingerprint[-8:]}")
        print(f"  Verification Code: [{offer.verification_code}]")
        if offer.is_text:
            print(f"  Text Length      : {offer.text_length} chars ({offer.text_syntax})")
            print(f"  Preview          : {offer.title}")
        else:
            top = offer.file_summary.top_level_count if offer.file_summary else offer.entry_count
            previews = ", ".join(offer.file_summary.preview_names) if offer.file_summary else offer.title
            print(f"  Items            : {top} top-level ({offer.entry_count} total entries)")
            print(f"  Preview          : {previews}")
            print(f"  Total Size       : {_fmt_size(offer.total_bytes)}")
        print("=" * 60)

        if args.auto_accept:
            print("[Auto-Accept] Accepting transfer...")
            return True

        try:
            ans = input("Accept transfer? [Y/n]: ").strip().lower()
        except EOFError:
            return False
        return ans in ("", "y", "yes")

    def on_progress(done: int, total: int, current_item: str) -> None:
        now = time.monotonic()
        if done < total and now - last_progress_ts[0] < 0.25:
            return
        last_progress_ts[0] = now
        pct = (done * 100.0 / total) if total > 0 else 100.0
        sys.stdout.write(f"\r  Progress: {pct:5.1f}% ({_fmt_size(done)} / {_fmt_size(total)}) {current_item[:40]:40s}")
        sys.stdout.flush()

    def on_complete(res: ReceiveResult) -> None:
        if not res.accepted:
            print("\n[Rejected] Transfer declined.")
            return
        print()
        speed = (res.bytes_transferred / res.elapsed_seconds) if res.elapsed_seconds > 0 else 0.0
        if res.offer.is_text:
            print(f"[Done] Received text ({len(res.received_text or '')} chars in {res.elapsed_seconds:.2f}s):")
            print("-" * 60)
            print(res.received_text)
            print("-" * 60)
            if args.save_text and res.received_text is not None:
                out_file = Path(args.save_dir) / f"text_{res.offer.transfer_id[:8]}.txt"
                out_file.write_text(res.received_text, encoding="utf-8")
                print(f"  Saved text to: {out_file.resolve()}")
        else:
            skip_note = f", skipped {res.skipped_count}" if res.skipped_count else ""
            print(
                f"[Done] Received {res.offer.entry_count} entries{skip_note} "
                f"({_fmt_size(res.bytes_transferred)}) in {res.elapsed_seconds:.2f}s "
                f"({_fmt_size(int(speed))}/s)"
            )
            for p in res.saved_paths:
                print(f"  -> {p}")

    def on_error(exc: Exception) -> None:
        print(f"\n[Error] {exc}", file=sys.stderr)

    receiver = QuickTransferReceiver(
        identity=identity,
        save_dir=args.save_dir,
        device_name=args.name,
        device_type=args.device_type,
        port=args.port,
        conflict_policy=args.conflict,
        enable_udp_discovery=True,
        enable_mdns_discovery=not args.no_mdns,
        on_offer=on_offer,
        on_progress=on_progress,
        on_complete=on_complete,
        on_error=on_error,
        on_log=lambda m: print(f"[Log] {m}"),
    )

    listen_port = receiver.start()
    ips = get_local_ipv4_addresses()

    print("MT Quick Transfer Python Receiver Started")
    print(f"  Device Name : {receiver.device_name}")
    print(f"  Fingerprint : {identity.fingerprint}")
    print(f"  TCP TLS Port: {listen_port}")
    print(f"  UDP DiscPort: {receiver.udp_port or 'disabled'}")
    print(f"  mDNS Active : {receiver.mdns_active}")
    print(f"  Save Dir    : {Path(args.save_dir).resolve()}")
    if ips:
        print("  Endpoints   : " + ", ".join(f"{ip}:{listen_port}" for ip in ips))
        qr_payload = receiver.get_qr_payload(ips)
        if qr_payload and not args.no_qr:
            print("\nScan this QR code in MT Manager -> 文件快传:")
            _print_qr(qr_payload)
            print("QR Payload (escaped):", repr(qr_payload))

    print("\nWaiting for incoming transfers... Press Ctrl+C to stop.")
    try:
        while True:
            time.sleep(0.5)
    except KeyboardInterrupt:
        print("\nStopping receiver...")
    finally:
        receiver.stop()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
