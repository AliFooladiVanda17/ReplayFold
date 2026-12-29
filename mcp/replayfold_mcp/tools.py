"""MCP tools, resources, and prompts backed strictly by ReplayFold CLI."""

from __future__ import annotations

import json
import os
from pathlib import Path
import re
import tempfile
from typing import Any

from .security import (
    BUNDLE_EXTENSIONS,
    ERR_INVALID_PARAMS,
    ERR_NOT_FOUND,
    ERR_PERMISSION_DENIED,
    JSONL_EXTENSIONS,
    MAX_ARTIFACTS_LIST,
    MAX_TEXT_PREVIEW_BYTES,
    RFTB_ONLY_EXTENSIONS,
    SPEC_EXTENSIONS,
    TRACE_EXTENSIONS,
    WRITE_FORMAL_EXTENSIONS,
    McpError,
    ServerPolicy,
    list_workspace_artifacts,
    make_artifact_uri,
    parse_artifact_uri,
    read_regular_text_bounded,
    resolve_safe_plugin_input_path,
    resolve_safe_read_path,
    resolve_safe_write_path,
    run_cli_json,
    validate_hex64,
)

MAX_BLOCKS_LIMIT = 256
DEFAULT_BLOCKS_LIMIT = 64
MAX_RANGE_COUNT = 128
DEFAULT_RANGE_COUNT = 32
MAX_CONE_NODES = 256
DEFAULT_CONE_NODES = 128
MAX_DIFF_RANGES = 256
DEFAULT_DIFF_RANGES = 64
MAX_STITCH_INPUTS = 32
MAX_STITCH_EDGES_PREVIEW = 128
MAX_REDUCE_BUDGET = 10000
DEFAULT_REDUCE_BUDGET = 500
REDUCE_STRATEGIES = ("single_delete", "ddmin", "hierarchical", "dependency", "probdd", "wprobdd")
ARTIFACT_KINDS = ("trace", "folded", "bundle", "jsonl_trace", "spec")


def _normalize_monitor_verdict(raw_status: str) -> str:
    low = (raw_status or "").lower()
    if low == "satisfied":
        return "SATISFIED"
    if low == "violated":
        return "VIOLATED"
    if low == "inconclusive_due_to_gap":
        return "INCONCLUSIVE_DUE_TO_GAP"
    if low == "target_reproduced":
        return "TARGET_REPRODUCED"
    if low == "conflict":
        return "CONFLICT"
    return raw_status.upper() if raw_status else "UNKNOWN"


def _ensure_same_root(
    roots_used: list[tuple[int, str]],
) -> None:
    if len({r[0] for r in roots_used}) > 1:
        names = ", ".join(f"{name}={idx}" for idx, name in roots_used)
        raise McpError(
            ERR_INVALID_PARAMS,
            f"multi-file tool inputs must resolve inside the same --root directory (got {names}); pass root_index",
        )


def _is_hex64(value: object) -> bool:
    if not isinstance(value, str) or len(value) != 64:
        return False
    return all(ch in "0123456789abcdefABCDEF" for ch in value)


def _is_strict_int(val: Any) -> bool:
    return isinstance(val, int) and not isinstance(val, bool)


def _validate_args(
    args: dict[str, Any],
    *,
    allowed: set[str],
    required: set[str] = frozenset(),
) -> None:
    unknown = sorted(set(args.keys()) - allowed)
    if unknown:
        raise McpError(ERR_INVALID_PARAMS, f"unknown argument(s): {', '.join(unknown)}")
    missing = sorted(k for k in required if k not in args or args[k] is None)
    if missing:
        raise McpError(ERR_INVALID_PARAMS, f"missing required argument(s): {', '.join(missing)}")


def _opt_int(args: dict[str, Any], key: str, default: int, lo: int, hi: int) -> int:
    if key not in args or args[key] is None:
        return default
    val = args[key]
    if not _is_strict_int(val):
        raise McpError(ERR_INVALID_PARAMS, f"'{key}' must be an integer")
    if val < lo or val > hi:
        raise McpError(ERR_INVALID_PARAMS, f"'{key}' must be in [{lo}, {hi}]")
    return val


def _opt_bool(args: dict[str, Any], key: str, default: bool = False) -> bool:
    if key not in args or args[key] is None:
        return default
    val = args[key]
    if not isinstance(val, bool):
        raise McpError(ERR_INVALID_PARAMS, f"'{key}' must be a boolean")
    return val


def _opt_str(args: dict[str, Any], key: str, *, allow_empty: bool = False) -> str | None:
    if key not in args or args[key] is None:
        return None
    val = args[key]
    if not isinstance(val, str):
        raise McpError(ERR_INVALID_PARAMS, f"'{key}' must be a string")
    if not allow_empty and not val:
        raise McpError(ERR_INVALID_PARAMS, f"'{key}' must not be empty")
    return val


def _req_str(args: dict[str, Any], key: str) -> str:
    val = _opt_str(args, key)
    if val is None:
        raise McpError(ERR_INVALID_PARAMS, f"missing required string '{key}'")
    return val


def _opt_root_index(args: dict[str, Any]) -> int | None:
    if "root_index" not in args or args["root_index"] is None:
        return None
    val = args["root_index"]
    if not _is_strict_int(val):
        raise McpError(ERR_INVALID_PARAMS, "'root_index' must be an integer")
    return val


def _opt_enum(args: dict[str, Any], key: str, choices: tuple[str, ...], default: str | None = None) -> str | None:
    raw = _opt_str(args, key)
    if raw is None:
        return default
    if raw not in choices:
        raise McpError(ERR_INVALID_PARAMS, f"'{key}' must be one of {list(choices)}")
    return raw


def _tool_result(summary_text: str, structured: dict[str, object], *, is_error: bool = False) -> dict[str, Any]:
    return {
        "content": [
            {"type": "text", "text": summary_text},
            {"type": "text", "text": json.dumps(structured, separators=(",", ":"), ensure_ascii=False)},
        ],
        "structuredContent": structured,
        "isError": is_error,
    }


