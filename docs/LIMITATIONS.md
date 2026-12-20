# ReplayFold Known Limitations & Risks

This document records technical boundaries, resource limits, unverified environments, and pending release decisions. All results from ReplayFold are **simulation evidence** from synthetic discrete-event traces.

## 1. Resource Limits

Matches [TRACE.md](TRACE.md) and `replayfold::Limits` in [types.hpp](../include/replayfold/types.hpp):

| Limit | Default (in-memory, implemented) | Opt-in streaming mode (specified only, **not implemented**) | Verdict on exceed |
| --- | ---: | ---: | --- |
| Max file size | 64 MiB | 512 MiB | `resource_exhaustion` (`4`) |
| Max line length | 16 KiB | 16 KiB | `resource_exhaustion` (`4`) |
| Max JSON nesting depth | 16 | 16 | `resource_exhaustion` (`4`) |
| Max keys per JSON object | 32 | 32 | `resource_exhaustion` (`4`) |
| Max string bytes | 256 | 256 | `resource_exhaustion` (`4`) |
| Max events | 100,000 | 1,000,000 | `resource_exhaustion` (`4`) |
| Max distinct actors / bays | 4,096 | 4,096 | `resource_exhaustion` (`4`) |
| Simulated queue limit | 4,096 | 4,096 | `resource_exhaustion` (`4`) |

Additional per-field UTF-8 byte limits enforced by the C++ parser: `64` bytes for `actor`/`bay`, `128` bytes for `generator` (`256` generic). JSON Schema `maxLength` counts Unicode codepoints rather than UTF-8 bytes.

## 2. Simulated-Model-Only Scope

ReplayFold does **not** provide:
- Physical rover trajectories, kinematics, or real hardware control.
- General distributed-system correctness proofs or formal verification certificates.
- Arbitrary native multithreaded execution recording or deterministic host thread replay.
- Support for proprietary trace formats, telemetry ingestion, or live production systems.

## 3. Minimization & Replay Semantics

- **1-minimality, not global shortest**: Verified reducers confirm no single retained event can be removed without losing `baseline_target`. They do **not** guarantee the shortest possible subsequence. Coupled workloads (`retry_same_actor_512`, `dispatch_interdep_512`) empirically produce multiple distinct 1-minimal sets of different lengths (see [ALGORITHMS.md](ALGORITHMS.md) and [RESULTS.md](benchmarks/RESULTS.md)).
- **Default stop-on-first-violation**: `ReplayOptions::validate_full_history` defaults to `false`. Events after the first invariant violation are ignored unless `--validate-full-history` is supplied. When `--validate-full-history` is enabled, a later invalid event updates `verdict` to `kInvalidHistory` and updates `diagnostic` while preserving the first `failure_key` (see [engine.hpp](../include/replayfold/engine.hpp)).
- **Easy-demo bias in standard Case A**: Naive `actor == "0"` filtering isolates `4/512` events on `retry_std_512`, but fails completely on `retry_same_actor_512` (`512/512`) and on multi-actor Case B conflicts.
- **Bounded internal logs & trackers**:
  - `HandleReduce` in [main.cpp](../src/main.cpp) caps `max_trial_log_entries` at `256` (library default in [reduce.hpp](../src/reduce.hpp) is `2000`).
  - `NonMonotonicityTracker` caps multi-element rejection history at `4096` sets / `262144` indices (no false positives, but not exhaustive past the cap).
  - `ExactSetDedup` caps closure deduplication at `256` sets / `32768` indices.

## 4. `PrefixCheckpointCache` Overhead at Small `N`

`PrefixCheckpointCache` ([timetravel.cpp](../src/timetravel.cpp)) scans cached entries linearly and checks exact element-by-element `Event` vector equality, storing deep `MachineVariant` snapshots (midpoint + end) up to `max_entries = 64`. On measured release benchmarks ([RESULTS.md](benchmarks/RESULTS.md)), enabling `--checkpoint-cache` **slowed down or barely matched** uncached `ddmin` while increasing peak RSS:

