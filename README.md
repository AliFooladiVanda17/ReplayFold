# ReplayFold

**0.1.0 release candidate — local repository only (no remote, tags, or public release).**

ReplayFold is a standalone ISO C++20 discrete-event simulator, trace reducer, and offline comparison tool that answers four questions for a failed synthetic simulation: **what happened**, **which events are necessary to reproduce it**, **where faulty and fixed policies first differ**, and **how to export a standalone regression test**.

![ReplayFold offline viewer interactive walkthrough: Case B conflict, stale release, 1-minimality proof, and Case A double move](docs/assets/replayfold-demo.gif)

*Animated demo recorded directly from live headless Chrome rendering [docs/index.html](docs/index.html) (`960×768`, `13` frames, `20s` loop, `680 KiB`; reproducible via [tools/record_demo.py](tools/record_demo.py)).*

- **Offline trace viewer:** Open [docs/index.html](docs/index.html) directly in a browser via `file://` (`348,539` bytes, LF-only, zero external requests, `tools/report.py --check-drift` passing).
- **Scope:** Zero third-party C++ runtime dependencies, no network calls, and synthetic data only. Every verdict is **simulation evidence** from two bounded models (`retry` and `dispatch`).

| Case B conflict (`event_id 426`) | Case B stale release (`event_id 341`) | Case A double move (`event_id 496`) |
| :---: | :---: | :---: |
| ![Case B loading-bay conflict at event 426](docs/assets/case-b-conflict-426.png) | ![Case B stale release at event 341](docs/assets/case-b-stale-release-341.png) | ![Case A double move at event 496](docs/assets/case-a-double-move-496.png) |

*Real headless Chrome captures of [docs/index.html](docs/index.html) (offline `file://`, `0` console errors, `0` external requests, WCAG 2.2 AA automated contrast `>= 4.99:1`).*

---

## Two Failure Case Studies

### Case A (`retry`): One Command, Two Moves
Golden trace: [examples/retry-golden.jsonl](examples/retry-golden.jsonl) (`actor = "0"`).

| Event ID | Action | Faulty Position | Fixed Position | Notes |
| ---: | --- | ---: | ---: | --- |
| `37` | `STEP 42` | `1` | `1` | First execution of command `42` |
| `168` | `SAVE` | `1` | `1` | Checkpoint stores `{position: 1, last_cmd_id: 42}` |
| `341` | `RESTART` | `1` | `1` | **First divergence:** faulty clears `last_cmd_id`; fixed restores `42` |
| `496` | `STEP 42` | `2` | `1` | **First violation:** `duplicate_command_moved` (fixed is a no-op) |

