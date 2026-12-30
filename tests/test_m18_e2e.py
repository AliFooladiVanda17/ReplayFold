"""End-to-end Milestone 18 verification: CLI, MCP (19 tools), and Studio Bridge."""

from __future__ import annotations

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import threading
import unittest
from urllib.error import HTTPError
from urllib.request import urlopen

REPO_ROOT = Path(__file__).resolve().parent.parent
TOOLS_DIR = REPO_ROOT / "tools"
MCP_SCRIPT = REPO_ROOT / "mcp" / "replayfold_mcp.py"
if str(TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(TOOLS_DIR))

import generate_studio_samples as gen  # noqa: E402
import studio_server as ss  # noqa: E402


def _default_cli() -> Path:
    for var in ("REPLAYFOLD_BIN", "REPLAYFOLD_CLI"):
        env = os.environ.get(var)
        if env:
            return Path(env)
    for rel in (
        "build/win-msvc-release/replayfold.exe",
        "build/win-clang-release/replayfold.exe",
        "build/linux-gcc-release/replayfold",
        "build/linux-gcc-debug/replayfold",
        "build/linux-clang-asan/replayfold",
        "build/macos-clang-release/replayfold",
        "build/macos-clang-debug/replayfold",
    ):
        cand = REPO_ROOT / rel
        if cand.is_file():
            return cand
    raise unittest.SkipTest("No built replayfold CLI found")


def _mcp_call(cli: Path, root: Path, calls: list[dict], extra_args: list[str] | None = None) -> list[dict]:
    cmd = [sys.executable, str(MCP_SCRIPT), "--root", str(root), "--cli", str(cli), *(extra_args or [])]
    proc = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    assert proc.stdin is not None and proc.stdout is not None and proc.stderr is not None
    responses: list[dict] = []
    try:
        def send(obj: dict) -> None:
            proc.stdin.write(json.dumps(obj) + "\n")
            proc.stdin.flush()

        send(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {"protocolVersion": "2025-03-26", "capabilities": {}, "clientInfo": {"name": "t", "version": "1"}},
            }
        )
        responses.append(json.loads(proc.stdout.readline()))
        send({"jsonrpc": "2.0", "method": "notifications/initialized"})
        for call in calls:
            send(call)
            line = proc.stdout.readline()
            if line.strip():
                responses.append(json.loads(line))
        proc.stdin.close()
        proc.wait(timeout=20)
    finally:
        for stream in (proc.stdin, proc.stdout, proc.stderr):
            try:
                if stream and not stream.closed:
                    stream.close()
            except OSError:
                pass
    return responses


