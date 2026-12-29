"""End-to-end Python unittest suite for the ReplayFold CLI (Milestone 1).

Uses Python 3.13 stdlib only. Discovers the CLI binary from REPLAYFOLD_BIN,
defaulting to build/win-msvc-release/replayfold.exe.

Run with:
    C:\\Users\\Lenovo\\AppData\\Local\\Programs\\Python\\Python313\\python.exe \\
        -m unittest discover -s tests -p "test_*.py" -v
"""

from __future__ import annotations

import hashlib
import json
import os
import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
TESTS_DIR = Path(__file__).resolve().parent
if str(TESTS_DIR) not in sys.path:
    sys.path.insert(0, str(TESTS_DIR))

from spec_oracle import (  # noqa: E402
    BayAction,
    BayEvent,
    Policy,
    RetryAction,
    RetryEvent,
    simulate_bay,
    simulate_retry,
)

DEFAULT_CLI = REPO_ROOT / "build" / "win-msvc-release" / "replayfold.exe"


def discover_cli() -> Path:
    env_bin = os.environ.get("REPLAYFOLD_BIN")
    if env_bin:
        return Path(env_bin)
    return DEFAULT_CLI


def run_cli(cli: Path, *args: str, env: dict[str, str] | None = None) -> subprocess.CompletedProcess[str]:
    merged_env = os.environ.copy()
    if env is not None:
        merged_env.update(env)
    return subprocess.run(
        [str(cli), *args],
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="strict",
        env=merged_env,
        timeout=30,
    )


def write_lf_bytes(path: Path, text: str) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    with open(path, "wb") as handle:
        handle.write(text.encode("utf-8"))


