#!/usr/bin/env python3
"""Official ReplayFold Filesystem I/O Trace JSON-RPC 2.0 plugin."""

from __future__ import annotations

import csv
import ctypes
import io
import json
import os
import stat
import sys

ALLOWED_OPS = {"open", "read", "write", "fsync", "rename", "close"}
MAX_LOG_BYTES = 16 * 1024 * 1024
MAX_RECORDS = 4096
MAX_EMPTY_LINES = 16384
MAX_PATH_LEN = 4096
MAX_I64 = (1 << 63) - 1
_FILE_ATTRIBUTE_REPARSE_POINT = 0x0400


def _percentile(sorted_vals: list[int], pct: float) -> int:
    if not sorted_vals:
        return 0
    idx = int(round((len(sorted_vals) - 1) * pct))
    return sorted_vals[max(0, min(len(sorted_vals) - 1, idx))]


def _reject_non_finite(token: str) -> object:
    raise ValueError(f"non-finite JSON constant rejected: {token}")


def _parse_int_strict(val: object, field: str, allow_negative: bool = False) -> int:
    if isinstance(val, bool):
        raise ValueError(f"{field} must be an integer, not bool")
    if isinstance(val, int):
        n = val
    elif isinstance(val, str):
        s = val.strip()
        if not s:
            return 0
        if s.startswith("-"):
            if not allow_negative or len(s) == 1 or not (s[1:].isascii() and s[1:].isdigit()):
                raise ValueError(f"{field} invalid integer")
            n = int(s)
        elif s.isascii() and s.isdigit():
            n = int(s)
        else:
            raise ValueError(f"{field} invalid integer")
    else:
        raise ValueError(f"{field} must be an integer")
    if not allow_negative and n < 0:
        raise ValueError(f"{field} must be non-negative")
    if n < -(1 << 63) or n > MAX_I64:
        raise ValueError(f"{field} out of int64 range")
    return n


def _check_safe_str(val: object, field: str, max_len: int) -> str:
    if not isinstance(val, str):
        raise ValueError(f"{field} must be a string")
    if len(val) > max_len or any(ord(ch) < 0x20 or ord(ch) == 0x7F for ch in val):
        raise ValueError(f"{field} exceeds {max_len} chars or contains control chars")
    return val


def _normalize_row(row: dict[str, object], seq: int) -> dict[str, object]:
    raw_op = row.get("op", "")
    if not isinstance(raw_op, str):
        raise ValueError(f"row {seq}: op must be a string")
    op = raw_op.lower()
    if len(op) > 64 or op not in ALLOWED_OPS:
        raise ValueError(f"row {seq}: unsupported op {op!r}")
    lat = _parse_int_strict(row.get("latency_us", 0), "latency_us", allow_negative=False)
    nbytes = _parse_int_strict(row.get("bytes", 0), "bytes", allow_negative=False)
    status = _parse_int_strict(row.get("status", 0), "status", allow_negative=True)
    ts_ns = _check_safe_str(str(row.get("timestamp_ns", "0")), "timestamp_ns", 32)
    if not (ts_ns.isascii() and ts_ns.isdigit()):
        raise ValueError(f"row {seq}: timestamp_ns must be unsigned decimal digits")
    actor_id = _check_safe_str(str(row.get("actor_id", "1")), "actor_id", 32)
    if not (actor_id.isascii() and actor_id.isdigit()):
        raise ValueError(f"row {seq}: actor_id must be unsigned decimal digits")
    path_s = _check_safe_str(row.get("path", ""), "path", MAX_PATH_LEN)
    return {
        "seq": seq,
        "op": op,
        "path": path_s,
        "bytes": nbytes,
        "latency_us": lat,
        "status": status,
        "is_error": status != 0,
        "timestamp_ns": ts_ns,
        "actor_id": actor_id,
        "io_seam_event": {
            "kind": "io_seam",
            "op_descriptor": f"fs.{op}",
            "actor_id": actor_id,
            "timestamp_ns": ts_ns,
            "payload": {"path": path_s, "bytes": nbytes, "status": status, "latency_us": lat},
        },
    }


def _check_not_reparse_win32(path_str: str) -> None:
    if os.name != "nt":
        return
    from ctypes import wintypes

    k32 = ctypes.WinDLL("kernel32", use_last_error=True, winmode=0x00000800)
    k32.GetFileAttributesW.argtypes = [wintypes.LPCWSTR]
    k32.GetFileAttributesW.restype = wintypes.DWORD
    attrs = k32.GetFileAttributesW(path_str)
    if attrs == 0xFFFFFFFF:
        raise ValueError("log_path does not exist or cannot be inspected")
    if attrs & _FILE_ATTRIBUTE_REPARSE_POINT:
        raise ValueError("reparse points/junctions are rejected")


