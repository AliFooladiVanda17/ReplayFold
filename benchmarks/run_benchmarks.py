#!/usr/bin/env python3
"""Reproducible Release-mode benchmark runner for ReplayFold (Python 3 stdlib only).

Runs deterministic, interleaved, warmup-separated measurements against the
prebuilt ReplayFold Release CLI, validates fixture legality and reducer semantic
equivalence before summarizing, captures Windows peak process memory via
K32GetProcessMemoryInfo (or explicitly records null when unavailable), writes
machine-readable raw observations to docs/benchmarks/raw/results.json, and
generates docs/benchmarks/RESULTS.md via benchmarks/analyze_benchmarks.py.
"""

from __future__ import annotations

import argparse
import ctypes
from ctypes import wintypes
from datetime import datetime, timezone
import hashlib
import json
import os
from pathlib import Path
import platform
import random
import re
import subprocess
import sys
import tempfile
import time
from typing import Any

# Allow running directly as `python benchmarks/run_benchmarks.py`.
SCRIPT_DIR = Path(__file__).resolve().parent
REPO_ROOT = SCRIPT_DIR.parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

import analyze_benchmarks  # noqa: E402


DEFAULT_CLI = REPO_ROOT / "build" / "win-msvc-release" / "replayfold.exe"
DEFAULT_RAW_OUT = REPO_ROOT / "docs" / "benchmarks" / "raw" / "results.json"
DEFAULT_REPORT_OUT = REPO_ROOT / "docs" / "benchmarks" / "RESULTS.md"

CACHE_STDERR_RE = re.compile(
    r"\[checkpoint-cache\]\s+enabled=true\s+hits=(\d+)\s+misses=(\d+)"
)

VARIANTS: list[tuple[str, list[str]]] = [
    ("single_delete", ["--strategy", "single_delete"]),
    ("ddmin", ["--strategy", "ddmin"]),
    ("hierarchical", ["--strategy", "hierarchical"]),
    ("dependency", ["--strategy", "dependency"]),
    ("probdd", ["--strategy", "probdd"]),
    ("wprobdd", ["--strategy", "wprobdd"]),
    ("ddmin_cached", ["--strategy", "ddmin", "--checkpoint-cache"]),
]


# ---------------------------------------------------------------------------
# Windows memory & hardware helpers (explicit null fallback on failure)
# ---------------------------------------------------------------------------


class _ProcessMemoryCountersEx(ctypes.Structure):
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
        ("PrivateUsage", ctypes.c_size_t),
    ]


class _MemoryStatusEx(ctypes.Structure):
    _fields_ = [
        ("dwLength", wintypes.DWORD),
        ("dwMemoryLoad", wintypes.DWORD),
        ("ullTotalPhys", ctypes.c_uint64),
        ("ullAvailPhys", ctypes.c_uint64),
        ("ullTotalPageFile", ctypes.c_uint64),
        ("ullAvailPageFile", ctypes.c_uint64),
        ("ullTotalVirtual", ctypes.c_uint64),
        ("ullAvailVirtual", ctypes.c_uint64),
        ("ullAvailExtendedVirtual", ctypes.c_uint64),
    ]


def _query_system_ram() -> tuple[int | None, int | None]:
    if os.name != "nt":
        return None, None
    try:
        ms = _MemoryStatusEx()
        ms.dwLength = ctypes.sizeof(ms)
        if ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(ms)):
            return int(ms.ullTotalPhys), int(ms.ullAvailPhys)
    except Exception:
        pass
    return None, None


def _query_cpu_registry() -> tuple[str, int | None]:
    if os.name == "nt":
        try:
            import winreg

            with winreg.OpenKey(
                winreg.HKEY_LOCAL_MACHINE,
                r"HARDWARE\DESCRIPTION\System\CentralProcessor\0",
            ) as key:
                name = str(winreg.QueryValueEx(key, "ProcessorNameString")[0]).strip()
                mhz = int(winreg.QueryValueEx(key, "~MHz")[0])
                return name, mhz
        except Exception:
            pass
    return platform.processor() or "unknown", None


def _sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def _read_cmake_build_info(cli_path: Path) -> dict[str, str]:
    info = {
        "compiler_id": "unknown",
        "compiler_version": "unknown",
        "build_type": "unknown",
        "cxx_standard": "unknown",
        "cxx_flags_release": "unknown",
    }
    build_dir = cli_path.parent
    cache_path = build_dir / "CMakeCache.txt"
    if cache_path.is_file():
        text = cache_path.read_text(encoding="utf-8", errors="replace")
        for line in text.splitlines():
            if line.startswith("CMAKE_BUILD_TYPE:"):
                info["build_type"] = line.split("=", 1)[1].strip()
            elif line.startswith("CMAKE_CXX_STANDARD:"):
                info["cxx_standard"] = line.split("=", 1)[1].strip()
            elif line.startswith("CMAKE_CXX_FLAGS_RELEASE:"):
                info["cxx_flags_release"] = line.split("=", 1)[1].strip()
    compiler_files = sorted(build_dir.glob("CMakeFiles/*/CMakeCXXCompiler.cmake"))
    if compiler_files:
        text = compiler_files[0].read_text(encoding="utf-8", errors="replace")
        m_id = re.search(r'set\(CMAKE_CXX_COMPILER_ID\s+"([^"]+)"\)', text)
        m_ver = re.search(r'set\(CMAKE_CXX_COMPILER_VERSION\s+"([^"]+)"\)', text)
        if m_id:
            info["compiler_id"] = m_id.group(1)
        if m_ver:
            info["compiler_version"] = m_ver.group(1)
    return info


def _collect_git_info() -> tuple[str, bool | None]:
    try:
        rev = subprocess.run(
            ["git", "rev-parse", "--short", "HEAD"],
            cwd=REPO_ROOT,
            capture_output=True,
            text=True,
            timeout=10,
            check=False,
        )
        short_hash = rev.stdout.strip() if rev.returncode == 0 else "unknown"
        st = subprocess.run(
            ["git", "status", "--porcelain"],
            cwd=REPO_ROOT,
            capture_output=True,
            text=True,
            timeout=10,
            check=False,
        )
        dirty = bool(st.stdout.strip()) if st.returncode == 0 else None
        return short_hash, dirty
    except Exception:
        return "unknown", None


def collect_provenance(cli_path: Path) -> dict[str, Any]:
    cpu_model, cpu_mhz = _query_cpu_registry()
    total_ram, avail_ram = _query_system_ram()
    build_info = _read_cmake_build_info(cli_path)
    git_rev, git_dirty = _collect_git_info()
    clock_info = time.get_clock_info("perf_counter")
    peak_api = (
        "Windows K32GetProcessMemoryInfo (PeakWorkingSetSize / PeakPagefileUsage)"
        if os.name == "nt"
        else "not_measured (non-Windows host)"
    )
    return {
        "timestamp_utc": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "git_revision": git_rev,
        "git_dirty": git_dirty,
        "os": f"{platform.platform()} ({platform.machine()})",
        "cpu_model": cpu_model,
        "logical_cores": os.cpu_count(),
        "cpu_nominal_mhz": cpu_mhz,
        "total_ram_bytes": total_ram,
        "avail_ram_bytes_start": avail_ram,
        "compiler_id": build_info["compiler_id"],
        "compiler_version": build_info["compiler_version"],
        "build_type": build_info["build_type"],
        "cxx_standard": build_info["cxx_standard"],
        "cxx_flags_release": build_info["cxx_flags_release"],
        "cli_path": str(cli_path),
        "cli_bytes": cli_path.stat().st_size,
        "cli_sha256": _sha256_file(cli_path),
        "python_version": platform.python_version(),
        "clock": "time.perf_counter_ns",
        "clock_resolution_ns": round(clock_info.resolution * 1e9, 3),
        "peak_memory_api": peak_api,
    }