TOOLS: list[dict[str, Any]] = [
    {
        "name": "replayfold_list_artifacts",
        "description": "List ReplayFold traces (.rftf, .rftb, .cpg, .jsonl), specs (.json, .rfspec), and proof bundles (.rfbundle) strictly inside allowlisted --root directories.",
        "inputSchema": {
            "type": "object",
            "additionalProperties": False,
            "properties": {
                "kind": {"type": "string", "enum": list(ARTIFACT_KINDS)},
                "root_index": {"type": "integer", "minimum": 0},
                "limit": {"type": "integer", "minimum": 1, "maximum": MAX_ARTIFACTS_LIST},
            },
        },
    },
    {
        "name": "replayfold_trace_summary",
        "description": "Return event count, actors, fold metadata, RFC 6962 Merkle root, gap/truncation/lossy flags, and optional monitor status for a trace and/or .rfbundle.",
        "inputSchema": {
            "type": "object",
            "additionalProperties": False,
            "properties": {
                "trace": {"type": "string", "minLength": 1, "maxLength": 512},
                "spec": {"type": "string", "minLength": 1, "maxLength": 512},
                "bundle": {"type": "string", "minLength": 1, "maxLength": 512},
                "enforce_causal_order": {"type": "boolean"},
                "root_index": {"type": "integer", "minimum": 0},
            },
        },
    },
    {
        "name": "replayfold_query_blocks",
        "description": "Progressive LOD block summaries over a folded .rftf (or .rftb) trace with bounded page size.",
        "inputSchema": {
            "type": "object",
            "additionalProperties": False,
            "required": ["trace"],
            "properties": {
                "trace": {"type": "string", "minLength": 1, "maxLength": 512},
                "start_leaf": {"type": "integer", "minimum": 0, "maximum": 1_000_000},
                "limit": {"type": "integer", "minimum": 1, "maximum": MAX_BLOCKS_LIMIT},
                "root_index": {"type": "integer", "minimum": 0},
            },
        },
    },
    {
        "name": "replayfold_expand_range",
        "description": "Expand a bounded slice of events and crossing causal edges from a .rftf or .rftb trace.",
        "inputSchema": {
            "type": "object",
            "additionalProperties": False,
            "required": ["trace"],
            "properties": {
                "trace": {"type": "string", "minLength": 1, "maxLength": 512},
                "start": {"type": "integer", "minimum": 0, "maximum": 100_000_000},
                "count": {"type": "integer", "minimum": 1, "maximum": MAX_RANGE_COUNT},
                "root_index": {"type": "integer", "minimum": 0},
            },
        },
    },
    {
        "name": "replayfold_check_invariants",
        "description": "Evaluate a MonitorSpec v1 JSON or declarative .rfspec specification against a trace and honestly report SATISFIED, VIOLATED, INCONCLUSIVE_DUE_TO_GAP, or CONFLICT (if cross-checked bundle disagrees).",
        "inputSchema": {
            "type": "object",
            "additionalProperties": False,
            "required": ["trace", "spec"],
            "properties": {
                "trace": {"type": "string", "minLength": 1, "maxLength": 512},
                "spec": {"type": "string", "minLength": 1, "maxLength": 512},
                "bundle": {"type": "string", "minLength": 1, "maxLength": 512},
                "enforce_causal_order": {"type": "boolean"},
                "root_index": {"type": "integer", "minimum": 0},
            },
        },
    },
    {
        "name": "replayfold_causal_cone",
        "description": "Return the earliest violating event and its bounded backward causal cone across actors/services, explicitly flagging truncated and gap_obscured states.",
        "inputSchema": {
            "type": "object",
            "additionalProperties": False,
            "required": ["trace", "spec"],
            "properties": {
                "trace": {"type": "string", "minLength": 1, "maxLength": 512},
                "spec": {"type": "string", "minLength": 1, "maxLength": 512},
                "enforce_causal_order": {"type": "boolean"},
                "max_nodes": {"type": "integer", "minimum": 1, "maximum": MAX_CONE_NODES},
                "root_index": {"type": "integer", "minimum": 0},
            },
        },
    },
    {
        "name": "replayfold_diff_traces",
        "description": "Sublinear Merkle-accelerated diff between two .rftb/.rftf traces returning divergence ranges and bounded before/after snapshots at the first divergence.",
        "inputSchema": {
            "type": "object",
            "additionalProperties": False,
            "required": ["baseline", "candidate"],
            "properties": {
                "baseline": {"type": "string", "minLength": 1, "maxLength": 512},
                "candidate": {"type": "string", "minLength": 1, "maxLength": 512},
                "max_ranges": {"type": "integer", "minimum": 1, "maximum": MAX_DIFF_RANGES},
                "root_index": {"type": "integer", "minimum": 0},
            },
        },
    },
    {
        "name": "replayfold_verify_bundle",
        "description": "Cryptographically verify a tamper-evident .rfbundle v1 proof archive (RFC 6962 Merkle root, domain-0x08 binding hash, optional require_causal_order and expected hashes).",
        "inputSchema": {
            "type": "object",
            "additionalProperties": False,
            "required": ["bundle"],
            "properties": {
                "bundle": {"type": "string", "minLength": 1, "maxLength": 512},
                "expected_spec_hash": {"type": "string", "pattern": "^[0-9a-fA-F]{64}$"},
                "expected_root": {"type": "string", "pattern": "^[0-9a-fA-F]{64}$"},
                "require_causal_order": {"type": "boolean"},
                "recheck_monitor": {"type": "boolean"},
                "root_index": {"type": "integer", "minimum": 0},
            },
        },
    },
    {
        "name": "replayfold_stitch_summary",
        "description": "Stitch multiple per-service .rftb traces (or inspect an existing stitched trace) and report cross-service causal links, orphan receives, duplicates, and gaps.",
        "inputSchema": {
            "type": "object",
            "additionalProperties": False,
            "properties": {
                "inputs": {
                    "type": "array",
                    "minItems": 1,
                    "maxItems": MAX_STITCH_INPUTS,
                    "items": {"type": "string", "minLength": 1, "maxLength": 512},
                },
                "trace": {"type": "string", "minLength": 1, "maxLength": 512},
                "spec": {"type": "string", "minLength": 1, "maxLength": 512},
                "strict_no_gaps": {"type": "boolean"},
                "out_path": {"type": "string", "minLength": 1, "maxLength": 512},
                "force": {"type": "boolean"},
                "root_index": {"type": "integer", "minimum": 0},
            },
        },
    },
    {
        "name": "replayfold_export_formal",
        "description": "Export TLA+ or SMT-LIB2 verification artifacts as bounded previews (read-only) or write to an allowlisted out_path when --allow-write is enabled.",
        "inputSchema": {
            "type": "object",
            "additionalProperties": False,
            "required": ["trace", "format"],
            "properties": {
                "trace": {"type": "string", "minLength": 1, "maxLength": 512},
                "format": {"type": "string", "enum": ["tla", "smt"]},
                "spec": {"type": "string", "minLength": 1, "maxLength": 512},
                "out_path": {"type": "string", "minLength": 1, "maxLength": 512},
                "force": {"type": "boolean"},
                "root_index": {"type": "integer", "minimum": 0},
            },
        },
    },
    {
        "name": "replayfold_minimize_fault",
        "description": "Minimize a failing .jsonl trace via ReplayFold generic reducer strategies. Gated behind --allow-exec (writing out_path also requires --allow-write).",
        "inputSchema": {
            "type": "object",
            "additionalProperties": False,
            "required": ["trace"],
            "properties": {
                "trace": {"type": "string", "minLength": 1, "maxLength": 512},
                "strategy": {"type": "string", "enum": list(REDUCE_STRATEGIES)},
                "budget": {"type": "integer", "minimum": 1, "maximum": MAX_REDUCE_BUDGET},
                "checkpoint_cache": {"type": "boolean"},
                "out_path": {"type": "string", "minLength": 1, "maxLength": 512},
                "force": {"type": "boolean"},
                "root_index": {"type": "integer", "minimum": 0},
            },
        },
    },
    {
        "name": "replayfold_replay",
        "description": "Deterministically replay a .jsonl trace (faulty/fixed policy) or isolated .rftb service trace (with optional MonitorSpec). Gated behind --allow-exec.",
        "inputSchema": {
            "type": "object",
            "additionalProperties": False,
            "required": ["trace"],
            "properties": {
                "trace": {"type": "string", "minLength": 1, "maxLength": 512},
                "policy": {"type": "string", "enum": ["faulty", "fixed"]},
                "validate_full_history": {"type": "boolean"},
                "spec": {"type": "string", "minLength": 1, "maxLength": 512},
                "root_index": {"type": "integer", "minimum": 0},
            },
        },
    },
    {
        "name": "replayfold_list_plugins",
        "description": "List validated ReplayFold plugins, effective capabilities, and declarative UI menu/panel/decoder contributions (read-only).",
        "inputSchema": {
            "type": "object",
            "additionalProperties": False,
            "properties": {},
        },
    },
    {
        "name": "replayfold_run_plugin",
        "description": "Execute a declared command on an enabled plugin. Strictly gated behind --allow-exec; file path arguments are confined to allowlisted --root directories.",
        "inputSchema": {
            "type": "object",
            "additionalProperties": False,
            "required": ["plugin_id", "command"],
            "properties": {
                "plugin_id": {"type": "string", "minLength": 3, "maxLength": 128},
                "command": {"type": "string", "minLength": 1, "maxLength": 128},
                "args": {"type": "object"},
                "timeout_ms": {"type": "integer", "minimum": 50, "maximum": 30000},
                "root_index": {"type": "integer", "minimum": 0},
            },
        },
    },
    {
        "name": "replayfold_time_travel_step",
        "description": "Inspect a trace at any 0-based step index with key-level state diffs and watch-key evaluations (read-only).",
        "inputSchema": {
            "type": "object",
            "additionalProperties": False,
            "required": ["trace"],
            "properties": {
                "trace": {"type": "string", "minLength": 1, "maxLength": 512},
                "index": {"type": "integer", "minimum": 0},
                "watch": {"type": "array", "maxItems": 32, "items": {"type": "string", "minLength": 1, "maxLength": 128}},
                "stride": {"type": "integer", "minimum": 1, "maximum": 4096},
                "root_index": {"type": "integer", "minimum": 0},
            },
        },
    },
    {
        "name": "replayfold_counterfactual",
        "description": "Apply declarative seam patches (drop, duplicate, delay_skew_ms, inject_error, override_rng, mutate_payload) to a copy of a trace, compute Original vs. Counterfactual RFC 6962 Merkle diff and monitor verdict delta. Strictly gated behind --allow-exec.",
        "inputSchema": {
            "type": "object",
            "additionalProperties": False,
            "required": ["trace", "patches"],
            "properties": {
                "trace": {"type": "string", "minLength": 1, "maxLength": 512},
                "patches": {"type": "array", "minItems": 1, "maxItems": 64, "items": {"type": "object"}},
                "spec": {"type": "string", "minLength": 1, "maxLength": 512},
                "root_index": {"type": "integer", "minimum": 0},
            },
        },
    },
    {
        "name": "replayfold_parse_spec",
        "description": "Parse and validate a declarative .rfspec DSL file (or MonitorSpec v1 JSON) strictly inside allowlisted --root directories, returning canonical spec_hash and 1-based line:col rule locations (read-only).",
        "inputSchema": {
            "type": "object",
            "additionalProperties": False,
            "required": ["spec"],
            "properties": {
                "spec": {"type": "string", "minLength": 1, "maxLength": 512},
                "root_index": {"type": "integer", "minimum": 0},
            },
        },
    },
    {
        "name": "replayfold_gate_report",
        "description": "Evaluate a fail-closed CI regression gate comparing baseline vs candidate traces against a .rfspec or JSON spec with optional Merkle-diff and latency budgets (read-only).",
        "inputSchema": {
            "type": "object",
            "additionalProperties": False,
            "required": ["baseline", "candidate", "spec"],
            "properties": {
                "baseline": {"type": "string", "minLength": 1, "maxLength": 512},
                "candidate": {"type": "string", "minLength": 1, "maxLength": 512},
                "spec": {"type": "string", "minLength": 1, "maxLength": 512},
                "max_diff_segments": {"type": "integer", "minimum": 0, "maximum": 1_000_000},
                "max_p99_us": {"type": "integer", "minimum": 0, "maximum": 1_000_000_000},
                "max_p99_regression_pct": {"type": "integer", "minimum": 0, "maximum": 100000},
                "strict_gaps": {"type": "boolean"},
                "enforce_causal_order": {"type": "boolean"},
                "root_index": {"type": "integer", "minimum": 0},
            },
        },
    },
    {
        "name": "replayfold_export_otel",
        "description": "Export a trace as Perfetto/Chrome Trace Event JSON or OpenTelemetry (OTLP) JSON (bounded preview read-only, or writes to an allowlisted .json out_path when --allow-write is enabled).",
        "inputSchema": {
            "type": "object",
            "additionalProperties": False,
            "required": ["trace", "format"],
            "properties": {
                "trace": {"type": "string", "minLength": 1, "maxLength": 512},
                "format": {"type": "string", "enum": ["chrome-trace", "otlp"]},
                "out_path": {"type": "string", "minLength": 1, "maxLength": 512},
                "force": {"type": "boolean"},
                "root_index": {"type": "integer", "minimum": 0},
            },
        },
    },
]


def _handle_list_artifacts(policy: ServerPolicy, args: dict[str, Any]) -> dict[str, Any]:
    _validate_args(args, allowed={"kind", "root_index", "limit"})
    kind = _opt_enum(args, "kind", ARTIFACT_KINDS)
    root_index = _opt_root_index(args)
    limit = _opt_int(args, "limit", MAX_ARTIFACTS_LIST, 1, MAX_ARTIFACTS_LIST)
    items, truncated = list_workspace_artifacts(policy, kind_filter=kind, root_index=root_index, limit=limit)
    text = f"Found {len(items)} artifact(s){' (truncated)' if truncated else ''} across allowlisted root(s)."
    return _tool_result(
        text,
        {"artifacts": items, "count": len(items), "truncated": truncated},
    )


