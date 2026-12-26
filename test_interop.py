"""Comprehensive automated tests for MT Quick Transfer Python dual-end implementation."""

from __future__ import annotations

import hashlib
import os
import random
import tempfile
import threading
import time
import unittest
from pathlib import Path

from mt_quick_transfer import (
    PeerEndpoint,
    QuickTransferReceiver,
    QuickTransferSender,
    ReceiveResult,
    TransferIdentity,
    compute_text_preview,
    compute_verification_code,
    encode_qr_payload,
    parse_qr_payload,
    probe_peer_tls,
    scan_peers,
)
from mt_quick_transfer.protocol import (
    MAGIC_UDP,
    decode_mutf8,
    decode_udp_probe,
    decode_udp_response,
    encode_mutf8,
    encode_udp_probe,
    encode_udp_response,
    utf16_len,
)


def _sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        while True:
            b = f.read(65536)
            if not b:
                break
            h.update(b)
    return h.hexdigest()


class TestProtocolCodecs(unittest.TestCase):
    def test_mutf8_roundtrip_ascii_cjk_nul_emoji(self) -> None:
        samples = [
            "",
            "hello.txt",
            "中文文件名_测试.apk",
            "a\x00b",
            "emoji 😀🚀🎉 + 中文 + ASCII",
            "\u007f\u0080\u07ff\u0800\uffff\U00010000\U0010ffff",
        ]
        for s in samples:
            enc = encode_mutf8(s)
            if "\x00" in s:
                self.assertIn(b"\xc0\x80", enc)
            if "😀" in s:
                # Java MUTF-8 encodes U+1F600 as two 3-byte surrogate sequences (6 bytes)
                self.assertEqual(len(encode_mutf8("😀")), 6)
            self.assertEqual(decode_mutf8(enc), s)

    def test_udp_le_codecs(self) -> None:
        nonce = 0x0123456789ABCDEF
        probe = encode_udp_probe(nonce)
        self.assertEqual(len(probe), 14)
        # Little-endian 0x4D545144 = b"DQTM"
        self.assertEqual(probe[:4], b"DQTM")
        self.assertEqual(decode_udp_probe(probe), nonce)

        fp = "a" * 64
        resp = encode_udp_response(
            nonce=nonce,
            tcp_port=43210,
            device_name="测试设备-MT",
            fingerprint=fp,
            host_hash="b" * 64,
            device_type="phone",
        )
        self.assertEqual(resp[:4], b"DQTM")
        peer = decode_udp_response(resp, "192.168.1.50", expected_nonce=nonce)
        self.assertIsNotNone(peer)
        assert peer is not None
        self.assertEqual(peer.name, "测试设备-MT")
        self.assertEqual(peer.fingerprint, fp)
        self.assertEqual(peer.port, 43210)
        self.assertEqual(peer.device_type, "phone")
        self.assertEqual(peer.host, "192.168.1.50")
        self.assertIsNone(decode_udp_response(resp, "192.168.1.50", expected_nonce=nonce ^ 1))

    def test_qr_roundtrip(self) -> None:
        fp = "0123456789abcdef" * 4
        qr = encode_qr_payload(fp, 54321, ["192.168.1.10", "10.0.0.5"], "My Phone")
        self.assertTrue(qr.startswith("mtquick:1\n"))
        eps = parse_qr_payload(qr)
        self.assertEqual(len(eps), 2)
        self.assertEqual(eps[0].host, "192.168.1.10")
        self.assertEqual(eps[1].host, "10.0.0.5")
        self.assertEqual(eps[0].port, 54321)
        self.assertEqual(eps[0].fingerprint, fp)
        self.assertEqual(eps[0].name, "My Phone")

    def test_text_preview_matches_java(self) -> None:
        self.assertEqual(compute_text_preview("  hello\t\n  world\u3000!  "), "hello world !")
        self.assertEqual(compute_text_preview("   \n\t  "), "")
        s80 = "a" * 80
        self.assertEqual(compute_text_preview(s80), s80)
        s81 = "a" * 81
        self.assertEqual(compute_text_preview(s81), "a" * 80 + "\u2026")
        # 40 emoji = 80 UTF-16 code units, 41st emoji overflows -> 40 emoji + ellipsis
        e40 = "😀" * 40
        self.assertEqual(utf16_len(e40), 80)
        self.assertEqual(compute_text_preview(e40), e40)
        self.assertEqual(compute_text_preview(e40 + "😀"), e40 + "\u2026")