def run_timed_subprocess(
    cmd: list[str], timeout_s: float
) -> dict[str, Any]:
    """Run subprocess, measuring wall time (perf_counter_ns) and Windows peak memory."""
    t0 = time.perf_counter_ns()
    proc = subprocess.Popen(
        cmd,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        encoding="utf-8",
        errors="replace",
    )
    timed_out = False
    try:
        stdout, stderr = proc.communicate(timeout=timeout_s)
    except subprocess.TimeoutExpired:
        timed_out = True
        proc.kill()
        stdout, stderr = proc.communicate()
    t1 = time.perf_counter_ns()

    peak_ws: int | None = None
    peak_pf: int | None = None
    mem_status = "not_measured"
    if os.name == "nt":
        try:
            pmc = _ProcessMemoryCountersEx()
            pmc.cb = ctypes.sizeof(pmc)
            handle = ctypes.c_void_p(int(proc._handle))  # type: ignore[attr-defined]
            fn = ctypes.windll.kernel32.K32GetProcessMemoryInfo
            fn.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_uint32]
            fn.restype = ctypes.c_int
            ok = fn(handle, ctypes.byref(pmc), pmc.cb)
            if ok:
                peak_ws = int(pmc.PeakWorkingSetSize)
                peak_pf = int(pmc.PeakPagefileUsage)
                mem_status = "ok"
            else:
                mem_status = "api_failed"
        except Exception:
            mem_status = "api_error"

    return {
        "exit_code": None if timed_out else int(proc.returncode),
        "timed_out": timed_out,
        "wall_ns": int(t1 - t0),
        "wall_ms": (t1 - t0) / 1_000_000.0,
        "peak_working_set_bytes": peak_ws,
        "peak_pagefile_bytes": peak_pf,
        "peak_memory_status": mem_status,
        "stdout": stdout,
        "stderr": stderr,
    }


# ---------------------------------------------------------------------------
# Custom valid synthetic trace generators (pure stdlib, strict TRACE.md v1)
# ---------------------------------------------------------------------------


def _write_jsonl_trace(
    path: Path,
    model: str,
    seed: int,
    generator: str,
    events: list[dict[str, Any]],
) -> None:
    header = {
        "record_type": "header",
        "format": "replayfold.trace",
        "schema_version": 1,
        "model": model,
        "seed": str(seed),
        "event_count": len(events),
        "generator": generator,
        "ordered": True,
    }
    lines = [json.dumps(header, separators=(",", ":"))]
    for ev in events:
        lines.append(json.dumps(ev, separators=(",", ":")))
    payload = ("\n".join(lines) + "\n").encode("utf-8")
    path.write_bytes(payload)


def generate_retry_same_actor_trace(
    path: Path, seed: int = 17, event_count: int = 512
) -> dict[str, Any]:
    """Generate a strictly valid Case A trace where EVERY event has actor == '0'.

    Golden core events remain at IDs 37 (STEP 42), 168 (SAVE), 341 (RESTART),
    and 496 (STEP 42). All remaining slots carry legal same-actor STEP/SAVE/
    RESTART/drop/interrupted_write noise that preserves 496 as the FIRST
    violation under faulty policy and keeps fixed policy completely clean.
    """
    if event_count != 512:
        raise ValueError("retry_same_actor fixture is defined for event_count=512")

    rng = random.Random(seed)
    events: list[dict[str, Any]] = []
    # Track observer state to guarantee strict legality and first violation at 496.
    has_ckpt = False
    ckpt_fresh = False
    next_pre_cmd = 1  # stays <= 36 before event 37
    next_post_cmd = 43  # strictly > 42 for trailing events after 496

    for eid in range(1, event_count + 1):
        if eid == 37:
            events.append(
                {
                    "record_type": "event",
                    "event_id": str(eid),
                    "tick": str(eid),
                    "actor": "0",
                    "action": "STEP",
                    "payload": {"command_id": "42"},
                }
            )
            ckpt_fresh = False
            continue
        if eid == 168:
            events.append(
                {
                    "record_type": "event",
                    "event_id": str(eid),
                    "tick": str(eid),
                    "actor": "0",
                    "action": "SAVE",
                    "payload": {},
                }
            )
            has_ckpt = True
            ckpt_fresh = True
            continue
        if eid == 341:
            events.append(
                {
                    "record_type": "event",
                    "event_id": str(eid),
                    "tick": str(eid),
                    "actor": "0",
                    "action": "RESTART",
                    "payload": {},
                }
            )
            # obs keeps has_ckpt=True, ckpt_fresh=True; faulty clears rt.last_cmd_id.
            continue
        if eid == 496:
            events.append(
                {
                    "record_type": "event",
                    "event_id": str(eid),
                    "tick": str(eid),
                    "actor": "0",
                    "action": "STEP",
                    "payload": {"command_id": "42"},
                }
            )
            ckpt_fresh = False
            continue

        roll = rng.randrange(100)
        if eid < 37:
            # Increasing commands < 42, plus saves/restarts/drops.
            if ckpt_fresh and roll < 12:
                ev: dict[str, Any] = {
                    "record_type": "event",
                    "event_id": str(eid),
                    "tick": str(eid),
                    "actor": "0",
                    "action": "RESTART",
                    "payload": {},
                }
                if roll == 0:
                    ev["fault"] = "drop"
            elif roll < 32:
                ev = {
                    "record_type": "event",
                    "event_id": str(eid),
                    "tick": str(eid),
                    "actor": "0",
                    "action": "SAVE",
                    "payload": {},
                }
                if rng.randrange(6) == 0:
                    ev["fault"] = "interrupted_write"
                elif rng.randrange(12) == 0:
                    ev["fault"] = "drop"
                else:
                    has_ckpt = True
                    ckpt_fresh = True
            else:
                cmd = next_pre_cmd
                next_pre_cmd += 1
                ev = {
                    "record_type": "event",
                    "event_id": str(eid),
                    "tick": str(eid),
                    "actor": "0",
                    "action": "STEP",
                    "payload": {"command_id": str(cmd)},
                }
                if rng.randrange(12) == 0:
                    ev["fault"] = "drop"
                else:
                    ckpt_fresh = False
            events.append(ev)
        elif eid < 341:
            # Keep obs.last_cmd_id == 42 and avoid non-dropped RESTART before 341.
            if roll < 45:
                ev = {
                    "record_type": "event",
                    "event_id": str(eid),
                    "tick": str(eid),
                    "actor": "0",
                    "action": "SAVE",
                    "payload": {},
                }
                if rng.randrange(5) == 0:
                    ev["fault"] = "interrupted_write"
                elif rng.randrange(10) == 0:
                    ev["fault"] = "drop"
                else:
                    has_ckpt = True
                    ckpt_fresh = True
            elif roll < 88:
                ev = {
                    "record_type": "event",
                    "event_id": str(eid),
                    "tick": str(eid),
                    "actor": "0",
                    "action": "STEP",
                    "payload": {"command_id": "42"},
                }
                if rng.randrange(10) == 0:
                    ev["fault"] = "drop"
            else:
                # Dropped RESTART is valid and keeps rt.last_cmd_id == 42.
                ev = {
                    "record_type": "event",
                    "event_id": str(eid),
                    "tick": str(eid),
                    "actor": "0",
                    "action": "RESTART",
                    "payload": {},
                    "fault": "drop",
                }
            events.append(ev)
        elif eid < 496:
            # Post-faulty-RESTART: avoid non-dropped STEP 42 so 496 stays FIRST trigger.
            # Repeated SAVE after faulty RESTART preserves rt.last_cmd_id == nullopt!
            if roll < 45:
                ev = {
                    "record_type": "event",
                    "event_id": str(eid),
                    "tick": str(eid),
                    "actor": "0",
                    "action": "SAVE",
                    "payload": {},
                }
                if rng.randrange(5) == 0:
                    ev["fault"] = "interrupted_write"
                elif rng.randrange(10) == 0:
                    ev["fault"] = "drop"
            elif roll < 75 and has_ckpt and ckpt_fresh:
                ev = {
                    "record_type": "event",
                    "event_id": str(eid),
                    "tick": str(eid),
                    "actor": "0",
                    "action": "RESTART",
                    "payload": {},
                }
                if rng.randrange(10) == 0:
                    ev["fault"] = "drop"
            else:
                ev = {
                    "record_type": "event",
                    "event_id": str(eid),
                    "tick": str(eid),
                    "actor": "0",
                    "action": "STEP",
                    "payload": {"command_id": "42"},
                    "fault": "drop",
                }
            events.append(ev)
        else:
            # Trailing events after trigger 496: strictly increasing commands > 42.
            if roll < 25:
                ev = {
                    "record_type": "event",
                    "event_id": str(eid),
                    "tick": str(eid),
                    "actor": "0",
                    "action": "SAVE",
                    "payload": {},
                }
                ckpt_fresh = True
            else:
                cmd = next_post_cmd
                next_post_cmd += 1
                ev = {
                    "record_type": "event",
                    "event_id": str(eid),
                    "tick": str(eid),
                    "actor": "0",
                    "action": "STEP",
                    "payload": {"command_id": str(cmd)},
                }
                ckpt_fresh = False
            events.append(ev)

    _write_jsonl_trace(path, "retry", seed, "bench-retry-same-actor-v1", events)
    actor_zero_count = sum(1 for e in events if e["actor"] == "0")
    return {
        "actor_filter_retained_count": actor_zero_count,
        "notes": (
            f"All {actor_zero_count}/{event_count} events belong to actor '0'; naive actor "
            "filtering achieves 0% reduction. Repeated SAVEs between 38..495 create valid "
            "alternate 1-minimal checkpoints and disable dependency actor slicing."
        ),
    }