def _handle_trace_summary(policy: ServerPolicy, args: dict[str, Any]) -> dict[str, Any]:
    _validate_args(args, allowed={"trace", "spec", "bundle", "enforce_causal_order", "root_index"})
    trace_raw = _opt_str(args, "trace")
    spec_raw = _opt_str(args, "spec")
    bundle_raw = _opt_str(args, "bundle")
    enforce = _opt_bool(args, "enforce_causal_order", False)
    root_index = _opt_root_index(args)

    if not trace_raw and not bundle_raw:
        raise McpError(ERR_INVALID_PARAMS, "provide 'trace' and/or 'bundle'")

    cli_args = ["studio-summary"]
    file_bytes: int | None = None
    trace_rel: str | None = None
    roots_used: list[tuple[int, str]] = []
    trace_ext: str | None = None
    if trace_raw:
        root, trace_path = resolve_safe_read_path(policy, trace_raw, TRACE_EXTENSIONS, root_index)
        roots_used.append((root.index, "trace"))
        file_bytes = os.lstat(trace_path).st_size
        trace_ext = trace_path.suffix.lower()
        trace_rel = trace_path.relative_to(root.real_path).as_posix()
        cli_args.append(str(trace_path))
    if spec_raw:
        sroot, spec_path = resolve_safe_read_path(policy, spec_raw, SPEC_EXTENSIONS, root_index)
        roots_used.append((sroot.index, "spec"))
        cli_args.extend(["--spec", str(spec_path)])
    if bundle_raw:
        broot, bundle_path = resolve_safe_read_path(policy, bundle_raw, BUNDLE_EXTENSIONS, root_index)
        roots_used.append((broot.index, "bundle"))
        cli_args.extend(["--bundle", str(bundle_path)])
    _ensure_same_root(roots_used)
    if enforce:
        cli_args.append("--enforce-causal-order")

    rc, payload, stderr_text = run_cli_json(
        policy.cli_bin,
        cli_args,
        max_stdout_bytes=policy.max_stdout_bytes,
        timeout_sec=policy.timeout_sec,
    )
    if rc != 0:
        return _tool_result(
            f"Summary failed (exit {rc}): {stderr_text or payload.get('verdict', 'error')}",
            {"exit_code": rc, "error": payload, "stderr": stderr_text},
            is_error=True,
        )

    trace_info = payload.get("trace") or {}
    mon_info = payload.get("monitor")
    bundle_info = payload.get("bundle")
    mon_verdict = _normalize_monitor_verdict(mon_info.get("status", "")) if isinstance(mon_info, dict) else None
    bundle_conflict = False
    conflict_reason: str | None = None
    if bundle_raw:
        if not isinstance(bundle_info, dict):
            bundle_conflict = True
            conflict_reason = "bundle summary missing from CLI response"
        elif trace_raw:
            t_root = trace_info.get("merkle_root")
            b_root = bundle_info.get("trace_merkle_root")
            if not (_is_hex64(t_root) and _is_hex64(b_root) and t_root.lower() == b_root.lower()):
                bundle_conflict = True
                conflict_reason = "bundle trace_merkle_root does not match supplied trace"
            elif enforce and not bundle_info.get("causal_order_checked"):
                bundle_conflict = True
                conflict_reason = "bundle does not record causal_order_checked=true"
            elif isinstance(mon_info, dict):
                m_spec = mon_info.get("spec_hash")
                b_spec = bundle_info.get("spec_hash")
                b_verdict = _normalize_monitor_verdict(str(bundle_info.get("monitor_status", "")))
                if not (_is_hex64(m_spec) and _is_hex64(b_spec) and m_spec.lower() == b_spec.lower()):
                    bundle_conflict = True
                    conflict_reason = "bundle spec_hash does not match supplied spec"
                elif mon_verdict != b_verdict:
                    bundle_conflict = True
                    conflict_reason = f"live monitor returned {mon_verdict} while bundle recorded {b_verdict}"
        elif enforce and not bundle_info.get("causal_order_checked"):
            bundle_conflict = True
            conflict_reason = "bundle does not record causal_order_checked=true"
        if bundle_conflict:
            mon_verdict = "CONFLICT"

    comp_note = (
        "already unfolded .rftb trace (raw size matches file_bytes)"
        if trace_ext == ".rftb"
        else "raw unfolded byte size unavailable unless source .rftb is supplied separately"
    )
    out: dict[str, object] = {
        "path": trace_rel,
        "file_bytes": str(file_bytes) if file_bytes is not None else None,
        "trace": trace_info,
        "monitor": mon_info,
        "monitor_verdict": mon_verdict,
        "bundle": bundle_info,
        "bundle_conflict": bundle_conflict,
        "conflict_reason": conflict_reason,
        "compression_note": comp_note,
    }
    saw_any_gap = bool(
        trace_info.get("saw_gap")
        or trace_info.get("saw_truncation")
        or (isinstance(bundle_info, dict) and (bundle_info.get("saw_gap") or bundle_info.get("saw_truncation")))
    )
    gap_note = " GAP/TRUNCATION DETECTED" if saw_any_gap else ""
    lossy_note = " LOSSY" if trace_info.get("lossy") else ""
    conflict_note = f" CONFLICT ({conflict_reason})" if bundle_conflict else ""
    text = (
        f"Trace format={trace_info.get('format')} events={trace_info.get('event_count')} "
        f"actors={trace_info.get('distinct_actors')} merkle={str(trace_info.get('merkle_root', ''))[:16]}..."
        f"{' monitor=' + mon_verdict if mon_verdict else ''}{gap_note}{lossy_note}{conflict_note}"
    )
    return _tool_result(text, out)


def _handle_query_blocks(policy: ServerPolicy, args: dict[str, Any]) -> dict[str, Any]:
    _validate_args(args, allowed={"trace", "start_leaf", "limit", "root_index"}, required={"trace"})
    trace_raw = _req_str(args, "trace")
    start_leaf = _opt_int(args, "start_leaf", 0, 0, 1_000_000)
    limit = _opt_int(args, "limit", DEFAULT_BLOCKS_LIMIT, 1, MAX_BLOCKS_LIMIT)
    root_index = _opt_root_index(args)
    _, trace_path = resolve_safe_read_path(policy, trace_raw, TRACE_EXTENSIONS, root_index)

    rc, payload, stderr_text = run_cli_json(
        policy.cli_bin,
        ["studio-blocks", str(trace_path), "--start-leaf", str(start_leaf), "--limit", str(limit)],
        max_stdout_bytes=policy.max_stdout_bytes,
        timeout_sec=policy.timeout_sec,
    )
    if rc != 0:
        return _tool_result(
            f"Block query failed (exit {rc}): {stderr_text or payload.get('verdict', 'error')}",
            {"exit_code": rc, "error": payload},
            is_error=True,
        )
    blocks = payload.get("blocks") or []
    text = (
        f"Returned {len(blocks)} block(s) starting at leaf {payload.get('start_leaf')} "
        f"of {payload.get('leaf_count')} total ({payload.get('event_count')} events)."
    )
    return _tool_result(text, payload)


def _handle_expand_range(policy: ServerPolicy, args: dict[str, Any]) -> dict[str, Any]:
    _validate_args(args, allowed={"trace", "start", "count", "root_index"}, required={"trace"})
    trace_raw = _req_str(args, "trace")
    start = _opt_int(args, "start", 0, 0, 100_000_000)
    count = _opt_int(args, "count", DEFAULT_RANGE_COUNT, 1, MAX_RANGE_COUNT)
    root_index = _opt_root_index(args)
    _, trace_path = resolve_safe_read_path(policy, trace_raw, TRACE_EXTENSIONS, root_index)

    rc, payload, stderr_text = run_cli_json(
        policy.cli_bin,
        ["studio-range", str(trace_path), "--start", str(start), "--count", str(count)],
        max_stdout_bytes=policy.max_stdout_bytes,
        timeout_sec=policy.timeout_sec,
    )
    if rc != 0:
        return _tool_result(
            f"Range expand failed (exit {rc}): {stderr_text or payload.get('verdict', 'error')}",
            {"exit_code": rc, "error": payload},
            is_error=True,
        )
    text = (
        f"Expanded {payload.get('returned')} event(s) from pos {payload.get('start')} "
        f"of {payload.get('total_events')} (cross_edges={len(payload.get('cross_edges') or [])})."
    )
    return _tool_result(text, payload)


def _handle_check_invariants(policy: ServerPolicy, args: dict[str, Any]) -> dict[str, Any]:
    _validate_args(
        args,
        allowed={"trace", "spec", "bundle", "enforce_causal_order", "root_index"},
        required={"trace", "spec"},
    )
    trace_raw = _req_str(args, "trace")
    spec_raw = _req_str(args, "spec")
    bundle_raw = _opt_str(args, "bundle")
    enforce = _opt_bool(args, "enforce_causal_order", False)
    root_index = _opt_root_index(args)

    troot, trace_path = resolve_safe_read_path(policy, trace_raw, TRACE_EXTENSIONS, root_index)
    sroot, spec_path = resolve_safe_read_path(policy, spec_raw, SPEC_EXTENSIONS, root_index)
    roots_used = [(troot.index, "trace"), (sroot.index, "spec")]
    bpath: Path | None = None
    if bundle_raw:
        broot, bpath = resolve_safe_read_path(policy, bundle_raw, BUNDLE_EXTENSIONS, root_index)
        roots_used.append((broot.index, "bundle"))
    _ensure_same_root(roots_used)

    cli_args = ["check-cpg", str(trace_path), "--spec", str(spec_path)]
    if enforce:
        cli_args.append("--enforce-causal-order")
    rc, payload, stderr_text = run_cli_json(
        policy.cli_bin,
        cli_args,
        max_stdout_bytes=policy.max_stdout_bytes,
        timeout_sec=policy.timeout_sec,
    )
    report = payload.get("report")
    if not isinstance(report, dict):
        return _tool_result(
            f"Invariant check failed (exit {rc}): {stderr_text or payload.get('verdict', 'error')}",
            {"exit_code": rc, "error": payload, "stderr": stderr_text},
            is_error=True,
        )

    raw_status = str(report.get("status", ""))
    verdict = _normalize_monitor_verdict(raw_status)
    bundle_check: dict[str, object] | None = None
    conflict_reason: str | None = None

    if bpath is not None:
        spec_hash = report.get("spec_hash")
        src_rc, src_sum, _ = run_cli_json(
            policy.cli_bin,
            ["studio-summary", str(trace_path)],
            max_stdout_bytes=policy.max_stdout_bytes,
            timeout_sec=policy.timeout_sec,
        )
        live_root = (src_sum.get("trace") or {}).get("merkle_root") if src_rc == 0 else None
        if not _is_hex64(spec_hash) or not _is_hex64(live_root):
            verdict = "CONFLICT"
            conflict_reason = "unable to verify live trace Merkle root or spec_hash against bundle"
        else:
            verify_args = [
                "bundle-verify",
                str(bpath),
                "--expected-spec-hash",
                spec_hash.lower(),
                "--expected-root",
                live_root.lower(),
            ]
            if enforce:
                verify_args.append("--require-causal-order")
            brc, bpayload, _ = run_cli_json(
                policy.cli_bin,
                verify_args,
                max_stdout_bytes=policy.max_stdout_bytes,
                timeout_sec=policy.timeout_sec,
            )
            bundle_check = bpayload
            if brc != 0:
                verdict = "CONFLICT"
                conflict_reason = "bundle verification failed against supplied trace/spec/causal-order"
            else:
                b_status = _normalize_monitor_verdict(str(bpayload.get("monitor_status", "")))
                if b_status != verdict:
                    verdict = "CONFLICT"
                    conflict_reason = f"live monitor returned {raw_status} while verified bundle recorded {b_status}"

    out: dict[str, object] = {
        "verdict": verdict,
        "raw_status": raw_status,
        "exit_code": rc,
        "saw_gap": bool(report.get("saw_gap", False)),
        "saw_truncation": bool(report.get("saw_truncation", False)),
        "causal_order_checked": bool(report.get("causal_order_checked", False)),
        "causal_order_valid": bool(report.get("causal_order_valid", False)),
        "first_violating_rule_id": report.get("first_violating_rule_id", ""),
        "first_violating_event_id": report.get("first_violating_event_id", "0"),
        "report": report,
        "bundle_check": bundle_check,
        "conflict_reason": conflict_reason,
    }
    detail = ""
    if verdict == "VIOLATED":
        detail = f" rule={report.get('first_violating_rule_id')} event={report.get('first_violating_event_id')}"
    elif verdict == "INCONCLUSIVE_DUE_TO_GAP":
        detail = " (missing evidence/gap/truncation prevents certification)"
    elif verdict == "CONFLICT" and conflict_reason:
        detail = f" ({conflict_reason})"
    return _tool_result(f"Monitor verdict: {verdict}{detail}", out)


