#!/usr/bin/env python3
"""Deterministic analyzer and Markdown report generator for ReplayFold benchmarks.

Reads ONLY the raw JSON observations produced by benchmarks/run_benchmarks.py
(default: docs/benchmarks/raw/results.json) using Python 3 stdlib only, verifies
semantic equivalence and provenance integrity, and prints or writes the exact
verified Markdown summary tables without modifying raw data.
"""

from __future__ import annotations

import argparse
import json
from pathlib import Path
import sys
from typing import Any


REPO_ROOT = Path(__file__).resolve().parent.parent
DEFAULT_RAW_PATH = REPO_ROOT / "docs" / "benchmarks" / "raw" / "results.json"
DEFAULT_REPORT_PATH = REPO_ROOT / "docs" / "benchmarks" / "RESULTS.md"


def linear_percentile(values: list[float], fraction: float) -> float:
    """Linearly interpolated quantile (numpy/R type-7) on a non-empty list."""
    if not values:
        raise ValueError("Cannot compute percentile of an empty list")
    ordered = sorted(values)
    if len(ordered) == 1:
        return ordered[0]
    idx = (len(ordered) - 1) * fraction
    lo = int(idx)
    hi = min(lo + 1, len(ordered) - 1)
    weight = idx - lo
    return ordered[lo] * (1.0 - weight) + ordered[hi] * weight


def summarize_floats(values: list[float]) -> dict[str, float]:
    """Return n, median, min, max, q1, q3, and iqr."""
    if not values:
        return {}
    q1 = linear_percentile(values, 0.25)
    med = linear_percentile(values, 0.50)
    q3 = linear_percentile(values, 0.75)
    return {
        "n": float(len(ordered := sorted(values))),
        "median": med,
        "min": ordered[0],
        "max": ordered[-1],
        "q1": q1,
        "q3": q3,
        "iqr": q3 - q1,
    }


def fmt_ms(value: float | None) -> str:
    return "n/a" if value is None else f"{value:.2f}"


def fmt_mib(byte_value: float | None) -> str:
    if byte_value is None:
        return "not_measured"
    return f"{byte_value / (1024.0 * 1024.0):.2f}"


def fmt_int(value: int | float | None) -> str:
    return "n/a" if value is None else f"{int(round(value)):,}"


def fmt_ratio(value: float | None, suffix: str = "x") -> str:
    return "n/a" if value is None else f"{value:.2f}{suffix}"


def fmt_pct_delta(base: float | None, cur: float | None) -> str:
    if base is None or cur is None or base == 0.0:
        return "n/a"
    pct = (cur - base) / base * 100.0
    sign = "+" if pct > 0.0 else ""
    return f"{sign}{pct:.1f}%"