def generate_dispatch_interdependent_trace(
    path: Path, seed: int = 17, event_count: int = 512, rover_count: int = 20
) -> dict[str, Any]:
    """Generate a valid Case B trace with heavy multi-rover contention on bay 'X'.

    Events 1..450 perform valid acquire/deny/release/safe-redeliver traffic
    exclusively on bay 'X' across 20 rovers, creating coupled (REQUEST, RELEASE)
    pairs and REDELIVER->RELEASE->REQUEST causal edges on the target bay itself.
    Golden core sits at 451, 461, 471, 481, 491 with denied REQUESTs and safe
    REDELIVERs on 'X' in between; 492..512 are trailing events on 'X', 'Y', 'Z'.
    """
    if event_count != 512:
        raise ValueError("dispatch_interdependent fixture is defined for event_count=512")

    rng = random.Random(seed)
    rovers = ["A", "B"] + [f"R{i}" for i in range(2, rover_count)]
    events: list[dict[str, Any]] = []
    # Track canonical bay occupancy on X, Y, Z.
    bay_owner: dict[str, tuple[str, int] | None] = {"X": None, "Y": None, "Z": None}
    past_releases_x: list[tuple[int, int, str]] = []  # (event_id, tick, actor)
    next_res_id = 1000

    golden = {
        451: ("REQUEST", "A", "X", 11, None),
        461: ("RELEASE", "A", "X", 11, None),
        471: ("REQUEST", "A", "X", 12, None),
        481: ("REDELIVER", "A", "X", 0, 461),
        491: ("REQUEST", "B", "X", 21, None),
    }

    for eid in range(1, event_count + 1):
        if eid in golden:
            act, actor, bay, res_id, cref = golden[eid]
            if act == "REQUEST":
                events.append(
                    {
                        "record_type": "event",
                        "event_id": str(eid),
                        "tick": str(eid),
                        "actor": actor,
                        "action": "REQUEST",
                        "payload": {"bay": bay, "reservation_id": str(res_id)},
                    }
                )
                if bay_owner[bay] is None:
                    bay_owner[bay] = (actor, res_id)
            elif act == "RELEASE":
                events.append(
                    {
                        "record_type": "event",
                        "event_id": str(eid),
                        "tick": str(eid),
                        "actor": actor,
                        "action": "RELEASE",
                        "payload": {"bay": bay, "reservation_id": str(res_id)},
                    }
                )
                bay_owner[bay] = None
                past_releases_x.append((eid, eid, actor))
            else:
                assert cref is not None
                emit_tick = cref
                events.append(
                    {
                        "record_type": "event",
                        "event_id": str(eid),
                        "tick": str(eid),
                        "emit_tick": str(emit_tick),
                        "actor": actor,
                        "action": "REDELIVER",
                        "payload": {},
                        "causal_ref": str(cref),
                    }
                )
            continue

        if eid <= 450:
            # Ensure bay X is free immediately before golden 451 REQ A X 11.
            if eid == 450 and bay_owner["X"] is not None:
                owner, rid = bay_owner["X"]
                events.append(
                    {
                        "record_type": "event",
                        "event_id": str(eid),
                        "tick": str(eid),
                        "actor": owner,
                        "action": "RELEASE",
                        "payload": {"bay": "X", "reservation_id": str(rid)},
                    }
                )
                bay_owner["X"] = None
                past_releases_x.append((eid, eid, owner))
                continue

            cur = bay_owner["X"]
            # Occasionally emit a strictly safe REDELIVER on X referencing a past release.
            if past_releases_x and rng.randrange(10) == 0:
                rel_id, rel_tick, rel_actor = rng.choice(past_releases_x)
                if cur is None or cur[0] != rel_actor:
                    delay = 1 + rng.randrange(4)
                    emit_tick = max(rel_tick, eid - delay)
                    events.append(
                        {
                            "record_type": "event",
                            "event_id": str(eid),
                            "tick": str(eid),
                            "emit_tick": str(emit_tick),
                            "actor": rel_actor,
                            "action": "REDELIVER",
                            "payload": {},
                            "causal_ref": str(rel_id),
                        }
                    )
                    continue

            if cur is None:
                actor = rng.choice(rovers)
                rid = next_res_id
                next_res_id += 1
                bay_owner["X"] = (actor, rid)
                events.append(
                    {
                        "record_type": "event",
                        "event_id": str(eid),
                        "tick": str(eid),
                        "actor": actor,
                        "action": "REQUEST",
                        "payload": {"bay": "X", "reservation_id": str(rid)},
                    }
                )
            else:
                roll = rng.randrange(100)
                if roll < 45:
                    # Denied REQUEST on X by any rover (keeps X occupied).
                    actor = rng.choice(rovers)
                    rid = next_res_id
                    next_res_id += 1
                    events.append(
                        {
                            "record_type": "event",
                            "event_id": str(eid),
                            "tick": str(eid),
                            "actor": actor,
                            "action": "REQUEST",
                            "payload": {"bay": "X", "reservation_id": str(rid)},
                        }
                    )
                else:
                    owner, rid = cur
                    ev = {
                        "record_type": "event",
                        "event_id": str(eid),
                        "tick": str(eid),
                        "actor": owner,
                        "action": "RELEASE",
                        "payload": {"bay": "X", "reservation_id": str(rid)},
                    }
                    # Rare dropped release only well before eid 450 so bay clears cleanly.
                    dropped = eid < 440 and rng.randrange(25) == 0
                    if dropped:
                        ev["fault"] = "drop"
                    else:
                        bay_owner["X"] = None
                        past_releases_x.append((eid, eid, owner))
                    events.append(ev)
        elif eid < 491:
            # Gaps between golden events 451..491: only denied REQUESTs on X (by non-A rovers)
            # or safe REDELIVERs by non-A rovers referencing prior delivered releases on X.
            non_a_rels = [r for r in past_releases_x if r[2] != "A"]
            if non_a_rels and rng.randrange(3) == 0:
                rel_id, rel_tick, rel_actor = rng.choice(non_a_rels)
                delay = 1 + rng.randrange(4)
                emit_tick = max(rel_tick, eid - delay)
                events.append(
                    {
                        "record_type": "event",
                        "event_id": str(eid),
                        "tick": str(eid),
                        "emit_tick": str(emit_tick),
                        "actor": rel_actor,
                        "action": "REDELIVER",
                        "payload": {},
                        "causal_ref": str(rel_id),
                    }
                )
            elif bay_owner["X"] is not None:
                actor = rng.choice(rovers)
                rid = next_res_id
                next_res_id += 1
                events.append(
                    {
                        "record_type": "event",
                        "event_id": str(eid),
                        "tick": str(eid),
                        "actor": actor,
                        "action": "REQUEST",
                        "payload": {"bay": "X", "reservation_id": str(rid)},
                    }
                )
            else:
                # Gap 462..470 when X is free: safe REDELIVER (no-op on free bay)
                # or denied-free? Can't acquire X without occupying it, so emit safe REDELIVER.
                rel_id, rel_tick, rel_actor = rng.choice(past_releases_x)
                delay = 1 + rng.randrange(4)
                emit_tick = max(rel_tick, eid - delay)
                events.append(
                    {
                        "record_type": "event",
                        "event_id": str(eid),
                        "tick": str(eid),
                        "emit_tick": str(emit_tick),
                        "actor": rel_actor,
                        "action": "REDELIVER",
                        "payload": {},
                        "causal_ref": str(rel_id),
                    }
                )
        else:
            # Trailing events 492..512 across X, Y, Z (valid if validated past first violation).
            bay = rng.choice(["X", "Y", "Z"])
            cur = bay_owner[bay]
            if cur is None:
                actor = rng.choice(rovers)
                rid = next_res_id
                next_res_id += 1
                bay_owner[bay] = (actor, rid)
                events.append(
                    {
                        "record_type": "event",
                        "event_id": str(eid),
                        "tick": str(eid),
                        "actor": actor,
                        "action": "REQUEST",
                        "payload": {"bay": bay, "reservation_id": str(rid)},
                    }
                )
            else:
                actor = rng.choice(rovers)
                rid = next_res_id
                next_res_id += 1
                events.append(
                    {
                        "record_type": "event",
                        "event_id": str(eid),
                        "tick": str(eid),
                        "actor": actor,
                        "action": "REQUEST",
                        "payload": {"bay": bay, "reservation_id": str(rid)},
                    }
                )

    _write_jsonl_trace(path, "dispatch", seed, "bench-dispatch-interdep-v1", events)
    on_x = sum(
        1
        for e in events
        if e["action"] == "REDELIVER" or e["payload"].get("bay") == "X"
    )
    return {
        "actor_filter_retained_count": None,
        "notes": (
            f"{on_x}/{event_count} events touch target bay 'X' (all events 1..491 including "
            "coupled REQUEST/RELEASE pairs and REDELIVER->RELEASE chains). Dependency slicing "
            "can only drop the tiny trailing window before falling back to ddmin, and "
            "single_delete cannot break coupled (REQUEST, RELEASE) pairs on 'X'."
        ),
    }


