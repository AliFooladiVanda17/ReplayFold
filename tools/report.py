#!/usr/bin/env python3
"""Generate self-contained offline ReplayFold HTML trace viewer reports.

Uses Python 3 standard library only. Reads web/viewer.css, web/viewer.js,
and tools/view.html, invokes the real ReplayFold C++ CLI binary to produce
simulator-grounded report.v1 and verification.v1 JSON, and writes a single
deterministic LF-encoded offline HTML file with strictly escaped embedded JSON.
"""

from __future__ import annotations

import argparse
import json
import os
import subprocess
import sys
import tempfile
from pathlib import Path
from typing import Any

REPO_ROOT = Path(__file__).resolve().parent.parent
TEMPLATE_PATH = REPO_ROOT / "tools" / "view.html"
CSS_PATH = REPO_ROOT / "web" / "viewer.css"
JS_PATH = REPO_ROOT / "web" / "viewer.js"

VALID_SIM_EXIT_CODES = {0, 3, 4, 10, 11}
VALID_REDUCE_EXIT_CODES = {0, 12}


def discover_default_cli() -> Path:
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
        if path.exists():
            return path
    return candidates[0]


def run_cli(cli: Path, args: list[str], allowed_codes: set[int]) -> subprocess.CompletedProcess[str]:
    proc = subprocess.run(
        [str(cli), *args],
        capture_output=True,
        text=True,
        encoding="utf-8",
        errors="strict",
        timeout=60,
    )
    if proc.returncode not in allowed_codes:
        raise RuntimeError(
            f"CLI command failed (exit {proc.returncode}): {cli} {' '.join(args)}\n"
            f"stderr: {proc.stderr}\nstdout: {proc.stdout}"
        )
    return proc


def escape_json_for_html_script(payload: Any) -> str:
    raw = json.dumps(payload, separators=(",", ":"), ensure_ascii=True, sort_keys=False)
    # Prevent </script>, <!--, HTML tag injection, and JS line separator hazards.
    return (
        raw.replace("&", "\\u0026")
        .replace("<", "\\u003c")
        .replace(">", "\\u003e")
        .replace("\u2028", "\\u2028")
        .replace("\u2029", "\\u2029")
    )


def compact_verification(verif: dict[str, Any]) -> dict[str, Any]:
    """Keep all summary fields, checks, and trial progression points lean.

    Full removed_event_ids lists are preserved for small removals (<= 6 items);
    larger chunk removals store removed_count so docs/index.html stays compact
    without dropping any trial point from the progression chart.
    """
    out = dict(verif)
    raw_trials = verif.get("trials")
    if isinstance(raw_trials, list):
        compact_trials: list[dict[str, Any]] = []
        for item in raw_trials:
            if not isinstance(item, dict):
                continue
            entry: dict[str, Any] = {
                "trial_index": item.get("trial_index"),
                "phase": item.get("phase"),
                "candidate_size": item.get("candidate_size"),
                "status": item.get("status"),
                "accepted": bool(item.get("accepted", False)),
            }
            rem_ids = item.get("removed_event_ids")
            if isinstance(rem_ids, list):
                entry["removed_count"] = len(rem_ids)
                if len(rem_ids) <= 6:
                    entry["removed_event_ids"] = rem_ids
            if item.get("failure_key") is not None:
                entry["failure_key"] = item["failure_key"]
            compact_trials.append(entry)
        out["trials"] = compact_trials
    return out