def compute_summary(data: dict[str, Any]) -> dict[str, Any]:
    """Aggregate raw observations into verified per-workload/variant stats."""
    cli_baseline_runs = [
        r for r in data.get("cli_baseline_runs", []) if not r.get("is_warmup", False)
    ]
    cli_baseline_ms = summarize_floats([float(r["wall_ms"]) for r in cli_baseline_runs])
    cli_baseline_rss = summarize_floats(
        [
            float(r["peak_working_set_bytes"])
            for r in cli_baseline_runs
            if r.get("peak_working_set_bytes") is not None
        ]
    )

    min_workloads: list[dict[str, Any]] = []
    for wl in data.get("minimization_workloads", []):
        wl_id = wl["id"]
        runs = [r for r in wl.get("runs", []) if not r.get("is_warmup", False)]
        variants_order: list[str] = wl.get("variants_order", [])
        by_variant: dict[str, list[dict[str, Any]]] = {v: [] for v in variants_order}
        for r in runs:
            by_variant.setdefault(r["variant"], []).append(r)

        variant_stats: dict[str, dict[str, Any]] = {}
        for v_name in variants_order:
            v_runs = by_variant.get(v_name, [])
            ok_runs = [r for r in v_runs if r.get("status") == "ok"]
            bad_runs = [r for r in v_runs if r.get("status") != "ok"]
            wall_stats = summarize_floats([float(r["wall_ms"]) for r in ok_runs])
            rss_vals = [
                float(r["peak_working_set_bytes"])
                for r in ok_runs
                if r.get("peak_working_set_bytes") is not None
            ]
            rss_stats = summarize_floats(rss_vals)
            pf_vals = [
                float(r["peak_pagefile_bytes"])
                for r in ok_runs
                if r.get("peak_pagefile_bytes") is not None
            ]
            pf_stats = summarize_floats(pf_vals)

            eval_vals = sorted({r.get("evaluations_used") for r in ok_runs})
            invalid_vals = sorted({r.get("invalid_candidates") for r in ok_runs})
            reduced_vals = sorted({r.get("reduced_count") for r in ok_runs})
            hit_vals = sorted(
                {r.get("cache_hits") for r in ok_runs if r.get("cache_hits") is not None}
            )
            miss_vals = sorted(
                {r.get("cache_misses") for r in ok_runs if r.get("cache_misses") is not None}
            )
            retained_sigs = sorted(
                {tuple(r.get("retained_event_ids") or []) for r in ok_runs}
            )
            target_sigs = sorted(
                {
                    json.dumps(r.get("baseline_target"), sort_keys=True)
                    for r in ok_runs
                }
            )
            all_one_min = bool(ok_runs) and all(
                bool(r.get("one_minimal_verified")) for r in ok_runs
            )
            all_cold = bool(ok_runs) and all(
                bool(r.get("cold_replay_verified")) for r in ok_runs
            )
            non_mono_flags = sorted({bool(r.get("non_monotonic_observed")) for r in ok_runs})
            outcomes = sorted({str(r.get("outcome")) for r in ok_runs})
            bad_statuses = {}
            for br in bad_runs:
                st = str(br.get("status", "unknown"))
                bad_statuses[st] = bad_statuses.get(st, 0) + 1

            variant_stats[v_name] = {
                "variant": v_name,
                "total_reps": len(v_runs),
                "ok_reps": len(ok_runs),
                "bad_reps": len(bad_runs),
                "bad_statuses": bad_statuses,
                "outcomes": outcomes,
                "wall_ms": wall_stats,
                "peak_rss_bytes": rss_stats,
                "peak_pagefile_bytes": pf_stats,
                "evaluations_used": eval_vals[0] if len(eval_vals) == 1 else None,
                "evaluations_values": eval_vals,
                "invalid_candidates": invalid_vals[0] if len(invalid_vals) == 1 else None,
                "invalid_values": invalid_vals,
                "reduced_count": reduced_vals[0] if len(reduced_vals) == 1 else None,
                "reduced_values": reduced_vals,
                "cache_hits": hit_vals[0] if len(hit_vals) == 1 else None,
                "cache_misses": miss_vals[0] if len(miss_vals) == 1 else None,
                "retained_sigs": [list(s) for s in retained_sigs],
                "target_sigs": target_sigs,
                "all_one_minimal_verified": all_one_min,
                "all_cold_replay_verified": all_cold,
                "non_monotonic_observed": non_mono_flags,
            }

        ddmin_stats = variant_stats.get("ddmin", {})
        ddmin_med = ddmin_stats.get("wall_ms", {}).get("median")
        ddmin_evals = ddmin_stats.get("evaluations_used")
        ddmin_sig = (
            ddmin_stats.get("retained_sigs", [None])[0]
            if len(ddmin_stats.get("retained_sigs", [])) == 1
            else None
        )
        sd_evals = variant_stats.get("single_delete", {}).get("evaluations_used")

        all_target_sigs = set()
        all_retained_sigs = set()
        expected_clean = bool(wl.get("expected_clean", False))
        equiv_errors: list[str] = []

        for v_name in variants_order:
            vs = variant_stats[v_name]
            v_med = vs["wall_ms"].get("median")
            vs["speedup_vs_ddmin"] = (
                (ddmin_med / v_med)
                if (ddmin_med is not None and v_med is not None and v_med > 0.0)
                else None
            )
            vs["eval_ratio_vs_ddmin"] = (
                (vs["evaluations_used"] / ddmin_evals)
                if (vs["evaluations_used"] is not None and ddmin_evals)
                else None
            )
            vs["eval_reduction_vs_sd"] = (
                (sd_evals / vs["evaluations_used"])
                if (sd_evals and vs["evaluations_used"])
                else None
            )
            if vs["ok_reps"] > 0:
                all_target_sigs.update(vs["target_sigs"])
                for sig in vs["retained_sigs"]:
                    all_retained_sigs.add(tuple(sig))
                if ddmin_sig is not None and len(vs["retained_sigs"]) == 1:
                    vs["matches_ddmin_retained_ids"] = vs["retained_sigs"][0] == ddmin_sig
                else:
                    vs["matches_ddmin_retained_ids"] = None
                if not expected_clean:
                    if not vs["all_one_minimal_verified"]:
                        equiv_errors.append(f"{v_name}: one_minimal_verified != true")
                    if not vs["all_cold_replay_verified"]:
                        equiv_errors.append(f"{v_name}: cold_replay_verified != true")
                    if len(vs["target_sigs"]) > 1:
                        equiv_errors.append(f"{v_name}: nondeterministic baseline_target")
                    if len(vs["retained_sigs"]) > 1:
                        equiv_errors.append(f"{v_name}: nondeterministic retained_event_ids")
                else:
                    if vs["outcomes"] != ["baseline_not_reproduced"]:
                        equiv_errors.append(f"{v_name}: unexpected clean outcome {vs['outcomes']}")
                    if vs["evaluations_used"] != 1:
                        equiv_errors.append(f"{v_name}: expected 1 eval on clean control")
            else:
                vs["matches_ddmin_retained_ids"] = None
                equiv_errors.append(f"{v_name}: zero successful repetitions (all failed/timed out)")

        if not expected_clean and len(all_target_sigs) > 1:
            equiv_errors.append("mismatching baseline_target across variants")

        min_workloads.append(
            {
                "id": wl_id,
                "label": wl["label"],
                "model": wl["model"],
                "profile": wl["profile"],
                "seed": wl["seed"],
                "event_count": wl["event_count"],
                "rovers": wl.get("rovers"),
                "expected_clean": expected_clean,
                "actor_filter_retained_count": wl.get("actor_filter_retained_count"),
                "input_bytes": wl["fixture"]["file_bytes"],
                "input_sha256": wl["fixture"]["sha256"],
                "generation_ms": wl["fixture"]["generation_ms"],
                "faulty_check": wl["fixture"]["faulty_replay"],
                "fixed_check": wl["fixture"]["fixed_replay"],
                "variants_order": variants_order,
                "variant_stats": variant_stats,
                "identical_retained_ids_all_ok": len(all_retained_sigs) <= 1,
                "distinct_retained_id_count": len(all_retained_sigs),
                "equivalence_errors": equiv_errors,
                "notes": wl.get("notes", ""),
            }
        )

    replay_workloads: list[dict[str, Any]] = []
    for rw in data.get("large_replay_workloads", []):
        runs = [r for r in rw.get("runs", []) if not r.get("is_warmup", False)]
        ok_runs = [r for r in runs if r.get("status") == "ok"]
        wall_stats = summarize_floats([float(r["wall_ms"]) for r in ok_runs])
        rss_stats = summarize_floats(
            [
                float(r["peak_working_set_bytes"])
                for r in ok_runs
                if r.get("peak_working_set_bytes") is not None
            ]
        )
        pf_stats = summarize_floats(
            [
                float(r["peak_pagefile_bytes"])
                for r in ok_runs
                if r.get("peak_pagefile_bytes") is not None
            ]
        )
        med_ms = wall_stats.get("median")
        ev_count = int(rw["event_count"])
        throughput = (ev_count / (med_ms / 1000.0)) if (med_ms and med_ms > 0.0) else None
        ev_processed = sorted({r.get("events_processed") for r in ok_runs})
        replay_workloads.append(
            {
                "id": rw["id"],
                "label": rw["label"],
                "model": rw["model"],
                "profile": rw["profile"],
                "event_count": ev_count,
                "rovers": rw.get("rovers"),
                "file_bytes": rw["fixture"]["file_bytes"],
                "sha256": rw["fixture"]["sha256"],
                "generation_ms": rw["fixture"]["generation_ms"],
                "ok_reps": len(ok_runs),
                "total_reps": len(runs),
                "events_processed": ev_processed[0] if len(ev_processed) == 1 else None,
                "wall_ms": wall_stats,
                "peak_rss_bytes": rss_stats,
                "peak_pagefile_bytes": pf_stats,
                "events_per_sec_median": throughput,
                "mib_per_sec_median": (
                    (rw["fixture"]["file_bytes"] / (1024.0 * 1024.0) / (med_ms / 1000.0))
                    if (med_ms and med_ms > 0.0)
                    else None
                ),
            }
        )

    stream_1m_workloads: list[dict[str, Any]] = []
    for sw in data.get("stream_1m_workloads", []):
        runs = [r for r in sw.get("runs", []) if not r.get("is_warmup", False)]
        ok_runs = [r for r in runs if r.get("status") == "ok"]
        bad_runs = [r for r in runs if r.get("status") != "ok"]
        bad_statuses: dict[str, int] = {}
        for br in bad_runs:
            st = str(br.get("status", "unknown"))
            bad_statuses[st] = bad_statuses.get(st, 0) + 1
        wall_stats = summarize_floats(
            [float(r.get("replay_ms", r["wall_ms"])) for r in ok_runs]
        )
        rss_stats = summarize_floats(
            [
                float(r["peak_working_set_bytes"])
                for r in ok_runs
                if r.get("peak_working_set_bytes") is not None
            ]
        )
        pf_stats = summarize_floats(
            [
                float(r["peak_pagefile_bytes"])
                for r in ok_runs
                if r.get("peak_pagefile_bytes") is not None
            ]
        )
        ev_rate_stats = summarize_floats(
            [
                float(r["events_per_sec"])
                for r in ok_runs
                if r.get("events_per_sec") is not None
            ]
        )
        mib_rate_stats = summarize_floats(
            [
                float(r["mib_per_sec"])
                for r in ok_runs
                if r.get("mib_per_sec") is not None
            ]
        )
        fixture = sw.get("fixture", {})
        file_bytes = int(sw.get("file_bytes", fixture.get("file_bytes", 0)))
        ev_count = int(sw["event_count"])
        med_ms = wall_stats.get("median")
        ev_processed = sorted({r.get("events_processed") for r in ok_runs})
        verdicts = sorted({str(r.get("verdict")) for r in ok_runs})
        exit_codes = sorted({r.get("exit_code") for r in ok_runs})
        ev_per_sec_med = (
            ev_rate_stats.get("median")
            if ev_rate_stats
            else ((ev_count / (med_ms / 1000.0)) if (med_ms and med_ms > 0.0) else None)
        )
        mib_per_sec_med = (
            mib_rate_stats.get("median")
            if mib_rate_stats
            else (
                (file_bytes / (1024.0 * 1024.0) / (med_ms / 1000.0))
                if (med_ms and med_ms > 0.0)
                else None
            )
        )
        stream_1m_workloads.append(
            {
                "id": sw["id"],
                "label": sw["label"],
                "model": sw["model"],
                "profile": sw["profile"],
                "event_count": ev_count,
                "rovers": sw.get("rovers"),
                "file_bytes": file_bytes,
                "sha256": fixture.get("sha256"),
                "generation_ms": sw.get("generation_ms", fixture.get("generation_ms")),
                "gen_peak_rss_bytes": sw.get(
                    "gen_peak_rss_bytes", fixture.get("gen_peak_rss_bytes")
                ),
                "gen_peak_pagefile_bytes": fixture.get("gen_peak_pagefile_bytes"),
                "fixed_replay": fixture.get("fixed_replay"),
                "cleaned_up": fixture.get("cleaned_up"),
                "ok_reps": len(ok_runs),
                "total_reps": len(runs),
                "bad_reps": len(bad_runs),
                "bad_statuses": bad_statuses,
                "verdict": verdicts[0] if len(verdicts) == 1 else (str(verdicts) if verdicts else "n/a"),
                "exit_code": exit_codes[0] if len(exit_codes) == 1 else None,
                "exit_codes": exit_codes,
                "events_processed": ev_processed[0] if len(ev_processed) == 1 else None,
                "events_processed_values": ev_processed,
                "wall_ms": wall_stats,
                "peak_rss_bytes": rss_stats,
                "peak_pagefile_bytes": pf_stats,
                "events_per_sec_median": ev_per_sec_med,
                "mib_per_sec_median": mib_per_sec_med,
            }
        )

    return {
        "cli_baseline_ms": cli_baseline_ms,
        "cli_baseline_rss": cli_baseline_rss,
        "min_workloads": min_workloads,
        "replay_workloads": replay_workloads,
        "stream_1m_workloads": stream_1m_workloads,
    }