def _handle_causal_cone(policy: ServerPolicy, args: dict[str, Any]) -> dict[str, Any]:
    _validate_args(
        args,
        allowed={"trace", "spec", "enforce_causal_order", "max_nodes", "root_index"},
        required={"trace", "spec"},
    )
    trace_raw = _req_str(args, "trace")
    spec_raw = _req_str(args, "spec")
    enforce = _opt_bool(args, "enforce_causal_order", False)
    max_nodes = _opt_int(args, "max_nodes", DEFAULT_CONE_NODES, 1, MAX_CONE_NODES)
    root_index = _opt_root_index(args)

    troot, trace_path = resolve_safe_read_path(policy, trace_raw, TRACE_EXTENSIONS, root_index)
    sroot, spec_path = resolve_safe_read_path(policy, spec_raw, SPEC_EXTENSIONS, root_index)
    _ensure_same_root([(troot.index, "trace"), (sroot.index, "spec")])

    cli_args = ["studio-summary", str(trace_path), "--spec", str(spec_path)]
    if enforce:
        cli_args.append("--enforce-causal-order")
    rc, payload, stderr_text = run_cli_json(
        policy.cli_bin,
        cli_args,
        max_stdout_bytes=policy.max_stdout_bytes,
        timeout_sec=policy.timeout_sec,
    )
    if rc != 0 or not isinstance(payload.get("monitor"), dict):
        return _tool_result(
            f"Causal cone query failed (exit {rc}): {stderr_text or payload.get('verdict', 'error')}",
            {"exit_code": rc, "error": payload},
            is_error=True,
        )

    mon = payload["monitor"]
    raw_status = str(mon.get("status", ""))
    verdict = _normalize_monitor_verdict(raw_status)
    node_ids = list(mon.get("backward_cone_ids") or [])
    edges = list(mon.get("backward_cone_edges") or [])
    truncated = bool(mon.get("cone_truncated", False))
    gap_obscured = bool(mon.get("cone_gap_obscured", False)) or bool(mon.get("saw_gap", False))
    if verdict == "INCONCLUSIVE_DUE_TO_GAP":
        gap_obscured = True

    if len(node_ids) > max_nodes:
        # Keep the tail containing highest/latest IDs plus violating event if present.
        viol_id = str(mon.get("first_violating_event_id", "0"))
        kept = node_ids[-max_nodes:]
        if viol_id != "0" and viol_id not in kept:
            kept[-1] = viol_id
        kept_set = set(kept)
        node_ids = kept
        edges = [e for e in edges if str(e.get("src")) in kept_set and str(e.get("dst")) in kept_set]
        truncated = True

    out: dict[str, object] = {
        "verdict": verdict,
        "raw_status": raw_status,
        "first_violating_rule_id": mon.get("first_violating_rule_id", ""),
        "first_violating_event_id": mon.get("first_violating_event_id", "0"),
        "first_violating_step": mon.get("first_violating_step", "0"),
        "first_violation_reason": mon.get("first_violation_reason", ""),
        "backward_cone_ids": node_ids,
        "backward_cone_edges": edges,
        "truncated": truncated,
        "gap_obscured": gap_obscured,
        "saw_truncation": bool(mon.get("saw_truncation", False)),
    }
    text = (
        f"Verdict={verdict} rule={out['first_violating_rule_id']} "
        f"event={out['first_violating_event_id']} cone_nodes={len(node_ids)} "
        f"cone_edges={len(edges)} truncated={truncated} gap_obscured={gap_obscured}"
    )
    return _tool_result(text, out)


def _handle_diff_traces(policy: ServerPolicy, args: dict[str, Any]) -> dict[str, Any]:
    _validate_args(
        args,
        allowed={"baseline", "candidate", "max_ranges", "root_index"},
        required={"baseline", "candidate"},
    )
    base_raw = _req_str(args, "baseline")
    cand_raw = _req_str(args, "candidate")
    max_ranges = _opt_int(args, "max_ranges", DEFAULT_DIFF_RANGES, 1, MAX_DIFF_RANGES)
    root_index = _opt_root_index(args)

    broot, base_path = resolve_safe_read_path(policy, base_raw, TRACE_EXTENSIONS, root_index)
    croot, cand_path = resolve_safe_read_path(policy, cand_raw, TRACE_EXTENSIONS, root_index)
    _ensure_same_root([(broot.index, "baseline"), (croot.index, "candidate")])

    rc, payload, stderr_text = run_cli_json(
        policy.cli_bin,
        ["diff-cpg", str(base_path), str(cand_path), "--max-ranges", str(max_ranges)],
        max_stdout_bytes=policy.max_stdout_bytes,
        timeout_sec=policy.timeout_sec,
    )
    if rc != 0:
        return _tool_result(
            f"Diff failed (exit {rc}): {stderr_text or payload.get('verdict', 'error')}",
            {"exit_code": rc, "error": payload},
            is_error=True,
        )

    first_div: dict[str, object] | None = None
    ranges = payload.get("ranges") or []
    if not payload.get("identical") and ranges:
        r0 = ranges[0]
        start_str = str(r0.get("start", "0"))
        count_val = min(max(int(str(r0.get("count", "1")), 10), 1), 4)
        try:
            brc, brange, _ = run_cli_json(
                policy.cli_bin,
                ["studio-range", str(base_path), "--start", start_str, "--count", str(count_val)],
                max_stdout_bytes=policy.max_stdout_bytes,
                timeout_sec=policy.timeout_sec,
            )
            crc, crange, _ = run_cli_json(
                policy.cli_bin,
                ["studio-range", str(cand_path), "--start", start_str, "--count", str(count_val)],
                max_stdout_bytes=policy.max_stdout_bytes,
                timeout_sec=policy.timeout_sec,
            )
            first_div = {
                "start": start_str,
                "count": str(r0.get("count", "0")),
                "baseline_events": brange.get("events", []) if brc == 0 else [],
                "candidate_events": crange.get("events", []) if crc == 0 else [],
            }
        except McpError:
            first_div = {"start": start_str, "count": str(r0.get("count", "0")), "snapshot_error": True}

    out = dict(payload)
    out["first_divergence"] = first_div
    if payload.get("identical"):
        text = f"Traces are Merkle-identical (root={str(payload.get('baseline_root', ''))[:16]}...)."
    else:
        r0_desc = f"first range start={ranges[0].get('start')} count={ranges[0].get('count')}" if ranges else "lengths differ"
        text = f"Traces differ ({len(ranges)} range(s), truncated={payload.get('truncated')}): {r0_desc}."
    return _tool_result(text, out)


def _handle_verify_bundle(policy: ServerPolicy, args: dict[str, Any]) -> dict[str, Any]:
    _validate_args(
        args,
        allowed={
            "bundle",
            "expected_spec_hash",
            "expected_root",
            "require_causal_order",
            "recheck_monitor",
            "root_index",
        },
        required={"bundle"},
    )
    bundle_raw = _req_str(args, "bundle")
    exp_spec = _opt_str(args, "expected_spec_hash")
    exp_root = _opt_str(args, "expected_root")
    req_causal = _opt_bool(args, "require_causal_order", False)
    recheck = _opt_bool(args, "recheck_monitor", True)
    root_index = _opt_root_index(args)

    _, bundle_path = resolve_safe_read_path(policy, bundle_raw, BUNDLE_EXTENSIONS, root_index)
    cli_args = ["bundle-verify", str(bundle_path)]
    if exp_spec is not None:
        cli_args.extend(["--expected-spec-hash", validate_hex64(exp_spec, "expected_spec_hash")])
    if exp_root is not None:
        cli_args.extend(["--expected-root", validate_hex64(exp_root, "expected_root")])
    if req_causal:
        cli_args.append("--require-causal-order")
    if not recheck:
        cli_args.append("--no-recheck-monitor")

    rc, payload, stderr_text = run_cli_json(
        policy.cli_bin,
        cli_args,
        max_stdout_bytes=policy.max_stdout_bytes,
        timeout_sec=policy.timeout_sec,
    )
    if rc != 0:
        return _tool_result(
            f"Bundle verification FAILED (exit {rc}): {stderr_text or payload.get('verdict', 'rejected')}",
            {"verified": False, "exit_code": rc, "error": payload, "stderr": stderr_text},
            is_error=True,
        )
    mon_v = _normalize_monitor_verdict(str(payload.get("monitor_status", "")))
    out = dict(payload)
    out["verified"] = True
    out["monitor_verdict"] = mon_v
    text = (
        f"Bundle VERIFIED: monitor={mon_v} rechecked={payload.get('monitor_rechecked')} "
        f"causal_order_checked={payload.get('causal_order_checked')} "
        f"saw_gap={payload.get('saw_gap')} minimized={payload.get('minimized')}"
    )
    return _tool_result(text, out)


