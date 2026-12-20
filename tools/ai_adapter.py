#!/usr/bin/env python3
"""Optional, disabled-by-default AI explanation adapter for ReplayFold.

The deterministic ReplayFold engine and offline viewer work completely without
this module, API keys, or network access. Outputs strictly separate measured
facts (sourced directly from simulator JSON) from labeled hypotheses, require
supporting source event IDs, and validate any proposed regression trace through
the real ``replayfold`` CLI parser and simulator.
"""

from __future__ import annotations

import argparse
import dataclasses
import json
import os
import subprocess
import sys
import tempfile
from pathlib import Path
from typing import Any, Protocol


@dataclasses.dataclass(frozen=True)
class Hypothesis:
    statement: str
    supporting_event_ids: list[str]
    confidence_label: str = "hypothesis (unverified)"


@dataclasses.dataclass(frozen=True)
class CandidateTraceCheck:
    description: str
    trace_jsonl: str
    parser_verdict: str
    faulty_verdict: str
    fixed_verdict: str
    validated_by_simulator: bool
    note: str


@dataclasses.dataclass(frozen=True)
class ExplanationBundle:
    adapter_mode: str  # "mock" or "external"
    real_model_exercised: bool
    enabled_explicitly: bool
    incident_summary: str
    measured_facts: list[dict[str, Any]]
    hypotheses: list[Hypothesis]
    suggested_invariants: list[str]
    candidate_checks: list[CandidateTraceCheck]
    disclaimer: str = (
        "Explanations never set verdicts, modify test expectations, or decide "
        "1-minimality. Hypotheses must be verified against simulator evidence."
    )


class ExplanationAdapter(Protocol):
    """Interface for separately configured explanation providers."""

    mode: str
    real_model: bool

    def explain(
        self,
        report: dict[str, Any],
        verification: dict[str, Any] | None,
    ) -> tuple[str, list[Hypothesis], list[str], list[tuple[str, str]]]:
        """Return (summary, hypotheses, suggested_invariants, candidate_traces)."""