Single deletions return `clean` (drop `37`, `341`, or `496`) or `invalid_history` (drop `168`). In the 512-event noise fixture ([examples/retry-512-seed17.jsonl](examples/retry-512-seed17.jsonl)), 7 independent noise streams allow a naive `actor == "0"` filter to isolate these exact 4 events; see [Simulation Scope & Limitations](#simulation-scope--limitations) for why that fails on same-actor noise and multi-actor traces.

### Case B (`dispatch`): Stale Release Conflict (Flagship)
Golden trace: [examples/dispatch-golden.jsonl](examples/dispatch-golden.jsonl) (`bay = "X"`).

| Event ID | Action | What Happens |
| ---: | --- | --- |
| `1` | `REQUEST A X 11` | Both policies grant bay `X` to rover `A` (reservation `11`) |
| `2` | `RELEASE A X 11` | Both policies release `X` |
| `3` | `REQUEST A X 12` | Both policies grant bay `X` to rover `A` (reservation `12`) |
| `4` | `REDELIVER A causal_ref=2` | **First divergence:** faulty clears `dispatcher.X` ignoring `res_id`; fixed keeps `A/12` |
| `5` | `REQUEST B X 21` | **First violation:** `conflicting_local_bay_claims` (`A/12` and `B/21`); fixed denies `B` |

The failure identity key includes **both** sorted conflicting claims (`A/12`, `B/21`) so removing an earlier release cannot silently substitute a different bug.

### Verdicts Are Not All the Same

ReplayFold distinguishes `clean` (exit `0`), `target_reproduced` (exit `10`), `different_failure` (exit `11`), `invalid_history` (exit `3`), `malformed_input` (exit `2`), and `resource_exhaustion` (exit `4`). Only `target_reproduced` with an exact `failure_key` match is accepted during reduction; `invalid_history` and `different_failure` candidates are rejected (see [docs/DESIGN.md](docs/DESIGN.md)).

---

## Quick Start

### Windows (PowerShell + VS 2022 BuildTools — Verified Locally)

```powershell
# Build and run CTest (Release)
cmd /c 'call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul && cmake --preset win-msvc-release && cmake --build --preset win-msvc-release && ctest --preset win-msvc-release'

# Run Python suites (oracle + E2E CLI + AI adapter mock)
$env:REPLAYFOLD_BIN = "D:\ReplayFold\build\win-msvc-release\replayfold.exe"
python -m unittest discover -s tests -p "test_*.py" -v
```

Use `win-msvc-debug` or `win-clang-debug` for debug builds. On hosts where the WindowsApps `python` stub precedes Python 3.13 on `PATH`, pass the full interpreter path (e.g., `C:\Users\Lenovo\AppData\Local\Programs\Python\Python313\python.exe`).

### Linux (`Makefile` — CI-Configured, Unverified Locally)

```bash
make test   # builds linux-gcc-debug, runs CTest and Python unittest discovery
make demo   # regenerates docs/index.html via tools/report.py
```

### Verification Status

| Environment / Check | Status | Recorded Evidence |
| --- | --- | --- |
| Windows MSVC `19.44.35229` Debug & Release | **Verified locally** | 0 warnings; CTest `7/7` suites passed (incl. `test_fuzz_smoke`) |
| Windows Clang `21.1.8` Debug & Release (`win-clang-debug`, `win-clang-release`) | **Verified locally** | 0 warnings; CTest `7/7` suites passed (`11.03s` / `14.40s`) |
| Windows Clang `21.1.8` ASan & UBSan | **Verified locally** | `7/7` suites passed on ASan (`13.69s`) & UBSan (`41.70s`), 0 bugs/UB |
| Formatting (`clang-format --dry-run --Werror`) | **Verified locally** | Exit `0` across `include/`, `src/`, and `tests/*.{hpp,cpp}` |
| Python stdlib suite (Release CLI) | **Verified locally** | `50/50` passed (`14.968s`: `30` oracle + `10` CLI + `6` `report.py` + `4` AI adapter) |
| Offline viewer ([docs/index.html](docs/index.html)) | **Verified locally** | `30/30` live Chrome CDP checks, `0` console/external errors, WCAG 2.2 AA contrast min `4.99:1`, `3` real PNGs under `docs/assets/` |
| Linux GCC Debug/Release, Linux Clang ASan+UBSan, `Makefile` | **CI-configured only** | In [.github/workflows/ci.yml](.github/workflows/ci.yml); WSL unavailable locally |
| Docker [Containerfile](Containerfile), remote GitHub Actions, `win-vs-msvc` | **Unverified locally** | Docker unavailable; no remote configured |

---

## CLI Workflow (Verified)

All commands below were executed against `build/win-msvc-release/replayfold.exe` in a temporary directory (`$tmp`):

```powershell
$cli = "D:\ReplayFold\build\win-msvc-release\replayfold.exe"
$tmp = Join-Path ([IO.Path]::GetTempPath()) "replayfold-quickstart"
New-Item -ItemType Directory -Force -Path $tmp | Out-Null

# 1. Generate synthetic 512-event Case A trace (exit 0)
& $cli generate --case retry --seed 17 --events 512 --out "$tmp\retry512.jsonl" --force

# 2. Reproduce failure on faulty policy (exit 10, target_reproduced, event 496)
& $cli replay "$tmp\retry512.jsonl" --policy faulty

# 3. Reduce 512 -> 4 with exhaustive 1-minimal check + cold replay (exit 0)
& $cli reduce "$tmp\retry512.jsonl" --strategy ddmin `
  --out "$tmp\retry4.jsonl" --verification-out "$tmp\retry4-verif.json" --force

# 4. Confirm fixed policy is clean on the reduced trace (exit 0)
& $cli replay "$tmp\retry4.jsonl" --policy fixed

# 5. Lockstep faulty-vs-fixed comparison on golden Case B (exit 10, div at 4, viol at 5)
& $cli compare "examples\dispatch-golden.jsonl" --out "$tmp\dispatch-compare.json" --force

# 6. Export standalone regression bundle (trace.jsonl, manifest.json, test_regression.py)
& $cli export-test "$tmp\retry4.jsonl" --out "$tmp\reg-retry4" --force
$env:REPLAYFOLD_BIN = $cli
python "$tmp\reg-retry4\test_regression.py"

# 7. Emit minimal single-trace HTML report (exit 0, 5 frames)
& $cli report "examples\dispatch-golden.jsonl" --out "$tmp\dispatch-report.html" --force

# 8. Verify checked-in rich offline viewer matches engine output (exit 0)
python tools\report.py --cli $cli --out docs\index.html --check-drift

Remove-Item -Recurse -Force $tmp
```

Observed key outputs:
- Step 2: `verdict: "target_reproduced"`, `events_processed: "496"`, `invariant: "duplicate_command_moved"`, exit `10`.
- Step 3: `outcome: "verified_1_minimal"`, `original_count: 512`, `reduced_count: 4`, `evaluations_used: 136`, `invalid_candidates: 38`, `retained_event_ids: ["37","168","341","496"]`, `one_minimal_verified: true`, `cold_replay_verified: true`, exit `0`.
- Step 4: `verdict: "clean"`, `events_processed: "4"`, exit `0`.
- Step 5: `first_divergence.event_id: "4"` (`dispatcher.X`), `first_violation.event_id: "5"` (`conflicting_local_bay_claims`), `stale_release_event_id: "2"`, exit `10`.
- Step 6: `Ran 2 tests in 0.046s — OK`, exit `0`.
- Step 8: `drift check passed: D:\ReplayFold\docs\index.html (348539 bytes)`, exit `0`.

`replayfold reduce` accepts `--strategy single_delete|ddmin|hierarchical|dependency|probdd|wprobdd`, optional `--budget <u64>`, and opt-in `--checkpoint-cache`. Run `replayfold --help` for full syntax.

---

## Measured Benchmark Highlights

Source: [docs/benchmarks/RESULTS.md](docs/benchmarks/RESULTS.md) (raw data: [docs/benchmarks/raw/results.json](docs/benchmarks/raw/results.json)). Measured on Windows 11, MSVC `19.44.35229.0` Release (`/O2 /Ob2 /DNDEBUG`), `seed=17`, `n=5` (512) or `n=3` (2048, 100k, and 1M `--stream`). Subprocess timings include an **~`18.24 ms` spawn floor** (`replayfold --version`).

| Finding | Workload | Measured Result |
| --- | --- | --- |
| **`wprobdd` (ICSE 2025) wins on dense coupling** | `dispatch_interdep_512` (496/512 on bay `X`) | **`117.56 ms`**, **`712` evals**, `149` kept vs `ddmin`'s `901.03 ms`, `15,010` evals, `217` kept (**`7.66×`** faster; **`1.59×`** vs `hierarchical`) |
| **`probdd` (ESEC/FSE 2021) on dense coupling** | `dispatch_interdep_512` | **`138.22 ms`**, **`868` evals**, `191` kept (**`6.52×`** vs `ddmin`; **`1.35×`** vs `hierarchical`) |
| `hierarchical` retains fewer on coupling | `dispatch_interdep_512` | `186.78 ms`, `1,473` evals, `135` kept (`dependency`: `373.10 ms`, `113` kept) |
| `dependency` slices isolated noise | `retry_std_2048` / `dispatch_std_2048` | **`6` evals** (`25.36 ms`) / **`8` evals** (`29.19 ms`) |
| `probdd`/`wprobdd` trade-off on sparse `N=2048` | `dispatch_std_2048` (fixed `p_init=0.1`) | `265` / `257` evals (`167.49` / `169.49 ms`) vs `ddmin` `206` (`68.84 ms`), `hierarchical` `110` (`45.35 ms`) |
| **1M `--stream` clean replay** | `retry_clean_1000000_stream` (`111.22 MiB`) | **`1,852.68 ms`** (`539,758` rec/s, **`29.21 MiB` RSS**) |
| **1M `--stream` clean replay** | `dispatch_clean_1000000_stream` (`134.80 MiB`) | **`2,886.64 ms`** (`346,424` rec/s, **`158.62 MiB` RSS**) |

Because `--checkpoint-cache` shows overlapping ranges at `N <= 2048`, it remains **opt-in**, and `probdd`/`wprobdd` remain selectable alongside `ddmin`/`hierarchical`/`dependency` (fixed `p_init=0.1` excels on dense coupling and trails on sparse traces). Only Windows MSVC Release was benchmarked; Linux/Clang timings and `p95`/`p99` tails are omitted.

---

## Documentation Index

| Category | Links |
| --- | --- |
| **Viewer** | [docs/index.html](docs/index.html) · [tools/record_demo.py](tools/record_demo.py) · [tools/report.py](tools/report.py) · [tools/view.html](tools/view.html) · [web/viewer.js](web/viewer.js) · [web/viewer.css](web/viewer.css) |
| **Core Docs** | [DESIGN.md](docs/DESIGN.md) · [TRACE.md](docs/TRACE.md) · [ARCHITECTURE.md](docs/ARCHITECTURE.md) · [ALGORITHMS.md](docs/ALGORITHMS.md) · [RESEARCH.md](docs/RESEARCH.md) · [TESTING.md](docs/TESTING.md) · [LIMITATIONS.md](docs/LIMITATIONS.md) · [DEMO_SCRIPT.md](docs/DEMO_SCRIPT.md) · [PLAN.md](docs/PLAN.md) · [STATUS.md](docs/STATUS.md) |
| **ADRs** | [0001: Trace Format & Strict JSON](docs/ADR/0001-trace-format-and-strict-json.md) · [0002: Oracle Separation & Failure Identity](docs/ADR/0002-oracle-separation-and-failure-identity.md) |
| **JSON Schemas** | [trace.v1](schemas/trace.v1.schema.json) · [verification.v1](schemas/verification.v1.schema.json) · [report.v1](schemas/report.v1.schema.json) |
| **Examples** | [retry-golden.jsonl](examples/retry-golden.jsonl) · [dispatch-golden.jsonl](examples/dispatch-golden.jsonl) · [retry-512-seed17.jsonl](examples/retry-512-seed17.jsonl) · [dispatch-512-seed17.jsonl](examples/dispatch-512-seed17.jsonl) |
| **Benchmarks** | [RESULTS.md](docs/benchmarks/RESULTS.md) · [raw/results.json](docs/benchmarks/raw/results.json) · [run_benchmarks.py](benchmarks/run_benchmarks.py) · [analyze_benchmarks.py](benchmarks/analyze_benchmarks.py) |
| **Governance & Build** | [LICENSE](LICENSE) · [AI_USAGE.md](AI_USAGE.md) · [CHANGELOG.md](CHANGELOG.md) · [CONTRIBUTING.md](CONTRIBUTING.md) · [SECURITY.md](SECURITY.md) · [ci.yml](.github/workflows/ci.yml) · [Containerfile](Containerfile) · [Makefile](Makefile) · [CMakePresets.json](CMakePresets.json) |
| **Optional AI Mock** | [tools/ai_adapter.py](tools/ai_adapter.py) (disabled by default; local mock only; zero network calls) |

---

## Simulation Scope & Limitations

- **Synthetic simulation evidence only.** ReplayFold does not model physical rover kinematics, prove general distributed-system correctness, record native host threads, or ingest production logs.
- **1-minimality, not global shortest length.** Verified reduction confirms no *single* retained event can be removed without losing `baseline_target`. Coupled traces (`retry_same_actor_512`, `dispatch_interdep_512`) yield distinct valid 1-minimal sets of different lengths (e.g., `113`–`289` events on `dispatch_interdep_512`).
- **Easy-demo actor-filter disclosure.** On [examples/retry-512-seed17.jsonl](examples/retry-512-seed17.jsonl), filtering `actor == "0"` already leaves the 4 golden events (`4/512`). That shortcut fails on `retry_same_actor_512` (`512/512`, 0% reduction) and on multi-actor Case B conflicts (`A` and `B` share bay `X`).
- **Streaming vs in-memory.** Default in-memory commands cap traces at `100,000` events / `64 MiB`. Opt-in `--stream` supports `generate` and `replay` up to `1,000,000` ordered events / `512 MiB` (`retry`: `29.38 MiB` RSS; `dispatch`: `158.61 MiB` RSS due to release/reservation history). Minimization (`reduce`) remains in-memory only, and streaming queue-limit checks have a non-monotonic `emit_tick` caveat (zero false positives; documented in [docs/TRACE.md](docs/TRACE.md)).
- **Stop-on-first-violation default.** Replay stops at the first invariant violation unless `--validate-full-history` is passed.
- **License & release status.** Licensed under the [MIT License](LICENSE). No public security contact email has been designated yet ([SECURITY.md](SECURITY.md)), and no push or Git release tags have been created yet.
- **AI disclosure.** The core engine, CLI, and viewer require no AI. [tools/ai_adapter.py](tools/ai_adapter.py) is disabled by default and bundles only a deterministic local mock (`real_model = False`); development AI assistance is recorded in [AI_USAGE.md](AI_USAGE.md).

See [docs/LIMITATIONS.md](docs/LIMITATIONS.md) for the complete list of limits and unverified items.