def _handle_stitch_summary(policy: ServerPolicy, args: dict[str, Any]) -> dict[str, Any]:
    _validate_args(
        args,
        allowed={"inputs", "trace", "spec", "strict_no_gaps", "out_path", "force", "root_index"},
    )
    inputs_raw = args.get("inputs")
    trace_raw = _opt_str(args, "trace")
    spec_raw = _opt_str(args, "spec")
    strict_no_gaps = _opt_bool(args, "strict_no_gaps", False)
    out_raw = _opt_str(args, "out_path")
    force = _opt_bool(args, "force", False)
    root_index = _opt_root_index(args)

    has_inputs = "inputs" in args and args["inputs"] is not None
    has_trace = trace_raw is not None
    if has_inputs == has_trace:
        raise McpError(ERR_INVALID_PARAMS, "provide exactly one of 'inputs' or 'trace'")

    if trace_raw:
        if out_raw or strict_no_gaps or force:
            raise McpError(
                ERR_INVALID_PARAMS,
                "'out_path', 'strict_no_gaps', and 'force' apply only with 'inputs'",
            )
        summary_resp = _handle_trace_summary(
            policy,
            {
                "trace": trace_raw,
                **({"spec": spec_raw} if spec_raw else {}),
                **({"root_index": root_index} if root_index is not None else {}),
            },
        )
        sc = summary_resp["structuredContent"]
        tinfo = sc.get("trace") or {}
        if isinstance(tinfo, dict):
            sc["stitch_status"] = (
                "INCONCLUSIVE_DUE_TO_GAP"
                if (tinfo.get("saw_gap") or tinfo.get("saw_truncation"))
                else "INSPECTED_NO_GAPS_RECORDED"
            )
        return summary_resp

    if not isinstance(inputs_raw, list) or not inputs_raw or len(inputs_raw) > MAX_STITCH_INPUTS:
        raise McpError(ERR_INVALID_PARAMS, f"'inputs' must be a list of 1..{MAX_STITCH_INPUTS} paths")
    input_paths: list[Path] = []
    roots_used: list[tuple[int, str]] = []
    for idx, item in enumerate(inputs_raw):
        if not isinstance(item, str) or not item:
            raise McpError(ERR_INVALID_PARAMS, "each entry in 'inputs' must be a non-empty string")
        iroot, p = resolve_safe_read_path(policy, item, RFTB_ONLY_EXTENSIONS, root_index)
        roots_used.append((iroot.index, f"inputs[{idx}]"))
        input_paths.append(p)
    _ensure_same_root(roots_used)

    if out_raw:
        _, out_target = resolve_safe_write_path(
            policy, out_raw, RFTB_ONLY_EXTENSIONS, root_index=root_index, force=force
        )
        cli_args = ["stitch", *[str(p) for p in input_paths], "--out", str(out_target)]
        if strict_no_gaps:
            cli_args.append("--strict-no-gaps")
        if force:
            cli_args.append("--force")
        rc, payload, stderr_text = run_cli_json(
            policy.cli_bin,
            cli_args,
            max_stdout_bytes=policy.max_stdout_bytes,
            timeout_sec=policy.timeout_sec,
        )
    else:
        with tempfile.TemporaryDirectory(prefix="rf_mcp_stitch_") as td:
            tmp_out = Path(td) / "stitched.rftb"
            cli_args = ["stitch", *[str(p) for p in input_paths], "--out", str(tmp_out), "--force"]
            if strict_no_gaps:
                cli_args.append("--strict-no-gaps")
            rc, payload, stderr_text = run_cli_json(
                policy.cli_bin,
                cli_args,
                max_stdout_bytes=policy.max_stdout_bytes,
                timeout_sec=policy.timeout_sec,
            )

    if rc != 0:
        return _tool_result(
            f"Stitch failed (exit {rc}): {stderr_text or payload.get('verdict', 'error')}",
            {"exit_code": rc, "error": payload, "stderr": stderr_text},
            is_error=True,
        )

    out = dict(payload)
    edges = list(out.get("cross_node_edges") or [])
    if len(edges) > MAX_STITCH_EDGES_PREVIEW:
        out["cross_node_edges"] = edges[:MAX_STITCH_EDGES_PREVIEW]
        out["cross_node_edges_truncated"] = True
    has_gap = bool(
        out.get("has_gaps")
        or out.get("has_truncation")
        or int(str(out.get("orphaned_recvs", "0")), 10) > 0
        or int(str(out.get("unmatched_sends", "0")), 10) > 0
    )
    out["stitch_status"] = "INCONCLUSIVE_DUE_TO_GAP" if has_gap else "COMPLETE"
    text = (
        f"Stitched {out.get('node_count')} node(s): status={out['stitch_status']} "
        f"matched_links={out.get('matched_links')} orphaned_recvs={out.get('orphaned_recvs')} "
        f"unmatched_sends={out.get('unmatched_sends')} duplicates={out.get('duplicate_deliveries')} "
        f"has_gaps={out.get('has_gaps')} has_truncation={out.get('has_truncation')}"
    )
    return _tool_result(text, out)


def _handle_export_formal(policy: ServerPolicy, args: dict[str, Any]) -> dict[str, Any]:
    _validate_args(
        args,
        allowed={"trace", "format", "spec", "out_path", "force", "root_index"},
        required={"trace", "format"},
    )
    trace_raw = _req_str(args, "trace")
    fmt = _opt_enum(args, "format", ("tla", "smt"))
    assert fmt is not None
    spec_raw = _opt_str(args, "spec")
    out_raw = _opt_str(args, "out_path")
    force = _opt_bool(args, "force", False)
    root_index = _opt_root_index(args)

    troot, trace_path = resolve_safe_read_path(policy, trace_raw, TRACE_EXTENSIONS, root_index)
    spec_path: Path | None = None
    if fmt == "smt" and not spec_raw:
        raise McpError(ERR_INVALID_PARAMS, "format='smt' requires 'spec'")
    if spec_raw:
        sroot, spec_path = resolve_safe_read_path(policy, spec_raw, SPEC_EXTENSIONS, root_index)
        _ensure_same_root([(troot.index, "trace"), (sroot.index, "spec")])

    if out_raw:
        if fmt == "tla":
            _, out_target = resolve_safe_write_path(
                policy, out_raw, None, root_index=root_index, expect_dir=True, force=force
            )
            cli_args = ["export-tla", str(trace_path), "--out-dir", str(out_target)]
        else:
            _, out_target = resolve_safe_write_path(
                policy, out_raw, WRITE_FORMAL_EXTENSIONS, root_index=root_index, force=force
            )
            cli_args = ["export-smt", str(trace_path), "--out", str(out_target)]
        if spec_path is not None:
            cli_args.extend(["--spec", str(spec_path)])
        if force:
            cli_args.append("--force")
        rc, payload, stderr_text = run_cli_json(
            policy.cli_bin,
            cli_args,
            max_stdout_bytes=policy.max_stdout_bytes,
            timeout_sec=policy.timeout_sec,
        )
        if rc != 0:
            return _tool_result(
                f"Formal export failed (exit {rc}): {stderr_text or payload.get('verdict', 'error')}",
                {"exit_code": rc, "error": payload},
                is_error=True,
            )
        return _tool_result(
            f"Exported {fmt.upper()} artifacts to allowlisted path.",
            {"format": fmt, "written": True, "out_path": out_raw, "cli": payload},
        )

    with tempfile.TemporaryDirectory(prefix="rf_mcp_export_") as td:
        td_path = Path(td)
        if fmt == "tla":
            tla_dir = td_path / "tla"
            cli_args = ["export-tla", str(trace_path), "--out-dir", str(tla_dir), "--force"]
            if spec_path is not None:
                cli_args.extend(["--spec", str(spec_path)])
            rc, payload, stderr_text = run_cli_json(
                policy.cli_bin,
                cli_args,
                max_stdout_bytes=policy.max_stdout_bytes,
                timeout_sec=policy.timeout_sec,
            )
            if rc != 0:
                return _tool_result(
                    f"TLA+ export failed (exit {rc}): {stderr_text or payload.get('verdict', 'error')}",
                    {"exit_code": rc, "error": payload},
                    is_error=True,
                )
            files_out: dict[str, dict[str, object]] = {}
            for name in sorted(p.name for p in tla_dir.iterdir()):
                fp = tla_dir / name
                text_data, trunc = read_regular_text_bounded(fp, MAX_TEXT_PREVIEW_BYTES)
                files_out[name] = {"content": text_data, "truncated": trunc}
            return _tool_result(
                f"Generated TLA+ preview ({', '.join(files_out.keys())}).",
                {"format": "tla", "written": False, "cli": payload, "files": files_out},
            )

        smt_file = td_path / "trace.smt2"
        assert spec_path is not None
        cli_args = ["export-smt", str(trace_path), "--spec", str(spec_path), "--out", str(smt_file), "--force"]
        rc, payload, stderr_text = run_cli_json(
            policy.cli_bin,
            cli_args,
            max_stdout_bytes=policy.max_stdout_bytes,
            timeout_sec=policy.timeout_sec,
        )
        if rc != 0:
            return _tool_result(
                f"SMT-LIB2 export failed (exit {rc}): {stderr_text or payload.get('verdict', 'error')}",
                {"exit_code": rc, "error": payload},
                is_error=True,
            )
        smt_text, trunc = read_regular_text_bounded(smt_file, MAX_TEXT_PREVIEW_BYTES)
        return _tool_result(
            f"Generated SMT-LIB2 preview (truncated={trunc}).",
            {
                "format": "smt",
                "written": False,
                "cli": payload,
                "smt2_preview": smt_text,
                "truncated": trunc,
            },
        )


def _handle_minimize_fault(policy: ServerPolicy, args: dict[str, Any]) -> dict[str, Any]:
    if not policy.allow_exec:
        raise McpError(
            ERR_PERMISSION_DENIED,
            "replayfold_minimize_fault is disabled by default; restart replayfold-mcp with --allow-exec",
        )
    _validate_args(
        args,
        allowed={"trace", "strategy", "budget", "checkpoint_cache", "out_path", "force", "root_index"},
        required={"trace"},
    )
    trace_raw = _req_str(args, "trace")
    strategy = _opt_enum(args, "strategy", REDUCE_STRATEGIES, "ddmin")
    assert strategy is not None
    budget = _opt_int(args, "budget", DEFAULT_REDUCE_BUDGET, 1, MAX_REDUCE_BUDGET)
    use_cache = _opt_bool(args, "checkpoint_cache", False)
    out_raw = _opt_str(args, "out_path")
    force = _opt_bool(args, "force", False)
    root_index = _opt_root_index(args)

    _, trace_path = resolve_safe_read_path(policy, trace_raw, JSONL_EXTENSIONS, root_index)

    if out_raw:
        _, out_target = resolve_safe_write_path(
            policy, out_raw, JSONL_EXTENSIONS, root_index=root_index, force=force
        )
        cli_args = [
            "reduce",
            str(trace_path),
            "--strategy",
            strategy,
            "--budget",
            str(budget),
            "--out",
            str(out_target),
        ]
        if use_cache:
            cli_args.append("--checkpoint-cache")
        if force:
            cli_args.append("--force")
        rc, payload, stderr_text = run_cli_json(
            policy.cli_bin,
            cli_args,
            max_stdout_bytes=policy.max_stdout_bytes,
            timeout_sec=policy.timeout_sec,
        )
        if rc != 0:
            return _tool_result(
                f"Reduction returned exit {rc}: {stderr_text or payload.get('outcome', 'error')}",
                {"exit_code": rc, "written": False, "verification": payload},
                is_error=True,
            )
        outcome = payload.get("outcome", "unknown")
        return _tool_result(
            f"Reduce ({strategy}, outcome={outcome}): {payload.get('original_count')} -> {payload.get('reduced_count')} events.",
            {"exit_code": rc, "written": True, "out_path": out_raw, "verification": payload},
        )

    with tempfile.TemporaryDirectory(prefix="rf_mcp_reduce_") as td:
        tmp_out = Path(td) / "reduced.jsonl"
        cli_args = [
            "reduce",
            str(trace_path),
            "--strategy",
            strategy,
            "--budget",
            str(budget),
            "--out",
            str(tmp_out),
            "--force",
        ]
        if use_cache:
            cli_args.append("--checkpoint-cache")
        rc, payload, stderr_text = run_cli_json(
            policy.cli_bin,
            cli_args,
            max_stdout_bytes=policy.max_stdout_bytes,
            timeout_sec=policy.timeout_sec,
        )
        if rc != 0:
            return _tool_result(
                f"Reduction returned exit {rc}: {stderr_text or payload.get('outcome', 'error')}",
                {"exit_code": rc, "written": False, "verification": payload},
                is_error=True,
            )
        preview = ""
        trunc = False
        if tmp_out.is_file():
            preview, trunc = read_regular_text_bounded(tmp_out, 32 * 1024)
        outcome = payload.get("outcome", "unknown")
        return _tool_result(
            f"Reduce ({strategy}, outcome={outcome}): {payload.get('original_count')} -> {payload.get('reduced_count')} events.",
            {
                "exit_code": rc,
                "written": False,
                "verification": payload,
                "reduced_preview": preview,
                "truncated": trunc,
            },
        )