| Workload | `ddmin` med ms / RSS | `ddmin_cached` med ms / RSS | Wall Ratio | Cache H/M |
| --- | ---: | ---: | ---: | :---: |
| `retry_std_512` | 23.45 ms / 4.96 MiB | 29.28 ms / 7.38 MiB | 0.80x | 43/92 |
| `dispatch_std_512` | 47.90 ms / 5.16 MiB | 57.43 ms / 10.94 MiB | 0.83x | 40/121 |
| `retry_std_2048` | 36.69 ms / 5.63 MiB | 35.43 ms / 8.82 MiB | 1.04x | 43/96 |
| `dispatch_std_2048` | 76.11 ms / 7.77 MiB | 147.01 ms / 25.60 MiB | 0.52x | 54/151 |
| `dispatch_interdep_512` | 1197.46 ms / 5.40 MiB | 1505.25 ms / 16.24 MiB | 0.80x | 3882/11127 |

Therefore `--checkpoint-cache` remains **opt-in** and off by default. The CLI also prints only `hits` and `misses` on stderr; `evictions`, `stores`, `events_reused`, and `events_replayed` are not emitted by the CLI.

## 5. No 1M-Event Streaming Mode

Although [TRACE.md](TRACE.md) reserves limits for a 1,000,000-event / 512 MiB streaming mode with `O(1)` pending-window buffering, the current CLI calls `ParseTraceFile` and loads the entire trace into memory. Measured in-memory replay stops at **100,000 events** (`retry_clean_100000`: 258.06 ms, 38.70 MiB RSS; `dispatch_clean_100000`: 351.84 ms, 45.71 MiB RSS). The 1M-event streaming workload is **not implemented, not measured, and not extrapolated**.

## 6. Benchmark Caveats

- Subprocess timing includes Windows process launch, CRT startup, JSONL parsing, disk I/O, atomic writes, and cold verification (~**18.21 ms** empty spawn floor for `replayfold --version`).
- Only Windows `MSVC 19.44.35229.0` Release was benchmarked, using `seed=17`, `n=5` (512/custom/clean) or `n=3` (2048 and 10k–100k), on an unpinned desktop without Defender exclusions. Tail percentiles (`p95`/`p99`) are intentionally omitted.

## 7. Unverified Platforms & Tooling

Per [STATUS.md](STATUS.md), [TESTING.md](TESTING.md), [Containerfile](../Containerfile), and [.github/workflows/ci.yml](../.github/workflows/ci.yml):

- **Linux GCC / Clang builds & ASan/UBSan**: configured in CI, **not executed locally** (WSL returned `E_ACCESSDENIED`).
- **Docker container (`Containerfile`)**: **not built or run locally** (Docker unavailable).
- **GNU Make (`Makefile`)**: **not tested locally** (unavailable on Windows).
- **Remote GitHub Actions**: **never executed** (no remote configured; local Git only).
- **Live browser / WCAG 2.2 AA viewer checks**: pending completion of Milestone 4 (`docs/index.html`).
- **Demo video**: not captured in this environment (see [DEMO_SCRIPT.md](DEMO_SCRIPT.md)).

## 8. Pending Governance & Security Decisions

- **Security contact**: [SECURITY.md](../SECURITY.md) has no designated public contact email yet; the repository owner must publish a monitored contact or enable GitHub Private Vulnerability Reporting before any public release.
- **Open-source license**: No license has been selected yet ([CHANGELOG.md](../CHANGELOG.md)).
- **Publication / tags**: Local repository only; no remote, public release, or Git tags exist.
- **AI adapter**: [tools/ai_adapter.py](../tools/ai_adapter.py) bundles no HTTP client and has no exercised external LLM integration; only the offline deterministic mock exists.

## 9. Remaining Technical Risks

- Custom zero-dependency JSON parser (`src/json_strict.cpp`) has strong unit tests but has not run continuous fuzzing or ASan/UBSan in this environment.
- Heavily coupled histories (`dispatch_interdep_512`) still cause high evaluation counts under `ddmin` (`15,010`) and `dependency` (`6,116`) when hints cannot disconnect events.
- `replayfold` has not been audited or certified for safety-critical or hostile multi-tenant environments.
