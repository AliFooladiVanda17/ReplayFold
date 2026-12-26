"""Independent Python oracle for M12 wire32/W3C codecs and 4-process exchange stack."""

from __future__ import annotations

import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

REPO_ROOT = Path(__file__).resolve().parent.parent
if str(REPO_ROOT / "tests") not in sys.path:
    sys.path.insert(0, str(REPO_ROOT / "tests"))
if str(REPO_ROOT / "examples" / "distributed_exchange") not in sys.path:
    sys.path.insert(0, str(REPO_ROOT / "examples" / "distributed_exchange"))

from test_cpg_oracle import crc32c  # noqa: E402
import run_demo as ex_demo  # noqa: E402


def _build_dir() -> Path:
    env_bin = os.environ.get("REPLAYFOLD_BIN")
    if env_bin:
        return Path(env_bin).resolve().parent
    for rel in (
        "build/win-msvc-release",
        "build/win-clang-release",
        "build/linux-gcc-release",
        "build/macos-clang-release",
    ):
        cand = REPO_ROOT / rel
        if (cand / ("replayfold.exe" if os.name == "nt" else "replayfold")).exists():
            return cand
    raise unittest.SkipTest("No built replayfold directory found")


def oracle_pack_wire32(
    trace_id_lo: int, node_id: int, event_id: int, hlc_ns: int, logical: int, flags: int
) -> bytes:
    hlc_packed = ((hlc_ns // 1000) << 12) | (logical & 0xFFF)
    # Exact layout: [0] magic, [1] ver|flags, [2..3] crc16, [4..11] trace_lo, [12..15] node, [16..23] event, [24..31] hlc
    raw = bytearray(
        struct.pack(
            "<BBHQIQQ",
            0x52,
            (1 << 4) | (flags & 0x0F),
            0,
            trace_id_lo,
            node_id,
            event_id,
            hlc_packed,
        )
    )
    crc16 = crc32c(bytes(raw)) & 0xFFFF
    struct.pack_into("<H", raw, 2, crc16)
    return bytes(raw)


class TestDistributedOracleAndExchange(unittest.TestCase):
    def test_wire32_oracle_exact_layout(self) -> None:
        w = oracle_pack_wire32(5001, 1001, 7, 1798000000123000, 9, 0x03)
        self.assertEqual(len(w), 32)
        self.assertEqual(w[0], 0x52)
        self.assertEqual(w[1], 0x13)
        zeroed = bytearray(w)
        zeroed[2:4] = b"\x00\x00"
        self.assertEqual(struct.unpack_from("<H", w, 2)[0], crc32c(bytes(zeroed)) & 0xFFFF)
        # Assert exact 32-byte golden vector matching tests/test_distributed.cpp.
        expected = bytes(
            [
                0x52, 0x13, 0x09, 0xAD, 0x89, 0x13, 0x00, 0x00,
                0x00, 0x00, 0x00, 0x00, 0xE9, 0x03, 0x00, 0x00,
                0x07, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                0x09, 0xB0, 0xC7, 0x6B, 0x12, 0x2A, 0x1A, 0x00,
            ]
        )
        self.assertEqual(w, expected)

    @unittest.skipUnless(os.name == "nt", "Windows FileMapping test")
    def test_agent_clean_exit_drains_trailing_after_corrupt_slot(self) -> None:
        import ctypes

        bdir = _build_dir()
        agent = bdir / "replayfold-agent.exe"
        if not agent.exists():
            self.skipTest("replayfold-agent not built in build dir")

        k32 = ctypes.windll.kernel32
        k32.OpenFileMappingW.argtypes = [ctypes.c_uint32, ctypes.c_int, ctypes.c_wchar_p]
        k32.OpenFileMappingW.restype = ctypes.c_void_p
        k32.MapViewOfFile.argtypes = [
            ctypes.c_void_p,
            ctypes.c_uint32,
            ctypes.c_uint32,
            ctypes.c_uint32,
            ctypes.c_size_t,
        ]
        k32.MapViewOfFile.restype = ctypes.c_void_p
        k32.UnmapViewOfFile.argtypes = [ctypes.c_void_p]
        k32.CloseHandle.argtypes = [ctypes.c_void_p]

        ring_name = f"corrupt_exit_{os.getpid()}"
        with tempfile.TemporaryDirectory(prefix="rf_corrupt_exit_") as td:
            proc = subprocess.Popen(
                [
                    str(agent),
                    "--create-rings",
                    "--ring",
                    f"{ring_name}:1:svc",
                    "--out-dir",
                    td,
                    "--force",
                ],
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
            )
            try:
                assert proc.stderr is not None
                ready = proc.stderr.readline().strip()
                self.assertEqual(ready, "READY")

                h = k32.OpenFileMappingW(0x000F001F, 0, f"Local\\rf_{ring_name}")
                self.assertTrue(h)
                try:
                    addr = k32.MapViewOfFile(h, 0x000F001F, 0, 0, 0)
                    self.assertTrue(addr)
                    try:
                        hdr_size = 448
                        slot_stride = (104 + 512 + 63) & ~63
                        buf = (ctypes.c_ubyte * (hdr_size + 2 * slot_stride)).from_address(addr)

                        def write_slot(idx: int, ev_id: int, seq_actor: int, op: bytes, corrupt: bool) -> None:
                            base = hdr_size + idx * slot_stride
                            slot = bytearray(104 + len(op))
                            struct.pack_into("<QQQBBBB", slot, 8, ev_id, 1, seq_actor, 1, 0, 0, 0)
                            struct.pack_into("<IIIII", slot, 84, len(op), 0, 0, 0, 0)
                            slot[104:] = op
                            crc = crc32c(bytes(slot[8:36]) + bytes(slot[40:]))
                            if corrupt:
                                crc ^= 0x1
                            struct.pack_into("<I", slot, 36, crc)
                            buf[base + 8 : base + len(slot)] = slot[8:]
                            struct.pack_into("<Q", buf, base, idx + 1)

                        # Write corrupt slot 0, then valid slot 1, then publish write_ticket=2 and kCleanExit=2.
                        write_slot(0, 1, 1, b"bad0", corrupt=True)
                        write_slot(1, 2, 2, b"good1", corrupt=False)
                        struct.pack_into("<Q", buf, 128, 2)  # write_ticket
                        struct.pack_into("<I", buf, 384, 2)  # producer_state = kCleanExit
                    finally:
                        k32.UnmapViewOfFile(addr)
                finally:
                    k32.CloseHandle(h)

                out, err = proc.communicate(timeout=10)
                self.assertEqual(proc.returncode, 0, err)
                summary = json.loads(out)
                r = summary["rings"][0]
                self.assertEqual(r["corrupt_slots"], 1)
                self.assertGreaterEqual(r["events"], 2)  # corrupt gap + trailing good1 event (+ seq gap)
                self.assertFalse(r["io_error"])
            finally:
                if proc.poll() is None:
                    proc.kill()
                    proc.communicate()

    def test_four_process_distributed_exchange_end_to_end(self) -> None:
        bdir = _build_dir()
        ext = ".exe" if os.name == "nt" else ""
        if not (bdir / f"replayfold-agent{ext}").exists():
            self.skipTest("replayfold-agent not built in build dir")
        pid = os.getpid()
        with tempfile.TemporaryDirectory(prefix="rf_dist_oracle_") as td:
            clean = ex_demo.run_stack(bdir, Path(td) / "clean", f"pyclean_{pid}", inject_fault=False)
            self.assertEqual(clean["agent"]["crashed_rings"], 0)
            self.assertEqual(clean["stitch"]["duplicate_deliveries"], 0)
            self.assertEqual(clean["stitch"]["orphaned_recvs"], 0)
            self.assertGreaterEqual(clean["stitch"]["matched_links"], 8)
            self.assertEqual(clean["check_rc"], 0)
            self.assertEqual(clean["check"]["report"]["status"], "satisfied")
            self.assertEqual(clean["isolated_replay_rc"], 0)
            self.assertFalse(clean["isolated_replay"]["violated"])
            self.assertEqual(clean["bundle_verify"]["verdict"], "clean")

            fault = ex_demo.run_stack(bdir, Path(td) / "fault", f"pyfault_{pid}", inject_fault=True)
            self.assertEqual(fault["agent"]["crashed_rings"], 0)
            self.assertEqual(fault["stitch"]["duplicate_deliveries"], 2)
            self.assertEqual(fault["stitch"]["orphaned_recvs"], 0)
            self.assertEqual(fault["check_rc"], 1)
            self.assertEqual(fault["check"]["report"]["status"], "violated")
            self.assertIn(
                fault["check"]["report"]["first_violating_rule_id"],
                ("non_negative_position", "no_overfill"),
            )
            self.assertEqual(fault["isolated_replay_rc"], 1)
            self.assertTrue(fault["isolated_replay"]["violated"])
            self.assertTrue(fault["isolated_replay"]["duplicate_order_seen"])
            self.assertEqual(fault["bundle_verify"]["verdict"], "clean")
            self.assertEqual(fault["bundle_verify"]["monitor_status"], "violated")


if __name__ == "__main__":
    unittest.main()