def _handle_replay(policy: ServerPolicy, args: dict[str, Any]) -> dict[str, Any]:
    if not policy.allow_exec:
        raise McpError(
            ERR_PERMISSION_DENIED,
            "replayfold_replay is disabled by default; restart replayfold-mcp with --allow-exec",
        )
    _validate_args(
        args,
        allowed={"trace", "policy", "validate_full_history", "spec", "root_index"},
        required={"trace"},
    )
    trace_raw = _req_str(args, "trace")
    replay_policy = _opt_enum(args, "policy", ("faulty", "fixed"), "faulty")
    assert replay_policy is not None
    validate_full = _opt_bool(args, "validate_full_history", False)
    spec_raw = _opt_str(args, "spec")
    root_index = _opt_root_index(args)

    troot, trace_path = resolve_safe_read_path(
        policy, trace_raw, JSONL_EXTENSIONS | RFTB_ONLY_EXTENSIONS, root_index
    )
    ext = trace_path.suffix.lower()
    if ext == ".jsonl":
        if spec_raw is not None:
            raise McpError(ERR_INVALID_PARAMS, "'spec' applies only to .rftb replay-service traces")
        cli_args = ["replay", str(trace_path), "--policy", replay_policy]
        if validate_full:
            cli_args.append("--validate-full-history")
    else:
        if "policy" in args and args["policy"] is not None:
            raise McpError(ERR_INVALID_PARAMS, "'policy' applies only to .jsonl replay traces")
        if "validate_full_history" in args and args["validate_full_history"] is not None:
            raise McpError(ERR_INVALID_PARAMS, "'validate_full_history' applies only to .jsonl replay traces")
        cli_args = ["replay-service", str(trace_path)]
        if spec_raw is not None:
            sroot, spec_path = resolve_safe_read_path(policy, spec_raw, SPEC_EXTENSIONS, root_index)
            _ensure_same_root([(troot.index, "trace"), (sroot.index, "spec")])
            cli_args.extend(["--spec", str(spec_path)])

    rc, payload, stderr_text = run_cli_json(
        policy.cli_bin,
        cli_args,
        max_stdout_bytes=policy.max_stdout_bytes,
        timeout_sec=policy.timeout_sec,
    )
    if ext == ".jsonl":
        verdict_raw = str(payload.get("verdict") or "")
        verdict_norm = _normalize_monitor_verdict(verdict_raw)
        is_err = rc not in (0, 10)
    else:
        mon_st = payload.get("monitor_status")
        if mon_st:
            verdict_norm = _normalize_monitor_verdict(str(mon_st))
            # Never certify SATISFIED if producer_crashed / input_truncated metadata flagged gaps.
            if verdict_norm == "SATISFIED" and payload.get("saw_gaps"):
                verdict_norm = "INCONCLUSIVE_DUE_TO_GAP"
            is_err = rc not in (0, 1, 3)
        else:
            if rc != 0:
                verdict_norm = _normalize_monitor_verdict(str(payload.get("verdict") or ""))
            elif payload.get("saw_gaps"):
                verdict_norm = "INCONCLUSIVE_DUE_TO_GAP"
            else:
                verdict_norm = "LOADED_NO_SPEC"
            is_err = rc != 0
    out = dict(payload)
    out["exit_code"] = rc
    out["normalized_verdict"] = verdict_norm
    text = f"Replay completed (exit {rc}): verdict={verdict_norm}"
    if is_err and stderr_text:
        text += f" ({stderr_text})"
    return _tool_result(text, out, is_error=is_err)


_PLUGIN_ID_RE = re.compile(r"^[a-z0-9][a-z0-9_-]*(\.[a-z0-9][a-z0-9_-]*)+$")
_PLUGIN_CMD_RE = re.compile(r"^[a-z0-9][a-z0-9._-]{0,127}$")
_PLUGIN_DATA_EXTENSIONS = frozenset(
    {".xml", ".json", ".jsonl", ".csv", ".log", ".rftb", ".rftf", ".cpg", ".rfbundle"}
)
_PLUGIN_SRC_EXTENSIONS = frozenset({".c", ".cc", ".cpp", ".cxx", ".h", ".hh", ".hpp", ".hxx"})
_PLUGIN_EXACT_PATH_KEYS = frozenset({"path", "file", "dir", "target", "binary", "report", "log", "input", "output"})
_PLUGIN_PATH_SUFFIXES = ("_path", "_file", "_dir")


def _is_plugin_path_key(key: str) -> bool:
    low = key.lower()
    return low in _PLUGIN_EXACT_PATH_KEYS or low.endswith(_PLUGIN_PATH_SUFFIXES)


def _handle_list_plugins(policy: ServerPolicy, args: dict[str, Any]) -> dict[str, Any]:
    _validate_args(args, allowed=set())
    if not policy.plugin_dirs:
        return _tool_result(
            "No --plugin-dir allowlist configured; 0 plugin(s) exposed to MCP.",
            {"command": "plugin-list", "plugins": [], "errors": []},
        )
    cli_args = ["plugin", "list", "--json"]
    for pdir in policy.plugin_dirs:
        cli_args.extend(["--plugin-dir", str(pdir)])
    rc, payload, stderr_text = run_cli_json(
        policy.cli_bin,
        cli_args,
        max_stdout_bytes=policy.max_stdout_bytes,
        timeout_sec=policy.timeout_sec,
    )
    if rc != 0:
        return _tool_result(
            f"Plugin list failed (exit {rc}): {stderr_text or 'error'}",
            {"exit_code": rc, "error": payload, "stderr": stderr_text},
            is_error=True,
        )
    plugins = payload.get("plugins") or []
    return _tool_result(f"Discovered {len(plugins)} plugin(s).", payload)


def _handle_run_plugin(policy: ServerPolicy, args: dict[str, Any]) -> dict[str, Any]:
    if not policy.allow_exec:
        raise McpError(
            ERR_PERMISSION_DENIED,
            "replayfold_run_plugin is disabled by default; restart replayfold-mcp with --allow-exec",
        )
    if not policy.plugin_dirs:
        raise McpError(
            ERR_PERMISSION_DENIED,
            "replayfold_run_plugin requires explicit --plugin-dir allowlist on replayfold-mcp",
        )
    _validate_args(
        args,
        allowed={"plugin_id", "command", "args", "timeout_ms", "root_index"},
        required={"plugin_id", "command"},
    )
    plugin_id = _req_str(args, "plugin_id")
    command = _req_str(args, "command")
    if len(plugin_id) > 128 or not _PLUGIN_ID_RE.fullmatch(plugin_id):
        raise McpError(ERR_INVALID_PARAMS, "invalid reverse-DNS plugin_id")
    if not _PLUGIN_CMD_RE.fullmatch(command) or command.endswith(".") or ".." in command:
        raise McpError(ERR_INVALID_PARAMS, "invalid plugin command identifier")
    timeout_ms = _opt_int(args, "timeout_ms", 10000, 50, 30000)
    root_index = _opt_root_index(args)
    raw_plugin_args = args.get("args")
    if raw_plugin_args is None:
        plugin_args: dict[str, Any] = {}
    elif isinstance(raw_plugin_args, dict):
        plugin_args = dict(raw_plugin_args)
    else:
        raise McpError(ERR_INVALID_PARAMS, "'args' must be a JSON object")

    # Reject nested objects/arrays to prevent hidden path traversal keys bypassing confinement.
    roots_used: list[tuple[int, str]] = []
    for k, val in list(plugin_args.items()):
        if not isinstance(k, str) or not k:
            raise McpError(ERR_INVALID_PARAMS, "plugin args keys must be non-empty strings")
        if isinstance(val, (dict, list)):
            raise McpError(
                ERR_INVALID_PARAMS,
                f"nested objects/arrays are not allowed in MCP plugin arg '{k}'",
            )
        if _is_plugin_path_key(k):
            if not isinstance(val, str) or not val:
                raise McpError(ERR_INVALID_PARAMS, f"plugin arg '{k}' must be a non-empty relative path")
            low = k.lower()
            if low == "target_path":
                aroot, resolved = resolve_safe_plugin_input_path(
                    policy,
                    val,
                    allowed_exts=_PLUGIN_SRC_EXTENSIONS | _PLUGIN_DATA_EXTENSIONS,
                    allow_dir=True,
                    root_index=root_index,
                )
            elif low == "binary_path":
                aroot, resolved = resolve_safe_plugin_input_path(
                    policy,
                    val,
                    allowed_exts=None,
                    allow_dir=False,
                    root_index=root_index,
                )
            else:
                aroot, resolved = resolve_safe_plugin_input_path(
                    policy,
                    val,
                    allowed_exts=_PLUGIN_DATA_EXTENSIONS | _PLUGIN_SRC_EXTENSIONS,
                    allow_dir=(low == "dir" or low.endswith("_dir")),
                    root_index=root_index,
                )
            roots_used.append((aroot.index, k))
            plugin_args[k] = str(resolved)
    _ensure_same_root(roots_used)

    args_json = json.dumps(plugin_args, separators=(",", ":"), ensure_ascii=False, allow_nan=False)
    if len(args_json.encode("utf-8")) > 65536:
        raise McpError(ERR_INVALID_PARAMS, "plugin 'args' exceeds 64 KiB cap")

    # Inspect declared capability first so --allow-exec is forwarded only for run_external_tool commands.
    pdir_flags: list[str] = []
    for pdir in policy.plugin_dirs:
        pdir_flags.extend(["--plugin-dir", str(pdir)])
    inspect_rc, inspect_payload, inspect_err = run_cli_json(
        policy.cli_bin,
        ["plugin", "inspect", *pdir_flags, "--json", "--", plugin_id],
        max_stdout_bytes=policy.max_stdout_bytes,
        timeout_sec=policy.timeout_sec,
    )
    if inspect_rc != 0:
        return _tool_result(
            f"Plugin '{plugin_id}' inspect failed (exit {inspect_rc}): {inspect_err or inspect_payload.get('verdict', 'error')}",
            {"exit_code": inspect_rc, "error": inspect_payload, "stderr": inspect_err},
            is_error=True,
        )
    cmd_cap = ""
    for cinfo in (inspect_payload.get("plugin") or {}).get("ui", {}).get("commands", []):
        if isinstance(cinfo, dict) and cinfo.get("id") == command:
            cmd_cap = str(cinfo.get("capability", ""))
            break

    with tempfile.TemporaryDirectory(prefix="rf_mcp_pargs_") as td:
        args_file = Path(td) / "args.json"
        args_file.write_text(args_json, encoding="utf-8", newline="\n")
        cli_args = [
            "plugin",
            "run",
            *pdir_flags,
            "--args-file",
            str(args_file),
            "--timeout-ms",
            str(timeout_ms),
            "--json",
        ]
        if cmd_cap == "run_external_tool":
            cli_args.append("--allow-exec")
        cli_args.extend(["--", plugin_id, command])
        rc, payload, stderr_text = run_cli_json(
            policy.cli_bin,
            cli_args,
            max_stdout_bytes=policy.max_stdout_bytes,
            timeout_sec=max(policy.timeout_sec, (timeout_ms / 1000.0) + 5.0),
        )
    if rc != 0:
        return _tool_result(
            f"Plugin '{plugin_id}' command '{command}' failed (exit {rc}): {stderr_text or payload.get('verdict', 'error')}",
            {"exit_code": rc, "error": payload, "stderr": stderr_text},
            is_error=True,
        )
    return _tool_result(f"Executed plugin '{plugin_id}' command '{command}'.", payload)