def _read_regular_utf8(path_str: str) -> str:
    if not path_str or any(ord(ch) < 0x20 or ord(ch) == 0x7F for ch in path_str):
        raise ValueError("log_path contains invalid characters")
    _check_not_reparse_win32(path_str)
    flags = os.O_RDONLY | getattr(os, "O_BINARY", 0)
    flags |= getattr(os, "O_NOFOLLOW", 0)
    flags |= getattr(os, "O_NONBLOCK", 0)
    flags |= getattr(os, "O_CLOEXEC", 0)
    fd = os.open(path_str, flags)
    try:
        st = os.fstat(fd)
        if not stat.S_ISREG(st.st_mode):
            raise ValueError("log_path must be a regular non-symlink file")
        if st.st_size > MAX_LOG_BYTES:
            raise ValueError("log_path exceeds 16 MiB cap")
        chunks: list[bytes] = []
        total = 0
        while True:
            chunk = os.read(fd, 65536)
            if not chunk:
                break
            total += len(chunk)
            if total > MAX_LOG_BYTES:
                raise ValueError("log_path exceeds 16 MiB cap")
            chunks.append(chunk)
        return b"".join(chunks).decode("utf-8", errors="strict")
    finally:
        os.close(fd)


def ingest(text: str, fmt: str) -> dict[str, object]:
    if len(text.encode("utf-8")) > MAX_LOG_BYTES:
        raise ValueError("I/O log exceeds 16 MiB cap")
    records: list[dict[str, object]] = []
    truncated = False
    if fmt == "csv":
        stream = io.StringIO(text, newline="")
        reader = csv.DictReader(stream, restkey="__extra__", restval=None)
        if not reader.fieldnames or "op" not in reader.fieldnames:
            raise ValueError("CSV log requires header containing 'op' column")
        if len(set(reader.fieldnames)) != len(reader.fieldnames):
            raise ValueError("CSV header contains duplicate column names")
        for idx, row in enumerate(reader, start=1):
            if "__extra__" in row or any(v is None for v in row.values()):
                raise ValueError(f"row {idx}: CSV column count mismatch")
            if len(records) >= MAX_RECORDS:
                truncated = True
                break
            records.append(_normalize_row(row, idx))
    else:
        stream = io.StringIO(text, newline="\n")
        empty_count = 0
        for idx, raw_line in enumerate(stream, start=1):
            if raw_line.endswith("\n"):
                raw_line = raw_line[:-1]
            if raw_line.endswith("\r"):
                raw_line = raw_line[:-1]
            line = raw_line.strip(" \t")
            if not line:
                empty_count += 1
                if empty_count > MAX_EMPTY_LINES:
                    truncated = True
                    break
                continue
            if len(records) >= MAX_RECORDS:
                truncated = True
                break
            obj = json.loads(line, parse_constant=_reject_non_finite)
            if not isinstance(obj, dict):
                raise ValueError(f"line {idx}: expected JSON object")
            records.append(_normalize_row(obj, idx))
    lats = sorted(int(r["latency_us"]) for r in records)
    errors = sum(1 for r in records if r["is_error"])
    return {
        "plugin": "io.replayfold.filesystem",
        "format": fmt,
        "record_count": len(records),
        "error_count": errors,
        "truncated": truncated,
        "latency_us": {
            "p50": _percentile(lats, 0.50),
            "p95": _percentile(lats, 0.95),
            "max": lats[-1] if lats else 0,
        },
        "events": records,
    }


def handle(command: str, args: dict[str, object], granted: list[str]) -> dict[str, object]:
    if command != "ingest_io_log":
        raise KeyError(f"unknown command: {command}")
    if "ingest_events" not in granted:
        raise PermissionError("missing ingest_events capability")
    fmt = str(args.get("format", "jsonl")).lower()
    if fmt not in ("jsonl", "csv"):
        raise ValueError("format must be 'jsonl' or 'csv'")
    if "log_text" in args and isinstance(args["log_text"], str):
        return ingest(args["log_text"], fmt)
    if "log_path" in args and isinstance(args["log_path"], str):
        if "read_trace" not in granted:
            raise PermissionError("missing read_trace capability for log_path")
        return ingest(_read_regular_utf8(args["log_path"]), fmt)
    raise ValueError("ingest_io_log requires 'log_text' or 'log_path'")


def main() -> int:
    line = sys.stdin.readline()
    if not line:
        return 0
    req_id = None
    try:
        req = json.loads(line)
        req_id = req.get("id")
        if req.get("jsonrpc") != "2.0" or req.get("method") != "plugin/run":
            raise ValueError("unsupported JSON-RPC request")
        params = req.get("params")
        if not isinstance(params, dict):
            raise ValueError("params must be an object")
        cmd = str(params.get("command", ""))
        args = params["args"] if "args" in params else {}
        granted = params.get("granted_capabilities", [])
        if not isinstance(args, dict) or not isinstance(granted, list):
            raise ValueError("params.args must be an object and granted_capabilities must be a list")
        result = handle(cmd, args, granted)
        sys.stdout.write(json.dumps({"jsonrpc": "2.0", "id": req_id, "result": result}, separators=(",", ":")) + "\n")
        sys.stdout.flush()
        return 0
    except PermissionError as exc:
        code, msg = -32001, str(exc)
    except Exception as exc:
        code, msg = -32602, str(exc)
    sys.stdout.write(json.dumps({"jsonrpc": "2.0", "id": req_id, "error": {"code": code, "message": msg}}, separators=(",", ":")) + "\n")
    sys.stdout.flush()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
