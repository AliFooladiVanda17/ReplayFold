# ReplayFold Known Limitations & Risks

This document records technical boundaries, resource limits, unverified environments, and pending release decisions. All results from ReplayFold are **simulation evidence** from synthetic discrete-event traces.

## 1. Resource Limits

Matches [TRACE.md](TRACE.md) and `replayfold::Limits` in [types.hpp](../core/include/replayfold/types.hpp):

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
- **Default stop-on-first-violation**: `ReplayOptions::validate_full_history` defaults to `false`. Events after the first invariant violation are ignored unless `--validate-full-history` is supplied. When `--validate-full-history` is enabled, a later invalid event updates `verdict` to `kInvalidHistory` and updates `diagnostic` while preserving the first `failure_key` (see [engine.hpp](../core/include/replayfold/engine.hpp)).
- **Easy-demo bias in standard Case A**: Naive `actor == "0"` filtering isolates `4/512` events on `retry_std_512`, but fails completely on `retry_same_actor_512` (`512/512`) and on multi-actor Case B conflicts.
- **Bounded internal logs & trackers**:
  - `HandleReduce` in [main.cpp](../cli/main.cpp) caps `max_trial_log_entries` at `256` (library default in [reduce.hpp](../core/src/reduce.hpp) is `2000`).
  - `NonMonotonicityTracker` caps multi-element rejection history at `4096` sets / `262144` indices (no false positives, but not exhaustive past the cap).
  - `ExactSetDedup` caps closure deduplication at `256` sets / `32768` indices.

## 4. `PrefixCheckpointCache` v2 Overhead at Small `N`

`PrefixCheckpointCache` v2 ([timetravel.cpp](../core/src/timetravel.cpp)) indexes prefixes by `(config, len, rolling_hash)` with O(1) bucket lookup, enforces a `max_total_events = 131072` cap alongside `max_entries = 64`, and still verifies full element-by-element `Event` equality on every hit. On updated release benchmarks ([RESULTS.md](benchmarks/RESULTS.md)), v2 cut cache overhead dramatically on `dispatch_std_2048` (`147.01 -> 66.12 ms`, `25.60 -> 15.99 MiB` RSS) and `dispatch_interdep_512` (`1505.25 -> 880.76 ms`), but `--checkpoint-cache` still trails plain `ddmin` on `dispatch_std_2048` (`0.85x`) and `retry_std_2048` (`0.92x`) because snapshot copies still dominate fast small traces:

| Workload | `ddmin` med ms / RSS | `ddmin_cached` med ms / RSS | Wall Ratio | Cache H/M |
| --- | ---: | ---: | ---: | :---: |
| `retry_std_512` | 25.34 ms / 4.96 MiB | 31.14 ms / 6.05 MiB | 0.81x | 43/92 |
| `dispatch_std_512` | 28.90 ms / 5.16 MiB | 34.23 ms / 8.00 MiB | 0.84x | 40/121 |
| `retry_std_2048` | 28.92 ms / 5.63 MiB | 31.28 ms / 7.26 MiB | 0.92x | 43/96 |
| `dispatch_std_2048` | 56.27 ms / 7.77 MiB | 66.12 ms / 15.99 MiB | 0.85x | 54/151 |
| `dispatch_interdep_512` | 883.65 ms / 5.40 MiB | 880.76 ms / 10.71 MiB | 1.00x | 3882/11127 |

Therefore `--checkpoint-cache` remains **opt-in** and off by default. The CLI also prints only `hits` and `misses` on stderr; `evictions`, `stores`, `events_reused`, and `events_replayed` are not emitted by the CLI.

## 5. Streaming Mode (`--stream`) Scope & Tradeoffs

Opt-in `--stream` mode ([stream.cpp](../core/src/stream.cpp)) supports `generate` and `replay` up to **1,000,000 events / 512 MiB** (measured in [RESULTS.md](benchmarks/RESULTS.md)):