def _handle_time_travel_step(policy: ServerPolicy, args: dict[str, Any]) -> dict[str, Any]:
    _validate_args(
        args,
        allowed={"trace", "index", "watch", "stride", "root_index"},
        required={"trace"},
    )
    root_idx = _opt_root_index(args)
    trace_rel = _req_str(args, "trace")
    idx = _opt_int(args, "index", 0, 0, 100_000_000)
    stride = _opt_int(args, "stride", 16, 1, 4096)
    watch_raw = args.get("watch")
    watch_keys: list[str] = []
    if watch_raw is not None:
        if not isinstance(watch_raw, list) or len(watch_raw) > 32:
            raise McpError(ERR_INVALID_PARAMS, "'watch' must be an array of at most 32 strings")
        for wk in watch_raw:
            if (
                not isinstance(wk, str)
                or not wk
                or len(wk) > 128
                or "," in wk
                or any(ord(c) < 0x20 or ord(c) == 0x7F for c in wk)
            ):
                raise McpError(ERR_INVALID_PARAMS, "invalid watch key")
            watch_keys.append(wk)
    _, trace_path = resolve_safe_read_path(policy, trace_rel, TRACE_EXTENSIONS, root_idx)
    cli_args = ["step", str(trace_path), "--index", str(idx), "--stride", str(stride)]
    if watch_keys:
        cli_args.extend(["--watch", ",".join(watch_keys)])
    rc, payload, stderr_text = run_cli_json(
        policy.cli_bin, cli_args, max_stdout_bytes=policy.max_stdout_bytes, timeout_sec=policy.timeout_sec
    )
    if rc != 0:
        return _tool_result(
            f"Time-travel step failed (exit {rc}): {stderr_text or payload.get('verdict', 'error')}",
            {"exit_code": rc, "error": payload, "stderr": stderr_text},
            is_error=True,
        )
    return _tool_result(
        f"Step {payload.get('step_index')}/{payload.get('total_events')}: {len(payload.get('deltas', []))} state delta(s).",
        payload,
    )


def _handle_counterfactual(policy: ServerPolicy, args: dict[str, Any]) -> dict[str, Any]:
    if not policy.allow_exec:
        raise McpError(
            ERR_PERMISSION_DENIED,
            "replayfold_counterfactual is disabled by default; restart replayfold-mcp with --allow-exec",
        )
    _validate_args(
        args,
        allowed={"trace", "patches", "spec", "root_index"},
        required={"trace", "patches"},
    )
    root_idx = _opt_root_index(args)
    trace_rel = _req_str(args, "trace")
    spec_rel = _opt_str(args, "spec")
    patches = args.get("patches")
    if not isinstance(patches, list) or not patches or len(patches) > 64:
        raise McpError(ERR_INVALID_PARAMS, "'patches' must be a non-empty array of at most 64 objects")
    if any(not isinstance(p, dict) for p in patches):
        raise McpError(ERR_INVALID_PARAMS, "each entry in 'patches' must be an object")
    t_root, trace_path = resolve_safe_read_path(policy, trace_rel, TRACE_EXTENSIONS, root_idx)
    roots_used = [(t_root.index, "trace")]
    spec_path: Path | None = None
    if spec_rel is not None:
        s_root, spec_path = resolve_safe_read_path(policy, spec_rel, SPEC_EXTENSIONS, root_idx)
        roots_used.append((s_root.index, "spec"))
    _ensure_same_root(roots_used)
    with tempfile.TemporaryDirectory(prefix="rf_mcp_cf_") as td:
        pf = Path(td) / "patches.json"
        pf.write_text(
            json.dumps({"patches": patches}, separators=(",", ":"), allow_nan=False),
            encoding="utf-8",
            newline="\n",
        )
        cli_args = ["counterfactual", str(trace_path), "--patches", str(pf)]
        if spec_path is not None:
            cli_args.extend(["--spec", str(spec_path)])
        rc, payload, stderr_text = run_cli_json(
            policy.cli_bin, cli_args, max_stdout_bytes=policy.max_stdout_bytes, timeout_sec=policy.timeout_sec
        )
    if rc != 0:
        return _tool_result(
            f"Counterfactual replay failed (exit {rc}): {stderr_text or payload.get('verdict', 'error')}",
            {"exit_code": rc, "error": payload, "stderr": stderr_text},
            is_error=True,
        )
    return _tool_result(
        f"Counterfactual diff: identical={payload.get('identical_merkle')}, "
        f"first_div={payload.get('first_divergence_step')}, "
        f"verdict={payload.get('original_verdict')}->{payload.get('counterfactual_verdict')}.",
        payload,
    )


def _handle_parse_spec(policy: ServerPolicy, args: dict[str, Any]) -> dict[str, Any]:
    _validate_args(args, allowed={"spec", "root_index"}, required={"spec"})
    spec_rel = _req_str(args, "spec")
    root_idx = _opt_root_index(args)
    _, spec_path = resolve_safe_read_path(policy, spec_rel, SPEC_EXTENSIONS, root_idx)
    rc, payload, stderr_text = run_cli_json(
        policy.cli_bin,
        ["parse-spec", str(spec_path)],
        max_stdout_bytes=policy.max_stdout_bytes,
        timeout_sec=policy.timeout_sec,
    )
    if rc != 0:
        return _tool_result(
            f"Spec parse failed (exit {rc}): {stderr_text or payload.get('verdict', 'error')}",
            {"exit_code": rc, "error": payload, "stderr": stderr_text},
            is_error=True,
        )
    return _tool_result(
        f"Parsed spec '{payload.get('spec_id')}' with {payload.get('rule_count')} rule(s) "
        f"(hash {str(payload.get('spec_hash', ''))[:16]}...).",
        payload,
    )


def _handle_gate_report(policy: ServerPolicy, args: dict[str, Any]) -> dict[str, Any]:
    _validate_args(
        args,
        allowed={
            "baseline",
            "candidate",
            "spec",
            "max_diff_segments",
            "max_p99_us",
            "max_p99_regression_pct",
            "strict_gaps",
            "enforce_causal_order",
            "root_index",
        },
        required={"baseline", "candidate", "spec"},
    )
    root_idx = _opt_root_index(args)
    b_root, base_path = resolve_safe_read_path(policy, _req_str(args, "baseline"), TRACE_EXTENSIONS, root_idx)
    c_root, cand_path = resolve_safe_read_path(policy, _req_str(args, "candidate"), TRACE_EXTENSIONS, root_idx)
    s_root, spec_path = resolve_safe_read_path(policy, _req_str(args, "spec"), SPEC_EXTENSIONS, root_idx)
    _ensure_same_root([(b_root.index, "baseline"), (c_root.index, "candidate"), (s_root.index, "spec")])
    cli_args = ["gate", str(base_path), str(cand_path), "--spec", str(spec_path)]
    if "max_diff_segments" in args and args["max_diff_segments"] is not None:
        cli_args.extend(
            ["--max-diff-segments", str(_opt_int(args, "max_diff_segments", 0, 0, 1_000_000))]
        )
    if "max_p99_us" in args and args["max_p99_us"] is not None:
        cli_args.extend(["--max-p99-us", str(_opt_int(args, "max_p99_us", 0, 0, 1_000_000_000))])
    if "max_p99_regression_pct" in args and args["max_p99_regression_pct"] is not None:
        cli_args.extend(
            ["--max-p99-regression-pct", str(_opt_int(args, "max_p99_regression_pct", 0, 0, 100000))]
        )
    if not _opt_bool(args, "strict_gaps", True):
        cli_args.append("--no-strict-gaps")
    if _opt_bool(args, "enforce_causal_order", False):
        cli_args.append("--enforce-causal-order")
    rc, payload, stderr_text = run_cli_json(
        policy.cli_bin,
        cli_args,
        max_stdout_bytes=policy.max_stdout_bytes,
        timeout_sec=policy.timeout_sec,
    )
    if rc not in (0, 1, 3) or "verdict" not in payload:
        return _tool_result(
            f"CI gate failed to run (exit {rc}): {stderr_text or payload.get('verdict', 'error')}",
            {"exit_code": rc, "error": payload, "stderr": stderr_text},
            is_error=True,
        )
    verdict = str(payload.get("verdict", "UNKNOWN"))
    return _tool_result(
        f"CI Gate verdict={verdict} (exit {rc}) diff_segments={payload.get('diff_segments')} "
        f"monitor={payload.get('monitor_status')}.",
        {"exit_code": rc, **payload},
    )


def _handle_export_otel(policy: ServerPolicy, args: dict[str, Any]) -> dict[str, Any]:
    _validate_args(
        args,
        allowed={"trace", "format", "out_path", "force", "root_index"},
        required={"trace", "format"},
    )
    root_idx = _opt_root_index(args)
    fmt = _opt_enum(args, "format", ("chrome-trace", "otlp"))
    assert fmt is not None
    t_root, trace_path = resolve_safe_read_path(policy, _req_str(args, "trace"), TRACE_EXTENSIONS, root_idx)
    out_raw = _opt_str(args, "out_path")
    force = _opt_bool(args, "force", False)
    if out_raw is not None:
        if not policy.allow_write:
            raise McpError(
                ERR_PERMISSION_DENIED,
                "writing export output requires replayfold-mcp --allow-write",
            )
        o_root, out_path = resolve_safe_write_path(
            policy, out_raw, frozenset({".json"}), root_index=root_idx, force=force
        )
        _ensure_same_root([(t_root.index, "trace"), (o_root.index, "out_path")])
        cli_args = ["export-trace", str(trace_path), "--format", fmt, "--out", str(out_path)]
        if force:
            cli_args.append("--force")
        rc, payload, stderr_text = run_cli_json(
            policy.cli_bin,
            cli_args,
            max_stdout_bytes=policy.max_stdout_bytes,
            timeout_sec=policy.timeout_sec,
        )
        if rc != 0:
            return _tool_result(
                f"Export failed (exit {rc}): {stderr_text or payload.get('verdict', 'error')}",
                {"exit_code": rc, "error": payload, "stderr": stderr_text},
                is_error=True,
            )
        return _tool_result(f"Exported {fmt} trace to {out_raw} ({payload.get('events')} events).", payload)

    with tempfile.TemporaryDirectory(prefix="rf_mcp_otel_") as td:
        tmp_out = Path(td) / "export.json"
        rc, payload, stderr_text = run_cli_json(
            policy.cli_bin,
            ["export-trace", str(trace_path), "--format", fmt, "--out", str(tmp_out), "--force"],
            max_stdout_bytes=policy.max_stdout_bytes,
            timeout_sec=policy.timeout_sec,
        )
        if rc != 0:
            return _tool_result(
                f"Export failed (exit {rc}): {stderr_text or payload.get('verdict', 'error')}",
                {"exit_code": rc, "error": payload, "stderr": stderr_text},
                is_error=True,
            )
        preview, truncated = read_regular_text_bounded(tmp_out, MAX_TEXT_PREVIEW_BYTES)
    return _tool_result(
        f"Exported {fmt} preview ({len(preview)} chars{', truncated' if truncated else ''}).",
        {
            "format": fmt,
            "events": payload.get("events"),
            "bytes": payload.get("bytes"),
            "preview": preview,
            "truncated": truncated,
        },
    )