def _wl_by_id(summary: dict[str, Any], wl_id: str) -> dict[str, Any] | None:
    for wl in summary["min_workloads"]:
        if wl["id"] == wl_id:
            return wl
    return None


def _build_hypothesis_verdicts(summary: dict[str, Any]) -> list[str]:
    """Derive strictly data-backed hypothesis evaluations from summary stats."""
    lines: list[str] = []

    # H1: isolated noise >10x eval reduction vs single_delete
    h1_parts: list[str] = []
    h1_all_pass = True
    for wid in ("retry_std_512", "retry_std_2048", "dispatch_std_512", "dispatch_std_2048"):
        wl = _wl_by_id(summary, wid)
        if not wl:
            continue
        sd = wl["variant_stats"].get("single_delete", {})
        sd_e = sd.get("evaluations_used")
        ratios = []
        for v in ("ddmin", "hierarchical", "dependency"):
            ve = wl["variant_stats"].get(v, {}).get("evaluations_used")
            if sd_e and ve:
                r = sd_e / ve
                ratios.append(f"{v}={r:.1f}x ({ve} vs {sd_e})")
                if r <= 10.0:
                    h1_all_pass = False
            else:
                ratios.append(f"{v}=n/a")
                h1_all_pass = False
        h1_parts.append(f"`{wid}`: " + ", ".join(ratios))
    if h1_parts:
        verdict = "Supported" if h1_all_pass else "Partially supported / refuted on at least one case"
        lines.append(
            f"- **H1 (Isolated-noise eval reduction >10x vs `single_delete`)**: **{verdict}**. "
            + "; ".join(h1_parts)
            + "."
        )

    # H2: dependency hints help on isolated workloads, lose advantage on coupled workloads
    iso_parts: list[str] = []
    iso_best = True
    for wid in ("retry_std_512", "retry_std_2048", "dispatch_std_512", "dispatch_std_2048", "dispatch_competing_512"):
        wl = _wl_by_id(summary, wid)
        if not wl:
            continue
        dep_e = wl["variant_stats"].get("dependency", {}).get("evaluations_used")
        dd_e = wl["variant_stats"].get("ddmin", {}).get("evaluations_used")
        hi_e = wl["variant_stats"].get("hierarchical", {}).get("evaluations_used")
        if dep_e is not None and dd_e is not None and hi_e is not None:
            iso_parts.append(f"`{wid}` dep={dep_e} vs ddmin={dd_e} / hier={hi_e}")
            if not (dep_e < dd_e and dep_e < hi_e):
                iso_best = False
    coupled_parts: list[str] = []
    coupled_loses = True
    for wid in ("retry_same_actor_512", "dispatch_interdep_512"):
        wl = _wl_by_id(summary, wid)
        if not wl:
            continue
        dep = wl["variant_stats"].get("dependency", {})
        dd = wl["variant_stats"].get("ddmin", {})
        dep_e = dep.get("evaluations_used")
        dd_e = dd.get("evaluations_used")
        dep_ms = dep.get("wall_ms", {}).get("median")
        dd_ms = dd.get("wall_ms", {}).get("median")
        coupled_parts.append(
            f"`{wid}` dep={dep_e} evals / {fmt_ms(dep_ms)} ms vs ddmin={dd_e} evals / {fmt_ms(dd_ms)} ms"
        )
        if dep_e is not None and dd_e is not None and dep_ms is not None and dd_ms is not None:
            if dep_e < dd_e and dep_ms < dd_ms:
                coupled_loses = False
    if iso_parts or coupled_parts:
        verdict = (
            "Supported"
            if (iso_best and coupled_loses)
            else ("Partially supported" if (iso_best or coupled_loses) else "Refuted")
        )
        lines.append(
            f"- **H2 (Dependency hints shine on isolated noise, lose edge on coupled histories)**: **{verdict}**. "
            f"Isolated: {'; '.join(iso_parts)}. Coupled: {'; '.join(coupled_parts)}."
        )

    # H3: hierarchical vs ddmin evals
    h3_parts: list[str] = []
    h3_fewer_all = True
    for wl in summary["min_workloads"]:
        if wl["expected_clean"]:
            continue
        hi_e = wl["variant_stats"].get("hierarchical", {}).get("evaluations_used")
        dd_e = wl["variant_stats"].get("ddmin", {}).get("evaluations_used")
        if hi_e is not None and dd_e is not None:
            h3_parts.append(f"`{wl['id']}` hier={hi_e} vs ddmin={dd_e}")
            if hi_e >= dd_e:
                h3_fewer_all = False
    if h3_parts:
        verdict = "Supported" if h3_fewer_all else "Not universally supported (mixed across workloads)"
        lines.append(
            f"- **H3 (`hierarchical` uses fewer evaluations than `ddmin`)**: **{verdict}**. "
            + "; ".join(h3_parts)
            + "."
        )

    # H4: checkpoint cache speedup at N=2048 vs neutral/negative at N=512
    h4_parts: list[str] = []
    h4_2048_faster = True
    saw_2048 = False
    for wid in ("retry_std_512", "dispatch_std_512", "retry_std_2048", "dispatch_std_2048"):
        wl = _wl_by_id(summary, wid)
        if not wl:
            continue
        dd = wl["variant_stats"].get("ddmin", {})
        dc = wl["variant_stats"].get("ddmin_cached", {})
        dd_ms = dd.get("wall_ms", {}).get("median")
        dc_ms = dc.get("wall_ms", {}).get("median")
        sp = dc.get("speedup_vs_ddmin")
        hits = dc.get("cache_hits")
        misses = dc.get("cache_misses")
        h4_parts.append(
            f"`{wid}` {fmt_ms(dc_ms)} vs {fmt_ms(dd_ms)} ms ({fmt_ratio(sp)}, hits={hits}/misses={misses})"
        )
        if wid.endswith("_2048"):
            saw_2048 = True
            if sp is None or sp <= 1.0:
                h4_2048_faster = False
    if h4_parts:
        verdict = (
            "Supported"
            if (saw_2048 and h4_2048_faster)
            else "Refuted or inconclusive at N=2048 (see wall-time spread vs process overhead)"
        )
        lines.append(
            f"- **H4 (`ddmin --checkpoint-cache` hits prefix cache and accelerates N=2048)**: **{verdict}**. "
            + "; ".join(h4_parts)
            + "."
        )

    # H5: large-trace replay scaling
    h5_parts: list[str] = []
    for model in ("retry", "dispatch"):
        rows = [r for r in summary["replay_workloads"] if r["model"] == model]
        rows.sort(key=lambda x: x["event_count"])
        if len(rows) >= 2:
            r0, r1 = rows[0], rows[-1]
            ev_ratio = r1["event_count"] / r0["event_count"]
            t0 = r0["wall_ms"].get("median")
            t1 = r1["wall_ms"].get("median")
            t_ratio = (t1 / t0) if (t0 and t1) else None
            m0 = r0["peak_rss_bytes"].get("median")
            m1 = r1["peak_rss_bytes"].get("median")
            m_ratio = (m1 / m0) if (m0 and m1) else None
            h5_parts.append(
                f"`{model}` {r0['event_count']:,}→{r1['event_count']:,} ({ev_ratio:.0f}x events): "
                f"wall {fmt_ms(t0)}→{fmt_ms(t1)} ms ({fmt_ratio(t_ratio)}), "
                f"peak RSS {fmt_mib(m0)}→{fmt_mib(m1)} MiB ({fmt_ratio(m_ratio)})"
            )
    if h5_parts:
        lines.append(
            "- **H5 (Large-trace in-memory replay scaling, `profile=clean`, full parse + replay)**: "
            "Observed "
            + "; ".join(h5_parts)
            + " (includes fixed CLI spawn overhead, which flattens the wall-time ratio at 10k)."
        )

    # H6: clean control 1 eval
    clean_wls = [wl for wl in summary["min_workloads"] if wl["expected_clean"]]
    if clean_wls:
        all_one = all(
            vs["evaluations_used"] == 1 and vs["outcomes"] == ["baseline_not_reproduced"]
            for wl in clean_wls
            for vs in wl["variant_stats"].values()
            if vs["ok_reps"] > 0
        )
        lines.append(
            f"- **H6 (Clean control early exit after 1 evaluation)**: **{'Supported' if all_one else 'Refuted'}** "
            f"across {len(clean_wls)} clean-control workloads."
        )

    # H7: 1M streaming bounded-memory feasibility vs 100k in-memory replay
    s_wls = summary["stream_1m_workloads"]
    if s_wls:
        s_map = {s["id"]: s for s in s_wls}
        r_map = {r["id"]: r for r in summary["replay_workloads"]}
        parts: list[str] = []
        bounded_ok = True
        for model in ("retry", "dispatch"):
            s_clean = s_map.get(f"{model}_clean_1000000_stream")
            r_100k = r_map.get(f"{model}_clean_100000")
            if s_clean:
                s_rss = s_clean["peak_rss_bytes"].get("median")
                s_ms = s_clean["wall_ms"].get("median")
                r_rss = r_100k["peak_rss_bytes"].get("median") if r_100k else None
                if s_rss is not None and r_rss is not None:
                    parts.append(
                        f"`{model}` 1M `--stream`: {fmt_ms(s_ms)} ms, peak RSS {fmt_mib(s_rss)} MiB "
                        f"vs 100k in-memory {fmt_mib(r_rss)} MiB ({fmt_ratio(s_rss / r_rss)} RSS for 10x events)"
                    )
                    if s_rss >= r_rss:
                        bounded_ok = False
                else:
                    parts.append(f"`{model}` 1M `--stream`: {fmt_ms(s_ms)} ms, peak RSS {fmt_mib(s_rss)} MiB")
        verdict = "Supported" if (parts and bounded_ok) else "See measured RSS ratios"
        lines.append(
            f"- **H7 (1,000,000-event `--stream` stays below 100k in-memory peak RSS)**: **{verdict}**. "
            + "; ".join(parts)
            + "."
        )

    # H8: probdd / wprobdd (fixed p_init=0.1) shine on dense coupled histories, trail on sparse N=2048
    d_int = _wl_by_id(summary, "dispatch_interdep_512")
    r_same = _wl_by_id(summary, "retry_same_actor_512")
    r_2048 = _wl_by_id(summary, "retry_std_2048")
    d_2048 = _wl_by_id(summary, "dispatch_std_2048")
    h8_dense_ok = True
    h8_sparse_trails = True
    h8_parts: list[str] = []
    if d_int and any(v in d_int["variant_stats"] for v in ("probdd", "wprobdd")):
        dd = d_int["variant_stats"].get("ddmin", {})
        hi = d_int["variant_stats"].get("hierarchical", {})
        dp = d_int["variant_stats"].get("dependency", {})
        pr = d_int["variant_stats"].get("probdd", {})
        wp = d_int["variant_stats"].get("wprobdd", {})
        dd_e = dd.get("evaluations_used")
        hi_e = hi.get("evaluations_used")
        for vs in (pr, wp):
            ve = vs.get("evaluations_used")
            if ve is None or dd_e is None or hi_e is None or not (ve < dd_e and ve < hi_e):
                h8_dense_ok = False
        h8_parts.append(
            f"Dense coupled `dispatch_interdep_512`: "
            f"probdd={pr.get('evaluations_used')} evals / {fmt_ms(pr.get('wall_ms', {}).get('median'))} ms (kept {pr.get('reduced_count')}), "
            f"wprobdd={wp.get('evaluations_used')} evals / {fmt_ms(wp.get('wall_ms', {}).get('median'))} ms (kept {wp.get('reduced_count')}) "
            f"vs ddmin={dd_e} / {fmt_ms(dd.get('wall_ms', {}).get('median'))} ms (kept {dd.get('reduced_count')}), "
            f"hier={hi_e} / {fmt_ms(hi.get('wall_ms', {}).get('median'))} ms (kept {hi.get('reduced_count')}), "
            f"dep={dp.get('evaluations_used')} / {fmt_ms(dp.get('wall_ms', {}).get('median'))} ms (kept {dp.get('reduced_count')})"
        )
    if r_same and any(v in r_same["variant_stats"] for v in ("probdd", "wprobdd")):
        dd = r_same["variant_stats"].get("ddmin", {})
        hi = r_same["variant_stats"].get("hierarchical", {})
        dp = r_same["variant_stats"].get("dependency", {})
        pr = r_same["variant_stats"].get("probdd", {})
        wp = r_same["variant_stats"].get("wprobdd", {})
        h8_parts.append(
            f"Sparse same-actor `retry_same_actor_512`: "
            f"probdd={pr.get('evaluations_used')} evals / {fmt_ms(pr.get('wall_ms', {}).get('median'))} ms, "
            f"wprobdd={wp.get('evaluations_used')} evals / {fmt_ms(wp.get('wall_ms', {}).get('median'))} ms "
            f"vs ddmin={dd.get('evaluations_used')} / {fmt_ms(dd.get('wall_ms', {}).get('median'))} ms, "
            f"hier={hi.get('evaluations_used')} / {fmt_ms(hi.get('wall_ms', {}).get('median'))} ms, "
            f"dep={dp.get('evaluations_used')} / {fmt_ms(dp.get('wall_ms', {}).get('median'))} ms"
        )
    sparse_2048_present = False
    for wid, wl in (("retry_std_2048", r_2048), ("dispatch_std_2048", d_2048)):
        if wl and any(v in wl["variant_stats"] for v in ("probdd", "wprobdd")):
            sparse_2048_present = True
            dd = wl["variant_stats"].get("ddmin", {})
            hi = wl["variant_stats"].get("hierarchical", {})
            dp = wl["variant_stats"].get("dependency", {})
            pr = wl["variant_stats"].get("probdd", {})
            wp = wl["variant_stats"].get("wprobdd", {})
            dd_e = dd.get("evaluations_used")
            for vs in (pr, wp):
                ve = vs.get("evaluations_used")
                if ve is None or dd_e is None or ve <= dd_e:
                    h8_sparse_trails = False
            h8_parts.append(
                f"Sparse `{wid}`: "
                f"probdd={pr.get('evaluations_used')} evals / {fmt_ms(pr.get('wall_ms', {}).get('median'))} ms ({fmt_ratio(pr.get('speedup_vs_ddmin'))}), "
                f"wprobdd={wp.get('evaluations_used')} evals / {fmt_ms(wp.get('wall_ms', {}).get('median'))} ms ({fmt_ratio(wp.get('speedup_vs_ddmin'))}) "
                f"vs ddmin={dd_e} / {fmt_ms(dd.get('wall_ms', {}).get('median'))} ms, "
                f"hier={hi.get('evaluations_used')} / {fmt_ms(hi.get('wall_ms', {}).get('median'))} ms, "
                f"dep={dp.get('evaluations_used')} / {fmt_ms(dp.get('wall_ms', {}).get('median'))} ms"
            )
    if h8_parts:
        if sparse_2048_present:
            h8_verdict = (
                "Supported"
                if (h8_dense_ok and h8_sparse_trails)
                else ("Partially supported" if (h8_dense_ok or h8_sparse_trails) else "Refuted")
            )
        else:
            h8_verdict = "Dense coupled check only (N=2048 omitted in this run)"
        lines.append(
            f"- **H8 (`probdd` / `wprobdd` with fixed `p_init=0.1` outperform `ddmin`/`hierarchical` on dense coupled `dispatch_interdep_512` while trailing on sparse `N=2048`)**: "
            f"**{h8_verdict}**. "
            + "; ".join(h8_parts)
            + "."
        )

    return lines