def window_report_frames(
    report: dict[str, Any],
    max_frames: int,
    retained_ids: list[str] | None = None,
) -> dict[str, Any]:
    """Deterministically window large frame arrays while keeping decisive events."""
    frames = report.get("frames")
    if not isinstance(frames, list) or max_frames <= 0 or len(frames) <= max_frames:
        return report

    total = len(frames)
    id_to_idx: dict[str, int] = {str(fr.get("event_id")): i for i, fr in enumerate(frames)}
    must_keep: set[int] = {0, total - 1}

    verdict = report.get("verdict") or {}
    for key in ("first_divergence", "first_violation"):
        info = verdict.get(key)
        if isinstance(info, dict) and info.get("event_id") is not None:
            idx = id_to_idx.get(str(info["event_id"]))
            if idx is not None:
                for delta in (-1, 0, 1):
                    if 0 <= idx + delta < total:
                        must_keep.add(idx + delta)

    stale_id = verdict.get("stale_release_event_id")
    if stale_id is not None and str(stale_id) in id_to_idx:
        must_keep.add(id_to_idx[str(stale_id)])

    if retained_ids:
        for eid in retained_ids:
            idx = id_to_idx.get(str(eid))
            if idx is not None:
                must_keep.add(idx)

    # Also keep frames where faulty stops or transitions status (halted/invalid).
    prev_faulty_status = None
    for i, fr in enumerate(frames):
        st = (fr.get("faulty") or {}).get("status")
        if prev_faulty_status is not None and st != prev_faulty_status:
            must_keep.add(i)
        prev_faulty_status = st

    # Add evenly spaced context frames until reaching max_frames (never dropping must_keep).
    target_total = max(len(must_keep), max_frames)
    selected = set(must_keep)
    remaining_budget = target_total - len(selected)
    if remaining_budget > 0:
        pool = [i for i in range(total) if i not in selected]
        if pool:
            step = len(pool) / float(remaining_budget)
            for k in range(remaining_budget):
                pos = min(len(pool) - 1, int(round(k * step)))
                selected.add(pool[pos])

    kept_indices = sorted(selected)
    kept_frames = [frames[i] for i in kept_indices]

    out = dict(report)
    metadata = dict(report.get("metadata") or {})
    metadata["sampling"] = {
        "windowed": True,
        "strategy": "decisive_plus_uniform",
        "omitted_count": total - len(kept_frames),
        "preserved_event_ids": [str(fr.get("event_id")) for fr in kept_frames],
    }
    out["metadata"] = metadata
    out["frames"] = kept_frames
    return out


