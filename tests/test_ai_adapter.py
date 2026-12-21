"""Tests for the optional disabled-by-default AI explanation adapter."""

from __future__ import annotations

import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

REPO_ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO_ROOT / "tools"))

import ai_adapter  # noqa: E402


def _default_cli() -> Path:
    env_bin = os.environ.get("REPLAYFOLD_BIN")
    if env_bin:
        return Path(env_bin)
    win_release = REPO_ROOT / "build" / "win-msvc-release" / "replayfold.exe"
    if win_release.is_file():
        return win_release
    return REPO_ROOT / "build" / "linux-gcc-release" / "replayfold"


class _BadEventIdAdapter:
    mode = "mock"
    real_model = False

    def explain(self, report, verification):
        return (
            "Bad summary",
            [ai_adapter.Hypothesis("Unsupported claim", ["999999"])],
            [],
            [],
        )


class _ExternalStubAdapter:
    mode = "external"
    real_model = True

    def explain(self, report, verification):
        return ("External", [], [], [])


class TestAiAdapter(unittest.TestCase):
    def setUp(self) -> None:
        self.cli = _default_cli()
        if not self.cli.is_file():
            self.skipTest(f"replayfold CLI not found at {self.cli}")

    def _build_case(self, work: Path, case: str) -> tuple[Path, Path]:
        trace = work / f"{case}.jsonl"
        comp = work / f"{case}_comp.json"
        verif = work / f"{case}_verif.json"
        short = work / f"{case}_short.jsonl"
        subprocess.run(
            [str(self.cli), "generate", "--case", case, "--golden", "--out", str(trace)],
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
                str(verif),
            ],
            check=True,
            capture_output=True,
        )
        subprocess.run(
            [str(self.cli), "compare", str(short), "--out", str(comp)],
            check=False,
            capture_output=True,
        )
        return comp, verif

    def test_disabled_by_default_and_external_blocked(self) -> None:
        with tempfile.TemporaryDirectory(prefix="replayfold_ai_") as tmp_str:
            comp, verif = self._build_case(Path(tmp_str), "retry")
            proc = subprocess.run(
                [
                    sys.executable,
                    str(REPO_ROOT / "tools" / "ai_adapter.py"),
                    "--cli",
                    str(self.cli),
                    "--report",
                    str(comp),
                    "--verification",
                    str(verif),
                ],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(proc.returncode, 2)
            self.assertIn("disabled by default", proc.stderr)

            proc_ext = subprocess.run(
                [
                    sys.executable,
                    str(REPO_ROOT / "tools" / "ai_adapter.py"),
                    "--enable-ai",
                    "--provider",
                    "external",
                    "--cli",
                    str(self.cli),
                    "--report",
                    str(comp),
                ],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(proc_ext.returncode, 2)
            self.assertIn("No data was transmitted", proc_ext.stderr)

            with self.assertRaises(RuntimeError):
                ai_adapter.run_explanation(
                    json.loads(comp.read_text(encoding="utf-8")),
                    json.loads(verif.read_text(encoding="utf-8")),
                    self.cli,
                    enabled=True,
                    adapter=_ExternalStubAdapter(),
                    allow_external=False,
                )

    def test_mock_adapter_validates_candidates_and_event_ids(self) -> None:
        with tempfile.TemporaryDirectory(prefix="replayfold_ai_") as tmp_str:
            for case in ("retry", "dispatch"):
                comp, verif = self._build_case(Path(tmp_str), case)
                report = json.loads(comp.read_text(encoding="utf-8"))
                verification = json.loads(verif.read_text(encoding="utf-8"))
                bundle = ai_adapter.run_explanation(
                    report,
                    verification,
                    self.cli,
                    enabled=True,
                    adapter=ai_adapter.MockDeterministicAdapter(),
                )
                self.assertEqual(bundle.adapter_mode, "mock")
                self.assertFalse(bundle.real_model_exercised)
                self.assertTrue(bundle.measured_facts)
                self.assertTrue(bundle.hypotheses)
                self.assertEqual(len(bundle.candidate_checks), 1)
                chk = bundle.candidate_checks[0]
                self.assertTrue(chk.validated_by_simulator)
                self.assertEqual(chk.parser_verdict, "valid")
                self.assertEqual(chk.faulty_verdict, "target_reproduced")
                self.assertEqual(chk.fixed_verdict, "clean")

    def test_rejects_unsupported_event_id_and_malformed_candidate(self) -> None:
        with tempfile.TemporaryDirectory(prefix="replayfold_ai_") as tmp_str:
            comp, verif = self._build_case(Path(tmp_str), "retry")
            report = json.loads(comp.read_text(encoding="utf-8"))
            verification = json.loads(verif.read_text(encoding="utf-8"))
            with self.assertRaises(ValueError):
                ai_adapter.run_explanation(
                    report,
                    verification,
                    self.cli,
                    enabled=True,
                    adapter=_BadEventIdAdapter(),
                )
            bad = ai_adapter._validate_candidate_trace(
                self.cli,
                "malformed candidate",
                '{"record_type":"header","bad":true}\n',
            )
            self.assertFalse(bad.validated_by_simulator)
            self.assertEqual(bad.parser_verdict, "malformed_input")

            # Mixed valid + invalid supporting event IDs must raise, not silently strip.
            valid_id = report["frames"][0]["event_id"]
            with self.assertRaises(ValueError):
                ai_adapter._validate_event_ids(
                    [ai_adapter.Hypothesis("Mixed ids", [valid_id, "999999"])],
                    {valid_id},
                )

            # Non-JSON / crashing CLI stub must return validated_by_simulator=False.
            stub = Path(tmp_str) / "broken_cli.cmd"
            stub.write_text("@echo off\r\necho not-json\r\n", encoding="utf-8")
            crashed = ai_adapter._validate_candidate_trace(
                stub,
                "crashing cli",
                '{"record_type":"header","format":"replayfold.trace","schema_version":1,"model":"retry","seed":"0","event_count":0}\n',
            )
            self.assertFalse(crashed.validated_by_simulator)
            self.assertEqual(crashed.parser_verdict, "internal_error")

            # Missing executable must also fail cleanly (not raise OSError).
            missing = ai_adapter._validate_candidate_trace(
                Path(tmp_str) / "does_not_exist.exe",
                "missing cli",
                '{"record_type":"header","format":"replayfold.trace","schema_version":1,"model":"retry","seed":"0","event_count":0}\n',
            )
            self.assertFalse(missing.validated_by_simulator)
            self.assertEqual(missing.parser_verdict, "internal_error")

    def test_external_configured_blocked_fixed_internal_error_and_timeout(self) -> None:
        empty_trace = (
            '{"record_type":"header","format":"replayfold.trace",'
            '"schema_version":1,"model":"retry","seed":"0","event_count":0}\n'
        )
        with tempfile.TemporaryDirectory(prefix="replayfold_ai_") as tmp_str:
            work = Path(tmp_str)
            comp, _ = self._build_case(work, "retry")

            # --provider external --allow-external with REPLAYFOLD_AI_ENDPOINT set must still block offline.
            env = os.environ.copy()
            env["REPLAYFOLD_AI_ENDPOINT"] = "https://example.invalid/v1"
            proc_ext = subprocess.run(
                [
                    sys.executable,
                    str(REPO_ROOT / "tools" / "ai_adapter.py"),
                    "--enable-ai",
                    "--provider",
                    "external",
                    "--allow-external",
                    "--cli",
                    str(self.cli),
                    "--report",
                    str(comp),
                ],
                capture_output=True,
                text=True,
                env=env,
                check=False,
            )
            self.assertEqual(proc_ext.returncode, 2)
            self.assertIn("No data was transmitted", proc_ext.stderr)

            # Stub CLI succeeds on faulty policy but returns internal_error on fixed policy.
            if os.name == "nt":
                stub = work / "fixed_err_cli.cmd"
                stub.write_text(
                    "@echo off\r\n"
                    'echo %* | findstr /C:"--policy fixed" >nul\r\n'
                    "if %errorlevel%==0 (\r\n"
                    '  echo {"verdict":"internal_error"}\r\n'
                    ") else (\r\n"
                    '  echo {"verdict":"target_reproduced"}\r\n'
                    ")\r\n",
                    encoding="utf-8",
                )
            else:
                stub = work / "fixed_err_cli.sh"
                stub.write_text(
                    "#!/bin/sh\n"
                    'case "$*" in\n'
                    '  *"--policy fixed"*) echo \'{"verdict":"internal_error"}\' ;;\n'
                    '  *) echo \'{"verdict":"target_reproduced"}\' ;;\n'
                    "esac\n",
                    encoding="utf-8",
                )
                stub.chmod(0o755)

            fixed_fail = ai_adapter._validate_candidate_trace(
                stub,
                "fixed policy internal_error",
                empty_trace,
            )
            self.assertFalse(fixed_fail.validated_by_simulator)
            self.assertEqual(fixed_fail.faulty_verdict, "target_reproduced")
            self.assertEqual(fixed_fail.fixed_verdict, "internal_error")
            self.assertEqual(fixed_fail.parser_verdict, "internal_error")

            # subprocess.TimeoutExpired must be converted into a clean unvalidated timeout result.
            with mock.patch.object(
                ai_adapter.subprocess,
                "run",
                side_effect=subprocess.TimeoutExpired(cmd=str(self.cli), timeout=30),
            ):
                timed_out = ai_adapter._validate_candidate_trace(
                    self.cli,
                    "timeout cli",
                    empty_trace,
                )
            self.assertFalse(timed_out.validated_by_simulator)
            self.assertEqual(timed_out.parser_verdict, "timeout")
            self.assertEqual(timed_out.faulty_verdict, "timeout")
            self.assertEqual(timed_out.fixed_verdict, "not_run")


if __name__ == "__main__":
    unittest.main()
