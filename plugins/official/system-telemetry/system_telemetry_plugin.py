#!/usr/bin/env python3
"""Official ReplayFold System Telemetry JSON-RPC 2.0 plugin."""

from __future__ import annotations

import ctypes
import json
import os
from pathlib import Path
import sys
import threading
import time


def _windows_snapshot() -> dict[str, object]:
    from ctypes import wintypes

    class FILETIME(ctypes.Structure):
        _fields_ = [("dwLowDateTime", wintypes.DWORD), ("dwHighDateTime", wintypes.DWORD)]

    class PROCESS_MEMORY_COUNTERS(ctypes.Structure):
        _fields_ = [
            ("cb", wintypes.DWORD),
            ("PageFaultCount", wintypes.DWORD),
            ("PeakWorkingSetSize", ctypes.c_size_t),
            ("WorkingSetSize", ctypes.c_size_t),
            ("QuotaPeakPagedPoolUsage", ctypes.c_size_t),
            ("QuotaPagedPoolUsage", ctypes.c_size_t),
            ("QuotaPeakNonPagedPoolUsage", ctypes.c_size_t),
            ("QuotaNonPagedPoolUsage", ctypes.c_size_t),
            ("PagefileUsage", ctypes.c_size_t),
            ("PeakPagefileUsage", ctypes.c_size_t),
        ]

    k32 = ctypes.WinDLL("kernel32", use_last_error=True, winmode=0x00000800)
    psapi = ctypes.WinDLL("psapi", use_last_error=True, winmode=0x00000800)
    k32.GetCurrentProcess.restype = wintypes.HANDLE
    k32.GetCurrentProcess.argtypes = []
    psapi.GetProcessMemoryInfo.restype = wintypes.BOOL
    psapi.GetProcessMemoryInfo.argtypes = [
        wintypes.HANDLE,
        ctypes.POINTER(PROCESS_MEMORY_COUNTERS),
        wintypes.DWORD,
    ]
    k32.GetProcessHandleCount.restype = wintypes.BOOL
    k32.GetProcessHandleCount.argtypes = [wintypes.HANDLE, ctypes.POINTER(wintypes.DWORD)]
    k32.GetSystemTimes.restype = wintypes.BOOL
    k32.GetSystemTimes.argtypes = [
        ctypes.POINTER(FILETIME),
        ctypes.POINTER(FILETIME),
        ctypes.POINTER(FILETIME),
    ]
    hproc = k32.GetCurrentProcess()
    pmc = PROCESS_MEMORY_COUNTERS()
    pmc.cb = ctypes.sizeof(pmc)
    rss_bytes = 0
    if psapi.GetProcessMemoryInfo(hproc, ctypes.byref(pmc), pmc.cb):
        rss_bytes = int(pmc.WorkingSetSize)
    handles = wintypes.DWORD(0)
    handle_count: int | None = None
    if k32.GetProcessHandleCount(hproc, ctypes.byref(handles)):
        handle_count = int(handles.value)

    idle_ft, kern_ft, user_ft = FILETIME(), FILETIME(), FILETIME()
    cpu_idle_100ns = 0
    cpu_total_100ns = 0
    if k32.GetSystemTimes(ctypes.byref(idle_ft), ctypes.byref(kern_ft), ctypes.byref(user_ft)):
        i_v = (idle_ft.dwHighDateTime << 32) | idle_ft.dwLowDateTime
        k_v = (kern_ft.dwHighDateTime << 32) | kern_ft.dwLowDateTime
        u_v = (user_ft.dwHighDateTime << 32) | user_ft.dwLowDateTime
        cpu_idle_100ns = i_v
        cpu_total_100ns = k_v + u_v

    return {
        "os": "windows",
        "scope": "plugin_process",
        "available": True,
        "timestamp_ns": str(time.monotonic_ns()),
        "pid": os.getpid(),
        "rss_bytes": rss_bytes,
        "handle_count": handle_count,
        "thread_count": threading.active_count(),
        "cpu_idle_100ns": str(cpu_idle_100ns),
        "cpu_total_100ns": str(cpu_total_100ns),
    }


def _posix_snapshot() -> dict[str, object]:
    rss_bytes = 0
    threads = threading.active_count()
    status_path = Path("/proc/self/status")
    has_proc = status_path.is_file()
    if has_proc:
        for line in status_path.read_text(encoding="utf-8", errors="replace").splitlines():
            if line.startswith("VmRSS:"):
                parts = line.split()
                if len(parts) >= 2 and parts[1].isascii() and parts[1].isdigit():
                    rss_bytes = int(parts[1]) * 1024
            elif line.startswith("Threads:"):
                parts = line.split()
                if len(parts) >= 2 and parts[1].isascii() and parts[1].isdigit():
                    threads = int(parts[1])
    handles: int | None = None
    fd_dir = Path("/proc/self/fd")
    if fd_dir.is_dir():
        try:
            handles = len(list(fd_dir.iterdir()))
        except OSError:
            handles = None
    cpu_total = 0
    cpu_idle = 0
    stat_path = Path("/proc/stat")
    if stat_path.is_file():
        first = stat_path.read_text(encoding="utf-8", errors="replace").splitlines()[:1]
        if first and first[0].startswith("cpu "):
            vals = [int(x) for x in first[0].split()[1:] if x.isascii() and x.isdigit()]
            cpu_total = sum(vals)
            cpu_idle = vals[3] if len(vals) > 3 else 0
    return {
        "os": sys.platform,
        "scope": "plugin_process",
        "available": has_proc,
        "timestamp_ns": str(time.monotonic_ns()),
        "pid": os.getpid(),
        "rss_bytes": rss_bytes,
        "handle_count": handles,
        "thread_count": threads,
        "cpu_idle_ticks": str(cpu_idle),
        "cpu_total_ticks": str(cpu_total),
    }


def capture_one() -> dict[str, object]:
    return _windows_snapshot() if os.name == "nt" else _posix_snapshot()


def handle(command: str, args: dict[str, object], granted: list[str]) -> dict[str, object]:
    if command != "capture_snapshot":
        raise KeyError(f"unknown command: {command}")
    if "ingest_events" not in granted:
        raise PermissionError("missing ingest_events capability")
    raw_samples = args.get("samples", 1)
    raw_interval = args.get("interval_ms", 0)
    if isinstance(raw_samples, bool) or not isinstance(raw_samples, int):
        raise ValueError("samples must be an integer in [1, 10]")
    if isinstance(raw_interval, bool) or not isinstance(raw_interval, int):
        raise ValueError("interval_ms must be an integer in [0, 500]")
    samples = raw_samples
    interval_ms = raw_interval
    if samples < 1 or samples > 10:
        raise ValueError("samples must be in [1, 10]")
    if interval_ms < 0 or interval_ms > 500:
        raise ValueError("interval_ms must be in [0, 500]")
    series = []
    for idx in range(samples):
        series.append(capture_one())
        if idx + 1 < samples and interval_ms > 0:
            time.sleep(interval_ms / 1000.0)
    return {
        "plugin": "io.replayfold.system-telemetry",
        "view_type": "timeseries",
        "sample_count": len(series),
        "series": series,
    }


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