def build_demo_bundle(cli: Path, max_original_frames: int) -> dict[str, Any]:
    cases = [
        {
            "id": "dispatch",
            "label": "Case B: Two-rover loading bay conflict",
            "short_label": "Case B · Loading Bay",
            "subtitle": "100-rover synthetic warehouse · seed 17 · 512 → 5 events",
            "case_arg": "dispatch",
            "seed": "17",
            "events": "512",
            "trace_name": "dispatch_512.jsonl",
            "short_name": "dispatch_short.jsonl",
            "verif_name": "dispatch_verification.json",
            "comp_name": "dispatch_comparison.json",
            "reg_dir": "dispatch_regression",
        },
        {
            "id": "retry",
            "label": "Case A: One command, two moves",
            "short_label": "Case A · Command Retry",
            "subtitle": "8-rover synthetic retry stream · seed 17 · 512 → 4 events",
            "case_arg": "retry",
            "seed": "17",
            "events": "512",
            "trace_name": "retry_512.jsonl",
            "short_name": "retry_short.jsonl",
            "verif_name": "retry_verification.json",
            "comp_name": "retry_comparison.json",
            "reg_dir": "retry_regression",
        },
    ]

    datasets: list[dict[str, Any]] = []
    tool_version = "0.1.0"

    with tempfile.TemporaryDirectory(prefix="replayfold_report_") as tmp_str:
        work = Path(tmp_str)
        for cfg in cases:
            trace_path = work / cfg["trace_name"]
            orig_comp_path = work / f"{cfg['id']}_orig_comp.json"
            short_path = work / cfg["short_name"]
            verif_path = work / cfg["verif_name"]
            short_comp_path = work / cfg["comp_name"]

            run_cli(
                cli,
                [
                    "generate",
                    "--case",
                    cfg["case_arg"],
                    "--seed",
                    cfg["seed"],
                    "--events",
                    cfg["events"],
                    "--out",
                    str(trace_path),
                ],
                {0},
            )
            run_cli(
                cli,
                ["compare", str(trace_path), "--out", str(orig_comp_path)],
                VALID_SIM_EXIT_CODES,
            )
            run_cli(
                cli,
                [
                    "reduce",
                    str(trace_path),
                    "--strategy",
                    "ddmin",
                    "--out",
                    str(short_path),
                    "--verification-out",
                    str(verif_path),
                ],
                VALID_REDUCE_EXIT_CODES,
            )
            run_cli(
                cli,
                ["compare", str(short_path), "--out", str(short_comp_path)],
                VALID_SIM_EXIT_CODES,
            )

            orig_comp = json.loads(orig_comp_path.read_text(encoding="utf-8"))
            short_comp = json.loads(short_comp_path.read_text(encoding="utf-8"))
            verif = json.loads(verif_path.read_text(encoding="utf-8"))
            tool_version = str((short_comp.get("metadata") or {}).get("tool_version") or tool_version)

            compact_verif = compact_verification(verif)
            retained_ids = [str(eid) for eid in (verif.get("retained_event_ids") or [])]

            # Attach accurate original vs reduced counts on both views.
            short_meta = dict(short_comp.get("metadata") or {})
            short_meta["original_event_count"] = int(verif.get("original_count", short_meta.get("original_event_count", 0)))
            short_meta["reduced_event_count"] = int(verif.get("reduced_count", len(retained_ids)))
            short_meta["static_precomputed"] = True
            short_comp["metadata"] = short_meta
            short_comp["reduction"] = compact_verif

            orig_meta = dict(orig_comp.get("metadata") or {})
            orig_meta["original_event_count"] = int(verif.get("original_count", orig_meta.get("original_event_count", 0)))
            orig_meta["reduced_event_count"] = int(verif.get("reduced_count", len(retained_ids)))
            orig_meta["static_precomputed"] = True
            orig_comp["metadata"] = orig_meta
            # Leave reduction null on original view to avoid duplicating the trial log;
            # viewer reads dataset.views.reduced.reduction for the reduction proof panel.
            orig_comp["reduction"] = None
            orig_windowed = window_report_frames(orig_comp, max_original_frames, retained_ids)

            commands = {
                "generate": f"replayfold generate --case {cfg['case_arg']} --seed {cfg['seed']} --events {cfg['events']} --out {cfg['trace_name']}",
                "replay_faulty": f"replayfold replay {cfg['trace_name']} --policy faulty",
                "reduce": f"replayfold reduce {cfg['trace_name']} --strategy ddmin --out {cfg['short_name']} --verification-out {cfg['verif_name']}",
                "replay_fixed": f"replayfold replay {cfg['short_name']} --policy fixed",
                "compare": f"replayfold compare {cfg['short_name']} --out {cfg['comp_name']}",
                "export_test": f"replayfold export-test {cfg['short_name']} --out {cfg['reg_dir']}",
                "rebuild_report": "python3 tools/report.py --cli build/linux-gcc-debug/replayfold --out docs/index.html",
            }

            datasets.append(
                {
                    "id": cfg["id"],
                    "label": cfg["label"],
                    "short_label": cfg["short_label"],
                    "subtitle": cfg["subtitle"],
                    "default_view": "reduced",
                    "commands": commands,
                    "views": {
                        "reduced": short_comp,
                        "original": orig_windowed,
                    },
                }
            )

    return {
        "schema": "replayfold.viewer_bundle",
        "schema_version": 1,
        "default_dataset_id": "dispatch",
        "generated_by": "tools/report.py",
        "tool_version": tool_version,
        "static_precomputed": True,
        "datasets": datasets,
    }


def build_single_trace_report(
    cli: Path,
    trace_path: Path,
    verification_path: Path | None,
    max_frames: int,
) -> dict[str, Any]:
    with tempfile.TemporaryDirectory(prefix="replayfold_single_report_") as tmp_str:
        comp_path = Path(tmp_str) / "compare.json"
        run_cli(
            cli,
            ["compare", str(trace_path), "--out", str(comp_path)],
            VALID_SIM_EXIT_CODES,
        )
        comp = json.loads(comp_path.read_text(encoding="utf-8"))

    retained_ids: list[str] | None = None
    if verification_path is not None:
        verif = json.loads(verification_path.read_text(encoding="utf-8"))
        compact_verif = compact_verification(verif)
        retained_ids = [str(eid) for eid in (verif.get("retained_event_ids") or [])]
        meta = dict(comp.get("metadata") or {})
        meta["original_event_count"] = int(verif.get("original_count", meta.get("original_event_count", 0)))
        meta["reduced_event_count"] = int(verif.get("reduced_count", len(retained_ids)))
        meta["static_precomputed"] = True
        comp["metadata"] = meta
        comp["reduction"] = compact_verif

    if max_frames > 0:
        comp = window_report_frames(comp, max_frames, retained_ids)
    return comp