class TestDualEndTransfer(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.tmpdir = tempfile.TemporaryDirectory()
        cls.root = Path(cls.tmpdir.name)
        cls.recv_id = TransferIdentity.load_or_create(cls.root / "recv.p12")
        cls.send_id = TransferIdentity.load_or_create(cls.root / "send.p12")

    @classmethod
    def tearDownClass(cls) -> None:
        cls.tmpdir.cleanup()

    def test_p12_reload_preserves_fingerprint(self) -> None:
        reloaded = TransferIdentity.load_or_create(self.root / "recv.p12")
        self.assertEqual(reloaded.fingerprint, self.recv_id.fingerprint)

    def test_full_files_dirs_empty_large_and_collision(self) -> None:
        src_dir = self.root / "src_files"
        dst_dir = self.root / "dst_files"
        src_dir.mkdir()
        dst_dir.mkdir()

        # Create:
        # 1) large 6.5 MiB binary file (spans multiple chunks across all 4 parallel lanes!)
        rng = random.Random(42)
        large_file = src_dir / "large_binary.bin"
        large_data = rng.randbytes(6 * 1024 * 1024 + 512 * 1024 + 137)
        large_file.write_bytes(large_data)

        # 2) nested directory tree with 0-byte file, empty subdir, and CJK/emoji file
        tree = src_dir / "项目文件夹"
        (tree / "empty_sub").mkdir(parents=True)
        (tree / "sub" / "deep").mkdir(parents=True)
        (tree / "zero.dat").write_bytes(b"")
        (tree / "sub" / "deep" / "测试_😀.txt").write_text("你好 MT 快传!\nLine 2", encoding="utf-8")

        # 3) Pre-existing colliding file at destination to verify auto-rename ("large_binary (1).bin")
        (dst_dir / "large_binary.bin").write_bytes(b"existing")

        results: list[ReceiveResult] = []
        done_ev = threading.Event()
        errors: list[Exception] = []

        def on_complete(res: ReceiveResult) -> None:
            results.append(res)
            done_ev.set()

        recv = QuickTransferReceiver(
            identity=self.recv_id,
            save_dir=dst_dir,
            device_name="PyReceiver",
            device_type="tablet",
            port=0,
            enable_udp_discovery=True,
            enable_mdns_discovery=False,
            on_offer=lambda offer: True,
            on_complete=on_complete,
            on_error=lambda e: (errors.append(e), done_ev.set()),
        )
        port = recv.start()
        try:
            # Verify TLS discovery probe works cleanly and does not trigger an error
            probed_fp = probe_peer_tls(self.send_id, "127.0.0.1", port, expected_fingerprint=self.recv_id.fingerprint)
            self.assertEqual(probed_fp, self.recv_id.fingerprint)

            # Verify UDP discovery discovers our receiver over 127.0.0.1
            discovered = scan_peers(
                self.send_id,
                timeout=1.2,
                extra_targets=["127.0.0.1"],
                verify_tls=True,
                use_mdns=False,
            )
            matching = [p for p in discovered if p.fingerprint == self.recv_id.fingerprint]
            self.assertGreaterEqual(len(matching), 1)
            self.assertEqual(matching[0].port, port)

            # Send files + directory tree
            sender = QuickTransferSender(
                identity=self.send_id,
                device_name="PySender",
                device_type="phone",
            )
            send_res = sender.send_files(
                PeerEndpoint("PyReceiver", self.recv_id.fingerprint, "127.0.0.1", port),
                [large_file, tree],
                generate_thumbnail=False,
            )
            self.assertTrue(done_ev.wait(timeout=15.0))
            self.assertEqual(errors, [])
            self.assertEqual(len(results), 1)
            r = results[0]
            self.assertTrue(r.accepted)
            expected_code = compute_verification_code(self.send_id.fingerprint, self.recv_id.fingerprint)
            self.assertEqual(send_res.verification_code, expected_code)
            self.assertEqual(r.offer.verification_code, expected_code)

            # Verify existing file untouched and renamed file matches SHA-256 bit-for-bit
            self.assertEqual((dst_dir / "large_binary.bin").read_bytes(), b"existing")
            renamed = dst_dir / "large_binary (1).bin"
            self.assertTrue(renamed.is_file())
            self.assertEqual(_sha256_file(renamed), _sha256_file(large_file))

            # Verify nested directory structure, empty subdir, 0-byte file, Unicode file
            self.assertTrue((dst_dir / "项目文件夹" / "empty_sub").is_dir())
            self.assertEqual((dst_dir / "项目文件夹" / "zero.dat").read_bytes(), b"")
            self.assertEqual(
                (dst_dir / "项目文件夹" / "sub" / "deep" / "测试_😀.txt").read_text(encoding="utf-8"),
                "你好 MT 快传!\nLine 2",
            )
        finally:
            recv.stop()

    def test_zero_byte_only_transfer(self) -> None:
        src_dir = self.root / "src_zero"
        dst_dir = self.root / "dst_zero"
        (src_dir / "only_empty_dir").mkdir(parents=True)
        empty_f = src_dir / "empty.txt"
        empty_f.write_bytes(b"")
        dst_dir.mkdir()

        done_ev = threading.Event()
        errors: list[Exception] = []
        recv = QuickTransferReceiver(
            identity=self.recv_id,
            save_dir=dst_dir,
            device_name="PyZeroRecv",
            port=0,
            enable_udp_discovery=False,
            enable_mdns_discovery=False,
            on_complete=lambda _: done_ev.set(),
            on_error=lambda e: (errors.append(e), done_ev.set()),
        )
        port = recv.start()
        try:
            sender = QuickTransferSender(self.send_id, "PyZeroSend")
            res = sender.send_files(
                PeerEndpoint("PyZeroRecv", self.recv_id.fingerprint, "127.0.0.1", port),
                [src_dir / "only_empty_dir", empty_f],
            )
            self.assertTrue(done_ev.wait(timeout=10.0))
            self.assertEqual(errors, [])
            self.assertEqual(res.total_bytes, 0)
            self.assertTrue((dst_dir / "only_empty_dir").is_dir())
            self.assertEqual((dst_dir / "empty.txt").read_bytes(), b"")
        finally:
            recv.stop()

    def test_text_transfer_and_rejection(self) -> None:
        dst_dir = self.root / "dst_text"
        dst_dir.mkdir()

        results: list[ReceiveResult] = []
        done_ev = threading.Event()
        accept_flag = [True]

        recv = QuickTransferReceiver(
            identity=self.recv_id,
            save_dir=dst_dir,
            device_name="PyTextRecv",
            port=0,
            enable_udp_discovery=False,
            enable_mdns_discovery=False,
            on_offer=lambda _: accept_flag[0],
            on_complete=lambda r: (results.append(r), done_ev.set()),
        )
        port = recv.start()
        try:
            sender = QuickTransferSender(self.send_id, "PyTextSend")
            ep = PeerEndpoint("PyTextRecv", self.recv_id.fingerprint, "127.0.0.1", port)

            # Long text with CJK, emoji, tabs/newlines (> 80 UTF-16 chars to trigger ellipsis)
            sample_text = (
                "  MT 管理器 文件快传 协议测试 🚀\n\t"
                + "这是一段超过八十个字符的测试文本，用于验证预览截断省略号与GZIP压缩和UTF-16长度校验。" * 3
            )
            sender.send_text(ep, sample_text, syntax="Markdown")
            self.assertTrue(done_ev.wait(timeout=10.0))
            self.assertEqual(len(results), 1)
            self.assertTrue(results[0].accepted)
            self.assertEqual(results[0].received_text, sample_text)
            self.assertEqual(results[0].offer.text_syntax, "Markdown")

            # Rejection test
            accept_flag[0] = False
            done_ev.clear()
            with self.assertRaises(PermissionError):
                sender.send_text(ep, "should be rejected")
            self.assertTrue(done_ev.wait(timeout=5.0))
            self.assertEqual(len(results), 2)
            self.assertFalse(results[1].accepted)
        finally:
            recv.stop()


if __name__ == "__main__":
    unittest.main(verbosity=2)
