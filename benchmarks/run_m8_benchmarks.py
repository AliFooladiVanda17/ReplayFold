"""Orchestrates controlled Milestone 8 Release benchmarks across MSVC & Clang.

Runs replayfold_m8_bench + real CLI Studio LOD queries on 131k and 1M folded
traces, records full system/build/git metadata, and saves raw JSON outputs so
docs/BENCHMARKS.md matches raw measurements verbatim.
"""

from __future__ import annotations

import json
import math
import os
from pathlib import Path
import platform
import subprocess
import sys
import tempfile
import time

REPO_ROOT = Path(__file__).resolve().parent.parent


def pct(sorted_vals: list[float], p: float) -> float:
    if not sorted_vals:
        return 0.0
    pos = (p / 100.0) * (len(sorted_vals) - 1)
    lo = int(math.floor(pos))
    hi = min(lo + 1, len(sorted_vals) - 1)
    frac = pos - lo
    return sorted_vals[lo] * (1.0 - frac) + sorted_vals[hi] * frac


def summarize(vals: list[float]) -> dict[str, float | int]:
    s = sorted(vals)
    return {
        "trials": len(s),
        "min": round(s[0], 3),
        "p50": round(pct(s, 50.0), 3),
        "p95": round(pct(s, 95.0), 3),
        "p99": round(pct(s, 99.0), 3),
        "iqr": round(pct(s, 75.0) - pct(s, 25.0), 3),
        "max": round(s[-1], 3),
    }


def measure_cli(cli: Path, args: list[str], warmups: int = 2, trials: int = 10) -> dict[str, float | int]:
    for _ in range(warmups):
        cp = subprocess.run([str(cli), *args], capture_output=True, check=False)
        if cp.returncode != 0:
            raise RuntimeError(f"CLI warmup failed: {args} -> {cp.stderr.decode('utf-8', 'replace')}")
    times: list[float] = []
    for _ in range(trials):
        t0 = time.perf_counter()
        cp = subprocess.run([str(cli), *args], capture_output=True, check=False)
        ms = (time.perf_counter() - t0) * 1000.0
        if cp.returncode != 0:
            raise RuntimeError(f"CLI trial failed: {args} -> {cp.stderr.decode('utf-8', 'replace')}")
        times.append(ms)
    return summarize(times)


def git_info() -> tuple[str, bool]:
    try:
        sha = subprocess.check_output(
            ["git", "rev-parse", "--short", "HEAD"], cwd=REPO_ROOT, text=True
        ).strip()
        dirty = bool(
            subprocess.check_output(
                ["git", "status", "--porcelain"], cwd=REPO_ROOT, text=True
            ).strip()
        )
        return sha, dirty
    except Exception:
        return "unknown", False


def cpu_brand() -> str:
    if sys.platform == "win32":
        try:
            import winreg

            with winreg.OpenKey(
                winreg.HKEY_LOCAL_MACHINE,
                r"HARDWARE\DESCRIPTION\System\CentralProcessor\0",
            ) as key:
                val, _ = winreg.QueryValueEx(key, "ProcessorNameString")
                return str(val).strip()
        except OSError:
            pass
    return platform.processor() or "unknown"


def build_flags(build_dir: Path) -> str:
    ninja = build_dir / "build.ninja"
    if not ninja.exists():
        return "unknown"
    for line in ninja.read_text(encoding="utf-8", errors="replace").splitlines():
        if line.startswith("  FLAGS = ") and ("/O2" in line or "-O2" in line or "-O3" in line):
            return line.split("=", 1)[1].strip()
    return "unknown"


def run_preset(preset: str, out_json: Path, rftf_131k: Path) -> None:
    build_dir = REPO_ROOT / "build" / preset
    bench_exe = build_dir / "benchmarks" / "replayfold_m8_bench.exe"
    if not bench_exe.exists():
        bench_exe = build_dir / "replayfold_m8_bench.exe"
    cli_exe = build_dir / "replayfold.exe"
    if not bench_exe.exists() or not cli_exe.exists():
        raise FileNotFoundError(f"Missing binaries in {build_dir}: {bench_exe}, {cli_exe}")

    with tempfile.TemporaryDirectory(prefix=f"rf_m8_{preset}_") as td:
        art_dir = Path(td)
        print(f"Running {bench_exe} ...", flush=True)
        cp = subprocess.run(
            [str(bench_exe), "--artifact-dir", str(art_dir)],
            capture_output=True,
            text=True,
            check=False,
        )
        if cp.returncode != 0:
            raise RuntimeError(f"bench failed ({cp.returncode}): {cp.stderr}")
        data = json.loads(cp.stdout)

        rftf_1m = art_dir / "bench_1m.rftf"
        studio_lod: dict[str, object] = {}
        if rftf_131k.exists():
            studio_lod["trace_131072"] = {
                "summary_ms": measure_cli(cli_exe, ["studio-summary", str(rftf_131k)]),
                "blocks_ms": measure_cli(cli_exe, ["studio-blocks", str(rftf_131k), "--start-leaf", "0", "--limit", "256"]),
                "range_128_ms": measure_cli(cli_exe, ["studio-range", str(rftf_131k), "--start", "4096", "--count", "128"]),
            }
        if rftf_1m.exists():
            studio_lod["trace_1000000"] = {
                "size_bytes": rftf_1m.stat().st_size,
                "summary_ms": measure_cli(cli_exe, ["studio-summary", str(rftf_1m)]),
                "blocks_ms": measure_cli(cli_exe, ["studio-blocks", str(rftf_1m), "--start-leaf", "0", "--limit", "256"]),
                "range_128_ms": measure_cli(cli_exe, ["studio-range", str(rftf_1m), "--start", "500000", "--count", "128"]),
            }

        sha, dirty = git_info()
        wrapped = {
            "meta": {
                "preset": preset,
                "build_flags": build_flags(build_dir),
                "git_sha": sha,
                "git_dirty": dirty,
                "cpu_brand": cpu_brand(),
                "os": platform.platform(),
                "machine": platform.machine(),
                "logical_cpus": os.cpu_count(),
                "python": sys.version.split()[0],
                "timestamp_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
            },
            "bench": data,
            "studio_lod": studio_lod,
        }
        out_json.parent.mkdir(parents=True, exist_ok=True)
        out_json.write_text(json.dumps(wrapped, indent=2) + "\n", encoding="utf-8", newline="\n")
        print(f"Wrote {out_json}", flush=True)


def main() -> int:
    if len(sys.argv) < 4:
        print("usage: run_m8_benchmarks.py <preset> <out.json> <large_131072.rftf>", file=sys.stderr)
        return 2
    run_preset(sys.argv[1], Path(sys.argv[2]), Path(sys.argv[3]))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