_TOOL_HANDLERS = {
    "replayfold_list_artifacts": _handle_list_artifacts,
    "replayfold_trace_summary": _handle_trace_summary,
    "replayfold_query_blocks": _handle_query_blocks,
    "replayfold_expand_range": _handle_expand_range,
    "replayfold_check_invariants": _handle_check_invariants,
    "replayfold_causal_cone": _handle_causal_cone,
    "replayfold_diff_traces": _handle_diff_traces,
    "replayfold_verify_bundle": _handle_verify_bundle,
    "replayfold_stitch_summary": _handle_stitch_summary,
    "replayfold_export_formal": _handle_export_formal,
    "replayfold_minimize_fault": _handle_minimize_fault,
    "replayfold_replay": _handle_replay,
    "replayfold_list_plugins": _handle_list_plugins,
    "replayfold_run_plugin": _handle_run_plugin,
    "replayfold_time_travel_step": _handle_time_travel_step,
    "replayfold_counterfactual": _handle_counterfactual,
    "replayfold_parse_spec": _handle_parse_spec,
    "replayfold_gate_report": _handle_gate_report,
    "replayfold_export_otel": _handle_export_otel,
}


def call_tool(policy: ServerPolicy, name: str, arguments: dict[str, Any]) -> dict[str, Any]:
    handler = _TOOL_HANDLERS.get(name)
    if handler is None:
        raise McpError(ERR_INVALID_PARAMS, f"unknown tool: {name}")
    return handler(policy, arguments)


def list_resources(policy: ServerPolicy) -> list[dict[str, Any]]:
    resources: list[dict[str, Any]] = [
        {
            "uri": "replayfold://workspace/artifacts",
            "name": "Workspace Artifacts",
            "description": "Allowlisted ReplayFold traces, specs, and .rfbundle proof archives.",
            "mimeType": "application/json",
        }
    ]
    items, _ = list_workspace_artifacts(policy, limit=64)
    for item in items:
        if item["kind"] in ("trace", "folded", "bundle"):
            resources.append(
                {
                    "uri": item["uri"],
                    "name": f"{item['path']} summary",
                    "description": f"Bounded summary of {item['kind']} artifact {item['path']}.",
                    "mimeType": "application/json",
                }
            )
    return resources


def list_resource_templates() -> list[dict[str, Any]]:
    return [
        {
            "uriTemplate": "replayfold://artifact/{path}/summary",
            "name": "Artifact Summary",
            "description": "Summary metadata for a percent-encoded relative trace or .rfbundle path inside allowlisted roots.",
            "mimeType": "application/json",
        }
    ]


def read_resource(policy: ServerPolicy, uri: str) -> list[dict[str, Any]]:
    if uri == "replayfold://workspace/artifacts":
        items, truncated = list_workspace_artifacts(policy, limit=MAX_ARTIFACTS_LIST)
        return [
            {
                "uri": uri,
                "mimeType": "application/json",
                "text": json.dumps(
                    {"artifacts": items, "count": len(items), "truncated": truncated},
                    separators=(",", ":"),
                ),
            }
        ]
    root, rel_raw = parse_artifact_uri(policy, uri)
    _, path = resolve_safe_read_path(policy, rel_raw, TRACE_EXTENSIONS | BUNDLE_EXTENSIONS, root.index)
    ext = path.suffix.lower()
    cli_args = ["studio-summary", "--bundle", str(path)] if ext == ".rfbundle" else ["studio-summary", str(path)]
    rc, payload, stderr_text = run_cli_json(
        policy.cli_bin,
        cli_args,
        max_stdout_bytes=policy.max_stdout_bytes,
        timeout_sec=policy.timeout_sec,
    )
    if rc != 0:
        raise McpError(ERR_NOT_FOUND, f"unable to summarize artifact: {stderr_text or payload.get('verdict')}")
    # Canonical URI matching request
    canon_uri = make_artifact_uri(policy, root, path.relative_to(root.real_path).as_posix())
    return [
        {
            "uri": canon_uri,
            "mimeType": "application/json",
            "text": json.dumps(payload, separators=(",", ":")),
        }
    ]


PROMPTS: list[dict[str, Any]] = [
    {
        "name": "diagnose-fault",
        "description": "Investigate a failing trace using summary, invariant checks, and bounded backward causal cone.",
        "arguments": [
            {"name": "trace", "description": "Relative trace path (.rftf or .rftb)", "required": True},
            {"name": "spec", "description": "Optional MonitorSpec JSON path", "required": False},
        ],
    },
    {
        "name": "compare-regression",
        "description": "Compare a passing baseline trace against a failing candidate using Merkle diffing.",
        "arguments": [
            {"name": "baseline_trace", "description": "Passing baseline trace path", "required": True},
            {"name": "candidate_trace", "description": "Failing candidate trace path", "required": True},
        ],
    },
    {
        "name": "audit-proof-bundle",
        "description": "Cryptographically verify a .rfbundle v1 certificate and inspect gap/causal flags.",
        "arguments": [
            {"name": "bundle", "description": "Relative .rfbundle path", "required": True},
            {"name": "expected_spec_hash", "description": "Optional 64-hex expected spec hash", "required": False},
            {"name": "expected_root", "description": "Optional 64-hex expected Merkle root", "required": False},
        ],
    },
    {
        "name": "trace-distributed-incident",
        "description": "Stitch per-service traces and locate cross-service causal edges or orphaned gaps.",
        "arguments": [
            {"name": "traces", "description": "Comma-separated relative .rftb trace paths", "required": True},
            {"name": "spec", "description": "Optional MonitorSpec JSON path", "required": False},
        ],
    },
]


def get_prompt(policy: ServerPolicy, name: str, arguments: dict[str, Any]) -> dict[str, Any]:
    del policy
    if name == "diagnose-fault":
        _validate_args(arguments, allowed={"trace", "spec"}, required={"trace"})
        trace = _req_str(arguments, "trace")
        spec = _opt_str(arguments, "spec")
        step_spec = (
            f"2. Call `replayfold_check_invariants` and `replayfold_causal_cone` with trace=`{trace}` and spec=`{spec}`.\n"
            if spec
            else "2. List specs with `replayfold_list_artifacts(kind='spec')` and run `replayfold_check_invariants`.\n"
        )
        return {
            "description": f"Diagnose fault in {trace}",
            "messages": [
                {
                    "role": "user",
                    "content": {
                        "type": "text",
                        "text": (
                            f"Diagnose trace `{trace}` using ReplayFold MCP:\n"
                            f"1. Call `replayfold_trace_summary` on `{trace}` and note any gap/truncation/lossy flags.\n"
                            f"{step_spec}"
                            "3. Expand only the relevant neighborhood with `replayfold_expand_range`.\n"
                            "4. Clearly separate engine-verified facts from hypotheses, and never report "
                            "`SATISFIED` if `INCONCLUSIVE_DUE_TO_GAP` or `gap_obscured` is set."
                        ),
                    },
                }
            ],
        }
    if name == "compare-regression":
        _validate_args(arguments, allowed={"baseline_trace", "candidate_trace"}, required={"baseline_trace", "candidate_trace"})
        base = _req_str(arguments, "baseline_trace")
        cand = _req_str(arguments, "candidate_trace")
        return {
            "description": f"Compare {base} vs {cand}",
            "messages": [
                {
                    "role": "user",
                    "content": {
                        "type": "text",
                        "text": (
                            f"Compare baseline `{base}` against candidate `{cand}`:\n"
                            f"1. Call `replayfold_diff_traces(baseline='{base}', candidate='{cand}')`.\n"
                            "2. Inspect the returned `first_divergence` before/after snapshots.\n"
                            "3. Report the exact divergence position, Merkle roots, and whether any ranges were truncated."
                        ),
                    },
                }
            ],
        }
    if name == "audit-proof-bundle":
        _validate_args(
            arguments,
            allowed={"bundle", "expected_spec_hash", "expected_root"},
            required={"bundle"},
        )
        bundle = _req_str(arguments, "bundle")
        exp_spec = _opt_str(arguments, "expected_spec_hash")
        exp_root = _opt_str(arguments, "expected_root")
        extra = ""
        if exp_spec:
            extra += f", expected_spec_hash='{exp_spec}'"
        if exp_root:
            extra += f", expected_root='{exp_root}'"
        return {
            "description": f"Audit proof bundle {bundle}",
            "messages": [
                {
                    "role": "user",
                    "content": {
                        "type": "text",
                        "text": (
                            f"Audit `{bundle}`:\n"
                            f"1. Call `replayfold_verify_bundle(bundle='{bundle}', require_causal_order=true, recheck_monitor=true{extra})`.\n"
                            "2. Confirm `verified`, `monitor_rechecked`, `causal_order_checked`, `saw_gap`, `saw_truncation`, and `minimized`.\n"
                            "3. Flag any mismatch, gap, or missing causal check explicitly."
                        ),
                    },
                }
            ],
        }
    if name == "trace-distributed-incident":
        _validate_args(arguments, allowed={"traces", "spec"}, required={"traces"})
        traces_csv = _req_str(arguments, "traces")
        spec = _opt_str(arguments, "spec")
        spec_note = f" Then check invariants against `{spec}`." if spec else ""
        return {
            "description": "Trace distributed incident",
            "messages": [
                {
                    "role": "user",
                    "content": {
                        "type": "text",
                        "text": (
                            f"Investigate distributed incident across traces [{traces_csv}]:\n"
                            "1. Call `replayfold_stitch_summary` with `inputs` set to those trace paths.\n"
                            "2. Report `stitch_status`, `matched_links`, `duplicate_deliveries`, `orphaned_recvs`, and `has_gaps`.\n"
                            f"3. Treat any orphan/gap as `INCONCLUSIVE_DUE_TO_GAP` (never assume missing sender was clean).{spec_note}"
                        ),
                    },
                }
            ],
        }
    raise McpError(ERR_INVALID_PARAMS, f"unknown prompt: {name}")