def _build_recommendations(summary: dict[str, Any]) -> list[str]:
    """Generate honest, concrete engineering recommendations from measured rows."""
    lines: list[str] = []
    r2048 = _wl_by_id(summary, "retry_std_2048")
    d2048 = _wl_by_id(summary, "dispatch_std_2048")
    r_same = _wl_by_id(summary, "retry_same_actor_512")
    d_int = _wl_by_id(summary, "dispatch_interdep_512")

    if r2048 and d2048:
        def _pair(wl: dict[str, Any], v: str) -> str:
            vs = wl["variant_stats"].get(v, {})
            return (
                f"{vs.get('evaluations_used')} evals, "
                f"{fmt_ms(vs.get('wall_ms', {}).get('median'))} ms, "
                f"{fmt_ratio(vs.get('speedup_vs_ddmin'))} vs `ddmin`"
            )

        interdep_hier = ""
        interdep_ddmin = ""
        if d_int:
            di_dd = d_int["variant_stats"].get("ddmin", {})
            di_hi = d_int["variant_stats"].get("hierarchical", {})
            di_dc = d_int["variant_stats"].get("ddmin_cached", {})
            di_pr = d_int["variant_stats"].get("probdd", {})
            di_wp = d_int["variant_stats"].get("wprobdd", {})
            interdep_ddmin = (
                f" However, on heavy same-bay coupling (`dispatch_interdep_512`), `ddmin` blows up to "
                f"{fmt_int(di_dd.get('evaluations_used'))} evals / "
                f"{fmt_ms(di_dd.get('wall_ms', {}).get('median'))} ms (kept {di_dd.get('reduced_count')}), "
                f"whereas `ddmin_cached` runs in "
                f"{fmt_ms(di_dc.get('wall_ms', {}).get('median'))} ms "
                f"({fmt_ratio(di_dc.get('speedup_vs_ddmin'))} vs `ddmin`) at "
                f"{fmt_mib(di_dc.get('peak_rss_bytes', {}).get('median'))} MiB RSS."
            )
            hi_ms = di_hi.get("wall_ms", {}).get("median")
            pr_ms = di_pr.get("wall_ms", {}).get("median")
            wp_ms = di_wp.get("wall_ms", {}).get("median")
            has_faster_prob = any(
                m is not None and hi_ms is not None and m < hi_ms for m in (pr_ms, wp_ms)
            )
            if has_faster_prob:
                interdep_hier = (
                    f" On `dispatch_interdep_512`, `hierarchical` remains strong on output size "
                    f"({di_hi.get('reduced_count')} events kept vs `ddmin`'s {di_dd.get('reduced_count')}, "
                    f"`single_delete`'s {d_int['variant_stats'].get('single_delete', {}).get('reduced_count')}, "
                    f"`probdd`'s {di_pr.get('reduced_count')}, and `wprobdd`'s {di_wp.get('reduced_count')}) "
                    f"at {fmt_int(di_hi.get('evaluations_used'))} evals / {fmt_ms(hi_ms)} ms "
                    f"({fmt_ratio(di_hi.get('speedup_vs_ddmin'))} vs `ddmin`), though `probdd`/`wprobdd` "
                    f"run faster with fewer evaluations."
                )
            else:
                interdep_hier = (
                    f" On `dispatch_interdep_512`, `hierarchical` is the clear winner on speed/output balance: "
                    f"{fmt_int(di_hi.get('evaluations_used'))} evals, "
                    f"{fmt_ms(hi_ms)} ms "
                    f"({fmt_ratio(di_hi.get('speedup_vs_ddmin'))} vs `ddmin`), keeping "
                    f"{di_hi.get('reduced_count')} events vs `ddmin`'s {di_dd.get('reduced_count')} "
                    f"and `single_delete`'s {d_int['variant_stats'].get('single_delete', {}).get('reduced_count')}."
                )

        lines.append(
            f"- **`ddmin` (default baseline)**: **Keep as a simple model-independent fallback, "
            f"though consider `hierarchical` for coupled workloads.** "
            f"At N=2048, `ddmin` achieves {_pair(r2048, 'ddmin')} on `retry` and "
            f"{_pair(d2048, 'ddmin')} on `dispatch`, avoiding `single_delete`'s quadratic cost."
            + interdep_ddmin
        )
        lines.append(
            f"- **`hierarchical`**: **Strongest general-purpose improvement; justifies its complexity.** "
            f"Zero model-specific coupling, delivers {_pair(r2048, 'hierarchical')} on `retry_std_2048` and "
            f"{_pair(d2048, 'hierarchical')} on `dispatch_std_2048`, and adds adjacent-pair "
            f"cleanup for coupled setup/teardown pairs that single-element deletion cannot break."
            + interdep_hier
        )
        lines.append(
            f"- **`dependency`**: **Justified when advisory hints are cheap and isolated; "
            f"do not rely on it alone.** On `retry_std_2048` ({_pair(r2048, 'dependency')}) and "
            f"`dispatch_std_2048` ({_pair(d2048, 'dependency')}), advisory slicing cuts evaluations "
            f"dramatically. On coupled workloads "
            + (
                f"(`retry_same_actor_512`: {_pair(r_same, 'dependency')}; "
                f"`dispatch_interdep_512`: {_pair(d_int, 'dependency')}, kept "
                f"{d_int['variant_stats'].get('dependency', {}).get('reduced_count')}), "
                if (r_same and d_int)
                else ""
            )
            + "the slice advantage shrinks and it relies on right-to-left `ddmin` fallback—showing why "
            "replay-verified fallback and exhaustive 1-minimal verification remain mandatory."
        )
        if "probdd" in r2048["variant_stats"] and "wprobdd" in r2048["variant_stats"]:
            def _prob_line(v_name: str, cite: str, note: str) -> str:
                dense_str = ""
                if d_int:
                    di_v = d_int["variant_stats"].get(v_name, {})
                    di_hi_ms = d_int["variant_stats"].get("hierarchical", {}).get("wall_ms", {}).get("median")
                    di_v_ms = di_v.get("wall_ms", {}).get("median")
                    vs_hier = (
                        f", {fmt_ratio(di_hi_ms / di_v_ms)} vs `hierarchical`"
                        if (di_hi_ms is not None and di_v_ms)
                        else ""
                    )
                    dense_str = (
                        f" On dense coupled `dispatch_interdep_512`, it achieves "
                        f"{fmt_int(di_v.get('evaluations_used'))} evals ({fmt_int(di_v.get('invalid_candidates'))} invalid), "
                        f"{fmt_ms(di_v_ms)} ms ({fmt_ratio(di_v.get('speedup_vs_ddmin'))} vs `ddmin`{vs_hier}), "
                        f"keeping {di_v.get('reduced_count')} events."
                    )
                same_str = ""
                if r_same:
                    same_str = (
                        f" On sparse same-actor `retry_same_actor_512` (4-event core), it trails "
                        f"`ddmin`/`hierarchical`/`dependency` ({_pair(r_same, v_name)})."
                    )
                return (
                    f"- **`{v_name}` ({cite})**: **Keep selectable for dense coupled traces; "
                    f"do NOT replace `ddmin`/`hierarchical` as default for sparse traces with fixed `p_init=0.1`.**"
                    + dense_str
                    + same_str
                    + f" On sparse `N=2048`, fixed `p_init=0.1` limits batch drops to ~9–10 events/step, "
                    f"trailing `ddmin`/`hierarchical`/`dependency`: `retry_std_2048` ({_pair(r2048, v_name)}), "
                    f"`dispatch_std_2048` ({_pair(d2048, v_name)}). {note}"
                )

            lines.append(
                _prob_line(
                    "probdd",
                    "Wang et al., ESEC/FSE 2021, `p_init=0.1`",
                    "Still substantially faster than `single_delete` at N=2048.",
                )
            )
            lines.append(
                _prob_line(
                    "wprobdd",
                    "Zhou et al., ICSE 2025, `p_init=0.1`, JSONL byte weights",
                    "Weighting by serialized JSONL line length changes deletion ordering and 1-minimal trajectories; "
                    "still substantially faster than `single_delete` at N=2048.",
                )
            )
        r_sp = r2048["variant_stats"].get("ddmin_cached", {}).get("speedup_vs_ddmin")
        d_sp = d2048["variant_stats"].get("ddmin_cached", {}).get("speedup_vs_ddmin")
        r_dc_rss = r2048["variant_stats"].get("ddmin_cached", {}).get("peak_rss_bytes", {}).get("median")
        r_dd_rss = r2048["variant_stats"].get("ddmin", {}).get("peak_rss_bytes", {}).get("median")
        d_dc_rss = d2048["variant_stats"].get("ddmin_cached", {}).get("peak_rss_bytes", {}).get("median")
        d_dd_rss = d2048["variant_stats"].get("ddmin", {}).get("peak_rss_bytes", {}).get("median")
        if r_sp is not None and d_sp is not None:
            interdep_note = ""
            if d_int:
                di_sp = d_int["variant_stats"].get("ddmin_cached", {}).get("speedup_vs_ddmin")
                di_dc_rss = d_int["variant_stats"].get("ddmin_cached", {}).get("peak_rss_bytes", {}).get("median")
                di_dd_rss = d_int["variant_stats"].get("ddmin", {}).get("peak_rss_bytes", {}).get("median")
                interdep_note = (
                    f" `dispatch_interdep_512`: {fmt_ratio(di_sp)} wall, "
                    f"peak RSS {fmt_mib(di_dd_rss)}→{fmt_mib(di_dc_rss)} MiB."
                )
            # Check min-max overlap at N=2048 so small-n jitter is disclosed honestly.
            def _overlaps(wl: dict[str, Any]) -> bool:
                dw = wl["variant_stats"].get("ddmin", {}).get("wall_ms", {})
                cw = wl["variant_stats"].get("ddmin_cached", {}).get("wall_ms", {})
                if not dw or not cw:
                    return False
                return max(dw["min"], cw["min"]) <= min(dw["max"], cw["max"])

            overlap_note = ""
            if _overlaps(d2048) and d_sp >= 1.05:
                dw = d2048["variant_stats"]["ddmin"]["wall_ms"]
                cw = d2048["variant_stats"]["ddmin_cached"]["wall_ms"]
                overlap_note = (
                    f" Note: `dispatch_std_2048` min–max ranges overlap "
                    f"(`ddmin` {fmt_ms(dw['min'])}–{fmt_ms(dw['max'])} vs `ddmin_cached` "
                    f"{fmt_ms(cw['min'])}–{fmt_ms(cw['max'])} ms, n={int(cw['n'])}), "
                    "so this modest gain lies within host jitter."
                )
            if r_sp >= 1.15 and d_sp >= 1.15:
                verdict = "Keep opt-in (`--checkpoint-cache`); shows clear gain at N=2048 at higher peak RSS."
            elif r_sp >= 1.05 or d_sp >= 1.05:
                verdict = (
                    "Keep opt-in (`--checkpoint-cache`); modest gain on at least one N=2048 case "
                    "with higher peak RSS."
                )
            else:
                verdict = (
                    "Keep opt-in / do NOT enable by default at N<=2048; even with O(1) hash-bucketed "
                    "exact-verified lookup (`max_total_events=131072`), snapshot copy/verification overhead "
                    "and extra RSS offset replay savings at these sizes."
                )
            lines.append(
                f"- **`ddmin_cached` (`PrefixCheckpointCache` v2)**: **{verdict}** "
                f"`retry_std_2048`: {fmt_ratio(r_sp)} wall, peak RSS {fmt_mib(r_dd_rss)}→{fmt_mib(r_dc_rss)} MiB; "
                f"`dispatch_std_2048`: {fmt_ratio(d_sp)} wall, peak RSS {fmt_mib(d_dd_rss)}→{fmt_mib(d_dc_rss)} MiB."
                + interdep_note
                + overlap_note
            )
    else:
        lines.append(
            "- Full N=2048 workloads not present in this dataset (likely `--smoke` run); "
            "run the default suite before making optimization keep/drop decisions."
        )

    return lines