class TestM18EndToEnd(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.cli = _default_cli()
        cls.td = tempfile.TemporaryDirectory(prefix="rf_m18_e2e_")
        cls.ws = Path(cls.td.name) / "ws"
        cls.ws.mkdir(parents=True, exist_ok=True)
        gen.generate_samples(cls.ws, cls.cli, large_events=256)

    @classmethod
    def tearDownClass(cls) -> None:
        cls.td.cleanup()

    def test_cli_m18_commands_and_exit_codes(self) -> None:
        # 1. parse-spec valid & invalid (with line:col)
        ok = subprocess.run([str(self.cli), "parse-spec", str(self.ws / "bounded_queue.rfspec")], capture_output=True, text=True)
        self.assertEqual(ok.returncode, 0, ok.stderr)
        parsed = json.loads(ok.stdout)
        self.assertEqual(parsed["spec_id"], "bounded_queue_rfspec")
        self.assertGreaterEqual(parsed["rule_count"], 5)

        bad_spec = self.ws / "bad.rfspec"
        bad_spec.write_text("spec bad\nnot_a_rule x: state.a == 1\n", encoding="utf-8")
        bad = subprocess.run([str(self.cli), "parse-spec", str(bad_spec)], capture_output=True, text=True)
        self.assertEqual(bad.returncode, 2)
        self.assertIn('"line":2', bad.stdout)

        # 2. explore finds bug deterministically & clean-control passes
        exp_dir = self.ws / "exp_repro"
        r1 = subprocess.run(
            [str(self.cli), "explore", "--workload", "bounded_queue", "--seeds", "1..40", "--reorder-pct", "25", "--drop-pct", "0", "--out-dir", str(exp_dir), "--force"],
            capture_output=True,
            text=True,
        )
        self.assertEqual(r1.returncode, 1)
        rep1 = json.loads(r1.stdout)
        self.assertTrue(rep1["found_violation"])
        self.assertTrue((exp_dir / "chaos_win.rfbundle").is_file())
        ver = subprocess.run([str(self.cli), "bundle-verify", str(exp_dir / "chaos_win.rfbundle")], capture_output=True, text=True)
        self.assertEqual(ver.returncode, 0, ver.stdout + ver.stderr)

        r_clean = subprocess.run(
            [str(self.cli), "explore", "--workload", "bounded_queue", "--seeds", "1..20", "--drop-pct", "0", "--clean-control"],
            capture_output=True,
            text=True,
        )
        self.assertEqual(r_clean.returncode, 0, r_clean.stderr)
        self.assertFalse(json.loads(r_clean.stdout)["found_violation"])

        # 3. prove returns honest status
        pv = subprocess.run([str(self.cli), "prove", "--bundle", str(exp_dir / "chaos_win.rfbundle"), "--solver", "auto"], capture_output=True, text=True)
        self.assertEqual(pv.returncode, 0, pv.stderr)
        pj = json.loads(pv.stdout)
        self.assertIn(pj["status"], ("SOLVER_UNAVAILABLE", "PROVED_UNSAT", "COUNTEREXAMPLE_SAT", "CHECKED_OK"))

        # 4. export-trace & import-trace OTLP round-trip
        otlp_out = self.ws / "rt_otlp.json"
        imp_rftb = self.ws / "rt_imported.rftb"
        self.assertEqual(
            subprocess.run([str(self.cli), "export-trace", str(self.ws / "bounded_queue_pass.rftf"), "--format", "otlp", "--out", str(otlp_out), "--force"]).returncode,
            0,
        )
        imp = subprocess.run([str(self.cli), "import-trace", str(otlp_out), "--format", "otlp", "--out", str(imp_rftb), "--force"], capture_output=True, text=True)
        self.assertEqual(imp.returncode, 0, imp.stderr)
        self.assertEqual(json.loads(imp.stdout)["spans"], 5)

        # 5. gate exit codes: 0 PASS, 1 FAIL, 3 INCONCLUSIVE_DUE_TO_GAP
        gp = subprocess.run([str(self.cli), "gate", str(self.ws / "bounded_queue_pass.rftf"), str(self.ws / "bounded_queue_pass.rftf"), "--spec", str(self.ws / "bounded_queue.rfspec"), "--max-diff-segments", "0"], capture_output=True, text=True)
        self.assertEqual(gp.returncode, 0, gp.stdout)
        gf = subprocess.run([str(self.cli), "gate", str(self.ws / "bounded_queue_pass.rftf"), str(self.ws / "bounded_queue_fail.rftf"), "--spec", str(self.ws / "bounded_queue.rfspec"), "--max-diff-segments", "0"], capture_output=True, text=True)
        self.assertEqual(gf.returncode, 1, gf.stdout)
        gg = subprocess.run([str(self.cli), "gate", str(self.ws / "bounded_queue_pass.rftf"), str(self.ws / "gap_inconclusive.rftb"), "--spec", str(self.ws / "legacy_spec.json")], capture_output=True, text=True)
        self.assertEqual(gg.returncode, 3, gg.stdout)

    def test_mcp_new_m18_tools_and_write_gate(self) -> None:
        resps = _mcp_call(
            self.cli,
            self.ws,
            [
                {"jsonrpc": "2.0", "id": 2, "method": "tools/call", "params": {"name": "replayfold_parse_spec", "arguments": {"spec": "bounded_queue.rfspec"}}},
                {"jsonrpc": "2.0", "id": 3, "method": "tools/call", "params": {"name": "replayfold_gate_report", "arguments": {"baseline": "bounded_queue_pass.rftf", "candidate": "bounded_queue_fail.rftf", "spec": "bounded_queue.rfspec", "max_diff_segments": 0}}},
                {"jsonrpc": "2.0", "id": 4, "method": "tools/call", "params": {"name": "replayfold_export_otel", "arguments": {"trace": "bounded_queue_pass.rftf", "format": "chrome-trace"}}},
                {"jsonrpc": "2.0", "id": 5, "method": "tools/call", "params": {"name": "replayfold_export_otel", "arguments": {"trace": "bounded_queue_pass.rftf", "format": "otlp", "out_path": "blocked.json"}}},
                {"jsonrpc": "2.0", "id": 6, "method": "tools/call", "params": {"name": "replayfold_list_artifacts", "arguments": {"kind": "spec"}}},
            ],
        )
        by_id = {r["id"]: r for r in resps if "id" in r}
        self.assertFalse(by_id[2]["result"]["isError"])
        self.assertEqual(by_id[2]["result"]["structuredContent"]["spec_id"], "bounded_queue_rfspec")
        self.assertFalse(by_id[3]["result"]["isError"])
        self.assertEqual(by_id[3]["result"]["structuredContent"]["verdict"], "FAIL")
        self.assertFalse(by_id[4]["result"]["isError"])
        self.assertIn("traceEvents", by_id[4]["result"]["structuredContent"]["preview"])
        self.assertIn("error", by_id[5])  # Blocked without --allow-write
        spec_paths = {a["path"] for a in by_id[6]["result"]["structuredContent"]["artifacts"]}
        self.assertIn("bounded_queue.rfspec", spec_paths)

        # Regression check (H1): --allow-write export_otel out_path + force=True succeeds cleanly.
        w_resps = _mcp_call(
            self.cli,
            self.ws,
            [
                {"jsonrpc": "2.0", "id": 7, "method": "tools/call", "params": {"name": "replayfold_export_otel", "arguments": {"trace": "bounded_queue_pass.rftf", "format": "otlp", "out_path": "allowed_otlp.json", "force": True}}},
            ],
            extra_args=["--allow-write"],
        )
        w_by_id = {r["id"]: r for r in w_resps if "id" in r}
        self.assertFalse(w_by_id[7]["result"]["isError"])
        self.assertTrue((self.ws / "allowed_otlp.json").is_file())

        # Regression check (M3/Pass 3): multi-root cross-root rejection & counterfactual exec gate.
        other_root = Path(self.td.name) / "ws2"
        other_root.mkdir(parents=True, exist_ok=True)
        (other_root / "other_spec.rfspec").write_text("spec o\ninvariant x: state.size >= 0\n", encoding="utf-8")
        cmd_mr = [sys.executable, str(MCP_SCRIPT), "--root", str(self.ws), "--root", str(other_root), "--cli", str(self.cli), "--allow-write", "--allow-exec"]
        proc = subprocess.Popen(cmd_mr, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        assert proc.stdin is not None and proc.stdout is not None and proc.stderr is not None
        try:
            def send_mr(obj: dict) -> dict | None:
                proc.stdin.write(json.dumps(obj) + "\n")
                proc.stdin.flush()
                if "id" not in obj:
                    return None
                return json.loads(proc.stdout.readline())

            send_mr({"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {"protocolVersion": "2025-03-26", "capabilities": {}, "clientInfo": {"name": "t", "version": "1"}}})
            send_mr({"jsonrpc": "2.0", "method": "notifications/initialized"})
            xr_gate = send_mr({"jsonrpc": "2.0", "id": 2, "method": "tools/call", "params": {"name": "replayfold_gate_report", "arguments": {"baseline": "bounded_queue_pass.rftf", "candidate": "bounded_queue_fail.rftf", "spec": "other_spec.rfspec"}}})
            xr_exp = send_mr({"jsonrpc": "2.0", "id": 3, "method": "tools/call", "params": {"name": "replayfold_export_otel", "arguments": {"trace": "bounded_queue_pass.rftf", "format": "otlp", "out_path": "out_x.json", "root_index": 1}}})
            cf_ok = send_mr({"jsonrpc": "2.0", "id": 4, "method": "tools/call", "params": {"name": "replayfold_counterfactual", "arguments": {"trace": "bounded_queue_fail.rftf", "spec": "bounded_queue_spec.json", "patches": [{"target_event_id": 2, "action": "delay_skew_ms", "value": 5}]}}})
            assert xr_gate is not None and xr_exp is not None and cf_ok is not None
            self.assertIn("error", xr_gate)
            self.assertIn("error", xr_exp)
            self.assertFalse(cf_ok["result"]["isError"], cf_ok)
            proc.stdin.close()
            proc.wait(timeout=20)
        finally:
            for stream in (proc.stdin, proc.stdout, proc.stderr):
                try:
                    if stream and not stream.closed:
                        stream.close()
                except OSError:
                    pass

    def test_studio_bridge_m18_routes_and_security(self) -> None:
        srv = ss.create_server(self.ws, self.cli, "127.0.0.1", 0)
        t = threading.Thread(target=srv.serve_forever, daemon=True)
        t.start()
        base = f"http://127.0.0.1:{srv.server_address[1]}"
        try:
            with urlopen(f"{base}/api/spec?spec=bounded_queue.rfspec", timeout=10) as r:
                data = json.loads(r.read().decode("utf-8"))
                self.assertTrue(data["valid"])
            with urlopen(f"{base}/api/chaos?report=explore_report.json", timeout=10) as r:
                data = json.loads(r.read().decode("utf-8"))
                self.assertEqual(data["command"], "explore")
            with urlopen(f"{base}/api/gate?baseline=bounded_queue_pass.rftf&candidate=bounded_queue_fail.rftf&spec=bounded_queue.rfspec&max_diff_segments=0", timeout=10) as r:
                data = json.loads(r.read().decode("utf-8"))
                self.assertEqual(data["verdict"], "FAIL")
            with urlopen(f"{base}/api/export-trace?trace=bounded_queue_pass.rftf&format=otlp", timeout=10) as r:
                data = json.loads(r.read().decode("utf-8"))
                self.assertIn("resourceSpans", data["preview"])
            with urlopen(f"{base}/chaos-empty-motif.svg", timeout=10) as r:
                self.assertEqual(r.status, 200)
                self.assertIn("cm-diamond-wave", r.read().decode("utf-8"))
            with self.assertRaises(HTTPError) as ctx:
                urlopen(f"{base}/api/spec?spec=../outside.rfspec", timeout=10)
            self.assertEqual(ctx.exception.code, 400)
        finally:
            srv.shutdown()
            srv.server_close()


if __name__ == "__main__":
    unittest.main()