class MockDeterministicAdapter:
    """Offline deterministic mock provider for tests and local demonstrations."""

    mode = "mock"
    real_model = False

    def explain(
        self,
        report: dict[str, Any],
        verification: dict[str, Any] | None,
    ) -> tuple[str, list[Hypothesis], list[str], list[tuple[str, str]]]:
        model = str(report.get("metadata", {}).get("model", "unknown"))
        verdict = report.get("verdict", {})
        failure_key = verdict.get("failure_key")
        div = verdict.get("first_divergence")
        vio = verdict.get("first_violation")
        frames = report.get("frames", [])
        frame_ids = [str(f.get("event_id", "")) for f in frames if f.get("event_id")]

        if not failure_key or not vio:
            summary = f"No invariant violation recorded for model '{model}' (mock summary)."
            return summary, [], ["Verify additional fault profiles (drop, delay, overflow)."], []

        trig_id = str(vio.get("event_id", ""))
        div_id = str(div.get("event_id", "")) if div else trig_id
        supporting = list(dict.fromkeys(eid for eid in (div_id, trig_id) if eid in frame_ids)) or frame_ids[:1]

        if model == "retry":
            actor = str(failure_key.get("actor", "0"))
            cmd_id = str(failure_key.get("command_id", "42"))
            summary = (
                f"[mock] Actor {actor} diverged at event {div_id} and moved twice on "
                f"command {cmd_id} at event {trig_id}."
            )
            hypotheses = [
                Hypothesis(
                    statement=(
                        "Checkpoint restore appears to omit last_cmd_id, causing the "
                        "subsequent retry to be treated as a new command."
                    ),
                    supporting_event_ids=supporting,
                )
            ]
            invariants = [
                "Repeated SAVE after RESTART must preserve prior command deduplication state.",
                "Lower command_id after RESTART must remain classified as invalid_history.",
            ]
            alt_trace = "\n".join(
                [
                    json.dumps(
                        {
                            "record_type": "header",
                            "format": "replayfold.trace",
                            "schema_version": 1,
                            "model": "retry",
                            "seed": "0",
                            "event_count": 4,
                            "generator": "ai-mock-candidate",
                        },
                        separators=(",", ":"),
                    ),
                    json.dumps(
                        {
                            "record_type": "event",
                            "event_id": "10",
                            "tick": "10",
                            "actor": actor,
                            "action": "STEP",
                            "payload": {"command_id": "99"},
                        },
                        separators=(",", ":"),
                    ),
                    json.dumps(
                        {
                            "record_type": "event",
                            "event_id": "20",
                            "tick": "20",
                            "actor": actor,
                            "action": "SAVE",
                            "payload": {},
                        },
                        separators=(",", ":"),
                    ),
                    json.dumps(
                        {
                            "record_type": "event",
                            "event_id": "30",
                            "tick": "30",
                            "actor": actor,
                            "action": "RESTART",
                            "payload": {},
                        },
                        separators=(",", ":"),
                    ),
                    json.dumps(
                        {
                            "record_type": "event",
                            "event_id": "40",
                            "tick": "40",
                            "actor": actor,
                            "action": "STEP",
                            "payload": {"command_id": "99"},
                        },
                        separators=(",", ":"),
                    ),
                ]
            ) + "\n"
            candidates = [("Shifted IDs and command_id=99 regression candidate", alt_trace)]
        elif model == "dispatch":
            bay = str(failure_key.get("bay", "X"))
            claims = failure_key.get("claims", [])
            claim_desc = ", ".join(
                f"{c.get('actor')}/{c.get('reservation_id')}" for c in claims if isinstance(c, dict)
            )
            summary = (
                f"[mock] Bay {bay} diverged at event {div_id} and reached conflicting local "
                f"claims ({claim_desc}) at event {trig_id}."
            )
            hypotheses = [
                Hypothesis(
                    statement=(
                        "Delayed release matching appears to ignore reservation_id, clearing "
                        "an active grant in the dispatcher while the incumbent keeps its local claim."
                    ),
                    supporting_event_ids=supporting,
                )
            ]
            invariants = [
                "No two distinct actors may hold active local claims for one bay simultaneously.",
                "Candidate reductions must keep both conflicting (actor, reservation_id) pairs identical.",
            ]
            alt_trace = "\n".join(
                [
                    json.dumps(
                        {
                            "record_type": "header",
                            "format": "replayfold.trace",
                            "schema_version": 1,
                            "model": "dispatch",
                            "seed": "0",
                            "event_count": 5,
                            "generator": "ai-mock-candidate",
                        },
                        separators=(",", ":"),
                    ),
                    json.dumps(
                        {
                            "record_type": "event",
                            "event_id": "101",
                            "tick": "101",
                            "actor": "R1",
                            "action": "REQUEST",
                            "payload": {"bay": "BAY2", "reservation_id": "501"},
                        },
                        separators=(",", ":"),
                    ),
                    json.dumps(
                        {
                            "record_type": "event",
                            "event_id": "102",
                            "tick": "102",
                            "actor": "R1",
                            "action": "RELEASE",
                            "payload": {"bay": "BAY2", "reservation_id": "501"},
                        },
                        separators=(",", ":"),
                    ),
                    json.dumps(
                        {
                            "record_type": "event",
                            "event_id": "103",
                            "tick": "103",
                            "actor": "R1",
                            "action": "REQUEST",
                            "payload": {"bay": "BAY2", "reservation_id": "502"},
                        },
                        separators=(",", ":"),
                    ),
                    json.dumps(
                        {
                            "record_type": "event",
                            "event_id": "104",
                            "tick": "104",
                            "emit_tick": "102",
                            "actor": "R1",
                            "action": "REDELIVER",
                            "payload": {},
                            "causal_ref": "102",
                        },
                        separators=(",", ":"),
                    ),
                    json.dumps(
                        {
                            "record_type": "event",
                            "event_id": "105",
                            "tick": "105",
                            "actor": "R2",
                            "action": "REQUEST",
                            "payload": {"bay": "BAY2", "reservation_id": "601"},
                        },
                        separators=(",", ":"),
                    ),
                ]
            ) + "\n"
            candidates = [("Shifted IDs bay BAY2 conflict candidate", alt_trace)]

        else:
            raise ValueError(f"Unsupported simulation model for mock adapter: {model!r}")

        if verification and verification.get("one_minimal_verified"):
            summary += (
                f" Simulator verified 1-minimality on {verification.get('reduced_count')} "
                f"of {verification.get('original_count')} events."
            )

        return summary, hypotheses, invariants, candidates