# ---------------------------------------------------------------------------
# Fixture preparation & validation
# ---------------------------------------------------------------------------


def _run_replay_check(
    cli_path: Path, trace_path: Path, policy: str, validate_full: bool = False
) -> dict[str, Any]:
    cmd = [str(cli_path), "replay", str(trace_path), "--policy", policy]
    if validate_full:
        cmd.append("--validate-full-history")
    res = run_timed_subprocess(cmd, timeout_s=60.0)
    parsed: dict[str, Any] = {}
    try:
        parsed = json.loads(res["stdout"])
    except json.JSONDecodeError:
        pass
    return {
        "exit_code": res["exit_code"],
        "verdict": parsed.get("verdict"),
        "events_processed": int(parsed["events_processed"])
        if parsed.get("events_processed") is not None
        else None,
        "failure_key": parsed.get("failure_key"),
    }


def _prepare_fixture(
    cli_path: Path,
    work_dir: Path,
    spec: dict[str, Any],
    seed: int,
) -> dict[str, Any]:
    trace_path = work_dir / f"{spec['id']}.jsonl"
    extra: dict[str, Any] = {"actor_filter_retained_count": None, "notes": spec.get("notes", "")}

    t0 = time.perf_counter_ns()
    if spec.get("custom") == "retry_same_actor":
        extra = generate_retry_same_actor_trace(trace_path, seed=seed, event_count=spec["event_count"])
    elif spec.get("custom") == "dispatch_interdep":
        extra = generate_dispatch_interdependent_trace(
            trace_path, seed=seed, event_count=spec["event_count"], rover_count=spec["rovers"]
        )
    else:
        cmd = [
            str(cli_path),
            "generate",
            "--case",
            spec["model"],
            "--seed",
            str(seed),
            "--events",
            str(spec["event_count"]),
            "--profile",
            spec["profile"],
            "--out",
            str(trace_path),
            "--force",
        ]
        if spec.get("rovers") is not None:
            cmd.extend(["--rovers", str(spec["rovers"])])
        gen_res = run_timed_subprocess(cmd, timeout_s=60.0)
        if gen_res["exit_code"] != 0:
            raise RuntimeError(
                f"Failed to generate fixture {spec['id']}: exit={gen_res['exit_code']} stderr={gen_res['stderr']}"
            )
    gen_ms = (time.perf_counter_ns() - t0) / 1_000_000.0

    # Verify fixture legality & target expectation before timing!
    faulty = _run_replay_check(cli_path, trace_path, "faulty")
    fixed = _run_replay_check(cli_path, trace_path, "fixed")
    expected_clean = bool(spec.get("expected_clean", False))
    expected_faulty = "clean" if expected_clean else "target_reproduced"
    if faulty["verdict"] != expected_faulty:
        raise RuntimeError(
            f"Fixture {spec['id']} faulty check failed: expected {expected_faulty}, got {faulty}"
        )
    if fixed["verdict"] != "clean":
        raise RuntimeError(
            f"Fixture {spec['id']} fixed check failed: expected clean, got {fixed}"
        )
    if spec.get("custom"):
        fixed_full = _run_replay_check(cli_path, trace_path, "fixed", validate_full=True)
        if fixed_full["verdict"] != "clean":
            raise RuntimeError(
                f"Fixture {spec['id']} fixed --validate-full-history failed: got {fixed_full}"
            )

    # For standard retry, record naive actor-filter retained count honestly.
    if spec["id"].startswith("retry_std_"):
        target_actor = (faulty.get("failure_key") or {}).get("actor")
        if target_actor is not None:
            count = 0
            with trace_path.open("r", encoding="utf-8") as fh:
                next(fh)  # header
                for line in fh:
                    if json.loads(line).get("actor") == target_actor:
                        count += 1
            extra["actor_filter_retained_count"] = count

    return {
        "trace_path": trace_path,
        "file_bytes": trace_path.stat().st_size,
        "sha256": _sha256_file(trace_path),
        "generation_ms": gen_ms,
        "faulty_replay": faulty,
        "fixed_replay": fixed,
        "extra": extra,
    }


