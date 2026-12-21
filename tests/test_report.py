"""Automated tests for tools/report.py offline HTML report generation."""

from __future__ import annotations

import json
import os
import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from typing import Any

REPO_ROOT = Path(__file__).resolve().parent.parent
REPORT_PY = REPO_ROOT / "tools" / "report.py"
DOCS_INDEX = REPO_ROOT / "docs" / "index.html"
SVG_NS = "http://www.w3.org/2000/svg"
DATA_SCRIPT_RE = re.compile(
    r'<script id="replayfold-data" type="application/json">(.*?)</script>',
    re.DOTALL,
)
URL_RE = re.compile(r"https?://[^\s\"'<>\\)]+")


def _default_cli() -> Path:
    env_bin = os.environ.get("REPLAYFOLD_BIN")
    if env_bin:
        return Path(env_bin)
    candidates = [
        REPO_ROOT / "build" / "win-msvc-release" / "replayfold.exe",
        REPO_ROOT / "build" / "win-msvc-debug" / "replayfold.exe",
        REPO_ROOT / "build" / "linux-gcc-release" / "replayfold",
        REPO_ROOT / "build" / "linux-gcc-debug" / "replayfold",
    ]
    for path in candidates:
        if path.is_file():
            return path
    return candidates[0]


def _extract_data_block(html: str) -> tuple[str, dict[str, Any]]:
    matches = list(DATA_SCRIPT_RE.finditer(html))
    if len(matches) != 1:
        raise AssertionError(f"Expected exactly 1 replayfold-data script tag, found {len(matches)}")
    raw_json = matches[0].group(1)
    parsed = json.loads(raw_json)
    if not isinstance(parsed, dict):
        raise AssertionError("Embedded replayfold-data JSON is not an object")
    return raw_json, parsed


def _write_jsonl(path: Path, records: list[dict[str, Any]], *, ensure_ascii: bool = True) -> None:
    text = "".join(
        json.dumps(rec, separators=(",", ":"), ensure_ascii=ensure_ascii) + "\n"
        for rec in records
    )
    with open(path, "w", encoding="utf-8", newline="\n") as fh:
        fh.write(text)


