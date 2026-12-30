"""Comprehensive test suite for the ReplayFold Python ctypes SDK (ABI v1.1)."""

from __future__ import annotations

import ctypes
import json
import os
from pathlib import Path
import sys
import tempfile
import unittest

REPO_ROOT = Path(__file__).resolve().parents[3]
PY_SRC = REPO_ROOT / "bindings" / "python" / "src"
if str(PY_SRC) not in sys.path:
    sys.path.insert(0, str(PY_SRC))

import replayfold as rf  # noqa: E402
from replayfold import _ffi  # noqa: E402


def _available_dlls() -> list[Path]:
    dll_name = (
        "replayfold_c.dll"
        if sys.platform == "win32"
        else ("libreplayfold_c.dylib" if sys.platform == "darwin" else "libreplayfold_c.so")
    )
    out: list[Path] = []
    for rel in ("build/win-msvc-release", "build/win-clang-release", "build/linux-gcc-release"):
        p = REPO_ROOT / rel / dll_name
        if p.is_file():
            out.append(p)
    return out


class TestPythonSdk(unittest.TestCase):
    def test_ctypes_struct_layouts_match_c99_abi_v11(self) -> None:
        expected_sizes = {
            _ffi.RfAllocator: 32,
            _ffi.RfSeams: 56,
            _ffi.RfContextOptions: 48,
            _ffi.RfRecorderConfig: 72,
            _ffi.RfRecorderStats: 88,
            _ffi.RfEventDesc: 96,
            _ffi.RfDecodedEvent: 80,
            _ffi.RfMonitorOptions: 16,
            _ffi.RfMonitorReport: 232,
            _ffi.RfBundleCreateOptions: 88,
            _ffi.RfBundleVerifyOptions: 96,
            _ffi.RfBundleSummary: 296,
            _ffi.RfTraceCtx: 56,
            _ffi.RfShmConfig: 96,
            _ffi.RfShmStats: 56,
        }
        for cls, sz in expected_sizes.items():
            self.assertEqual(ctypes.sizeof(cls), sz, cls.__name__)
        self.assertEqual(_ffi.RfTraceCtx.hlc_logical.offset, 48)
        self.assertEqual(_ffi.RfTraceCtx.reserved0.offset, 50)
        self.assertEqual(_ffi.RfTraceCtx.flags.offset, 52)
        self.assertEqual(_ffi.RfShmConfig.service_name.offset, 32)
        self.assertEqual(_ffi.RfBundleSummary.first_violating_rule_id.offset, 168)

    def test_all_available_shared_libraries_end_to_end(self) -> None:
        dlls = _available_dlls()
        if not dlls:
            self.skipTest("No built replayfold_c shared library found")
        for dll in dlls:
            with self.subTest(lib=str(dll)):
                self._exercise_library(dll)

    def _exercise_library(self, lib_path: Path) -> None:
        abi = rf.abi_version(lib_path)
        self.assertEqual(abi >> 16, 1)
        self.assertGreaterEqual(abi & 0xFFFF, 1)
        self.assertEqual(rf.version_string(lib_path), "1.0.0")

        # 32-byte wire header & golden parity.
        tx = rf.TraceContext(
            trace_id_hi=0,
            trace_id_lo=5001,
            origin_node_id=1001,
            origin_event_id=7,
            hlc_ns=1798000000123000,
            hlc_logical=9,
            flags=0x03,
        )
        wire = rf.encode_binary_header(tx, lib_path)
        self.assertEqual(
            wire,
            bytes(
                [
                    0x52, 0x13, 0x09, 0xAD, 0x89, 0x13, 0x00, 0x00,
                    0x00, 0x00, 0x00, 0x00, 0xE9, 0x03, 0x00, 0x00,
                    0x07, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
                    0x09, 0xB0, 0xC7, 0x6B, 0x12, 0x2A, 0x1A, 0x00,
                ]
            ),
        )
        self.assertEqual(rf.decode_binary_header(wire, lib_path), tx)
        with self.assertRaises(rf.ReplayFoldError):
            bad = bytearray(wire)
            bad[10] ^= 0x01
            rf.decode_binary_header(bad, lib_path)

        # W3C round-trip + symmetric origin_event_id == 0 rejection.
        wtx = rf.TraceContext(
            trace_id_hi=0x0123456789ABCDEF,
            trace_id_lo=0xFEDCBA9876543210,
            origin_node_id=0xABCDEF0123456789,
            origin_event_id=42,
            hlc_ns=1798000123456000,
            hlc_logical=5,
            flags=0x01,
        )
        tp, ts = rf.format_w3c_headers(wtx, lib_path)
        self.assertEqual(len(tp), 55)
        self.assertEqual(rf.parse_w3c_headers(tp, ts, lib_path), wtx)
        with self.assertRaises(rf.ReplayFoldError):
            rf.format_w3c_headers(rf.TraceContext(trace_id_lo=1, origin_event_id=0), lib_path)
        with self.assertRaises(rf.ReplayFoldError):
            rf.parse_w3c_headers("00-" + "é" * 32 + "-0000000000000001-01", "", lib_path)

        with tempfile.TemporaryDirectory(prefix="rf_py_sdk_") as td:
            tdir = Path(td)
            trace_p = tdir / "sdk.rftb"
            spec_p = tdir / "spec.json"
            bundle_p = tdir / "sdk.rfbundle"
            spec_dict = {
                "spec_version": 1,
                "spec_id": "py_sdk_spec",
                "rules": [
                    {
                        "id": "non_neg",
                        "kind": "state_invariant",
                        "expr": {
                            "op": "ge",
                            "args": [
                                {"op": "field", "scope": "state", "key": "pos"},
                                {"op": "int", "value": 0},
                            ],
                        },
                    }
                ],
            }
            spec_p.write_text(json.dumps(spec_dict), encoding="utf-8")

            # Test refcounted lifetime safety: closing ctx before rec must NOT UAF!
            ctx = rf.Context(start_active=False, lib_path=lib_path)
            self.assertFalse(ctx.active)
            rec = ctx.open_recorder(trace_p, trace_id=9, force_overwrite=True)
            try:
                self.assertEqual(rec.record("ignored_while_dormant"), 0)
                self.assertEqual(rec.checkpoint("ignored_ck", {"pos": 0}), 0)
                self.assertEqual(rec.send("ignored_tx", 1, b"{}")[0], 0)
                self.assertEqual(rec.recv("ignored_rx", tx, b"{}"), 0)
                dorm_ring_name = f"pysdk_dorm_{os.getpid()}"
                with ctx.create_shm_ring(
                    dorm_ring_name, node_id=7, service_name="py_dorm", slot_count=16
                ) as dring:
                    self.assertEqual(
                        dring.publish("ignored", kind=rf.EventKind.OP, input=b"{}"), 0
                    )
                    self.assertEqual(dring.stats().published, 0)
                ctx.set_active(True)
                self.assertTrue(ctx.active)
                with self.assertRaises(rf.ReplayFoldError):
                    rec.checkpoint("bad\x00op", {"pos": 0})

                @rf.trace(rec, "work")
                def compute(x: int) -> int:
                    return x + 1

                self.assertEqual(compute(41), 42)
                with rec.span("outer"):
                    send_id, out_ctx = rec.send("msg.tx", node_id=1, payload=b"{}")
                    self.assertGreaterEqual(send_id, 1)
                    self.assertEqual(out_ctx.origin_node_id, 1)
                    rec.recv("msg.rx", out_ctx, b"{}")
                    rec.checkpoint("state", {"pos": 3})
                rec.flush()
                st = rec.stats()
                self.assertGreaterEqual(st.delivered_events, 7)
            finally:
                ctx.close()  # Deferred until rec closes.
                rec.close()
                rec.close()  # Idempotent close.

            # Re-open context for monitor, replay, SHM, and bundle verification.
            with rf.Context(start_active=True, lib_path=lib_path) as ctx2:
                rep = ctx2.check_trace_file(trace_p, spec_p)
                self.assertEqual(rep.status, rf.MonitorStatus.SATISFIED)
                self.assertFalse(rep.saw_gap)

                with ctx2.open_monitor(spec_dict) as mon:
                    mon.feed(1, 1, 1, "bad", state_snapshot={"pos": -1})
                    mrep = mon.finalize()
                    self.assertEqual(mrep.status, rf.MonitorStatus.VIOLATED)
                    self.assertEqual(mrep.first_violating_rule_id, "non_neg")

                with ctx2.open_replay(trace_p) as replay:
                    events = list(replay)
                    self.assertGreaterEqual(len(events), 7)
                    self.assertEqual(len(replay), len(events))
                    replay.seek(0)
                    first = replay.next_event()
                    self.assertIsNotNone(first)

                csum = ctx2.create_bundle(trace_p, spec_p, bundle_p, force_overwrite=True)
                self.assertEqual(csum.verdict, rf.MonitorStatus.SATISFIED)
                vsum = ctx2.verify_bundle(bundle_p, require_causal_order_checked=True)
                self.assertTrue(vsum.causal_order_checked)
                self.assertEqual(vsum.trace_merkle_root_hex, csum.trace_merkle_root_hex)

                # Tamper must fail cleanly.
                raw = bytearray(bundle_p.read_bytes())
                raw[len(raw) // 2] ^= 0xFF
                bundle_p.write_bytes(raw)
                with self.assertRaises(rf.ReplayFoldError):
                    ctx2.verify_bundle(bundle_p)

                # SHM ring producer smoke.
                rname = f"pysdk_{os.getpid()}"
                with ctx2.create_shm_ring(rname, node_id=7, service_name="py_svc", slot_count=32) as ring:
                    ev_id = ring.publish("tx", kind=rf.EventKind.SEND, input=b"{}", trace_ctx=tx)
                    self.assertGreaterEqual(ev_id, 1)
                    sst = ring.stats()
                    self.assertEqual(sst.published, 1)
                    ring.mark_producer_exit()


if __name__ == "__main__":
    unittest.main()