def sha256_file(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def make_retry_jsonl(events: list[dict[str, object]], seed: str = "17") -> str:
    header = {
        "record_type": "header",
        "format": "replayfold.trace",
        "schema_version": 1,
        "model": "retry",
        "seed": seed,
        "event_count": len(events),
    }
    lines = [json.dumps(header, separators=(",", ":"))]
    lines.extend(json.dumps(ev, separators=(",", ":")) for ev in events)
    return "\n".join(lines) + "\n"


def golden_case_a_json_events() -> list[dict[str, object]]:
    return [
        {"record_type": "event", "event_id": "37", "tick": "37", "actor": "0", "action": "STEP", "payload": {"command_id": "42"}},
        {"record_type": "event", "event_id": "168", "tick": "168", "actor": "0", "action": "SAVE", "payload": {}},
        {"record_type": "event", "event_id": "341", "tick": "341", "actor": "0", "action": "RESTART", "payload": {}},
        {"record_type": "event", "event_id": "496", "tick": "496", "actor": "0", "action": "STEP", "payload": {"command_id": "42"}},
    ]


def golden_case_a_oracle_events() -> list[RetryEvent]:
    return [
        RetryEvent(event_id=37, delivery_tick=37, rover=0, action=RetryAction.STEP, cmd_id=42),
        RetryEvent(event_id=168, delivery_tick=168, rover=0, action=RetryAction.SAVE),
        RetryEvent(event_id=341, delivery_tick=341, rover=0, action=RetryAction.RESTART),
        RetryEvent(event_id=496, delivery_tick=496, rover=0, action=RetryAction.STEP, cmd_id=42),
    ]


def make_dispatch_jsonl(
    events: list[dict[str, object]],
    seed: str = "17",
    ordered: bool = True,
) -> str:
    header = {
        "record_type": "header",
        "format": "replayfold.trace",
        "schema_version": 1,
        "model": "dispatch",
        "seed": seed,
        "event_count": len(events),
        "ordered": ordered,
    }
    lines = [json.dumps(header, separators=(",", ":"))]
    lines.extend(json.dumps(ev, separators=(",", ":")) for ev in events)
    return "\n".join(lines) + "\n"


def golden_case_b_json_events() -> list[dict[str, object]]:
    return [
        {
            "record_type": "event",
            "event_id": "1",
            "tick": "1",
            "actor": "A",
            "action": "REQUEST",
            "payload": {"bay": "X", "reservation_id": "11"},
        },
        {
            "record_type": "event",
            "event_id": "2",
            "tick": "2",
            "actor": "A",
            "action": "RELEASE",
            "payload": {"bay": "X", "reservation_id": "11"},
        },
        {
            "record_type": "event",
            "event_id": "3",
            "tick": "3",
            "actor": "A",
            "action": "REQUEST",
            "payload": {"bay": "X", "reservation_id": "12"},
        },
        {
            "record_type": "event",
            "event_id": "4",
            "tick": "4",
            "emit_tick": "2",
            "actor": "A",
            "action": "REDELIVER",
            "payload": {},
            "causal_ref": "2",
        },
        {
            "record_type": "event",
            "event_id": "5",
            "tick": "5",
            "actor": "B",
            "action": "REQUEST",
            "payload": {"bay": "X", "reservation_id": "21"},
        },
    ]


def golden_case_b_oracle_events() -> list[BayEvent]:
    return [
        BayEvent(event_id=1, delivery_tick=1, action=BayAction.REQUEST, rover="A", bay="X", res_id=11),
        BayEvent(event_id=2, delivery_tick=2, action=BayAction.RELEASE, rover="A", bay="X", res_id=11),
        BayEvent(event_id=3, delivery_tick=3, action=BayAction.REQUEST, rover="A", bay="X", res_id=12),
        BayEvent(event_id=4, delivery_tick=4, action=BayAction.REDELIVER, rover="A", release_event_id=2),
        BayEvent(event_id=5, delivery_tick=5, action=BayAction.REQUEST, rover="B", bay="X", res_id=21),
    ]


class TestReplayFoldCli(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        cls.cli = discover_cli()
        if not cls.cli.exists():
            raise unittest.SkipTest(f"ReplayFold CLI binary not found at {cls.cli}")

    def test_help_and_version(self) -> None:
        res_help = run_cli(self.cli, "--help")
        self.assertEqual(res_help.returncode, 0, res_help.stderr)
        self.assertIn("replayfold", res_help.stdout.lower())
        self.assertIn("reduce", res_help.stdout)

        res_ver = run_cli(self.cli, "--version")
        self.assertEqual(res_ver.returncode, 0, res_ver.stderr)
        self.assertIn("1.0.0", res_ver.stdout)

    def test_end_to_end_case_a_workflow_in_path_with_spaces(self) -> None:
        expected_key = {
            "model": "retry",
            "invariant": "duplicate_command_moved",
            "trigger_event_id": "496",
            "actor": "0",
            "command_id": "42",
        }

        with tempfile.TemporaryDirectory(prefix="replayfold e2e ") as tmp_str:
            work = Path(tmp_str) / "dir with spaces"
            work.mkdir(parents=True)
            trace1 = work / "retry 1.jsonl"
            trace2 = work / "retry 2.jsonl"

            # Generate twice and assert byte-for-byte determinism + LF-only line endings.
            g1 = run_cli(self.cli, "generate", "--case", "retry", "--seed", "17", "--events", "512", "--out", str(trace1))
            g2 = run_cli(self.cli, "generate", "--case", "retry", "--seed", "17", "--events", "512", "--out", str(trace2))
            self.assertEqual(g1.returncode, 0, g1.stderr)
            self.assertEqual(g2.returncode, 0, g2.stderr)
            self.assertEqual(sha256_file(trace1), sha256_file(trace2))
            raw_bytes = trace1.read_bytes()
            self.assertNotIn(b"\r", raw_bytes)
            self.assertTrue(raw_bytes.endswith(b"\n"))

            # Replay faulty -> exit 10 + exact FailureKey.
            rf = run_cli(self.cli, "replay", str(trace1), "--policy", "faulty")
            self.assertEqual(rf.returncode, 10, rf.stderr)
            rf_data = json.loads(rf.stdout)
            self.assertEqual(rf_data["verdict"], "target_reproduced")
            self.assertEqual(rf_data["failure_key"], expected_key)

            # Reduce with ddmin and single_delete.
            short_dd = work / "short ddmin.jsonl"
            verif_dd = work / "verif ddmin.json"
            rd = run_cli(
                self.cli,
                "reduce",
                str(trace1),
                "--strategy",
                "ddmin",
                "--out",
                str(short_dd),
                "--verification-out",
                str(verif_dd),
            )
            self.assertEqual(rd.returncode, 0, rd.stderr)
            rd_data = json.loads(rd.stdout)
            self.assertEqual(rd_data, json.loads(verif_dd.read_text(encoding="utf-8")))
            self.assertEqual(rd_data["schema"], "replayfold.verification")
            self.assertEqual(rd_data["schema_version"], 1)
            self.assertEqual(rd_data["strategy"], "ddmin")
            self.assertEqual(rd_data["outcome"], "verified_1_minimal")
            self.assertEqual(rd_data["retained_event_ids"], ["37", "168", "341", "496"])
            self.assertTrue(rd_data["one_minimal_verified"])
            self.assertTrue(rd_data["cold_replay_verified"])
            self.assertEqual(
                [c["removal_status"] for c in rd_data["single_deletion_checks"]],
                ["clean", "invalid_history", "clean", "clean"],
            )
            self.assertEqual(rd_data["baseline_target"], expected_key)

            short_sd = work / "short sd.jsonl"
            rs = run_cli(self.cli, "reduce", str(trace1), "--strategy", "single_delete", "--out", str(short_sd))
            self.assertEqual(rs.returncode, 0, rs.stderr)
            rs_data = json.loads(rs.stdout)
            self.assertEqual(rs_data["retained_event_ids"], ["37", "168", "341", "496"])
            self.assertTrue(rs_data["one_minimal_verified"])
            self.assertTrue(rs_data["cold_replay_verified"])
            self.assertLess(rd_data["evaluations_used"], rs_data["evaluations_used"])

            # Replay short.jsonl under fixed -> exit 0, clean.
            rx = run_cli(self.cli, "replay", str(short_dd), "--policy", "fixed")
            self.assertEqual(rx.returncode, 0, rx.stderr)
            rx_data = json.loads(rx.stdout)
            self.assertEqual(rx_data["verdict"], "clean")

            # Compare short.jsonl -> exit 10, report.v1 schema keys, exact divergence/violation.
            comp_path = work / "comparison.json"
            cmp_proc = run_cli(self.cli, "compare", str(short_dd), "--out", str(comp_path))
            self.assertEqual(cmp_proc.returncode, 10, cmp_proc.stderr)
            comp = json.loads(comp_path.read_text(encoding="utf-8"))
            self.assertEqual(comp["schema"], "replayfold.report")
            self.assertEqual(comp["schema_version"], 1)
            for key in ("schema", "schema_version", "metadata", "verdict", "entities", "frames"):
                self.assertIn(key, comp)
            self.assertEqual(comp["verdict"]["faulty_verdict"], "target_reproduced")
            self.assertEqual(comp["verdict"]["fixed_verdict"], "clean")
            self.assertEqual(comp["verdict"]["failure_key"], expected_key)
            self.assertEqual(comp["verdict"]["first_divergence"]["event_id"], "341")
            self.assertEqual(comp["verdict"]["first_violation"]["event_id"], "496")

            # Export regression bundle and execute it against real CLI (PASS) and negative control (FAIL).
            reg_dir = work / "regression"
            exp = run_cli(self.cli, "export-test", str(short_dd), "--out", str(reg_dir))
            self.assertEqual(exp.returncode, 0, exp.stderr)
            test_py = reg_dir / "test_regression.py"
            self.assertTrue(test_py.exists())
            self.assertTrue((reg_dir / "trace.jsonl").exists())
            self.assertTrue((reg_dir / "manifest.json").exists())

            reg_pass = subprocess.run(
                [sys.executable, str(test_py)],
                capture_output=True,
                text=True,
                encoding="utf-8",
                env={**os.environ, "REPLAYFOLD_BIN": str(self.cli)},
                timeout=30,
            )
            self.assertEqual(reg_pass.returncode, 0, f"stdout={reg_pass.stdout}\nstderr={reg_pass.stderr}")

            # Negative control: stub CLI claiming "clean" for faulty policy must FAIL regression test.
            stub_py = work / "fake_cli.py"
            stub_py.write_text(
                "import json, sys\n"
                "print(json.dumps({'verdict': 'clean', 'failure_key': None}))\n"
                "sys.exit(0)\n",
                encoding="utf-8",
            )
            stub_cmd = work / "fake_cli.cmd"
            stub_cmd.write_text(f'@"{sys.executable}" "{stub_py}" %*\r\n', encoding="utf-8")
            reg_fail = subprocess.run(
                [sys.executable, str(test_py)],
                capture_output=True,
                text=True,
                encoding="utf-8",
                env={**os.environ, "REPLAYFOLD_BIN": str(stub_cmd)},
                timeout=30,
            )
            self.assertNotEqual(
                reg_fail.returncode,
                0,
                "Negative control stub returning clean for faulty policy must fail exported test_regression.py",
            )

            # Negative control 2: stub CLI claiming target_reproduced for fixed policy must also FAIL.
            stub2_py = work / "fake_cli_fixed_bad.py"
            stub2_py.write_text(
                "import json, sys\n"
                f"key = {expected_key!r}\n"
                "print(json.dumps({'verdict': 'target_reproduced', 'failure_key': key}))\n"
                "sys.exit(10)\n",
                encoding="utf-8",
            )
            stub2_cmd = work / "fake_cli_fixed_bad.cmd"
            stub2_cmd.write_text(f'@"{sys.executable}" "{stub2_py}" %*\r\n', encoding="utf-8")
            reg_fail2 = subprocess.run(
                [sys.executable, str(test_py)],
                capture_output=True,
                text=True,
                encoding="utf-8",
                env={**os.environ, "REPLAYFOLD_BIN": str(stub2_cmd)},
                timeout=30,
            )
            self.assertNotEqual(
                reg_fail2.returncode,
                0,
                "Negative control stub returning target_reproduced for fixed policy must fail exported test_regression.py",
            )

            # Offline HTML report check.
            html_path = work / "report.html"
            rep = run_cli(self.cli, "report", str(short_dd), "--out", str(html_path))
            self.assertEqual(rep.returncode, 0, rep.stderr)
            html = html_path.read_text(encoding="utf-8")
            self.assertIn("Content-Security-Policy", html)
            self.assertIsNone(re.search(r"https?://", html, flags=re.IGNORECASE))

            # Tight budget -> exit 12, one_minimal_verified: false.
            budget_out = work / "budget_short.jsonl"
            rb = run_cli(
                self.cli,
                "reduce",
                str(trace1),
                "--strategy",
                "ddmin",
                "--budget",
                "2",
                "--out",
                str(budget_out),
            )
            self.assertEqual(rb.returncode, 12, rb.stderr)
            rb_data = json.loads(rb.stdout)
            self.assertEqual(rb_data["outcome"], "budget_exhausted")
            self.assertFalse(rb_data["one_minimal_verified"])
            self.assertEqual(rb_data["evaluations_used"], 2)

            # Overwrite protection without --force (exit 2), allowed with --force (exit 0).
            orig_sha = sha256_file(trace1)
            no_force = run_cli(self.cli, "generate", "--case", "retry", "--golden", "--out", str(trace1))
            self.assertEqual(no_force.returncode, 2)
            self.assertEqual(sha256_file(trace1), orig_sha)
            with_force = run_cli(self.cli, "generate", "--case", "retry", "--golden", "--out", str(trace1), "--force")
            self.assertEqual(with_force.returncode, 0, with_force.stderr)
            self.assertNotEqual(sha256_file(trace1), orig_sha)

    def test_report_xss_safety(self) -> None:
        xss_actor = "</script><img src=x onerror=alert(1)>"
        trace_text = make_retry_jsonl(
            [
                {"record_type": "event", "event_id": "1", "tick": "1", "actor": xss_actor, "action": "STEP", "payload": {"command_id": "1"}},
                {"record_type": "event", "event_id": "2", "tick": "2", "actor": xss_actor, "action": "SAVE", "payload": {}},
                {"record_type": "event", "event_id": "3", "tick": "3", "actor": xss_actor, "action": "RESTART", "payload": {}},
                {"record_type": "event", "event_id": "4", "tick": "4", "actor": xss_actor, "action": "STEP", "payload": {"command_id": "1"}},
            ]
        )
        with tempfile.TemporaryDirectory(prefix="replayfold_xss_") as tmp_str:
            work = Path(tmp_str)
            trace_path = work / "xss.jsonl"
            html_path = work / "xss.html"
            write_lf_bytes(trace_path, trace_text)
            rep = run_cli(self.cli, "report", str(trace_path), "--out", str(html_path))
            self.assertEqual(rep.returncode, 0, rep.stderr)
            html = html_path.read_text(encoding="utf-8")
            self.assertNotIn("</script><img", html.lower())
            self.assertNotIn("<img src=x", html.lower())
            self.assertIn("Content-Security-Policy", html)
            self.assertIsNone(re.search(r"https?://", html, flags=re.IGNORECASE))
            # Verify embedded JSON still round-trips the exact actor string.
            m = re.search(r'<script id="replayfold-data" type="application/json">(.*?)</script>', html, flags=re.DOTALL)
            self.assertIsNotNone(m)
            assert m is not None
            embedded = json.loads(m.group(1))
            self.assertEqual(embedded["verdict"]["failure_key"]["actor"], xss_actor)

    def test_parity_all_16_subsequences_against_spec_oracle(self) -> None:
        json_events = golden_case_a_json_events()
        oracle_events = golden_case_a_oracle_events()
        with tempfile.TemporaryDirectory(prefix="replayfold_parity_") as tmp_str:
            work = Path(tmp_str)
            for mask in range(1 << len(json_events)):
                sub_json = [json_events[i] for i in range(len(json_events)) if (mask >> i) & 1]
                sub_oracle = [oracle_events[i] for i in range(len(oracle_events)) if (mask >> i) & 1]
                trace_path = work / f"sub_{mask}.jsonl"
                write_lf_bytes(trace_path, make_retry_jsonl(sub_json))

                for policy_str, policy_enum in (("faulty", Policy.FAULTY), ("fixed", Policy.FIXED)):
                    with self.subTest(mask=mask, policy=policy_str):
                        expected = simulate_retry(sub_oracle, policy_enum).verdict.value
                        proc = run_cli(self.cli, "replay", str(trace_path), "--policy", policy_str)
                        data = json.loads(proc.stdout)
                        self.assertEqual(data["verdict"], expected)
                        expected_exit = {
                            "clean": 0,
                            "invalid_history": 3,
                            "target_reproduced": 10,
                        }[expected]
                        self.assertEqual(proc.returncode, expected_exit)

    def test_empty_trace_expect_flag_malformed_and_empty_dispatch(self) -> None:
        with tempfile.TemporaryDirectory(prefix="replayfold_edge_") as tmp_str:
            work = Path(tmp_str)

            # Empty 0-event trace -> clean, exit 0.
            empty_path = work / "empty.jsonl"
            write_lf_bytes(empty_path, make_retry_jsonl([]))
            res_empty = run_cli(self.cli, "replay", str(empty_path), "--policy", "faulty")
            self.assertEqual(res_empty.returncode, 0, res_empty.stderr)
            self.assertEqual(json.loads(res_empty.stdout)["verdict"], "clean")

            # --expect matches -> exit 0; mismatch -> non-zero.
            golden_path = work / "golden.jsonl"
            write_lf_bytes(golden_path, make_retry_jsonl(golden_case_a_json_events()))
            exp_ok = run_cli(self.cli, "replay", str(golden_path), "--policy", "faulty", "--expect", "target_reproduced")
            self.assertEqual(exp_ok.returncode, 0, exp_ok.stderr)
            exp_bad = run_cli(self.cli, "replay", str(golden_path), "--policy", "faulty", "--expect", "clean")
            self.assertNotEqual(exp_bad.returncode, 0)

            # Malformed input -> exit 2, actionable (line, col) diagnostic on stderr.
            bad_path = work / "bad.jsonl"
            write_lf_bytes(bad_path, '{"record_type":"header","format":"replayfold.trace","schema_version":1,"model":"retry","seed":"1","event_count":0,}\n')
            res_bad = run_cli(self.cli, "replay", str(bad_path), "--policy", "faulty")
            self.assertEqual(res_bad.returncode, 2)
            self.assertIn("line 1", res_bad.stderr)
            self.assertIn("col ", res_bad.stderr)
            # Contract note: main.cpp prints structured error JSON on stdout (not empty).
            if res_bad.stdout.strip():
                err_obj = json.loads(res_bad.stdout)
                self.assertEqual(err_obj["verdict"], "malformed_input")
                self.assertEqual(err_obj["exit_code"], 2)

            # Empty 0-event dispatch trace is now supported -> clean, exit 0.
            disp_path = work / "disp.jsonl"
            write_lf_bytes(disp_path, make_dispatch_jsonl([]))
            res_disp_f = run_cli(self.cli, "replay", str(disp_path), "--policy", "faulty")
            self.assertEqual(res_disp_f.returncode, 0, res_disp_f.stderr)
            self.assertEqual(json.loads(res_disp_f.stdout)["verdict"], "clean")
            res_disp_x = run_cli(self.cli, "replay", str(disp_path), "--policy", "fixed")
            self.assertEqual(res_disp_x.returncode, 0, res_disp_x.stderr)
            self.assertEqual(json.loads(res_disp_x.stdout)["verdict"], "clean")

    def test_case_b_golden_and_all_32_subsequences_parity(self) -> None:
        json_events = golden_case_b_json_events()
        oracle_events = golden_case_b_oracle_events()
        expected_key = {
            "model": "dispatch",
            "invariant": "conflicting_local_bay_claims",
            "trigger_event_id": "5",
            "bay": "X",
            "claims": [
                {"actor": "A", "reservation_id": "12"},
                {"actor": "B", "reservation_id": "21"},
            ],
        }

        with tempfile.TemporaryDirectory(prefix="replayfold_case_b_parity_") as tmp_str:
            work = Path(tmp_str)
            golden_path = work / "golden_b.jsonl"
            write_lf_bytes(golden_path, make_dispatch_jsonl(json_events))

            # Golden Case B replay (faulty & fixed).
            rf = run_cli(self.cli, "replay", str(golden_path), "--policy", "faulty")
            self.assertEqual(rf.returncode, 10, rf.stderr)
            rf_data = json.loads(rf.stdout)
            self.assertEqual(rf_data["verdict"], "target_reproduced")
            self.assertEqual(rf_data["failure_key"], expected_key)
            self.assertEqual(rf_data.get("stale_release_event_id"), "2")
            self.assertEqual(rf_data.get("incumbent"), {"actor": "A", "reservation_id": "12"})
            self.assertEqual(rf_data.get("challenger"), {"actor": "B", "reservation_id": "21"})

            rx = run_cli(self.cli, "replay", str(golden_path), "--policy", "fixed")
            self.assertEqual(rx.returncode, 0, rx.stderr)
            self.assertEqual(json.loads(rx.stdout)["verdict"], "clean")

            # Golden Case B compare.
            comp_path = work / "compare_b.json"
            cmp_proc = run_cli(self.cli, "compare", str(golden_path), "--out", str(comp_path))
            self.assertEqual(cmp_proc.returncode, 10, cmp_proc.stderr)
            comp = json.loads(comp_path.read_text(encoding="utf-8"))
            self.assertEqual(comp["schema"], "replayfold.report")
            self.assertEqual(comp["verdict"]["failure_key"], expected_key)
            self.assertEqual(comp["verdict"]["first_divergence"]["event_id"], "4")
            self.assertEqual(comp["verdict"]["first_violation"]["event_id"], "5")
            in_flight = comp["frames"][3]["faulty"]["state"]["in_flight_release"]
            self.assertEqual(in_flight["release_event_id"], "2")
            self.assertEqual(in_flight["reservation_id"], "11")
            self.assertEqual(in_flight["matched_active_res_id"], "12")

            # Trailing invalid RELEASE with --validate-full-history preserves first failure_key.
            inv_events = list(json_events)
            inv_events.append(
                {
                    "record_type": "event",
                    "event_id": "6",
                    "tick": "6",
                    "actor": "B",
                    "action": "RELEASE",
                    "payload": {"bay": "X", "reservation_id": "21"},
                }
            )
            inv_path = work / "golden_b_trailing_inv.jsonl"
            write_lf_bytes(inv_path, make_dispatch_jsonl(inv_events))
            rv = run_cli(
                self.cli, "replay", str(inv_path), "--policy", "faulty", "--validate-full-history"
            )
            self.assertEqual(rv.returncode, 3, rv.stderr)
            rv_data = json.loads(rv.stdout)
            self.assertEqual(rv_data["verdict"], "invalid_history")
            self.assertEqual(rv_data["failure_key"], expected_key)

            # All 32 ordered subsequences match independent spec_oracle.
            faulty_counts = {"invalid_history": 0, "clean": 0, "target_reproduced": 0}
            fixed_counts = {"invalid_history": 0, "clean": 0, "target_reproduced": 0}
            for mask in range(1 << len(json_events)):
                sub_json = [json_events[i] for i in range(len(json_events)) if (mask >> i) & 1]
                sub_oracle = [oracle_events[i] for i in range(len(oracle_events)) if (mask >> i) & 1]
                trace_path = work / f"sub_b_{mask}.jsonl"
                write_lf_bytes(trace_path, make_dispatch_jsonl(sub_json))

                for policy_str, policy_enum, counts in (
                    ("faulty", Policy.FAULTY, faulty_counts),
                    ("fixed", Policy.FIXED, fixed_counts),
                ):
                    with self.subTest(mask=mask, policy=policy_str):
                        expected = simulate_bay(sub_oracle, policy_enum).verdict.value
                        proc = run_cli(self.cli, "replay", str(trace_path), "--policy", policy_str)
                        data = json.loads(proc.stdout)
                        self.assertEqual(data["verdict"], expected)
                        expected_exit = {
                            "clean": 0,
                            "invalid_history": 3,
                            "target_reproduced": 10,
                        }[expected]
                        self.assertEqual(proc.returncode, expected_exit)
                        counts[expected] += 1

            self.assertEqual(
                faulty_counts,
                {"invalid_history": 16, "clean": 15, "target_reproduced": 1},
            )
            self.assertEqual(
                fixed_counts,
                {"invalid_history": 16, "clean": 16, "target_reproduced": 0},
            )

    def test_end_to_end_case_b_100_rover_warehouse(self) -> None:
        with tempfile.TemporaryDirectory(prefix="replayfold_warehouse_") as tmp_str:
            work = Path(tmp_str)
            trace1 = work / "warehouse_1.jsonl"
            trace2 = work / "warehouse_2.jsonl"

            g1 = run_cli(
                self.cli, "generate", "--case", "dispatch", "--seed", "17", "--events", "512", "--out", str(trace1)
            )
            g2 = run_cli(
                self.cli, "generate", "--case", "dispatch", "--seed", "17", "--events", "512", "--out", str(trace2)
            )
            self.assertEqual(g1.returncode, 0, g1.stderr)
            self.assertEqual(g2.returncode, 0, g2.stderr)
            self.assertEqual(sha256_file(trace1), sha256_file(trace2))
            raw = trace1.read_bytes()
            self.assertNotIn(b"\r", raw)
            self.assertTrue(raw.endswith(b"\n"))

            lines = [json.loads(line) for line in raw.decode("utf-8").splitlines()]
            self.assertEqual(lines[0]["model"], "dispatch")
            self.assertEqual(lines[0]["event_count"], 512)
            distinct_actors = {rec["actor"] for rec in lines[1:]}
            self.assertEqual(len(distinct_actors), 100)

            rf = run_cli(self.cli, "replay", str(trace1), "--policy", "faulty")
            self.assertEqual(rf.returncode, 10, rf.stderr)
            rf_data = json.loads(rf.stdout)
            self.assertEqual(rf_data["verdict"], "target_reproduced")
            target_key = rf_data["failure_key"]
            self.assertEqual(target_key["model"], "dispatch")
            self.assertEqual(target_key["invariant"], "conflicting_local_bay_claims")

            retained_by_strategy: dict[str, list[str]] = {}
            short_path = work / "short_ddmin.jsonl"
            for strategy in ("ddmin", "hierarchical", "dependency"):
                out_trace = short_path if strategy == "ddmin" else work / f"short_{strategy}.jsonl"
                verif_path = work / f"verif_{strategy}.json"
                rd = run_cli(
                    self.cli,
                    "reduce",
                    str(trace1),
                    "--strategy",
                    strategy,
                    "--out",
                    str(out_trace),
                    "--verification-out",
                    str(verif_path),
                )
                self.assertEqual(rd.returncode, 0, f"{strategy}: {rd.stderr}")
                rd_data = json.loads(rd.stdout)
                self.assertEqual(rd_data, json.loads(verif_path.read_text(encoding="utf-8")))
                self.assertEqual(rd_data["strategy"], strategy)
                self.assertEqual(rd_data["outcome"], "verified_1_minimal")
                self.assertTrue(rd_data["one_minimal_verified"])
                self.assertTrue(rd_data["cold_replay_verified"])
                self.assertEqual(len(rd_data["retained_event_ids"]), 5)
                self.assertEqual(rd_data["baseline_target"], target_key)
                self.assertEqual(
                    [c["removal_status"] for c in rd_data["single_deletion_checks"]],
                    ["invalid_history", "invalid_history", "clean", "clean", "clean"],
                )
                retained_by_strategy[strategy] = rd_data["retained_event_ids"]

            self.assertEqual(retained_by_strategy["ddmin"], retained_by_strategy["hierarchical"])
            self.assertEqual(retained_by_strategy["ddmin"], retained_by_strategy["dependency"])
            retained_ids = retained_by_strategy["ddmin"]

            # Reduced trace under fixed -> clean (exit 0).
            rx = run_cli(self.cli, "replay", str(short_path), "--policy", "fixed")
            self.assertEqual(rx.returncode, 0, rx.stderr)
            self.assertEqual(json.loads(rx.stdout)["verdict"], "clean")

            # Compare reduced trace.
            comp_path = work / "compare_b.json"
            cmp_proc = run_cli(self.cli, "compare", str(short_path), "--out", str(comp_path))
            self.assertEqual(cmp_proc.returncode, 10, cmp_proc.stderr)
            comp = json.loads(comp_path.read_text(encoding="utf-8"))
            self.assertEqual(comp["schema"], "replayfold.report")
            for key in ("schema", "schema_version", "metadata", "verdict", "entities", "frames"):
                self.assertIn(key, comp)
            self.assertEqual(comp["verdict"]["faulty_verdict"], "target_reproduced")
            self.assertEqual(comp["verdict"]["fixed_verdict"], "clean")
            self.assertEqual(comp["verdict"]["failure_key"], target_key)
            self.assertEqual(comp["verdict"]["first_divergence"]["event_id"], retained_ids[3])
            self.assertEqual(comp["verdict"]["first_violation"]["event_id"], retained_ids[4])
            self.assertEqual(comp["verdict"].get("stale_release_event_id"), retained_ids[1])

            # Export regression bundle and execute against real CLI (PASS) and negative controls (FAIL).
            reg_dir = work / "regression_b"
            exp = run_cli(self.cli, "export-test", str(short_path), "--out", str(reg_dir))
            self.assertEqual(exp.returncode, 0, exp.stderr)
            test_py = reg_dir / "test_regression.py"
            self.assertTrue(test_py.exists())

            reg_pass = subprocess.run(
                [sys.executable, str(test_py)],
                capture_output=True,
                text=True,
                encoding="utf-8",
                env={**os.environ, "REPLAYFOLD_BIN": str(self.cli)},
                timeout=30,
            )
            self.assertEqual(reg_pass.returncode, 0, f"stdout={reg_pass.stdout}\nstderr={reg_pass.stderr}")

            # Negative control 1: stub returning clean for faulty policy must FAIL.
            stub1_py = work / "fake_b_clean.py"
            stub1_py.write_text(
                "import json, sys\n"
                "print(json.dumps({'verdict': 'clean', 'failure_key': None}))\n"
                "sys.exit(0)\n",
                encoding="utf-8",
            )
            stub1_cmd = work / "fake_b_clean.cmd"
            stub1_cmd.write_text(f'@"{sys.executable}" "{stub1_py}" %*\r\n', encoding="utf-8")
            reg_fail1 = subprocess.run(
                [sys.executable, str(test_py)],
                capture_output=True,
                text=True,
                encoding="utf-8",
                env={**os.environ, "REPLAYFOLD_BIN": str(stub1_cmd)},
                timeout=30,
            )
            self.assertNotEqual(reg_fail1.returncode, 0)

            # Negative control 2: stub returning target_reproduced for fixed policy must FAIL.
            stub2_py = work / "fake_b_broken_fix.py"
            stub2_py.write_text(
                "import json, sys\n"
                f"key = {target_key!r}\n"
                "print(json.dumps({'verdict': 'target_reproduced', 'failure_key': key}))\n"
                "sys.exit(10)\n",
                encoding="utf-8",
            )
            stub2_cmd = work / "fake_b_broken_fix.cmd"
            stub2_cmd.write_text(f'@"{sys.executable}" "{stub2_py}" %*\r\n', encoding="utf-8")
            reg_fail2 = subprocess.run(
                [sys.executable, str(test_py)],
                capture_output=True,
                text=True,
                encoding="utf-8",
                env={**os.environ, "REPLAYFOLD_BIN": str(stub2_cmd)},
                timeout=30,
            )
            self.assertNotEqual(reg_fail2.returncode, 0)

            # Offline HTML report check.
            html_path = work / "report_b.html"
            rep = run_cli(self.cli, "report", str(short_path), "--out", str(html_path))
            self.assertEqual(rep.returncode, 0, rep.stderr)
            html = html_path.read_text(encoding="utf-8")
            self.assertIn("Content-Security-Policy", html)
            self.assertIsNone(re.search(r"https?://", html, flags=re.IGNORECASE))

    def test_case_b_report_xss_safety(self) -> None:
        xss_actor = "</script><img src=x onerror=alert(1)>"
        xss_bay = "</script><img src=x onerror=alert(1)>"
        trace_text = make_dispatch_jsonl(
            [
                {
                    "record_type": "event",
                    "event_id": "1",
                    "tick": "1",
                    "actor": xss_actor,
                    "action": "REQUEST",
                    "payload": {"bay": xss_bay, "reservation_id": "11"},
                },
                {
                    "record_type": "event",
                    "event_id": "2",
                    "tick": "2",
                    "actor": xss_actor,
                    "action": "RELEASE",
                    "payload": {"bay": xss_bay, "reservation_id": "11"},
                },
                {
                    "record_type": "event",
                    "event_id": "3",
                    "tick": "3",
                    "actor": xss_actor,
                    "action": "REQUEST",
                    "payload": {"bay": xss_bay, "reservation_id": "12"},
                },
                {
                    "record_type": "event",
                    "event_id": "4",
                    "tick": "4",
                    "actor": xss_actor,
                    "action": "REDELIVER",
                    "payload": {},
                    "causal_ref": "2",
                },
                {
                    "record_type": "event",
                    "event_id": "5",
                    "tick": "5",
                    "actor": "B",
                    "action": "REQUEST",
                    "payload": {"bay": xss_bay, "reservation_id": "21"},
                },
            ]
        )
        with tempfile.TemporaryDirectory(prefix="replayfold_xss_b_") as tmp_str:
            work = Path(tmp_str)
            trace_path = work / "xss_b.jsonl"
            html_path = work / "xss_b.html"
            write_lf_bytes(trace_path, trace_text)
            rep = run_cli(self.cli, "report", str(trace_path), "--out", str(html_path))
            self.assertEqual(rep.returncode, 0, rep.stderr)
            html = html_path.read_text(encoding="utf-8")
            self.assertNotIn("</script><img", html.lower())
            self.assertNotIn("<img src=x", html.lower())
            self.assertIn("Content-Security-Policy", html)
            self.assertIsNone(re.search(r"https?://", html, flags=re.IGNORECASE))
            m = re.search(
                r'<script id="replayfold-data" type="application/json">(.*?)</script>',
                html,
                flags=re.DOTALL,
            )
            self.assertIsNotNone(m)
            assert m is not None
            embedded = json.loads(m.group(1))
            self.assertEqual(embedded["verdict"]["failure_key"]["bay"], xss_bay)
            actors_in_claims = {c["actor"] for c in embedded["verdict"]["failure_key"]["claims"]}
            self.assertIn(xss_actor, actors_in_claims)

    def test_profiles_and_checkpoint_cache_cli(self) -> None:
        with tempfile.TemporaryDirectory(prefix="replayfold_profiles_") as tmp_str:
            work = Path(tmp_str)

            # competing (dispatch): faulty 10, fixed 0, ddmin keeps original incumbent.
            comp_path = work / "dispatch_competing.jsonl"
            self.assertEqual(
                run_cli(
                    self.cli,
                    "generate",
                    "--case",
                    "dispatch",
                    "--seed",
                    "17",
                    "--events",
                    "32",
                    "--rovers",
                    "4",
                    "--profile",
                    "competing",
                    "--out",
                    str(comp_path),
                ).returncode,
                0,
            )
            cf = run_cli(self.cli, "replay", str(comp_path), "--policy", "faulty")
            self.assertEqual(cf.returncode, 10, cf.stderr)
            cf_key = json.loads(cf.stdout)["failure_key"]
            self.assertEqual(
                run_cli(self.cli, "replay", str(comp_path), "--policy", "fixed").returncode, 0
            )
            comp_short = work / "dispatch_competing_short.jsonl"
            comp_red = run_cli(
                self.cli,
                "reduce",
                str(comp_path),
                "--strategy",
                "ddmin",
                "--out",
                str(comp_short),
            )
            self.assertEqual(comp_red.returncode, 0, comp_red.stderr)
            comp_red_data = json.loads(comp_red.stdout)
            self.assertEqual(comp_red_data["baseline_target"], cf_key)
            self.assertTrue(comp_red_data["one_minimal_verified"])
            self.assertTrue(comp_red_data["cold_replay_verified"])

            # clean (retry & dispatch): both policies clean (exit 0).
            for case_name in ("retry", "dispatch"):
                p = work / f"{case_name}_clean.jsonl"
                g = run_cli(
                    self.cli,
                    "generate",
                    "--case",
                    case_name,
                    "--seed",
                    "17",
                    "--events",
                    "32",
                    "--profile",
                    "clean",
                    "--out",
                    str(p),
                )
                self.assertEqual(g.returncode, 0, g.stderr)
                for pol in ("faulty", "fixed"):
                    r = run_cli(self.cli, "replay", str(p), "--policy", pol)
                    self.assertEqual(r.returncode, 0, r.stderr)
                    self.assertEqual(json.loads(r.stdout)["verdict"], "clean")

            # drop (retry: faulty 10 / fixed 0; dispatch: both clean 0).
            retry_drop = work / "retry_drop.jsonl"
            self.assertEqual(
                run_cli(
                    self.cli,
                    "generate",
                    "--case",
                    "retry",
                    "--seed",
                    "17",
                    "--events",
                    "32",
                    "--profile",
                    "drop",
                    "--out",
                    str(retry_drop),
                ).returncode,
                0,
            )
            self.assertEqual(
                run_cli(self.cli, "replay", str(retry_drop), "--policy", "faulty").returncode, 10
            )
            self.assertEqual(
                run_cli(self.cli, "replay", str(retry_drop), "--policy", "fixed").returncode, 0
            )

            disp_drop = work / "dispatch_drop.jsonl"
            self.assertEqual(
                run_cli(
                    self.cli,
                    "generate",
                    "--case",
                    "dispatch",
                    "--seed",
                    "17",
                    "--events",
                    "32",
                    "--rovers",
                    "6",
                    "--profile",
                    "drop",
                    "--out",
                    str(disp_drop),
                ).returncode,
                0,
            )
            self.assertEqual(
                run_cli(self.cli, "replay", str(disp_drop), "--policy", "faulty").returncode, 0
            )
            self.assertEqual(
                run_cli(self.cli, "replay", str(disp_drop), "--policy", "fixed").returncode, 0
            )

            # interrupted (retry: faulty 10 / fixed 0; dispatch: refused exit 2).
            retry_iw = work / "retry_interrupted.jsonl"
            self.assertEqual(
                run_cli(
                    self.cli,
                    "generate",
                    "--case",
                    "retry",
                    "--seed",
                    "17",
                    "--events",
                    "32",
                    "--profile",
                    "interrupted",
                    "--out",
                    str(retry_iw),
                ).returncode,
                0,
            )
            self.assertEqual(
                run_cli(self.cli, "replay", str(retry_iw), "--policy", "faulty").returncode, 10
            )
            self.assertEqual(
                run_cli(self.cli, "replay", str(retry_iw), "--policy", "fixed").returncode, 0
            )
            disp_iw = run_cli(
                self.cli,
                "generate",
                "--case",
                "dispatch",
                "--seed",
                "17",
                "--events",
                "16",
                "--profile",
                "interrupted",
                "--out",
                str(work / "disp_iw.jsonl"),
            )
            self.assertEqual(disp_iw.returncode, 2)
            self.assertIn("profile_model_mismatch", disp_iw.stderr)

            # overflow (retry & dispatch): both policies exit 4 (simulated_queue_overflow).
            for case_name in ("retry", "dispatch"):
                p = work / f"{case_name}_overflow.jsonl"
                g = run_cli(
                    self.cli,
                    "generate",
                    "--case",
                    case_name,
                    "--seed",
                    "17",
                    "--events",
                    "5",
                    "--profile",
                    "overflow",
                    "--out",
                    str(p),
                )
                self.assertEqual(g.returncode, 0, g.stderr)
                for pol in ("faulty", "fixed"):
                    r = run_cli(self.cli, "replay", str(p), "--policy", pol)
                    self.assertEqual(r.returncode, 4, r.stderr)
                    rdata = json.loads(r.stdout)
                    self.assertEqual(rdata["verdict"], "resource_exhaustion")
                    self.assertEqual(rdata["diagnostic"]["code"], "simulated_queue_overflow")

            # --checkpoint-cache parity with cold ddmin on dispatch warehouse.
            wh = work / "wh_cache.jsonl"
            self.assertEqual(
                run_cli(
                    self.cli,
                    "generate",
                    "--case",
                    "dispatch",
                    "--seed",
                    "17",
                    "--events",
                    "128",
                    "--out",
                    str(wh),
                ).returncode,
                0,
            )
            cold_out = work / "wh_cold.jsonl"
            cached_out = work / "wh_cached.jsonl"
            cold_verif = work / "wh_cold_verif.json"
            cached_verif = work / "wh_cached_verif.json"
            allowed_verification_keys = {
                "schema",
                "schema_version",
                "strategy",
                "outcome",
                "one_minimal_verified",
                "cold_replay_verified",
                "non_monotonic_observed",
                "original_count",
                "reduced_count",
                "evaluations_used",
                "invalid_candidates",
                "budget_limit",
                "retained_event_ids",
                "baseline_target",
                "single_deletion_checks",
                "trials_truncated",
                "trials",
            }
            rc = run_cli(
                self.cli,
                "reduce",
                str(wh),
                "--strategy",
                "ddmin",
                "--out",
                str(cold_out),
                "--verification-out",
                str(cold_verif),
            )
            rk = run_cli(
                self.cli,
                "reduce",
                str(wh),
                "--strategy",
                "ddmin",
                "--checkpoint-cache",
                "--out",
                str(cached_out),
                "--verification-out",
                str(cached_verif),
            )
            self.assertEqual(rc.returncode, 0, rc.stderr)
            self.assertEqual(rk.returncode, 0, rk.stderr)
            rc_data = json.loads(rc.stdout)
            rk_data = json.loads(rk.stdout)
            self.assertEqual(rc_data, json.loads(cold_verif.read_text(encoding="utf-8")))
            self.assertEqual(rk_data, json.loads(cached_verif.read_text(encoding="utf-8")))
            self.assertTrue(set(rc_data.keys()).issubset(allowed_verification_keys))
            self.assertTrue(set(rk_data.keys()).issubset(allowed_verification_keys))
            self.assertRegex(
                rk.stderr,
                r"\[checkpoint-cache\] enabled=true hits=\d+ misses=\d+",
            )
            self.assertEqual(rc_data["retained_event_ids"], rk_data["retained_event_ids"])
            self.assertEqual(rc_data["evaluations_used"], rk_data["evaluations_used"])
            self.assertTrue(rk_data["one_minimal_verified"])
            self.assertTrue(rk_data["cold_replay_verified"])

    def test_milestone1_review_regressions(self) -> None:
        # No-arg invocation prints usage to stderr (exit 2, empty stdout).
        no_args = run_cli(self.cli)
        self.assertEqual(no_args.returncode, 2)
        self.assertEqual(no_args.stdout, "")
        self.assertIn("Usage:", no_args.stderr)

        with tempfile.TemporaryDirectory(prefix="replayfold_m1_fix_") as tmp_str:
            work = Path(tmp_str)
            golden_path = work / "golden.jsonl"
            write_lf_bytes(golden_path, make_retry_jsonl(golden_case_a_json_events()))

            # reduce --budget 0 -> exit 12, evaluations_used == 0, --out not created.
            out_b0 = work / "out_b0.jsonl"
            rb0 = run_cli(self.cli, "reduce", str(golden_path), "--strategy", "ddmin", "--budget", "0", "--out", str(out_b0))
            self.assertEqual(rb0.returncode, 12, rb0.stderr)
            rb0_data = json.loads(rb0.stdout)
            self.assertEqual(rb0_data["outcome"], "budget_exhausted")
            self.assertEqual(rb0_data["evaluations_used"], 0)
            self.assertFalse(rb0_data["one_minimal_verified"])
            self.assertFalse(out_b0.exists())

            # reduce --budget 1 -> exit 12, evaluations_used == 1, one_minimal_verified == False.
            out_b1 = work / "out_b1.jsonl"
            rb1 = run_cli(self.cli, "reduce", str(golden_path), "--strategy", "ddmin", "--budget", "1", "--out", str(out_b1))
            self.assertEqual(rb1.returncode, 12, rb1.stderr)
            rb1_data = json.loads(rb1.stdout)
            self.assertEqual(rb1_data["outcome"], "budget_exhausted")
            self.assertEqual(rb1_data["evaluations_used"], 1)
            self.assertFalse(rb1_data["one_minimal_verified"])

            # reduce with --out == --verification-out -> exit 2.
            same_path = work / "same.json"
            r_same = run_cli(
                self.cli,
                "reduce",
                str(golden_path),
                "--strategy",
                "ddmin",
                "--out",
                str(same_path),
                "--verification-out",
                str(same_path),
            )
            self.assertEqual(r_same.returncode, 2)
            self.assertFalse(same_path.exists())

            # reduce with --verification-out in missing directory -> exit 2, --out not created.
            out_miss = work / "out_miss.jsonl"
            verif_miss = work / "missing_dir" / "v.json"
            r_miss = run_cli(
                self.cli,
                "reduce",
                str(golden_path),
                "--strategy",
                "ddmin",
                "--out",
                str(out_miss),
                "--verification-out",
                str(verif_miss),
            )
            self.assertEqual(r_miss.returncode, 2)
            self.assertFalse(out_miss.exists())
            self.assertFalse(verif_miss.exists())

            # reduce on a non-empty clean trace -> exit 0, --out not created.
            clean_path = work / "clean.jsonl"
            write_lf_bytes(
                clean_path,
                make_retry_jsonl(
                    [
                        {"record_type": "event", "event_id": "1", "tick": "1", "actor": "0", "action": "STEP", "payload": {"command_id": "1"}},
                    ]
                ),
            )
            out_clean = work / "out_clean.jsonl"
            r_clean = run_cli(self.cli, "reduce", str(clean_path), "--strategy", "ddmin", "--out", str(out_clean))
            self.assertEqual(r_clean.returncode, 0, r_clean.stderr)
            self.assertFalse(out_clean.exists())
            self.assertEqual(json.loads(r_clean.stdout)["outcome"], "baseline_not_reproduced")

            # replay --expect JSON exit_code matches actual process exit code (0 on match, non-zero on mismatch).
            exp_match = run_cli(self.cli, "replay", str(golden_path), "--policy", "faulty", "--expect", "target_reproduced")
            self.assertEqual(exp_match.returncode, 0, exp_match.stderr)
            exp_match_data = json.loads(exp_match.stdout)
            self.assertEqual(exp_match_data["exit_code"], exp_match.returncode)

            exp_mismatch = run_cli(self.cli, "replay", str(golden_path), "--policy", "faulty", "--expect", "clean")
            self.assertNotEqual(exp_mismatch.returncode, 0)
            exp_mismatch_data = json.loads(exp_mismatch.stdout)
            self.assertEqual(exp_mismatch_data["exit_code"], exp_mismatch.returncode)

            # Windows Unicode path round-trip (café_测试).
            uni_dir = work / "café_测试"
            uni_dir.mkdir(parents=True)
            uni_trace = uni_dir / "trace_café_测试.jsonl"
            uni_short = uni_dir / "short_café_测试.jsonl"
            uni_comp = uni_dir / "compare_café_测试.json"
            uni_reg = uni_dir / "reg_café_测试"
            uni_html = uni_dir / "report_café_测试.html"

            ug = run_cli(self.cli, "generate", "--case", "retry", "--golden", "--out", str(uni_trace))
            self.assertEqual(ug.returncode, 0, ug.stderr)
            ur = run_cli(self.cli, "replay", str(uni_trace), "--policy", "faulty")
            self.assertEqual(ur.returncode, 10, ur.stderr)
            self.assertEqual(json.loads(ur.stdout)["verdict"], "target_reproduced")
            ud = run_cli(self.cli, "reduce", str(uni_trace), "--strategy", "ddmin", "--out", str(uni_short))
            self.assertEqual(ud.returncode, 0, ud.stderr)
            self.assertEqual(json.loads(ud.stdout)["retained_event_ids"], ["37", "168", "341", "496"])
            uc = run_cli(self.cli, "compare", str(uni_short), "--out", str(uni_comp))
            self.assertEqual(uc.returncode, 10, uc.stderr)
            self.assertEqual(json.loads(uni_comp.read_text(encoding="utf-8"))["verdict"]["first_violation"]["event_id"], "496")
            ue = run_cli(self.cli, "export-test", str(uni_short), "--out", str(uni_reg))
            self.assertEqual(ue.returncode, 0, ue.stderr)
            uni_reg_run = subprocess.run(
                [sys.executable, str(uni_reg / "test_regression.py")],
                capture_output=True,
                text=True,
                encoding="utf-8",
                env={**os.environ, "REPLAYFOLD_BIN": str(self.cli)},
                timeout=30,
            )
            self.assertEqual(uni_reg_run.returncode, 0, f"stdout={uni_reg_run.stdout}\nstderr={uni_reg_run.stderr}")
            uh = run_cli(self.cli, "report", str(uni_short), "--out", str(uni_html))
            self.assertEqual(uh.returncode, 0, uh.stderr)
            self.assertIn("Content-Security-Policy", uni_html.read_text(encoding="utf-8"))

    def test_probdd_and_wprobdd_cli(self) -> None:
        with tempfile.TemporaryDirectory(prefix="replayfold_probdd_") as tmp_str:
            work = Path(tmp_str)
            allowed_keys = {
                "schema",
                "schema_version",
                "strategy",
                "outcome",
                "one_minimal_verified",
                "cold_replay_verified",
                "non_monotonic_observed",
                "original_count",
                "reduced_count",
                "evaluations_used",
                "invalid_candidates",
                "budget_limit",
                "retained_event_ids",
                "baseline_target",
                "single_deletion_checks",
                "trials_truncated",
                "trials",
            }
            cases = [
                ("retry", ["37", "168", "341", "496"]),
                ("dispatch", ["85", "170", "256", "341", "426"]),
            ]
            for case, expected_ids in cases:
                trace = work / f"{case}_512.jsonl"
                gen = run_cli(self.cli, "generate", "--case", case, "--seed", "17", "--events", "512", "--out", str(trace))
                self.assertEqual(gen.returncode, 0, gen.stderr)
                for strat in ("probdd", "wprobdd"):
                    out_trace = work / f"{case}_{strat}.jsonl"
                    out_verif = work / f"{case}_{strat}.json"
                    red = run_cli(
                        self.cli,
                        "reduce",
                        str(trace),
                        "--strategy",
                        strat,
                        "--out",
                        str(out_trace),
                        "--verification-out",
                        str(out_verif),
                    )
                    self.assertEqual(red.returncode, 0, red.stderr)
                    data = json.loads(red.stdout)
                    self.assertEqual(data, json.loads(out_verif.read_text(encoding="utf-8")))
                    self.assertTrue(set(data.keys()).issubset(allowed_keys))
                    self.assertEqual(data["strategy"], strat)
                    self.assertEqual(data["outcome"], "verified_1_minimal")
                    self.assertTrue(data["one_minimal_verified"])
                    self.assertTrue(data["cold_replay_verified"])
                    self.assertEqual(data["retained_event_ids"], expected_ids)


if __name__ == "__main__":
    unittest.main()