def _validate_event_ids(hypotheses: list[Hypothesis], valid_ids: set[str]) -> list[Hypothesis]:
    checked: list[Hypothesis] = []
    for h in hypotheses:
        invalid = [eid for eid in h.supporting_event_ids if eid not in valid_ids]
        supported = list(dict.fromkeys(eid for eid in h.supporting_event_ids if eid in valid_ids))
        if invalid:
            raise ValueError(
                f"Hypothesis cites unknown event_id(s) {invalid}: {h.statement!r}"
            )
        if not supported:
            raise ValueError(
                f"Hypothesis lacks valid supporting event_id from trace: {h.statement!r}"
            )
        checked.append(
            Hypothesis(
                statement=h.statement,
                supporting_event_ids=supported,
                confidence_label=h.confidence_label,
            )
        )
    return checked


def _validate_candidate_trace(cli_bin: Path, description: str, trace_jsonl: str) -> CandidateTraceCheck:
    """Validate candidate trace strictly through the real C++ parser & simulator."""
    with tempfile.TemporaryDirectory(prefix="replayfold_ai_val_") as tmp_str:
        trace_path = Path(tmp_str) / "candidate.jsonl"
        with open(trace_path, "w", encoding="utf-8", newline="\n") as fh:
            fh.write(trace_jsonl)

        def run_policy(policy: str) -> dict[str, Any]:
            try:
                proc = subprocess.run(
                    [str(cli_bin), "replay", str(trace_path), "--policy", policy],
                    capture_output=True,
                    text=True,
                    encoding="utf-8",
                    timeout=30,
                    check=False,
                )
            except (subprocess.TimeoutExpired, OSError) as exc:
                return {"verdict": "timeout" if isinstance(exc, subprocess.TimeoutExpired) else "internal_error", "raw_stderr": str(exc)}
            try:
                parsed = json.loads(proc.stdout)
                if not isinstance(parsed, dict):
                    return {"verdict": "internal_error", "raw_stderr": "CLI stdout was not a JSON object"}
                return parsed
            except json.JSONDecodeError:
                return {"verdict": "internal_error", "raw_stderr": proc.stderr.strip()}

        bad_verdicts = ("malformed_input", "resource_exhaustion", "internal_error", "cancelled", "timeout")
        faulty_res = run_policy("faulty")
        faulty_v = str(faulty_res.get("verdict", "internal_error"))
        if faulty_v in bad_verdicts:
            return CandidateTraceCheck(
                description=description,
                trace_jsonl=trace_jsonl,
                parser_verdict=faulty_v,
                faulty_verdict=faulty_v,
                fixed_verdict="not_run",
                validated_by_simulator=False,
                note=f"Rejected or failed on faulty replay ({faulty_v}).",
            )

        fixed_res = run_policy("fixed")
        fixed_v = str(fixed_res.get("verdict", "internal_error"))
        if fixed_v in bad_verdicts:
            return CandidateTraceCheck(
                description=description,
                trace_jsonl=trace_jsonl,
                parser_verdict=fixed_v,
                faulty_verdict=faulty_v,
                fixed_verdict=fixed_v,
                validated_by_simulator=False,
                note=f"Rejected or failed on fixed replay ({fixed_v}).",
            )
        return CandidateTraceCheck(
            description=description,
            trace_jsonl=trace_jsonl,
            parser_verdict="valid",
            faulty_verdict=faulty_v,
            fixed_verdict=fixed_v,
            validated_by_simulator=True,
            note="Validated by real replayfold CLI parser and simulator.",
        )


def _extract_measured_facts(
    report: dict[str, Any],
    verification: dict[str, Any] | None,
) -> list[dict[str, Any]]:
    verdict = report.get("verdict", {})
    facts: list[dict[str, Any]] = [
        {"fact": "model", "value": report.get("metadata", {}).get("model")},
        {"fact": "faulty_verdict", "value": verdict.get("faulty_verdict")},
        {"fact": "fixed_verdict", "value": verdict.get("fixed_verdict")},
    ]
    if verdict.get("first_divergence"):
        facts.append({"fact": "first_divergence", "value": verdict["first_divergence"]})
    if verdict.get("first_violation"):
        facts.append({"fact": "first_violation", "value": verdict["first_violation"]})
    if verdict.get("failure_key"):
        facts.append({"fact": "failure_key", "value": verdict["failure_key"]})
    if verification:
        facts.append(
            {
                "fact": "reduction_verification",
                "value": {
                    "strategy": verification.get("strategy"),
                    "outcome": verification.get("outcome"),
                    "original_count": verification.get("original_count"),
                    "reduced_count": verification.get("reduced_count"),
                    "one_minimal_verified": verification.get("one_minimal_verified"),
                    "cold_replay_verified": verification.get("cold_replay_verified"),
                },
            }
        )
    return facts