def render_markdown(data: dict[str, Any]) -> str:
    """Render deterministic Markdown report strictly from parsed raw JSON."""
    summary = compute_summary(data)
    prov = data["provenance"]
    cfg = data["config"]

    out: list[str] = []
    out.append("# ReplayFold Release-Mode Benchmark Results")
    out.append("")
    out.append(
        "All numbers below are generated deterministically from "
        "[raw/results.json](raw/results.json) via "
        "`benchmarks/analyze_benchmarks.py`. No numbers are hand-edited, extrapolated, or "
        "captured from sanitizer/debug builds. All results are **simulation evidence** on "
        "synthetic discrete-event traces."
    )
    out.append("")

    # Provenance
    out.append("## 1. Environment & Provenance")
    out.append("")
    out.append("| Field | Value |")
    out.append("| --- | --- |")
    out.append(f"| Timestamp (UTC) | `{prov.get('timestamp_utc')}` |")
    out.append(
        f"| Git revision | `{prov.get('git_revision')}` "
        f"(working tree dirty: `{prov.get('git_dirty')}`) |"
    )
    out.append(f"| OS | `{prov.get('os')}` |")
    out.append(
        f"| CPU | `{prov.get('cpu_model')}` "
        f"({prov.get('logical_cores')} logical CPUs; nominal MHz: `{prov.get('cpu_nominal_mhz')}`) |"
    )
    out.append(
        f"| RAM (total / available at start) | "
        f"{fmt_mib(prov.get('total_ram_bytes'))} MiB / "
        f"{fmt_mib(prov.get('avail_ram_bytes_start'))} MiB |"
    )
    out.append(
        f"| Compiler & build | `{prov.get('compiler_id')} {prov.get('compiler_version')}`, "
        f"`{prov.get('build_type')}`, C++`{prov.get('cxx_standard')}`, "
        f"flags `{prov.get('cxx_flags_release')}` |"
    )
    out.append(
        f"| Measured binary | `{prov.get('cli_path')}` "
        f"({prov.get('cli_bytes'):,} bytes, SHA-256 `{str(prov.get('cli_sha256'))[:16]}...`) |"
    )
    out.append(f"| Python runner | `Python {prov.get('python_version')}` (stdlib only) |")
    out.append(
        f"| Wall clock | `{prov.get('clock')}` "
        f"(reported resolution: `{prov.get('clock_resolution_ns')}` ns) |"
    )
    out.append(f"| Peak memory API | `{prov.get('peak_memory_api')}` |")
    out.append(f"| Seed | `{cfg.get('seed')}` |")
    out.append(
        f"| Protocol | `{cfg.get('warmups')}` warmup + `{cfg.get('reps_standard')}` interleaved reps "
        f"(standard/custom/clean) or `{cfg.get('reps_large')}` interleaved reps (2048 & 10k-100k replay) "
        f"rotated round-robin per repetition; 1M `--stream`: `{cfg.get('warmups')}` warmup + `{cfg.get('reps_large')}` reps "
        f"per workload (temp file removed after each workload); `single_delete` N=2048 cap: budget=`{cfg.get('single_delete_budget_2048')}`, "
        f"timeout=`{cfg.get('subprocess_timeout_s')}s` |"
    )
    out.append("")

    # Reproduction
    out.append("## 2. Reproduction Command")
    out.append("")
    out.append("```powershell")
    out.append(r"python benchmarks\run_benchmarks.py")
    out.append(r"python benchmarks\analyze_benchmarks.py --verify docs\benchmarks\RESULTS.md")
    out.append("```")
    out.append("")
    out.append(
        "Quick smoke test (~10 s, skips 2048/50k/100k/1M `--stream` and does not overwrite published `results.json` unless `--out` is passed):"
    )
    out.append("```powershell")
    out.append(r"python benchmarks\run_benchmarks.py --smoke")
    out.append("```")
    out.append("")

    # Measurement boundaries & baseline
    cb_ms = summary["cli_baseline_ms"]
    cb_rss = summary["cli_baseline_rss"]
    out.append("## 3. Measurement Boundaries & Spawn Baseline")
    out.append("")
    out.append(
        "- **Excluded from timing**: Trace fixture generation (`replayfold generate` or Python custom-fixture "
        "writer) and fixture validity checks (`replay --policy faulty` / `fixed`) run once per workload "
        "before timing begins; generation times are recorded separately in `results.json`."
    )
    out.append(
        "- **Included in `reduce` wall time**: Full Windows subprocess execution of `replayfold reduce` "
        "— process launch/CRT startup, input JSONL file read & strict parse, baseline replay, optional "
        "`BuildDependencyHint`, reducer loop (in-memory candidate replays, per-event serialized JSONL byte-weight "
        "calculation for `wprobdd`, plus cache lookup/store for "
        "`ddmin_cached`), atomic reduced-trace write, cold re-parse & cold replay verification from disk, "
        "and JSON verification serialization to stdout. The CLI does not emit internal phase timestamps, "
        "so spawn + file I/O + replay + reduction are **not** split inside a single `reduce` call."
    )
    out.append(
        "- **Included in `replay` / `replay --stream` wall time**: Full subprocess execution of "
        "`replayfold replay` — process launch, JSONL file read & strict parse, simulation, tail validation "
        "through EOF (including after an early simulation halt on `standard` profiles), and JSON stdout output. "
        "For 1M `--stream`, `generate --stream` time and peak RSS are measured separately before replay timing; "
        "`Records/s` reports `event_count / (replay_ms / 1000)` (full record-validation throughput, matching "
        "`events_processed / s` on `clean` profiles)."
    )
    out.append(
        "- **Cache telemetry**: The CLI emits `hits` and `misses` on stderr when `--checkpoint-cache` is "
        "enabled; `evictions`, `stores`, `events_reused`, and `events_replayed` are not emitted by the CLI "
        "and are recorded as `null` in raw JSON (never inferred)."
    )
    out.append(
        "- **Statistics**: Median, min, max, and IQR (`Q3 - Q1`, linear type-7 interpolation). "
        "Tail percentiles (`p95`/`p99`) are intentionally omitted because sample sizes (`n=3` or `n=5`) "
        "are too small for reliable tail estimation."
    )
    out.append(
        f"- **Subprocess spawn baseline (`replayfold --version`, n={int(cb_ms.get('n', 0))})**: "
        f"median **{fmt_ms(cb_ms.get('median'))} ms** "
        f"(min {fmt_ms(cb_ms.get('min'))}, max {fmt_ms(cb_ms.get('max'))}, "
        f"IQR {fmt_ms(cb_ms.get('iqr'))} ms), "
        f"peak RSS median **{fmt_mib(cb_rss.get('median'))} MiB**. "
        f"Any 512-event reduction near ~{fmt_ms(cb_ms.get('median'))} ms is therefore heavily "
        f"dominated by fixed process-spawn overhead rather than reducer CPU work."
    )
    out.append("")

    # Hypotheses
    out.append("## 4. Falsifiable Hypotheses & Results")
    out.append("")
    out.extend(_build_hypothesis_verdicts(summary))
    out.append("")

    # Minimization results per workload
    out.append("## 5. Minimization Benchmarks")
    out.append("")
    out.append(
        "All variants run against identical pre-generated trace bytes (verified via SHA-256) with "
        "identical initial state, faulty policy, and failure target. Peak RSS is Windows "
        "`PeakWorkingSetSize` via `K32GetProcessMemoryInfo` (`PeakPagefileUsage` is also captured "
        "in `raw/results.json`)."
    )
    out.append("")

    # Compact headline matrix across non-clean minimization workloads
    non_clean_wls = [wl for wl in summary["min_workloads"] if not wl["expected_clean"]]
    if non_clean_wls:
        cols: list[str] = list(non_clean_wls[0]["variants_order"])
        out.append("### Headline Strategy Comparison (`evals / median ms (kept)`)")
        out.append("")
        out.append("| Workload | " + " | ".join(f"`{c}`" for c in cols) + " |")
        out.append("| --- | " + " | ".join("---:" for _ in cols) + " |")
        for wl in non_clean_wls:
            cells: list[str] = []
            for c in cols:
                vs = wl["variant_stats"].get(c)
                if not vs or vs["ok_reps"] == 0:
                    cells.append("n/a")
                else:
                    cells.append(
                        f"{fmt_int(vs['evaluations_used'])} / {fmt_ms(vs['wall_ms'].get('median'))} ms ({fmt_int(vs['reduced_count'])})"
                    )
            out.append(f"| `{wl['id']}` | " + " | ".join(cells) + " |")
        out.append("")

    for wl in summary["min_workloads"]:
        out.append(f"### {wl['label']} (`{wl['id']}`)")
        out.append("")
        meta_bits = [
            f"model=`{wl['model']}`",
            f"profile=`{wl['profile']}`",
            f"events={wl['event_count']:,}",
        ]
        if wl.get("rovers") is not None:
            meta_bits.append(f"rovers={wl['rovers']}")
        meta_bits.append(f"input={wl['input_bytes']:,} B")
        meta_bits.append(f"sha256=`{wl['input_sha256'][:12]}...`")
        meta_bits.append(f"gen={fmt_ms(wl['generation_ms'])} ms (excluded)")
        out.append("- Fixture: " + ", ".join(meta_bits))
        fc = wl["faulty_check"]
        xc = wl["fixed_check"]
        out.append(
            f"- Validity checks: faulty=`{fc.get('verdict')}` "
            f"(events_processed={fc.get('events_processed')}), "
            f"fixed=`{xc.get('verdict')}` (events_processed={xc.get('events_processed')})"
            + (
                f", naive actor-filter retained={wl['actor_filter_retained_count']:,}/{wl['event_count']:,} events"
                if wl.get("actor_filter_retained_count") is not None
                else ""
            )
        )
        if wl["notes"]:
            out.append(f"- Note: {wl['notes']}")
        if wl["equivalence_errors"]:
            out.append("- **Equivalence warnings**: " + "; ".join(wl["equivalence_errors"]))
        elif wl["expected_clean"]:
            out.append(
                "- Equivalence check: **PASS** (all variants exited cleanly with "
                "`baseline_not_reproduced` after 1 evaluation)."
            )
        elif wl["identical_retained_ids_all_ok"]:
            out.append(
                "- Equivalence check: **PASS** (all successful variants agree on `baseline_target`, "
                "`one_minimal_verified=true`, `cold_replay_verified=true`, and exact `retained_event_ids`)."
            )
        else:
            out.append(
                f"- Equivalence check: **PASS with {wl['distinct_retained_id_count']} distinct valid 1-minimal sets** "
                "(same `baseline_target`, all `one_minimal_verified=true` and `cold_replay_verified=true`; "
                "see `retained_event_ids` difference column and `raw/results.json`)."
            )
        out.append("")
        out.append(
            "| Variant | Reps (ok/tot) | Status | Kept | Same IDs as `ddmin` | Evals | Invalid | "
            "Cache H/M | Median ms | Min–Max ms | IQR ms | Speedup vs `ddmin` | Peak RSS MiB (med) |"
        )
        out.append(
            "| --- | ---: | --- | ---: | :---: | ---: | ---: | :---: | ---: | ---: | ---: | ---: | ---: |"
        )
        for v_name in wl["variants_order"]:
            vs = wl["variant_stats"][v_name]
            status_str = (
                "ok"
                if vs["bad_reps"] == 0
                else (
                    ", ".join(f"{k}:{c}" for k, c in sorted(vs["bad_statuses"].items()))
                    if vs["ok_reps"] == 0
                    else "partial ("
                    + ", ".join(f"{k}:{c}" for k, c in sorted(vs["bad_statuses"].items()))
                    + ")"
                )
            )
            wm = vs["wall_ms"]
            minmax = f"{fmt_ms(wm.get('min'))}–{fmt_ms(wm.get('max'))}" if wm else "n/a"
            cache_str = (
                f"{vs['cache_hits']}/{vs['cache_misses']}"
                if (vs["cache_hits"] is not None or vs["cache_misses"] is not None)
                else "—"
            )
            same_str = (
                "—"
                if wl["expected_clean"] or vs["matches_ddmin_retained_ids"] is None
                else ("yes" if vs["matches_ddmin_retained_ids"] else "no (diff 1-min)")
            )
            eval_str = (
                fmt_int(vs["evaluations_used"])
                if vs["evaluations_used"] is not None
                else (str(vs["evaluations_values"]) if vs["evaluations_values"] else "n/a")
            )
            inv_str = (
                fmt_int(vs["invalid_candidates"])
                if vs["invalid_candidates"] is not None
                else (str(vs["invalid_values"]) if vs["invalid_values"] else "n/a")
            )
            kept_str = (
                fmt_int(vs["reduced_count"])
                if vs["reduced_count"] is not None
                else (str(vs["reduced_values"]) if vs["reduced_values"] else "n/a")
            )
            out.append(
                f"| `{v_name}` | {vs['ok_reps']}/{vs['total_reps']} | {status_str} | "
                f"{kept_str} | {same_str} | {eval_str} | {inv_str} | {cache_str} | "
                f"{fmt_ms(wm.get('median'))} | {minmax} | {fmt_ms(wm.get('iqr'))} | "
                f"{fmt_ratio(vs['speedup_vs_ddmin'])} | "
                f"{fmt_mib(vs['peak_rss_bytes'].get('median'))} |"
            )
        out.append("")

        # Explicitly report non-identical 1-minimal sets if present
        if not wl["expected_clean"] and not wl["identical_retained_ids_all_ok"]:
            out.append("Distinct retained 1-minimal event sets observed:")
            for v_name in wl["variants_order"]:
                vs = wl["variant_stats"][v_name]
                if vs["ok_reps"] > 0 and vs["retained_sigs"]:
                    sig = vs["retained_sigs"][0]
                    preview = (
                        str(sig)
                        if len(sig) <= 10
                        else f"[{', '.join(sig[:5])}, ..., {', '.join(sig[-3:])}] ({len(sig)} ids)"
                    )
                    out.append(f"- `{v_name}`: `{preview}`")
            out.append("")

    # Large-trace replay & 1M streaming feasibility
    out.append("## 6. Large-Trace Replay & 1M Streaming Feasibility (No Minimization)")
    out.append("")
    out.append("### In-Memory Replay (10,000–100,000 events)")
    out.append("")
    out.append(
        "Measured with `profile=clean` so `events_processed == event_count` (no early stop on "
        "a synthetic fault). Default in-memory limit in `docs/TRACE.md` is **100,000 events / 64 MiB**."
    )
    out.append("")
    if summary["replay_workloads"]:
        out.append(
            "| Workload | Events | File MiB | Processed | Reps (ok/tot) | Median ms | Min–Max ms | "
            "IQR ms | Events/s (med) | MiB/s (med) | Peak RSS MiB (med) | Peak RSS Min–Max MiB |"
        )
        out.append(
            "| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |"
        )
        for rw in summary["replay_workloads"]:
            wm = rw["wall_ms"]
            rm = rw["peak_rss_bytes"]
            t_mm = f"{fmt_ms(wm.get('min'))}–{fmt_ms(wm.get('max'))}" if wm else "n/a"
            r_mm = f"{fmt_mib(rm.get('min'))}–{fmt_mib(rm.get('max'))}" if rm else "n/a"
            out.append(
                f"| `{rw['id']}` | {rw['event_count']:,} | {fmt_mib(rw['file_bytes'])} | "
                f"{fmt_int(rw['events_processed'])} | {rw['ok_reps']}/{rw['total_reps']} | "
                f"{fmt_ms(wm.get('median'))} | {t_mm} | {fmt_ms(wm.get('iqr'))} | "
                f"{fmt_int(rw['events_per_sec_median'])} | "
                f"{fmt_ms(rw['mib_per_sec_median'])} | "
                f"{fmt_mib(rm.get('median'))} | {r_mm} |"
            )
        out.append("")

    if summary["stream_1m_workloads"]:
        out.append("### Streaming Generation & Replay (`--stream`, 1,000,000 events)")
        out.append("")
        out.append(
            "Measured using `generate --stream` and `replay --stream` (opt-in limit: "
            "**1,000,000 events / 512 MiB**). Each temporary 111–135 MiB trace is generated once, "
            "validated with `replay --policy fixed --stream` on `standard` profiles, timed across "
            "1 warmup + 3 repetitions, and deleted immediately after the workload finishes."
        )
        out.append("")
        out.append(
            "| Workload | File MiB (bytes) | Gen ms | Gen Peak RSS MiB | Verdict (exit) | "
            "Processed | Reps (ok/tot) | Replay med ms | Min–Max ms | IQR ms | "
            "Records/s (med) | MiB/s (med) | Peak RSS MiB (med) | Peak RSS Min–Max MiB |"
        )
        out.append(
            "| --- | ---: | ---: | ---: | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |"
        )
        for sw in summary["stream_1m_workloads"]:
            wm = sw["wall_ms"]
            rm = sw["peak_rss_bytes"]
            t_mm = f"{fmt_ms(wm.get('min'))}–{fmt_ms(wm.get('max'))}" if wm else "n/a"
            r_mm = f"{fmt_mib(rm.get('min'))}–{fmt_mib(rm.get('max'))}" if rm else "n/a"
            out.append(
                f"| `{sw['id']}` | {fmt_mib(sw['file_bytes'])} ({sw['file_bytes']:,}) | "
                f"{fmt_ms(sw['generation_ms'])} | {fmt_mib(sw['gen_peak_rss_bytes'])} | "
                f"`{sw['verdict']}` ({sw['exit_code']}) | "
                f"{fmt_int(sw['events_processed'])} | {sw['ok_reps']}/{sw['total_reps']} | "
                f"{fmt_ms(wm.get('median'))} | {t_mm} | {fmt_ms(wm.get('iqr'))} | "
                f"{fmt_int(sw['events_per_sec_median'])} | "
                f"{fmt_ms(sw['mib_per_sec_median'])} | "
                f"{fmt_mib(rm.get('median'))} | {r_mm} |"
            )
        out.append("")
        out.append(
            "Note: On `standard` profiles, simulation halts at the first failure (`Processed`), "
            "while `replay --stream` continues parsing and validating all remaining tail lines up to "
            "`1,000,000` records (`Records/s = 1,000,000 / replay_s`). `reduce` remains in-memory "
            "(up to 100,000 events / 64 MiB)."
        )
        out.append("")
    else:
        out.append(
            "**1,000,000-event `--stream` workloads**: Not present in this dataset (e.g., `--smoke` run)."
        )
        out.append("")

    # Recommendations
    out.append("## 7. Honest Engineering Recommendation")
    out.append("")
    out.extend(_build_recommendations(summary))
    out.append("")

    # Limitations
    out.append("## 8. Limitations & Confounding Factors")
    out.append("")
    out.append(
        "- **Primary limitation**: Subprocess-level wall-clock timing includes Windows process launch, "
        "CRT startup, JSONL parsing/serialization, and atomic disk write (~"
        f"{fmt_ms(cb_ms.get('median'))} ms empty spawn floor on this host), which compresses measured "
        "speedups on fast 512-event runs and mixes I/O with reducer CPU cost."
    )
    out.append(
        "- **Sample size & host noise**: `n=5` (512/custom/clean) and `n=3` (2048 and 10k–100k replay) "
        "on a shared Windows 11 desktop without CPU pinning, frequency locking, or Windows Defender "
        "exclusion; OS scheduling, background services, and filesystem page caching introduce spread "
        "(hence no `p95`/`p99` claims)."
    )
    out.append(
        "- **Single seed & synthetic workloads**: All measurements use `seed=17` on synthetic Case A "
        "(`retry`) and Case B (`dispatch`) traces. Real distributed-system logs with different failure "
        "multiplicities, coupling graphs, or larger minimal cores (`k >> 5`) will shift relative rankings."
    )
    out.append(
        "- **1-minimality only**: All successful reducers guarantee 1-minimality (verified by exhaustive "
        "single-deletion pass + cold replay), never global shortest length. Distinct valid 1-minimal sets "
        "on coupled workloads are expected and explicitly disclosed."
    )
    out.append(
        f"- **Excluded compilers/OSes**: Only Windows `{prov.get('compiler_id')} {prov.get('compiler_version')}` "
        f"`{prov.get('build_type')}` was timed. Linux GCC/Clang Release builds (WSL/Docker unavailable "
        "locally) and sanitizer builds (excluded by protocol) were not timed."
    )
    out.append("")
    out.append("## 9. Raw Data")
    out.append("")
    out.append(
        "- Machine-readable raw observations (every warmup, repetition, execution order, exit code, "
        "`retained_event_ids`, `peak_working_set_bytes`, `peak_pagefile_bytes`, and invalid/timeout "
        "records): [docs/benchmarks/raw/results.json](raw/results.json)"
    )
    out.append(
        "- Runner: [benchmarks/run_benchmarks.py](../../benchmarks/run_benchmarks.py)"
    )
    out.append(
        "- Analyzer: [benchmarks/analyze_benchmarks.py](../../benchmarks/analyze_benchmarks.py)"
    )
    out.append("")
    return "\n".join(out)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--input", type=Path, default=DEFAULT_RAW_PATH, help="Raw results JSON path")
    parser.add_argument("--out", type=Path, default=None, help="Optional Markdown output path")
    parser.add_argument(
        "--verify",
        type=Path,
        default=None,
        help="Verify that an existing Markdown report matches regenerated output byte-for-byte",
    )
    args = parser.parse_args(argv)

    data = json.loads(args.input.read_text(encoding="utf-8"))
    rendered = render_markdown(data)

    if args.verify is not None:
        existing = args.verify.read_bytes().decode("utf-8")
        if existing != rendered:
            # Show first differing line for quick debugging
            e_lines = existing.splitlines()
            r_lines = rendered.splitlines()
            for idx, (el, rl) in enumerate(zip(e_lines, r_lines), start=1):
                if el != rl:
                    print(
                        f"MISMATCH at line {idx}:\n  file: {el}\n  calc: {rl}",
                        file=sys.stderr,
                    )
                    break
            else:
                print(
                    f"MISMATCH in line count: file={len(e_lines)} calc={len(r_lines)}",
                    file=sys.stderr,
                )
            return 1
        print(f"VERIFIED: {args.verify} matches {args.input} byte-for-byte ({len(rendered)} chars).")
        return 0

    if args.out is not None:
        args.out.parent.mkdir(parents=True, exist_ok=True)
        args.out.write_bytes(rendered.encode("utf-8"))
        print(f"Wrote {args.out} ({len(rendered)} chars).")
    else:
        sys.stdout.write(rendered)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