- `retry_clean_1000000_stream` (`111.22 MiB`): `1,822.54 ms`, **`29.38 MiB` peak RSS** (`548,684` records/s).
- `dispatch_clean_1000000_stream` (`134.80 MiB`): `2,876.62 ms`, **`158.61 MiB` peak RSS** (`347,630` records/s) — higher because `DispatchMachine` retains `O(events)` release/reservation observer histories.
- Minimization (`reduce`), `compare`, `export-test`, and `report` remain **in-memory only**.
- Streaming requires strictly monotonic `(tick, event_id)` (`"ordered": false` is rejected).
- The single-pass delayed-event queue-limit min-heap has **zero false positives**, but when `emit_tick` is non-monotonic across non-overlapping intervening intervals, it can miss an overflow or report a different `event_id` than the full lookahead sweep (`CheckSimulatedQueueLimit`).
- Single-pass `dispatch` streaming cannot see future `RELEASE` IDs ahead of time, so a `REDELIVER` referencing a future release reports `missing_release_reference` (still `invalid_history`).

## 6. Benchmark Caveats

- Subprocess timing includes Windows process launch, CRT startup, JSONL parsing, disk I/O, atomic writes, and cold verification (~**20.27 ms** empty spawn floor for `replayfold --version` in the updated run).
- Only Windows `MSVC 19.44.35229.0` Release was benchmarked, using `seed=17`, `n=5` (512/custom/clean) or `n=3` (2048, 10k–100k, and 1M `--stream`), on an unpinned desktop without Defender exclusions. Tail percentiles (`p95`/`p99`) are intentionally omitted.

## 7. Unverified Platforms & Tooling

Per [STATUS.md](STATUS.md), [TESTING.md](TESTING.md), [packaging/Containerfile](../packaging/Containerfile), and [.github/workflows/ci.yml](../.github/workflows/ci.yml):

- **Linux GCC / Clang builds & Linux ASan/UBSan**: configured in CI, **not executed locally** (WSL returned `E_ACCESSDENIED`). (Windows Clang 21 ASan and UBSan **were** verified locally: `7/7` CTest passed.)
- **Docker container (`packaging/Containerfile`)**: **not built or run locally** (Docker unavailable; uses unpinned `debian:bookworm-slim` tag).
- **GNU Make (`Makefile`)**: **not tested locally** (unavailable on Windows).
- **Remote GitHub Actions**: **never executed** (no remote configured; local Git only).
- **Manual screen-reader narration (NVDA/VoiceOver)**: not run. (Live headless Chrome CDP audit + automated WCAG 2.2 AA luminance checks passed with min `4.99:1` contrast.)
- **Demo video**: not captured in this environment (see [DEMO_SCRIPT.md](DEMO_SCRIPT.md)).

## 8. Pending Governance & Security Decisions

- **Security contact**: [SECURITY.md](../SECURITY.md) has no designated public contact email yet; the repository owner must publish a monitored contact or enable GitHub Private Vulnerability Reporting before any public release.
- **Open-source license**: Licensed under the [MIT License](../LICENSE).
- **Publication / tags**: Local commits only; not pushed, and no Git release tags exist yet.
- **AI adapter**: [tools/ai_adapter.py](../tools/ai_adapter.py) bundles no HTTP client and has no exercised external LLM integration; only the offline deterministic mock exists.

## 9. Remaining Technical Risks

- Custom zero-dependency JSON parser (`core/src/json_strict.cpp`) has strong unit tests, deterministic mutation fuzz smoke coverage (`tests/test_fuzz_smoke.cpp`: `25k` mutated + `5k` random inputs), and passed Windows Clang 21 ASan/UBSan (`7/7`), but has not run a continuous standalone `libFuzzer` campaign.
- Heavily coupled histories (`dispatch_interdep_512`) still cause high evaluation counts under `ddmin` (`15,010`) and `dependency` (`6,116`) when hints cannot disconnect events.
- `replayfold` has not been audited or certified for safety-critical or hostile multi-tenant environments.