def _parse_reduce_observation(
    variant: str,
    res: dict[str, Any],
    expected_clean: bool,
    budget: int | None,
) -> dict[str, Any]:
    obs: dict[str, Any] = {
        "variant": variant,
        "exit_code": res["exit_code"],
        "timed_out": res["timed_out"],
        "budget_limit_requested": budget,
        "wall_ns": res["wall_ns"],
        "wall_ms": res["wall_ms"],
        "peak_working_set_bytes": res["peak_working_set_bytes"],
        "peak_pagefile_bytes": res["peak_pagefile_bytes"],
        "peak_memory_status": res["peak_memory_status"],
        "cache_hits": None,
        "cache_misses": None,
        "cache_evictions": None,
        "cache_stores": None,
        "cache_events_reused": None,
        "cache_events_replayed": None,
    }
    m_cache = CACHE_STDERR_RE.search(res["stderr"])
    if m_cache:
        obs["cache_hits"] = int(m_cache.group(1))
        obs["cache_misses"] = int(m_cache.group(2))

    if res["timed_out"]:
        obs["status"] = "timeout"
        obs["outcome"] = "timeout"
        return obs

    parsed: dict[str, Any] = {}
    try:
        parsed = json.loads(res["stdout"])
    except json.JSONDecodeError:
        obs["status"] = "malformed_output"
        obs["stderr_excerpt"] = res["stderr"][:300]
        return obs

    obs["outcome"] = parsed.get("outcome")
    obs["one_minimal_verified"] = parsed.get("one_minimal_verified")
    obs["cold_replay_verified"] = parsed.get("cold_replay_verified")
    obs["non_monotonic_observed"] = parsed.get("non_monotonic_observed")
    obs["original_count"] = parsed.get("original_count")
    obs["reduced_count"] = parsed.get("reduced_count")
    obs["evaluations_used"] = parsed.get("evaluations_used")
    obs["invalid_candidates"] = parsed.get("invalid_candidates")
    obs["retained_event_ids"] = parsed.get("retained_event_ids")
    obs["baseline_target"] = parsed.get("baseline_target")
    obs["trials_truncated"] = parsed.get("trials_truncated")

    if res["exit_code"] == 12 or obs["outcome"] == "budget_exhausted":
        obs["status"] = "budget_exhausted"
    elif res["exit_code"] == 0:
        if expected_clean and obs["outcome"] == "baseline_not_reproduced":
            obs["status"] = "ok"
        elif (
            not expected_clean
            and obs["outcome"] == "verified_1_minimal"
            and obs["one_minimal_verified"] is True
            and obs["cold_replay_verified"] is True
        ):
            obs["status"] = "ok"
        else:
            obs["status"] = "verification_failed"
    else:
        obs["status"] = f"error_exit_{res['exit_code']}"
        obs["stderr_excerpt"] = res["stderr"][:300]
    return obs


def build_workload_specs(smoke: bool) -> tuple[list[dict[str, Any]], list[dict[str, Any]]]:
    min_specs: list[dict[str, Any]] = [
        {
            "id": "retry_std_512",
            "label": "Case A (`retry`) standard isolated noise, 512 events",
            "model": "retry",
            "profile": "standard",
            "event_count": 512,
            "rovers": None,
            "expected_clean": False,
            "is_large": False,
            "notes": "Golden 4-event core on actor '0' with 7 independent noise actors.",
        },
        {
            "id": "retry_same_actor_512",
            "label": "Case A (`retry`) same-actor noise, 512 events",
            "model": "retry",
            "profile": "custom_same_actor",
            "custom": "retry_same_actor",
            "event_count": 512,
            "rovers": None,
            "expected_clean": False,
            "is_large": False,
        },
        {
            "id": "dispatch_std_512",
            "label": "Case B (`dispatch`, 100 rovers) standard warehouse, 512 events",
            "model": "dispatch",
            "profile": "standard",
            "event_count": 512,
            "rovers": 100,
            "expected_clean": False,
            "is_large": False,
            "notes": "Golden 5-event stale-release conflict on bay 'X'; noise on 10 distinct bays.",
        },
        {
            "id": "dispatch_competing_512",
            "label": "Case B (`dispatch`, 100 rovers) competing failure, 512 events",
            "model": "dispatch",
            "profile": "competing",
            "event_count": 512,
            "rovers": 100,
            "expected_clean": False,
            "is_large": False,
            "notes": "7-event core where deleting REL A X 12 changes incumbent A/13 -> A/12 (different_failure).",
        },
        {
            "id": "dispatch_interdep_512",
            "label": "Case B (`dispatch`, 20 rovers) interdependent same-bay contention, 512 events",
            "model": "dispatch",
            "profile": "custom_interdependent_same_bay",
            "custom": "dispatch_interdep",
            "event_count": 512,
            "rovers": 20,
            "expected_clean": False,
            "is_large": False,
        },
        {
            "id": "retry_clean_512",
            "label": "Clean control (`retry`), 512 events",
            "model": "retry",
            "profile": "clean",
            "event_count": 512,
            "rovers": None,
            "expected_clean": True,
            "is_large": False,
            "notes": "No invariant violation; reduce must exit after 1 baseline evaluation.",
        },
        {
            "id": "dispatch_clean_512",
            "label": "Clean control (`dispatch`, 100 rovers), 512 events",
            "model": "dispatch",
            "profile": "clean",
            "event_count": 512,
            "rovers": 100,
            "expected_clean": True,
            "is_large": False,
            "notes": "No invariant violation; reduce must exit after 1 baseline evaluation.",
        },
    ]

    if not smoke:
        # Insert 2048 workloads next to their 512 counterparts for readability.
        min_specs.insert(
            1,
            {
                "id": "retry_std_2048",
                "label": "Case A (`retry`) standard isolated noise, 2048 events",
                "model": "retry",
                "profile": "standard",
                "event_count": 2048,
                "rovers": None,
                "expected_clean": False,
                "is_large": True,
                "notes": "Larger isolated-noise Case A trace; tests scaling of O(N^2) vs O(k log N) vs advisory slice and prefix cache.",
            },
        )
        min_specs.insert(
            4,
            {
                "id": "dispatch_std_2048",
                "label": "Case B (`dispatch`, 100 rovers) standard warehouse, 2048 events",
                "model": "dispatch",
                "profile": "standard",
                "event_count": 2048,
                "rovers": 100,
                "expected_clean": False,
                "is_large": True,
                "notes": "Larger 100-rover warehouse trace; tests scaling and prefix-cache amortization.",
            },
        )

    replay_sizes = [10_000] if smoke else [10_000, 50_000, 100_000]
    replay_specs: list[dict[str, Any]] = []
    for size in replay_sizes:
        replay_specs.append(
            {
                "id": f"retry_clean_{size}",
                "label": f"Retry clean replay ({size:,} events)",
                "model": "retry",
                "profile": "clean",
                "event_count": size,
                "rovers": None,
                "expected_clean": True,
            }
        )
        replay_specs.append(
            {
                "id": f"dispatch_clean_{size}",
                "label": f"Dispatch clean replay ({size:,} events, 100 rovers)",
                "model": "dispatch",
                "profile": "clean",
                "event_count": size,
                "rovers": 100,
                "expected_clean": True,
            }
        )

    return min_specs, replay_specs


def build_stream_1m_specs(smoke: bool) -> list[dict[str, Any]]:
    if smoke:
        return []
    event_count = 1_000_000
    return [
        {
            "id": "retry_clean_1000000_stream",
            "label": "Retry clean streaming (1,000,000 events)",
            "model": "retry",
            "profile": "clean",
            "event_count": event_count,
            "rovers": None,
            "expected_verdict": "clean",
            "expected_exit_code": 0,
        },
        {
            "id": "retry_std_1000000_stream",
            "label": "Retry standard streaming (1,000,000 events)",
            "model": "retry",
            "profile": "standard",
            "event_count": event_count,
            "rovers": None,
            "expected_verdict": "target_reproduced",
            "expected_exit_code": 10,
        },
        {
            "id": "dispatch_clean_1000000_stream",
            "label": "Dispatch clean streaming (1,000,000 events, 100 rovers)",
            "model": "dispatch",
            "profile": "clean",
            "event_count": event_count,
            "rovers": 100,
            "expected_verdict": "clean",
            "expected_exit_code": 0,
        },
        {
            "id": "dispatch_std_1000000_stream",
            "label": "Dispatch standard streaming (1,000,000 events, 100 rovers)",
            "model": "dispatch",
            "profile": "standard",
            "event_count": event_count,
            "rovers": 100,
            "expected_verdict": "target_reproduced",
            "expected_exit_code": 10,
        },
    ]