def run_explanation(
    report: dict[str, Any],
    verification: dict[str, Any] | None,
    cli_bin: Path,
    *,
    enabled: bool = False,
    adapter: ExplanationAdapter | None = None,
    allow_external: bool = False,
) -> ExplanationBundle:
    if not enabled:
        raise RuntimeError(
            "AI explanation adapter is disabled by default. Pass --enable-ai explicitly."
        )
    chosen = adapter if adapter is not None else MockDeterministicAdapter()
    if chosen.real_model and not allow_external:
        raise RuntimeError(
            "External model adapters require explicit authorization (--allow-external)."
        )

    valid_ids = {str(f.get("event_id", "")) for f in report.get("frames", []) if f.get("event_id")}
    summary, raw_hypotheses, invariants, raw_candidates = chosen.explain(report, verification)
    hypotheses = _validate_event_ids(raw_hypotheses, valid_ids)
    checks = [
        _validate_candidate_trace(cli_bin, desc, trace_text)
        for desc, trace_text in raw_candidates
    ]
    return ExplanationBundle(
        adapter_mode=chosen.mode,
        real_model_exercised=chosen.real_model,
        enabled_explicitly=True,
        incident_summary=summary,
        measured_facts=_extract_measured_facts(report, verification),
        hypotheses=hypotheses,
        suggested_invariants=invariants,
        candidate_checks=checks,
    )


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Optional disabled-by-default AI explanation adapter for ReplayFold."
    )
    parser.add_argument("--enable-ai", action="store_true", help="Explicitly opt in.")
    parser.add_argument(
        "--provider",
        choices=["mock", "external"],
        default="mock",
        help="Provider backend (only local deterministic mock is built in).",
    )
    parser.add_argument(
        "--allow-external",
        action="store_true",
        help="Explicitly authorize sending synthetic trace summaries to a configured endpoint.",
    )
    parser.add_argument("--cli", type=Path, required=True, help="Path to replayfold CLI binary.")
    parser.add_argument("--report", type=Path, required=True, help="Path to comparison JSON.")
    parser.add_argument("--verification", type=Path, default=None, help="Optional verification JSON.")
    parser.add_argument("--out", type=Path, default=None, help="Optional output JSON path.")
    args = parser.parse_args(argv)

    if not args.enable_ai:
        print(
            "AI adapter is disabled by default. Core replay and viewer require no AI. "
            "Pass --enable-ai --provider mock to run the local deterministic mock.",
            file=sys.stderr,
        )
        return 2

    if args.provider == "external":
        if not args.allow_external or not os.environ.get("REPLAYFOLD_AI_ENDPOINT"):
            print(
                "External provider is unconfigured (requires --allow-external and "
                "REPLAYFOLD_AI_ENDPOINT). No data was transmitted.",
                file=sys.stderr,
            )
            return 2
        print(
            "No external HTTP client is bundled in this offline build; configure a custom "
            "ExplanationAdapter implementation in Python. No data was transmitted.",
            file=sys.stderr,
        )
        return 2

    report = json.loads(args.report.read_text(encoding="utf-8"))
    verification = (
        json.loads(args.verification.read_text(encoding="utf-8"))
        if args.verification is not None
        else None
    )
    bundle = run_explanation(
        report,
        verification,
        args.cli,
        enabled=True,
        adapter=MockDeterministicAdapter(),
        allow_external=False,
    )
    payload = json.dumps(dataclasses.asdict(bundle), indent=2) + "\n"
    if args.out is not None:
        with open(args.out, "w", encoding="utf-8", newline="\n") as fh:
            fh.write(payload)
    else:
        sys.stdout.write(payload)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