class TestReportPy(unittest.TestCase):
    def setUp(self) -> None:
        self.cli = _default_cli()
        if not self.cli.is_file():
            self.skipTest(f"replayfold CLI not found at {self.cli}")

    def _run_report(self, *args: str) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [sys.executable, str(REPORT_PY), "--cli", str(self.cli), *args],
            capture_output=True,
            text=True,
            encoding="utf-8",
            errors="strict",
            timeout=60,
            check=False,
        )

    def _assert_offline_and_csp(self, html: str) -> None:
        self.assertNotIn("\r", html, "Generated HTML must use LF line endings only")
        self.assertIn('http-equiv="Content-Security-Policy"', html)
        self.assertIn("default-src 'none'", html)
        self.assertEqual(
            html.lower().count("</script>"),
            2,
            "HTML must contain exactly two </script> closing tags (data + viewer JS)",
        )
        urls = URL_RE.findall(html)
        unexpected = [url for url in urls if url != SVG_NS]
        self.assertEqual(
            unexpected,
            [],
            f"Unexpected external URL(s) in generated offline HTML: {unexpected}",
        )

    def test_check_drift_passes_and_detects_modification(self) -> None:
        if not DOCS_INDEX.is_file():
            self.skipTest(f"docs/index.html not found at {DOCS_INDEX}")

        ok = self._run_report("--out", str(DOCS_INDEX), "--check-drift")
        self.assertEqual(ok.returncode, 0, msg=ok.stderr)
        self.assertIn("drift check passed", ok.stdout)

        html = DOCS_INDEX.read_bytes().decode("utf-8")
        self._assert_offline_and_csp(html)
        _, bundle = _extract_data_block(html)
        self.assertEqual(bundle.get("schema"), "replayfold.viewer_bundle")
        self.assertEqual(bundle.get("schema_version"), 1)
        dataset_ids = {ds.get("id") for ds in bundle.get("datasets", [])}
        self.assertEqual(dataset_ids, {"dispatch", "retry"})

        with tempfile.TemporaryDirectory(prefix="replayfold_report_drift_") as tmp_str:
            tampered = Path(tmp_str) / "index.html"
            tampered.write_bytes((html + "<!-- drift -->\n").encode("utf-8"))
            bad = self._run_report("--out", str(tampered), "--check-drift")
            self.assertEqual(bad.returncode, 1, msg=bad.stdout + bad.stderr)
            self.assertIn("drift check failed", bad.stderr)

    def test_invalid_cli_arguments_exit_2(self) -> None:
        with tempfile.TemporaryDirectory(prefix="replayfold_report_args_") as tmp_str:
            work = Path(tmp_str)
            verif = work / "verification.json"
            verif.write_text("{}", encoding="utf-8")
            out_html = work / "out.html"

            no_trace = self._run_report("--verification", str(verif), "--out", str(out_html))
            self.assertEqual(no_trace.returncode, 2, msg=no_trace.stdout + no_trace.stderr)
            self.assertIn("--verification requires --trace", no_trace.stderr)

            neg_max = self._run_report("--max-original-frames", "-1", "--out", str(out_html))
            self.assertEqual(neg_max.returncode, 2, msg=neg_max.stdout + neg_max.stderr)
            self.assertIn("--max-original-frames must be >= 0", neg_max.stderr)

    def test_windowing_512_event_dispatch_and_retry(self) -> None:
        with tempfile.TemporaryDirectory(prefix="replayfold_report_win_") as tmp_str:
            work = Path(tmp_str)
            for case in ("dispatch", "retry"):
                trace = work / f"{case}_512.jsonl"
                out_html = work / f"{case}_512.html"
                subprocess.run(
                    [
                        str(self.cli),
                        "generate",
                        "--case",
                        case,
                        "--seed",
                        "17",
                        "--events",
                        "512",
                        "--out",
                        str(trace),
                    ],
                    check=True,
                    capture_output=True,
                )
                proc = self._run_report(
                    "--trace",
                    str(trace),
                    "--max-original-frames",
                    "32",
                    "--out",
                    str(out_html),
                )
                self.assertEqual(proc.returncode, 0, msg=proc.stderr)
                html = out_html.read_bytes().decode("utf-8")
                self._assert_offline_and_csp(html)
                _, payload = _extract_data_block(html)

                frames = payload["frames"]
                sampling = payload["metadata"]["sampling"]
                verdict = payload["verdict"]
                self.assertTrue(sampling["windowed"])
                self.assertEqual(sampling["omitted_count"], 480)
                self.assertLessEqual(len(frames), 32)
                self.assertEqual(len(frames), 32)
                self.assertEqual(payload["metadata"]["original_event_count"], 512)

                frame_ids = [str(fr["event_id"]) for fr in frames]
                self.assertEqual(sampling["preserved_event_ids"], frame_ids)
                frame_id_set = set(frame_ids)
                self.assertIsNotNone(verdict["first_divergence"])
                self.assertIsNotNone(verdict["first_violation"])
                self.assertIn(str(verdict["first_divergence"]["event_id"]), frame_id_set)
                self.assertIn(str(verdict["first_violation"]["event_id"]), frame_id_set)

    def test_single_trace_with_verification_round_trip(self) -> None:
        with tempfile.TemporaryDirectory(prefix="replayfold_report_verif_") as tmp_str:
            work = Path(tmp_str)
            trace = work / "dispatch_512.jsonl"
            short = work / "dispatch_short.jsonl"
            verif_path = work / "dispatch_verif.json"
            short_html = work / "dispatch_short.html"
            full_html = work / "dispatch_full.html"

            subprocess.run(
                [
                    str(self.cli),
                    "generate",
                    "--case",
                    "dispatch",
                    "--seed",
                    "17",
                    "--events",
                    "512",
                    "--out",
                    str(trace),
                ],
                check=True,
                capture_output=True,
            )
            subprocess.run(
                [
                    str(self.cli),
                    "reduce",
                    str(trace),
                    "--strategy",
                    "ddmin",
                    "--out",
                    str(short),
                    "--verification-out",
                    str(verif_path),
                ],
                check=True,
                capture_output=True,
            )
            raw_verif = json.loads(verif_path.read_text(encoding="utf-8"))

            proc_short = self._run_report(
                "--trace",
                str(short),
                "--verification",
                str(verif_path),
                "--out",
                str(short_html),
            )
            self.assertEqual(proc_short.returncode, 0, msg=proc_short.stderr)
            html_short = short_html.read_bytes().decode("utf-8")
            self._assert_offline_and_csp(html_short)
            _, payload_short = _extract_data_block(html_short)

            reduction = payload_short.get("reduction")
            self.assertIsInstance(reduction, dict)
            for field in (
                "strategy",
                "outcome",
                "original_count",
                "reduced_count",
                "one_minimal_verified",
                "cold_replay_verified",
                "retained_event_ids",
            ):
                self.assertEqual(reduction.get(field), raw_verif.get(field), msg=f"field={field}")
            self.assertEqual(len(reduction["trials"]), len(raw_verif["trials"]))
            self.assertEqual(payload_short["metadata"]["original_event_count"], raw_verif["original_count"])
            self.assertEqual(payload_short["metadata"]["reduced_event_count"], raw_verif["reduced_count"])
            self.assertTrue(payload_short["metadata"]["static_precomputed"])

            saw_large_compacted = False
            for compact_t, raw_t in zip(reduction["trials"], raw_verif["trials"]):
                raw_removed = raw_t.get("removed_event_ids")
                if isinstance(raw_removed, list):
                    self.assertEqual(compact_t.get("removed_count"), len(raw_removed))
                    if len(raw_removed) > 6:
                        self.assertNotIn("removed_event_ids", compact_t)
                        saw_large_compacted = True
                    else:
                        self.assertEqual(compact_t.get("removed_event_ids"), raw_removed)
            self.assertTrue(saw_large_compacted)

            proc_full = self._run_report(
                "--trace",
                str(trace),
                "--verification",
                str(verif_path),
                "--max-original-frames",
                "32",
                "--out",
                str(full_html),
            )
            self.assertEqual(proc_full.returncode, 0, msg=proc_full.stderr)
            _, payload_full = _extract_data_block(full_html.read_bytes().decode("utf-8"))
            full_frame_ids = {str(fr["event_id"]) for fr in payload_full["frames"]}
            for eid in raw_verif["retained_event_ids"]:
                self.assertIn(str(eid), full_frame_ids)

    def test_xss_and_prototype_keys_strictly_escaped(self) -> None:
        xss_actor = "</script><img src=x onerror=alert(1)><!--"
        sep_bay = "bay-\u2028line\u2029sep-<script>&\"'"
        proto_actor = "constructor"
        proto_bay = "toString"

        records = [
            {
                "record_type": "header",
                "format": "replayfold.trace",
                "schema_version": 1,
                "model": "dispatch",
                "seed": "0",
                "event_count": 6,
                "generator": "test-xss",
            },
            {
                "record_type": "event",
                "event_id": "1",
                "tick": "1",
                "actor": proto_bay,
                "action": "REQUEST",
                "payload": {"bay": proto_bay, "reservation_id": "10"},
            },
            {
                "record_type": "event",
                "event_id": "2",
                "tick": "2",
                "actor": xss_actor,
                "action": "REQUEST",
                "payload": {"bay": sep_bay, "reservation_id": "11"},
            },
            {
                "record_type": "event",
                "event_id": "3",
                "tick": "3",
                "actor": xss_actor,
                "action": "RELEASE",
                "payload": {"bay": sep_bay, "reservation_id": "11"},
            },
            {
                "record_type": "event",
                "event_id": "4",
                "tick": "4",
                "actor": xss_actor,
                "action": "REQUEST",
                "payload": {"bay": sep_bay, "reservation_id": "12"},
            },
            {
                "record_type": "event",
                "event_id": "5",
                "tick": "5",
                "emit_tick": "3",
                "actor": xss_actor,
                "action": "REDELIVER",
                "payload": {},
                "causal_ref": "3",
            },
            {
                "record_type": "event",
                "event_id": "6",
                "tick": "6",
                "actor": proto_actor,
                "action": "REQUEST",
                "payload": {"bay": sep_bay, "reservation_id": "21"},
            },
        ]

        with tempfile.TemporaryDirectory(prefix="replayfold_report_xss_") as tmp_str:
            work = Path(tmp_str)
            trace = work / "xss.jsonl"
            out_html = work / "xss.html"
            _write_jsonl(trace, records, ensure_ascii=False)

            proc = self._run_report("--trace", str(trace), "--out", str(out_html))
            self.assertEqual(proc.returncode, 0, msg=proc.stderr)
            html = out_html.read_bytes().decode("utf-8")

            self.assertNotIn("</script><img", html.lower())
            self.assertNotIn("<img src=x", html.lower())
            self.assertNotIn("\u2028", html)
            self.assertNotIn("\u2029", html)
            self._assert_offline_and_csp(html)

            raw_json, payload = _extract_data_block(html)
            self.assertNotIn("<", raw_json)
            self.assertNotIn(">", raw_json)
            self.assertNotIn("&", raw_json)
            self.assertNotIn("<!--", raw_json)

            self.assertEqual(payload["verdict"]["faulty_verdict"], "target_reproduced")
            self.assertEqual(payload["verdict"]["fixed_verdict"], "clean")
            entities = payload["entities"]
            self.assertIn(xss_actor, entities["actors"])
            self.assertIn(proto_actor, entities["actors"])
            self.assertIn(proto_bay, entities["actors"])
            self.assertIn(sep_bay, entities["bays"])
            self.assertIn(proto_bay, entities["bays"])
            self.assertEqual(payload["frames"][0]["actor"], proto_bay)
            self.assertEqual(payload["frames"][0]["payload"]["bay"], proto_bay)
            self.assertEqual(payload["frames"][1]["actor"], xss_actor)
            self.assertEqual(payload["frames"][1]["payload"]["bay"], sep_bay)
            self.assertEqual(payload["frames"][5]["actor"], proto_actor)
            fk = payload["verdict"]["failure_key"]
            self.assertEqual(fk["bay"], sep_bay)
            claim_actors = {c["actor"] for c in fk["claims"]}
            self.assertEqual(claim_actors, {xss_actor, proto_actor})

    def test_single_trace_edge_states(self) -> None:
        with tempfile.TemporaryDirectory(prefix="replayfold_report_states_") as tmp_str:
            work = Path(tmp_str)

            # 1. Empty 0-event trace.
            empty_trace = work / "empty.jsonl"
            empty_html = work / "empty.html"
            _write_jsonl(
                empty_trace,
                [
                    {
                        "record_type": "header",
                        "format": "replayfold.trace",
                        "schema_version": 1,
                        "model": "retry",
                        "seed": "0",
                        "event_count": 0,
                    }
                ],
            )
            res = self._run_report("--trace", str(empty_trace), "--out", str(empty_html))
            self.assertEqual(res.returncode, 0, msg=res.stderr)
            html = empty_html.read_bytes().decode("utf-8")
            self._assert_offline_and_csp(html)
            _, data = _extract_data_block(html)
            self.assertEqual(data["verdict"]["faulty_verdict"], "clean")
            self.assertEqual(data["verdict"]["fixed_verdict"], "clean")
            self.assertEqual(data["metadata"]["original_event_count"], 0)
            self.assertEqual(data["frames"], [])

            # 2. Clean trace.
            clean_trace = work / "clean.jsonl"
            clean_html = work / "clean.html"
            subprocess.run(
                [
                    str(self.cli),
                    "generate",
                    "--case",
                    "dispatch",
                    "--seed",
                    "17",
                    "--events",
                    "16",
                    "--profile",
                    "clean",
                    "--out",
                    str(clean_trace),
                ],
                check=True,
                capture_output=True,
            )
            res = self._run_report("--trace", str(clean_trace), "--out", str(clean_html))
            self.assertEqual(res.returncode, 0, msg=res.stderr)
            html = clean_html.read_bytes().decode("utf-8")
            self._assert_offline_and_csp(html)
            _, data = _extract_data_block(html)
            self.assertEqual(data["verdict"]["faulty_verdict"], "clean")
            self.assertEqual(data["verdict"]["fixed_verdict"], "clean")
            self.assertIsNone(data["verdict"]["first_violation"])
            self.assertEqual(len(data["frames"]), 16)

            # 3. Invalid history trace.
            inv_trace = work / "invalid.jsonl"
            inv_html = work / "invalid.html"
            _write_jsonl(
                inv_trace,
                [
                    {
                        "record_type": "header",
                        "format": "replayfold.trace",
                        "schema_version": 1,
                        "model": "dispatch",
                        "seed": "0",
                        "event_count": 1,
                    },
                    {
                        "record_type": "event",
                        "event_id": "1",
                        "tick": "1",
                        "actor": "A",
                        "action": "RELEASE",
                        "payload": {"bay": "X", "reservation_id": "99"},
                    },
                ],
            )
            res = self._run_report("--trace", str(inv_trace), "--out", str(inv_html))
            self.assertEqual(res.returncode, 0, msg=res.stderr)
            html = inv_html.read_bytes().decode("utf-8")
            self._assert_offline_and_csp(html)
            _, data = _extract_data_block(html)
            self.assertEqual(data["verdict"]["faulty_verdict"], "invalid_history")
            self.assertEqual(data["verdict"]["fixed_verdict"], "invalid_history")

            # 4. self_claim_overwritten trace (Case B B6).
            ow_trace = work / "self_overwrite.jsonl"
            ow_html = work / "self_overwrite.html"
            _write_jsonl(
                ow_trace,
                [
                    {
                        "record_type": "header",
                        "format": "replayfold.trace",
                        "schema_version": 1,
                        "model": "dispatch",
                        "seed": "0",
                        "event_count": 5,
                    },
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
                        "actor": "A",
                        "action": "REQUEST",
                        "payload": {"bay": "X", "reservation_id": "13"},
                    },
                ],
            )
            res = self._run_report("--trace", str(ow_trace), "--out", str(ow_html))
            self.assertEqual(res.returncode, 0, msg=res.stderr)
            html = ow_html.read_bytes().decode("utf-8")
            self._assert_offline_and_csp(html)
            _, data = _extract_data_block(html)
            self.assertEqual(data["verdict"]["faulty_verdict"], "clean")
            self.assertEqual(data["verdict"]["fixed_verdict"], "clean")
            self.assertEqual(data["verdict"]["first_divergence"]["event_id"], "4")
            self.assertIsNone(data["verdict"]["first_violation"])
            self.assertEqual(len(data["frames"]), 5)
            self.assertEqual(data["frames"][4]["faulty"]["outcome"], "granted_self_overwrite")
            self.assertEqual(data["frames"][4]["faulty"]["observer_reason"], "self_claim_overwritten")
            self.assertEqual(data["frames"][4]["fixed"]["outcome"], "denied")

            # 5. Overflow resource_exhaustion trace.
            ov_trace = work / "overflow.jsonl"
            ov_html = work / "overflow.html"
            subprocess.run(
                [
                    str(self.cli),
                    "generate",
                    "--case",
                    "dispatch",
                    "--seed",
                    "17",
                    "--events",
                    "16",
                    "--profile",
                    "overflow",
                    "--out",
                    str(ov_trace),
                ],
                check=True,
                capture_output=True,
            )
            res = self._run_report("--trace", str(ov_trace), "--out", str(ov_html))
            self.assertEqual(res.returncode, 0, msg=res.stderr)
            html = ov_html.read_bytes().decode("utf-8")
            self._assert_offline_and_csp(html)
            _, data = _extract_data_block(html)
            self.assertEqual(data["verdict"]["faulty_verdict"], "resource_exhaustion")
            self.assertEqual(data["verdict"]["fixed_verdict"], "resource_exhaustion")
            self.assertGreater(data["metadata"]["original_event_count"], 0)
            self.assertEqual(data["metadata"]["original_event_count"], 16)
            self.assertEqual(data["frames"], [])


if __name__ == "__main__":
    unittest.main()
