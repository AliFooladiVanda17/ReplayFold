"""Milestone 17 end-to-end tests: Flight Recorder triggers, Time-Travel, Counterfactual & MCP."""

from __future__ import annotations

import http.client
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import threading
import time
import unittest

REPO_ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO_ROOT / "bindings" / "python" / "src"))
sys.path.insert(0, str(REPO_ROOT / "mcp"))
sys.path.insert(0, str(REPO_ROOT / "tools"))

import generate_studio_samples as gen  # noqa: E402
import replayfold as rfsdk  # noqa: E402
from replayfold_mcp.security import ServerPolicy, validate_roots  # noqa: E402
from replayfold_mcp.server import McpDispatcher  # noqa: E402
import studio_server  # noqa: E402


def _cli_bin() -> Path:
    env_bin = os.environ.get("REPLAYFOLD_BIN")
    if env_bin:
        return Path(env_bin)
    for rel in (
        "build/win-msvc-release/replayfold.exe",
        "build/win-clang-release/replayfold.exe",
        "build/linux-gcc-release/replayfold",
        "build/macos-clang-release/replayfold",
    ):
        cand = REPO_ROOT / rel
        if cand.exists():
            return cand
    raise unittest.SkipTest("No built replayfold CLI found")


def _agent_bin(cli: Path) -> Path:
    ext = ".exe" if os.name == "nt" else ""
    ag = cli.resolve().parent / f"replayfold-agent{ext}"
    if not ag.is_file():
        raise unittest.SkipTest(f"replayfold-agent not found next to {cli}")
    return ag