def render_html(payload: dict[str, Any]) -> str:
    template = TEMPLATE_PATH.read_text(encoding="utf-8")
    css = CSS_PATH.read_text(encoding="utf-8").strip()
    js = JS_PATH.read_text(encoding="utf-8").strip()
    safe_json = escape_json_for_html_script(payload)

    # Guard against accidental literal closing tags in inline assets.
    if "</script" in js.lower():
        raise ValueError("web/viewer.js must not contain literal </script sequences.")
    if "</style" in css.lower():
        raise ValueError("web/viewer.css must not contain literal </style sequences.")

    html = (
        template.replace("__REPLAYFOLD_CSS__", css, 1)
        .replace("__REPLAYFOLD_JS__", js, 1)
        .replace("__REPLAYFOLD_DATA__", safe_json, 1)
    )
    # Normalize strictly to LF line endings for deterministic drift checks.
    html = html.replace("\r\n", "\n").replace("\r", "\n")
    if not html.endswith("\n"):
        html += "\n"
    return html


def write_atomic_lf(out_path: Path, content: str) -> None:
    out_path.parent.mkdir(parents=True, exist_ok=True)
    fd, tmp_name = tempfile.mkstemp(prefix=".replayfold_tmp_", suffix=".html", dir=str(out_path.parent))
    tmp_path = Path(tmp_name)
    try:
        with os.fdopen(fd, "w", encoding="utf-8", newline="\n") as handle:
            handle.write(content)
        os.replace(tmp_path, out_path)
    except Exception:
        if tmp_path.exists():
            tmp_path.unlink(missing_ok=True)
        raise


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Build offline ReplayFold interactive HTML trace reports from real CLI output."
    )
    parser.add_argument(
        "--cli",
        type=Path,
        default=None,
        help="Path to replayfold CLI binary (auto-detected if omitted).",
    )
    parser.add_argument(
        "--out",
        type=Path,
        default=REPO_ROOT / "docs" / "index.html",
        help="Output HTML path (default: docs/index.html).",
    )
    parser.add_argument(
        "--trace",
        type=Path,
        default=None,
        help="Generate a single-trace replayfold.report v1 HTML report instead of the demo bundle.",
    )
    parser.add_argument(
        "--verification",
        type=Path,
        default=None,
        help="Optional verification.v1 JSON file to attach when using --trace.",
    )
    parser.add_argument(
        "--bundle-demo",
        action="store_true",
        help="Generate the multi-dataset demo bundle (Case B + Case A; default when --trace is omitted).",
    )
    parser.add_argument(
        "--max-original-frames",
        type=int,
        default=32,
        help="Maximum frames kept for large original traces (default: 32; 0 disables windowing).",
    )
    parser.add_argument(
        "--check-drift",
        action="store_true",
        help="Verify that existing --out matches fresh deterministic output byte-for-byte.",
    )
    return parser.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    cli = args.cli if args.cli is not None else discover_default_cli()
    if not cli.exists():
        print(f"error: ReplayFold CLI binary not found: {cli}", file=sys.stderr)
        return 2

    if args.trace is not None and args.bundle_demo:
        print("error: --trace and --bundle-demo are mutually exclusive", file=sys.stderr)
        return 2

    if args.trace is None and args.verification is not None:
        print("error: --verification requires --trace", file=sys.stderr)
        return 2
    if args.max_original_frames < 0:
        print("error: --max-original-frames must be >= 0", file=sys.stderr)
        return 2
    if args.trace is not None:
        if not args.trace.exists():
            print(f"error: trace file not found: {args.trace}", file=sys.stderr)
            return 2
        if args.verification is not None and not args.verification.exists():
            print(f"error: verification file not found: {args.verification}", file=sys.stderr)
            return 2
        payload = build_single_trace_report(cli, args.trace, args.verification, args.max_original_frames)
    else:
        payload = build_demo_bundle(cli, args.max_original_frames)

    html = render_html(payload)

    if args.check_drift:
        if not args.out.exists():
            print(f"drift check failed: output file missing: {args.out}", file=sys.stderr)
            return 1
        existing = args.out.read_bytes().decode("utf-8")
        if existing != html:
            print(
                f"drift check failed: {args.out} differs from fresh output "
                f"(existing={len(existing.encode('utf-8'))} bytes, fresh={len(html.encode('utf-8'))} bytes)",
                file=sys.stderr,
            )
            return 1
        print(f"drift check passed: {args.out} ({len(html.encode('utf-8'))} bytes)")
        return 0

    write_atomic_lf(args.out, html)
    print(f"wrote {args.out} ({len(html.encode('utf-8'))} bytes)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