def _run_stream_1m_workload(
    cli_path: Path,
    work_dir: Path,
    spec: dict[str, Any],
    seed: int,
    warmups: int,
    reps: int,
    timeout_s: float,
) -> dict[str, Any]:
    """Generate one 1M-event streaming trace, time replay --stream, and delete it immediately."""
    trace_path = work_dir / f"{spec['id']}.jsonl"
    runs: list[dict[str, Any]] = []
    cleaned_up = False
    fixed_check: dict[str, Any] | None = None
    file_bytes = 0
    sha256_hex = ""
    gen_ms = 0.0
    gen_peak_rss: int | None = None
    gen_peak_pf: int | None = None
    gen_mem_status = "not_measured"
    gen_exit_code: int | None = None

    try:
        gen_cmd = [
            str(cli_path),
            "generate",
            "--case",
            spec["model"],
            "--seed",
            str(seed),
            "--events",
            str(spec["event_count"]),
            "--profile",
            spec["profile"],
            "--stream",
            "--out",
            str(trace_path),
            "--force",
        ]
        if spec.get("rovers") is not None:
            gen_cmd.extend(["--rovers", str(spec["rovers"])])
        gen_res = run_timed_subprocess(gen_cmd, timeout_s=timeout_s)
        gen_ms = gen_res["wall_ms"]
        gen_peak_rss = gen_res["peak_working_set_bytes"]
        gen_peak_pf = gen_res["peak_pagefile_bytes"]
        gen_mem_status = gen_res["peak_memory_status"]
        gen_exit_code = gen_res["exit_code"]
        if gen_res["exit_code"] != 0:
            raise RuntimeError(
                f"Failed to stream-generate {spec['id']}: exit={gen_res['exit_code']} stderr={gen_res['stderr']}"
            )

        file_bytes = trace_path.stat().st_size
        sha256_hex = _sha256_file(trace_path)

        # Verify fixed policy stays clean on faulty/standard fixtures before timing.
        if spec["profile"] != "clean":
            fx_res = run_timed_subprocess(
                [str(cli_path), "replay", str(trace_path), "--policy", "fixed", "--stream"],
                timeout_s=timeout_s,
            )
            fx_parsed: dict[str, Any] = {}
            try:
                fx_parsed = json.loads(fx_res["stdout"])
            except json.JSONDecodeError:
                pass
            fixed_check = {
                "exit_code": fx_res["exit_code"],
                "verdict": fx_parsed.get("verdict"),
                "events_processed": int(fx_parsed["events_processed"])
                if fx_parsed.get("events_processed") is not None
                else None,
                "wall_ms": fx_res["wall_ms"],
                "peak_working_set_bytes": fx_res["peak_working_set_bytes"],
            }
            if fx_res["exit_code"] != 0 or fx_parsed.get("verdict") != "clean":
                raise RuntimeError(
                    f"Stream fixture {spec['id']} fixed check failed: {fixed_check}"
                )

        total_rounds = warmups + reps
        for rnd in range(total_rounds):
            is_warmup = rnd < warmups
            rep_idx = rnd if is_warmup else (rnd - warmups)
            res = run_timed_subprocess(
                [str(cli_path), "replay", str(trace_path), "--policy", "faulty", "--stream"],
                timeout_s=timeout_s,
            )
            parsed: dict[str, Any] = {}
            try:
                parsed = json.loads(res["stdout"])
            except json.JSONDecodeError:
                pass
            ev_proc = (
                int(parsed["events_processed"])
                if parsed.get("events_processed") is not None
                else None
            )
            verdict = parsed.get("verdict")
            exit_code = res["exit_code"]
            wall_ms = res["wall_ms"]
            wall_s = wall_ms / 1000.0 if wall_ms > 0.0 else 0.0
            ev_per_sec = (spec["event_count"] / wall_s) if wall_s > 0.0 else None
            sim_ev_per_sec = (
                (ev_proc / wall_s) if (ev_proc is not None and wall_s > 0.0) else None
            )
            mib_per_sec = (
                ((file_bytes / (1024.0 * 1024.0)) / wall_s) if wall_s > 0.0 else None
            )
            expected_proc_ok = (
                ev_proc == spec["event_count"]
                if spec["profile"] == "clean"
                else (ev_proc is not None and 0 < ev_proc <= spec["event_count"])
            )
            status = (
                "timeout"
                if res["timed_out"]
                else (
                    "ok"
                    if exit_code == spec["expected_exit_code"]
                    and verdict == spec["expected_verdict"]
                    and expected_proc_ok
                    else f"unexpected_verdict_{verdict}_exit_{exit_code}"
                )
            )
            runs.append(
                {
                    "is_warmup": is_warmup,
                    "rep_index": rep_idx,
                    "exec_order": rnd,
                    "status": status,
                    "exit_code": exit_code,
                    "timed_out": res["timed_out"],
                    "verdict": verdict,
                    "events_processed": ev_proc,
                    "failure_key": parsed.get("failure_key"),
                    "wall_ns": res["wall_ns"],
                    "wall_ms": wall_ms,
                    "replay_ms": wall_ms,
                    "events_per_sec": ev_per_sec,
                    "sim_events_per_sec": sim_ev_per_sec,
                    "mib_per_sec": mib_per_sec,
                    "peak_working_set_bytes": res["peak_working_set_bytes"],
                    "peak_pagefile_bytes": res["peak_pagefile_bytes"],
                    "peak_memory_status": res["peak_memory_status"],
                }
            )
    finally:
        trace_path.unlink(missing_ok=True)
        cleaned_up = not trace_path.exists()

    return {
        "id": spec["id"],
        "label": spec["label"],
        "model": spec["model"],
        "profile": spec["profile"],
        "seed": seed,
        "event_count": spec["event_count"],
        "rovers": spec["rovers"],
        "expected_verdict": spec["expected_verdict"],
        "expected_exit_code": spec["expected_exit_code"],
        "file_bytes": file_bytes,
        "generation_ms": gen_ms,
        "gen_peak_rss_bytes": gen_peak_rss,
        "fixture": {
            "file_bytes": file_bytes,
            "sha256": sha256_hex,
            "generation_ms": gen_ms,
            "gen_peak_rss_bytes": gen_peak_rss,
            "gen_peak_pagefile_bytes": gen_peak_pf,
            "gen_peak_memory_status": gen_mem_status,
            "gen_exit_code": gen_exit_code,
            "fixed_replay": fixed_check,
            "cleaned_up": cleaned_up,
        },
        "runs": runs,
    }


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cli", type=Path, default=DEFAULT_CLI, help="Path to replayfold Release executable")
    parser.add_argument("--seed", type=int, default=17, help="Deterministic generator seed")
    parser.add_argument("--warmups", type=int, default=1, help="Warmup rounds per workload")
    parser.add_argument("--reps-standard", type=int, default=5, help="Interleaved reps for 512/custom/clean")
    parser.add_argument("--reps-large", type=int, default=3, help="Interleaved reps for 2048 and 10k-100k replay")
    parser.add_argument(
        "--single-delete-budget-2048",
        type=int,
        default=3000,
        help="Explicit --budget cap for single_delete on N=2048 (0 = uncapped)",
    )
    parser.add_argument("--subprocess-timeout", type=float, default=60.0, help="Per-run timeout in seconds")
    parser.add_argument("--smoke", action="store_true", help="Quick ~10s sanity run (1 warmup + 1 rep, skips 2048/50k/100k)")
    parser.add_argument("--out", type=Path, default=None, help="Raw JSON output path")
    parser.add_argument("--report", type=Path, default=None, help="Markdown report output path")
    args = parser.parse_args(argv)

    cli_path = args.cli.resolve()
    if not cli_path.is_file():
        print(f"ERROR: CLI binary not found: {cli_path}", file=sys.stderr)
        return 2

    warmups = 1 if args.smoke else args.warmups
    reps_std = 1 if args.smoke else args.reps_standard
    reps_large = 1 if args.smoke else args.reps_large

    out_path = args.out
    report_path = args.report
    if not args.smoke:
        if out_path is None:
            out_path = DEFAULT_RAW_OUT
        if report_path is None:
            report_path = DEFAULT_REPORT_OUT

    t_suite_start = time.perf_counter_ns()
    provenance = collect_provenance(cli_path)
    min_specs, replay_specs = build_workload_specs(args.smoke)
    stream_1m_specs = build_stream_1m_specs(args.smoke)

    print(f"ReplayFold benchmark suite ({'SMOKE' if args.smoke else 'FULL'})")
    print(f"  CLI: {cli_path} ({provenance['compiler_id']} {provenance['compiler_version']} {provenance['build_type']})")
    print(f"  CPU: {provenance['cpu_model']} ({provenance['logical_cores']} logical cores)")
    print(f"  Git: {provenance['git_revision']} (dirty={provenance['git_dirty']})")
    sys.stdout.flush()

    cli_baseline_runs: list[dict[str, Any]] = []
    # Spawn baseline: 1 warmup + reps_std reps of `replayfold --version`.
    for w_idx in range(warmups):
        r = run_timed_subprocess([str(cli_path), "--version"], args.subprocess_timeout)
        cli_baseline_runs.append(
            {
                "is_warmup": True,
                "rep_index": w_idx,
                "exit_code": r["exit_code"],
                "wall_ns": r["wall_ns"],
                "wall_ms": r["wall_ms"],
                "peak_working_set_bytes": r["peak_working_set_bytes"],
                "peak_pagefile_bytes": r["peak_pagefile_bytes"],
                "peak_memory_status": r["peak_memory_status"],
            }
        )
    for r_idx in range(reps_std):
        r = run_timed_subprocess([str(cli_path), "--version"], args.subprocess_timeout)
        cli_baseline_runs.append(
            {
                "is_warmup": False,
                "rep_index": r_idx,
                "exit_code": r["exit_code"],
                "wall_ns": r["wall_ns"],
                "wall_ms": r["wall_ms"],
                "peak_working_set_bytes": r["peak_working_set_bytes"],
                "peak_pagefile_bytes": r["peak_pagefile_bytes"],
                "peak_memory_status": r["peak_memory_status"],
            }
        )

    min_results: list[dict[str, Any]] = []
    replay_results: list[dict[str, Any]] = []
    stream_1m_results: list[dict[str, Any]] = []

    with tempfile.TemporaryDirectory(prefix="replayfold_bench_") as tmp_str:
        work_dir = Path(tmp_str)

        # Minimization workloads
        for spec in min_specs:
            reps = reps_large if spec["is_large"] else reps_std
            print(f"[min] preparing {spec['id']} ({spec['event_count']} events, {warmups}w+{reps}r)...")
            sys.stdout.flush()
            fixture = _prepare_fixture(cli_path, work_dir, spec, args.seed)
            trace_path: Path = fixture["trace_path"]
            reduced_out = work_dir / f"{spec['id']}_reduced.jsonl"

            runs: list[dict[str, Any]] = []
            exec_order = 0
            total_rounds = warmups + reps
            for rnd in range(total_rounds):
                is_warmup = rnd < warmups
                rep_idx = rnd if is_warmup else (rnd - warmups)
                # Rotated round-robin so every variant shares thermal/cache drift equally.
                offset = rep_idx % len(VARIANTS)
                ordered_variants = VARIANTS[offset:] + VARIANTS[:offset]
                for v_name, v_flags in ordered_variants:
                    budget: int | None = None
                    cmd = [str(cli_path), "reduce", str(trace_path), *v_flags, "--out", str(reduced_out), "--force"]
                    if (
                        v_name == "single_delete"
                        and spec["event_count"] >= 2048
                        and args.single_delete_budget_2048 > 0
                    ):
                        budget = args.single_delete_budget_2048
                        cmd.extend(["--budget", str(budget)])
                    res = run_timed_subprocess(cmd, args.subprocess_timeout)
                    obs = _parse_reduce_observation(v_name, res, spec["expected_clean"], budget)
                    obs["is_warmup"] = is_warmup
                    obs["rep_index"] = rep_idx
                    obs["exec_order"] = exec_order
                    runs.append(obs)
                    exec_order += 1

            # Brief console summary for progress visibility
            for v_name, _ in VARIANTS:
                ok_ms = [r["wall_ms"] for r in runs if not r["is_warmup"] and r["variant"] == v_name and r["status"] == "ok"]
                ok_ev = {r.get("evaluations_used") for r in runs if not r["is_warmup"] and r["variant"] == v_name and r["status"] == "ok"}
                bad = [r["status"] for r in runs if not r["is_warmup"] and r["variant"] == v_name and r["status"] != "ok"]
                if ok_ms:
                    med = analyze_benchmarks.linear_percentile(ok_ms, 0.5)
                    print(f"    {v_name:14s}: med={med:7.2f} ms  evals={sorted(ok_ev)}  bad={bad or 'none'}")
                else:
                    print(f"    {v_name:14s}: NO OK RUNS  bad={bad}")
            sys.stdout.flush()

            min_results.append(
                {
                    "id": spec["id"],
                    "label": spec["label"],
                    "model": spec["model"],
                    "profile": spec["profile"],
                    "seed": args.seed,
                    "event_count": spec["event_count"],
                    "rovers": spec["rovers"],
                    "expected_clean": spec["expected_clean"],
                    "actor_filter_retained_count": fixture["extra"].get("actor_filter_retained_count"),
                    "notes": fixture["extra"].get("notes", ""),
                    "variants_order": [v[0] for v in VARIANTS],
                    "fixture": {
                        "file_bytes": fixture["file_bytes"],
                        "sha256": fixture["sha256"],
                        "generation_ms": fixture["generation_ms"],
                        "faulty_replay": fixture["faulty_replay"],
                        "fixed_replay": fixture["fixed_replay"],
                    },
                    "runs": runs,
                }
            )

        # Large-trace replay feasibility (interleaved across all sizes/models!)
        prepared_replays: list[tuple[dict[str, Any], dict[str, Any], list[dict[str, Any]]]] = []
        for rspec in replay_specs:
            print(f"[replay] preparing {rspec['id']} ({rspec['event_count']:,} events)...")
            sys.stdout.flush()
            fixture = _prepare_fixture(cli_path, work_dir, rspec, args.seed)
            prepared_replays.append((rspec, fixture, []))

        total_r_rounds = warmups + reps_large
        r_exec_order = 0
        for rnd in range(total_r_rounds):
            is_warmup = rnd < warmups
            rep_idx = rnd if is_warmup else (rnd - warmups)
            offset = rep_idx % len(prepared_replays)
            ordered = prepared_replays[offset:] + prepared_replays[:offset]
            for rspec, fixture, r_runs in ordered:
                res = run_timed_subprocess(
                    [str(cli_path), "replay", str(fixture["trace_path"]), "--policy", "faulty"],
                    args.subprocess_timeout,
                )
                parsed: dict[str, Any] = {}
                try:
                    parsed = json.loads(res["stdout"])
                except json.JSONDecodeError:
                    pass
                ev_proc = (
                    int(parsed["events_processed"])
                    if parsed.get("events_processed") is not None
                    else None
                )
                status = (
                    "timeout"
                    if res["timed_out"]
                    else (
                        "ok"
                        if res["exit_code"] == 0
                        and parsed.get("verdict") == "clean"
                        and ev_proc == rspec["event_count"]
                        else f"error_exit_{res['exit_code']}"
                    )
                )
                r_runs.append(
                    {
                        "is_warmup": is_warmup,
                        "rep_index": rep_idx,
                        "exec_order": r_exec_order,
                        "status": status,
                        "exit_code": res["exit_code"],
                        "timed_out": res["timed_out"],
                        "verdict": parsed.get("verdict"),
                        "events_processed": ev_proc,
                        "wall_ns": res["wall_ns"],
                        "wall_ms": res["wall_ms"],
                        "peak_working_set_bytes": res["peak_working_set_bytes"],
                        "peak_pagefile_bytes": res["peak_pagefile_bytes"],
                        "peak_memory_status": res["peak_memory_status"],
                    }
                )
                r_exec_order += 1

        for rspec, fixture, r_runs in prepared_replays:
            ok_ms = [r["wall_ms"] for r in r_runs if not r["is_warmup"] and r["status"] == "ok"]
            ok_rss = [
                r["peak_working_set_bytes"] / (1024 * 1024)
                for r in r_runs
                if not r["is_warmup"] and r["status"] == "ok" and r["peak_working_set_bytes"] is not None
            ]
            med_ms = analyze_benchmarks.linear_percentile(ok_ms, 0.5) if ok_ms else 0.0
            med_rss = analyze_benchmarks.linear_percentile(ok_rss, 0.5) if ok_rss else 0.0
            print(f"    [replay] {rspec['id']:22s}: med={med_ms:7.2f} ms  peak_rss={med_rss:6.2f} MiB  bytes={fixture['file_bytes']:,}")
            replay_results.append(
                {
                    "id": rspec["id"],
                    "label": rspec["label"],
                    "model": rspec["model"],
                    "profile": rspec["profile"],
                    "seed": args.seed,
                    "event_count": rspec["event_count"],
                    "rovers": rspec["rovers"],
                    "fixture": {
                        "file_bytes": fixture["file_bytes"],
                        "sha256": fixture["sha256"],
                        "generation_ms": fixture["generation_ms"],
                        "faulty_replay": fixture["faulty_replay"],
                        "fixed_replay": fixture["fixed_replay"],
                    },
                    "runs": r_runs,
                }
            )

        # Promptly release 10k-100k fixtures before generating 111-135 MiB 1M traces.
        for _, fixture, _ in prepared_replays:
            Path(fixture["trace_path"]).unlink(missing_ok=True)

        # 1,000,000-event streaming generate & replay feasibility (each file cleaned immediately).
        stream_timeout = max(args.subprocess_timeout, 180.0)
        for sspec in stream_1m_specs:
            print(
                f"[stream-1m] {sspec['id']} ({sspec['event_count']:,} events, "
                f"{warmups}w+{reps_large}r, temp file removed after workload)..."
            )
            sys.stdout.flush()
            sres = _run_stream_1m_workload(
                cli_path=cli_path,
                work_dir=work_dir,
                spec=sspec,
                seed=args.seed,
                warmups=warmups,
                reps=reps_large,
                timeout_s=stream_timeout,
            )
            ok_ms = [r["replay_ms"] for r in sres["runs"] if not r["is_warmup"] and r["status"] == "ok"]
            ok_rss = [
                r["peak_working_set_bytes"] / (1024 * 1024)
                for r in sres["runs"]
                if not r["is_warmup"] and r["status"] == "ok" and r["peak_working_set_bytes"] is not None
            ]
            ok_proc = sorted({r["events_processed"] for r in sres["runs"] if not r["is_warmup"] and r["status"] == "ok"})
            ok_verdict = sorted({r["verdict"] for r in sres["runs"] if not r["is_warmup"] and r["status"] == "ok"})
            med_ms = analyze_benchmarks.linear_percentile(ok_ms, 0.5) if ok_ms else 0.0
            med_rss = analyze_benchmarks.linear_percentile(ok_rss, 0.5) if ok_rss else 0.0
            gen_rss_mib = (sres["gen_peak_rss_bytes"] / (1024 * 1024)) if sres["gen_peak_rss_bytes"] else 0.0
            print(
                f"    [stream-1m] {sspec['id']:28s}: bytes={sres['file_bytes']:,} "
                f"gen={sres['generation_ms']:.2f} ms (rss={gen_rss_mib:.2f} MiB)  "
                f"replay_med={med_ms:.2f} ms  rss={med_rss:.2f} MiB  "
                f"verdict={ok_verdict}  processed={ok_proc}  cleaned={sres['fixture']['cleaned_up']}"
            )
            sys.stdout.flush()
            stream_1m_results.append(sres)

    suite_wall_s = (time.perf_counter_ns() - t_suite_start) / 1e9
    payload: dict[str, Any] = {
        "schema": "replayfold.benchmark",
        "schema_version": 1,
        "provenance": provenance,
        "config": {
            "smoke": bool(args.smoke),
            "seed": args.seed,
            "warmups": warmups,
            "reps_standard": reps_std,
            "reps_large": reps_large,
            "single_delete_budget_2048": args.single_delete_budget_2048,
            "subprocess_timeout_s": args.subprocess_timeout,
            "interleaving": "rotated_round_robin_per_rep",
            "total_suite_wall_s": round(suite_wall_s, 3),
        },
        "cli_baseline_runs": cli_baseline_runs,
        "minimization_workloads": min_results,
        "large_replay_workloads": replay_results,
        "stream_1m_workloads": stream_1m_results,
        "excluded_workloads": [
            {
                "id": "streaming_1000000_reduce",
                "reason": "Opt-in --stream supports generate and replay up to 1,000,000 events / 512 MiB; reduce remains in-memory (default limit 100,000 events / 64 MiB).",
            },
            {
                "id": "sanitizer_builds",
                "reason": "Excluded by measurement protocol; sanitizer binaries are never timed as release benchmarks.",
            },
            {
                "id": "linux_gcc_clang_release",
                "reason": "WSL and Docker are unavailable on this Windows host; only Windows MSVC Release was timed.",
            },
        ],
    }

    if out_path is not None:
        out_path.parent.mkdir(parents=True, exist_ok=True)
        out_path.write_bytes((json.dumps(payload, indent=2) + "\n").encode("utf-8"))
        print(f"Wrote raw results: {out_path} ({out_path.stat().st_size:,} bytes)")
    if report_path is not None:
        rendered = analyze_benchmarks.render_markdown(payload)
        report_path.parent.mkdir(parents=True, exist_ok=True)
        report_path.write_bytes(rendered.encode("utf-8"))
        print(f"Wrote report: {report_path} ({len(rendered):,} chars)")

    # Print equivalence & streaming check summary
    summary = analyze_benchmarks.compute_summary(payload)
    eq_failures = [
        f"{wl['id']}: {wl['equivalence_errors']}"
        for wl in summary["min_workloads"]
        if wl["equivalence_errors"]
    ]
    for sw in summary["stream_1m_workloads"]:
        if sw["ok_reps"] != sw["total_reps"] or sw["ok_reps"] == 0:
            eq_failures.append(
                f"{sw['id']}: stream_1m ok_reps={sw['ok_reps']}/{sw['total_reps']} bad={sw['bad_statuses']}"
            )
    print(f"Completed in {suite_wall_s:.2f}s. Equivalence/validity errors: {len(eq_failures)}")
    for msg in eq_failures:
        print(f"  EQUIV ERROR: {msg}", file=sys.stderr)
    return 1 if eq_failures else 0


if __name__ == "__main__":
    raise SystemExit(main())