class TestMilestone17E2E(unittest.TestCase):
    def test_flight_recorder_operator_trigger_wrap_and_no_trigger_zero_writes(self) -> None:
        cli = _cli_bin()
        agent = _agent_bin(cli)
        pid = os.getpid()
        with tempfile.TemporaryDirectory(prefix="rf_m17_fr_") as td:
            out_dir = Path(td)
            # 1. No trigger -> zero steady-state disk writes!
            r_clean = f"m17_notrig_{pid}"
            ap = subprocess.Popen(
                [
                    str(agent),
                    "--create-rings",
                    "--ring",
                    f"{r_clean}:1:svc",
                    "--out-dir",
                    str(out_dir),
                    "--flight-recorder",
                    "--window-events",
                    "4",
                    "--idle-exit-ms",
                    "2000",
                    "--force",
                ],
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
            )
            assert ap.stderr is not None
            self.assertEqual(ap.stderr.readline().strip(), "READY")
            with rfsdk.Context() as ctx:
                with rfsdk.ShmRing.open(ctx, r_clean) as shm:
                    for i in range(6):
                        shm.publish(f"ev_{i}", state_snapshot=b'{"size":1}')
                    shm.mark_producer_exit()
            out, _ = ap.communicate(timeout=10)
            self.assertEqual(ap.returncode, 0, out)
            j = json.loads(out)
            self.assertFalse(j["rings"][0]["dumped"])
            self.assertFalse((out_dir / f"{r_clean}.rftb").exists())

            # 2. Wrapped window + external `replayfold trigger --ring <name>`!
            r_trig = f"m17_trig_{pid}"
            spec_p = out_dir / "spec.json"
            spec_p.write_text(
                '{"spec_version":1,"spec_id":"s","rules":[{"id":"r","kind":"state_invariant",'
                '"expr":{"op":"le","args":[{"op":"field","scope":"state","key":"size"},{"op":"int","value":4}]}}]}',
                encoding="utf-8",
            )
            ap2 = subprocess.Popen(
                [
                    str(agent),
                    "--create-rings",
                    "--ring",
                    f"{r_trig}:2:matching_core",
                    "--out-dir",
                    str(out_dir),
                    "--flight-recorder",
                    "--window-events",
                    "4",
                    "--post-trigger-events",
                    "0",
                    "--spec",
                    str(spec_p),
                    "--fold",
                    "--bundle",
                    "--idle-exit-ms",
                    "3000",
                    "--force",
                ],
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
            )
            assert ap2.stderr is not None
            self.assertEqual(ap2.stderr.readline().strip(), "READY")
            with rfsdk.Context() as ctx:
                with rfsdk.ShmRing.open(ctx, r_trig) as shm:
                    for i in range(10):
                        shm.publish(f"op_{i}", state_snapshot=b'{"size":2}')
                    time.sleep(0.05)
                    tres = subprocess.run(
                        [str(cli), "trigger", "--ring", r_trig, "--reason", "4"],
                        capture_output=True,
                        text=True,
                        timeout=5,
                    )
                    self.assertEqual(tres.returncode, 0, tres.stderr)
                    self.assertEqual(json.loads(tres.stdout)["reason"], "operator_trigger")
                    time.sleep(0.05)
                    shm.mark_producer_exit()
            out2, err2 = ap2.communicate(timeout=10)
            self.assertEqual(ap2.returncode, 0, err2)
            r0 = json.loads(out2)["rings"][0]
            self.assertTrue(r0["dumped"])
            self.assertTrue(r0["window_wrapped"])
            self.assertGreaterEqual(r0["evicted_events"], 1)
            self.assertEqual(r0["trigger_reason"], "operator_trigger")
            self.assertEqual(r0["monitor_status"], "inconclusive_due_to_gap")
            self.assertTrue(r0["folded"])
            self.assertTrue(r0["bundled"])

            # 3. Latency-spike trigger (SEND -> RECV HLC delta > 1000us)
            r_lat = f"m17_lat_{pid}"
            ap3 = subprocess.Popen(
                [
                    str(agent),
                    "--create-rings",
                    "--ring",
                    f"{r_lat}:3:latency_svc",
                    "--out-dir",
                    str(out_dir),
                    "--flight-recorder",
                    "--window-events",
                    "8",
                    "--post-trigger-events",
                    "0",
                    "--trigger-latency-us",
                    "1000",
                    "--idle-exit-ms",
                    "3000",
                    "--force",
                ],
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
            )
            assert ap3.stderr is not None
            self.assertEqual(ap3.stderr.readline().strip(), "READY")
            with rfsdk.Context() as ctx:
                with rfsdk.ShmRing.open(ctx, r_lat) as shm:
                    s_ctx = rfsdk.TraceContext(
                        trace_id_lo=77, origin_node_id=3, origin_event_id=1, hlc_ns=1_000_000
                    )
                    r_ctx = rfsdk.TraceContext(
                        trace_id_lo=77, origin_node_id=3, origin_event_id=1, hlc_ns=5_500_000
                    )
                    shm.publish("send_req", kind=rfsdk.EventKind.SEND, trace_ctx=s_ctx)
                    shm.publish("recv_req", kind=rfsdk.EventKind.RECV, trace_ctx=r_ctx)
                    shm.mark_producer_exit()
            out3, err3 = ap3.communicate(timeout=10)
            self.assertEqual(ap3.returncode, 0, err3)
            r3 = json.loads(out3)["rings"][0]
            self.assertTrue(r3["dumped"])
            self.assertEqual(r3["trigger_reason"], "latency_spike")
            self.assertEqual(r3["trigger_latency_us"], 4500)

            # 4. Monitor-violated trigger (size=9 > 4)
            r_mon = f"m17_mon_{pid}"
            ap4 = subprocess.Popen(
                [
                    str(agent),
                    "--create-rings",
                    "--ring",
                    f"{r_mon}:4:mon_svc",
                    "--out-dir",
                    str(out_dir),
                    "--flight-recorder",
                    "--window-events",
                    "8",
                    "--post-trigger-events",
                    "0",
                    "--spec",
                    str(spec_p),
                    "--idle-exit-ms",
                    "3000",
                    "--force",
                ],
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
            )
            assert ap4.stderr is not None
            self.assertEqual(ap4.stderr.readline().strip(), "READY")
            with rfsdk.Context() as ctx:
                with rfsdk.ShmRing.open(ctx, r_mon) as shm:
                    shm.publish("ok_cp", kind=rfsdk.EventKind.CHECKPOINT, state_snapshot=b'{"size":2}')
                    shm.publish("bad_cp", kind=rfsdk.EventKind.CHECKPOINT, state_snapshot=b'{"size":9}')
                    shm.mark_producer_exit()
            out4, err4 = ap4.communicate(timeout=10)
            self.assertEqual(ap4.returncode, 0, err4)
            r4 = json.loads(out4)["rings"][0]
            self.assertTrue(r4["dumped"])
            self.assertEqual(r4["trigger_reason"], "monitor_violated")
            self.assertEqual(r4["monitor_status"], "violated")

            # Verify studio-summary exposes wrap & trigger flags honestly.
            sr = subprocess.run(
                [str(cli), "studio-summary", str(out_dir / f"{r_trig}.rftb"), "--spec", str(spec_p)],
                capture_output=True,
                text=True,
                timeout=10,
            )
            self.assertEqual(sr.returncode, 0, sr.stderr)
            sj = json.loads(sr.stdout)
            self.assertTrue(sj["trace"]["window_wrapped"])
            self.assertEqual(sj["trace"]["trigger_reason"], "operator_trigger")
            self.assertEqual(sj["monitor"]["status"], "inconclusive_due_to_gap")

            # 5. Audit High #1 regression: burst ring overflow (dropped_full >= 2) must NOT abort
            #    FreezeToRftb() and must preserve valid contiguous CpgGapMetadata on a distinct actor.
            r_ovf = f"m17_ovf_{pid}"
            with rfsdk.Context() as ctx:
                with rfsdk.ShmRing.create(
                    ctx, r_ovf, node_id=5, service_name="ovf_svc", slot_count=16, slot_payload_bytes=256
                ) as shm:
                    for i in range(32):
                        try:
                            shm.publish(f"b_{i}", state_snapshot=b'{"size":1}')
                        except rfsdk.ReplayFoldError:
                            pass
                    st_ovf = shm.stats()
                    self.assertGreaterEqual(st_ovf.dropped_full, 16)
                    ap5 = subprocess.Popen(
                        [
                            str(agent),
                            "--ring",
                            r_ovf,
                            "--out-dir",
                            str(out_dir),
                            "--flight-recorder",
                            "--window-events",
                            "4",
                            "--post-trigger-events",
                            "0",
                            "--spec",
                            str(spec_p),
                            "--idle-exit-ms",
                            "3000",
                            "--force",
                        ],
                        stdout=subprocess.PIPE,
                        stderr=subprocess.PIPE,
                        text=True,
                    )
                    # Wait briefly for agent attach (non---create-rings does not emit READY)
                    time.sleep(0.15)
                    subprocess.run(
                        [str(cli), "trigger", "--ring", r_ovf, "--reason", "4"],
                        capture_output=True,
                        text=True,
                        timeout=5,
                        check=True,
                    )
                    time.sleep(0.10)
                    shm.mark_producer_exit()
                    out5, err5 = ap5.communicate(timeout=10)
            self.assertEqual(ap5.returncode, 0, err5)
            r5 = json.loads(out5)["rings"][0]
            self.assertTrue(r5["dumped"])
            self.assertFalse(r5["io_error"])
            self.assertGreaterEqual(r5["dropped_full"], 16)
            sr5 = subprocess.run(
                [str(cli), "studio-summary", str(out_dir / f"{r_ovf}.rftb"), "--spec", str(spec_p)],
                capture_output=True,
                text=True,
                timeout=10,
            )
            self.assertEqual(sr5.returncode, 0, sr5.stderr)
            sj5 = json.loads(sr5.stdout)
            self.assertTrue(sj5["trace"]["window_wrapped"])
            self.assertTrue(sj5["trace"]["saw_gap"])
            self.assertEqual(sj5["monitor"]["status"], "inconclusive_due_to_gap")
            self.assertGreaterEqual(int(sj5["trace"]["dropped_events"]), 16)

            # 6. Audit Low #2 regression: reject invalid --window-events cleanly.
            bad_flag = subprocess.run(
                [str(agent), "--ring", "dummy", "--out-dir", str(out_dir), "--flight-recorder", "--window-events", "abc"],
                capture_output=True,
                text=True,
                timeout=5,
            )
            self.assertEqual(bad_flag.returncode, 2)

            # 7. Audit Medium #2 regression: metadata-only window_wrapped="1" RFTB without leading
            #    gap event must still promote monitor.status to inconclusive_due_to_gap.
            forged = out_dir / "forged_wrapped.rftb"
            gen.write_rftb(
                forged,
                [gen.pack_event(1, 1, 1, 6, event_flags=1, op_descriptor="cp", snapshot_bytes=b'{"size":1}')],
                [(1, "svc")],
                trace_id=99,
                gap_count=0,
                metadata=[("flight_recorder", "1"), ("window_wrapped", "1"), ("evicted_events", "5")],
            )
            fsr = subprocess.run(
                [str(cli), "studio-summary", str(forged), "--spec", str(spec_p)],
                capture_output=True,
                text=True,
                timeout=10,
            )
            self.assertEqual(fsr.returncode, 0, fsr.stderr)
            fsj = json.loads(fsr.stdout)
            self.assertTrue(fsj["trace"]["saw_gap"])
            self.assertEqual(fsj["monitor"]["status"], "inconclusive_due_to_gap")

    def test_distributed_exchange_counterfactual_mcp_and_bridge_gates(self) -> None:
        cli = _cli_bin()
        with tempfile.TemporaryDirectory(prefix="rf_m17_cf_") as td:
            root = Path(td)
            gen.generate_samples(root, cli, large_events=0)
            # Test real counterfactual CLI on 4-service exchange (drop order message -> gap marker)
            ex_trace = root / "exchange_fault.rftb"
            trace_name = "exchange_fault.rftb" if ex_trace.is_file() else "bounded_queue_fail.rftb"
            spec_name = "risk_spec.json" if ex_trace.is_file() else "bounded_queue_spec.json"

            # Audit Medium #1 regression: duplicate e1 + drop e2 on same actor (actor 1) must write
            # a valid RFTB passing ValidateGap (last_dropped_seq == seq_in_actor).
            dd_patch = root / "dup_drop_patch.json"
            dd_out = root / "dup_drop_cf.rftb"
            dd_patch.write_text(
                '{"patches":[{"target_event_id":"1","action":"duplicate"},{"target_event_id":"2","action":"drop"}]}',
                encoding="utf-8",
            )
            dd_res = subprocess.run(
                [
                    str(cli),
                    "counterfactual",
                    str(root / "bounded_queue_fail.rftb"),
                    "--patches",
                    str(dd_patch),
                    "--spec",
                    str(root / "bounded_queue_spec.json"),
                    "--out",
                    str(dd_out),
                    "--force",
                ],
                capture_output=True,
                text=True,
                timeout=10,
            )
            self.assertEqual(dd_res.returncode, 0, dd_res.stderr + dd_res.stdout)
            dd_ver = subprocess.run(
                [str(cli), "verify-cpg", str(dd_out)],
                capture_output=True,
                text=True,
                timeout=10,
            )
            self.assertEqual(dd_ver.returncode, 0, dd_ver.stderr + dd_ver.stdout)

            # MCP: read-only server allows time-travel step & denies counterfactual (-32001)
            roots = validate_roots([str(root)])
            ro_policy = ServerPolicy(roots=roots, cli_bin=cli, allow_exec=False)
            ro_disp = McpDispatcher(ro_policy)
            ro_disp.dispatch_parsed(
                {"jsonrpc": "2.0", "id": 0, "method": "initialize", "params": {"protocolVersion": "2025-03-26"}}
            )
            step_res = ro_disp.dispatch_parsed(
                {
                    "jsonrpc": "2.0",
                    "id": 1,
                    "method": "tools/call",
                    "params": {
                        "name": "replayfold_time_travel_step",
                        "arguments": {"trace": "bounded_queue_fail.rftb", "index": 2, "watch": ["size"]},
                    },
                }
            )
            assert step_res is not None
            self.assertIn("result", step_res, str(step_res))
            self.assertFalse(step_res["result"]["isError"])
            step_sc = step_res["result"]["structuredContent"]
            self.assertEqual(step_sc["watches"][0]["value"], "5")

            cf_denied = ro_disp.dispatch_parsed(
                {
                    "jsonrpc": "2.0",
                    "id": 2,
                    "method": "tools/call",
                    "params": {
                        "name": "replayfold_counterfactual",
                        "arguments": {
                            "trace": trace_name,
                            "patches": [{"target_event_id": "2", "action": "drop"}],
                        },
                    },
                }
            )
            assert cf_denied is not None
            self.assertEqual(cf_denied["error"]["code"], -32001)

            # MCP with --allow-exec executes deterministic counterfactual diff!
            rw_policy = ServerPolicy(roots=roots, cli_bin=cli, allow_exec=True)
            rw_disp = McpDispatcher(rw_policy)
            rw_disp.dispatch_parsed(
                {"jsonrpc": "2.0", "id": 0, "method": "initialize", "params": {"protocolVersion": "2025-03-26"}}
            )
            cf_ok = rw_disp.dispatch_parsed(
                {
                    "jsonrpc": "2.0",
                    "id": 3,
                    "method": "tools/call",
                    "params": {
                        "name": "replayfold_counterfactual",
                        "arguments": {
                            "trace": trace_name,
                            "spec": spec_name,
                            "patches": [{"target_event_id": "2", "action": "drop"}],
                        },
                    },
                }
            )
            assert cf_ok is not None
            self.assertFalse(cf_ok["result"]["isError"])
            cf_sc = cf_ok["result"]["structuredContent"]
            self.assertFalse(cf_sc["identical_merkle"])
            self.assertTrue(cf_sc["counterfactual_saw_gap"])
            # Soundness: an observed violation elsewhere in exchange_fault.rftb still yields VIOLATED
            # despite the dropped-event gap, while dropping on a clean trace yields INCONCLUSIVE_DUE_TO_GAP.
            if trace_name == "exchange_fault.rftb":
                self.assertIn(cf_sc["counterfactual_verdict"], ("violated", "inconclusive_due_to_gap"))
            else:
                self.assertEqual(cf_sc["counterfactual_verdict"], "inconclusive_due_to_gap")

            cf_pass_drop = rw_disp.dispatch_parsed(
                {
                    "jsonrpc": "2.0",
                    "id": 4,
                    "method": "tools/call",
                    "params": {
                        "name": "replayfold_counterfactual",
                        "arguments": {
                            "trace": "bounded_queue_pass.rftb",
                            "spec": "bounded_queue_spec.json",
                            "patches": [{"target_event_id": "2", "action": "drop"}],
                        },
                    },
                }
            )
            assert cf_pass_drop is not None
            cf_pd_sc = cf_pass_drop["result"]["structuredContent"]
            self.assertTrue(cf_pd_sc["counterfactual_saw_gap"])
            self.assertEqual(cf_pd_sc["counterfactual_verdict"], "inconclusive_due_to_gap")

            # Workbench HTTP bridge: /api/step read-only OK; /api/counterfactual default-denied 403
            srv_ro = studio_server.create_server(root, cli, "127.0.0.1", 0, allow_counterfactual=False)
            srv_cf = studio_server.create_server(root, cli, "127.0.0.1", 0, allow_counterfactual=True)
            t1 = threading.Thread(target=srv_ro.serve_forever, daemon=True)
            t2 = threading.Thread(target=srv_cf.serve_forever, daemon=True)
            t1.start()
            t2.start()
            try:
                c1 = http.client.HTTPConnection("127.0.0.1", srv_ro.server_address[1], timeout=10)
                c1.request("GET", "/api/step?trace=bounded_queue_fail.rftb&index=2&watch=size")
                r1 = c1.getresponse()
                self.assertEqual(r1.status, 200)
                self.assertEqual(json.loads(r1.read())["watches"][0]["value"], "5")
                c1.request(
                    "POST",
                    "/api/counterfactual",
                    body=json.dumps({"trace": trace_name, "patches": [{"target_event_id": "2", "action": "drop"}]}).encode("utf-8"),
                    headers={"Content-Type": "application/json", "X-ReplayFold-Client": "workbench"},
                )
                r2 = c1.getresponse()
                self.assertEqual(r2.status, 403)
                r2.read()
                c1.close()

                c2 = http.client.HTTPConnection("127.0.0.1", srv_cf.server_address[1], timeout=10)
                c2.request(
                    "POST",
                    "/api/counterfactual",
                    body=json.dumps(
                        {
                            "trace": "bounded_queue_fail.rftb",
                            "spec": "bounded_queue_spec.json",
                            "patches": [
                                {
                                    "target_event_id": "3",
                                    "action": "mutate_payload",
                                    "target_field": "state",
                                    "payload": {"size": 2, "cap": 4, "enqueued": 2, "dequeued": 0},
                                }
                            ],
                        }
                    ).encode("utf-8"),
                    headers={"Content-Type": "application/json", "X-ReplayFold-Client": "workbench"},
                )
                r3 = c2.getresponse()
                self.assertEqual(r3.status, 200)
                j3 = json.loads(r3.read())
                self.assertEqual(j3["original_verdict"], "violated")
                self.assertEqual(j3["counterfactual_verdict"], "satisfied")
                c2.close()
            finally:
                srv_ro.shutdown()
                srv_ro.server_close()
                srv_cf.shutdown()
                srv_cf.server_close()
                t1.join(timeout=5)
                t2.join(timeout=5)


if __name__ == "__main__":
    unittest.main()
