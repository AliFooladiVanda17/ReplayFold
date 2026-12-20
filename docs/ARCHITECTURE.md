# ReplayFold Architecture

ReplayFold is a standalone, portable ISO C++20 discrete-event simulator, trace reducer, and offline comparison CLI. All results are **simulation evidence** from two bounded synthetic models (`retry` and `dispatch`).

See [DESIGN.md](DESIGN.md) for invariants and verdict codes, [TRACE.md](TRACE.md) for the JSON Lines wire format, and [ALGORITHMS.md](ALGORITHMS.md) for reducer complexity and fault-scheduling algorithms.

## 1. Repository & Build Targets

Defined in [CMakeLists.txt](../CMakeLists.txt) and [tests/CMakeLists.txt](../tests/CMakeLists.txt) with `CMAKE_CXX_STANDARD=20` and `CMAKE_CXX_EXTENSIONS=OFF`:

| Target / Layer | Files | Responsibility |
| --- | --- | --- |
| Public headers | [types.hpp](../include/replayfold/types.hpp), [trace.hpp](../include/replayfold/trace.hpp), [engine.hpp](../include/replayfold/engine.hpp) | Shared enums, `FailureKey`, `Limits`, `Trace`, `Event`, `ReplayResult`, `ComparisonResult`, public APIs |
| `replayfold_core` (static lib) | `src/types.cpp`, `src/json_strict.cpp`, `src/trace.cpp`, `src/scheduler.cpp`, `src/rover.cpp`, `src/dispatch.cpp`, `src/timetravel.cpp`, `src/compare.cpp`, `src/export_test.cpp` | Strict JSONL parsing, deterministic generators, queue-limit sweep, Case A/B state machines, time travel, checkpoint cache, lockstep compare, regression export |
| Generic reducer (header-only) | [reduce.hpp](../src/reduce.hpp) | Model-independent ordered subsequence reducer (`single_delete`, `ddmin`, `hierarchical`, `dependency`) and `verification.v1` serialization |
| `replayfold` (CLI executable) | [main.cpp](../src/main.cpp) | Thin command dispatcher (`generate`, `replay`, `reduce`, `compare`, `export-test`, `report`), `BuildDependencyHint`, minimal HTML report, signal cancellation, Windows `wmain` UTF-16-to-UTF-8 conversion |
| C++20 tests (CTest) | `tests/test_*.cpp` (6 executables) | Parser, Case A, Case B, reducer, fault families, time travel, and cache parity |
| Python stdlib tools & tests | `tests/spec_oracle.py`, `tests/test_*.py`, [ai_adapter.py](../tools/ai_adapter.py), `benchmarks/*.py` | Independent blind oracle, E2E CLI checks, disabled-by-default AI adapter, release benchmarks |
| Offline viewer assets | `web/`, [view.html](../tools/view.html), [report.py](../tools/report.py), [index.html](index.html) | Self-contained offline interactive viewer (`docs/index.html` bundled from real CLI output; `replayfold report` also emits standalone single-trace HTML) |
| JSON Schemas | [trace.v1.schema.json](../schemas/trace.v1.schema.json), [verification.v1.schema.json](../schemas/verification.v1.schema.json), [report.v1.schema.json](../schemas/report.v1.schema.json) | Versioned wire contracts for traces, reduction verification records, and comparison reports |

Zero third-party C++ runtime dependencies are linked.

```mermaid
flowchart LR
  Input["JSONL Trace (replayfold.trace v1)"] --> Parser["json_strict + trace (ParseTraceFile)"]
  Parser --> Canon["CanonicalizeOrder (tick, event_id)"]
  Canon --> Queue["CheckSimulatedQueueLimit"]
  Queue --> Engine["RetryMachine / DispatchMachine"]
  Engine --> Observer["Independent Observer (legality + invariants)"]
  Engine --> Compare["CompareTrace (faulty vs fixed)"]
  Canon --> Reducer["src/reduce.hpp (generic reducer)"]
  Hint["BuildDependencyHint (advisory, src/main.cpp)"] -. "optional edges/priorities" .-> Reducer
  Cache["PrefixCheckpointCache (opt-in)"] -. "verified clean prefixes" .-> Predicate["Replay predicate"]
  Reducer --> Predicate
  Predicate --> Engine
  Reducer --> Verif["verification.v1 JSON + Cold Replay"]
  Compare --> Report["Minimal HTML (replayfold report) / Comparison JSON"]
  Compare --> Export["export-test (trace.jsonl + manifest.json + test_regression.py)"]
  Report -. "explicit --enable-ai only" .-> AI["tools/ai_adapter.py (mock only)"]
  AI -. "validates candidates via CLI" .-> Parser
```

## 2. Deterministic Ordering & Exact 64-bit Transport

- **Canonical total order**: `CanonicalizeOrder` orders events strictly by numeric `(tick, event_id)` where both are `uint64_t` (`event_id >= 1`). Host wall clocks, memory addresses, hash iteration order, and thread scheduling never influence outcomes.
- **No hidden randomness**: Synthetic trace generators use `SplitMix64` ([scheduler.hpp](../src/scheduler.hpp)) and persist all delays, duplicates, drops, and interrupted writes inside the JSONL trace. Replaying a trace never invokes the generator.
- **64-bit string encoding**: All 64-bit fields cross JSON as canonical decimal strings verified with `ParseUint64Canonical` / `ParseInt64Canonical` so JavaScript retains precision above `2^53 - 1`. See [ADR-0001](ADR/0001-trace-format-and-strict-json.md).

## 3. Data Ownership & Safe I/O

- **Immutable source identity**: `event_id` and `causal_ref` are immutable properties of each `Event`. Reduction, cold re-import, comparison, and `export-test` keep original source IDs separate from `display_index`.
- **Single-threaded in-memory trace ownership**: `ParseTraceFile` returns an owned `Trace` value. Candidate traces in `HandleReduce` copy only `Event` structs into a temporary `Trace` header wrapper without mutating the baseline input.
- **Atomic non-overwriting writes**: `WriteFileAtomic` writes LF bytes in binary mode via a temp file in the destination directory and rename. `CheckOutputAllowed` rejects existing outputs (unless `--force`), directories, missing parent directories, and colliding `--out` / `--verification-out` paths before execution starts.
- **Cooperative cancellation**: `src/main.cpp` installs a `SIGINT` handler setting a `volatile std::sig_atomic_t` flag checked between CLI stages and inside `src/reduce.hpp`'s evaluation gate.

## 4. Three-Way Separation (Runtime / Observer / Reducer)

Per [ADR-0002](ADR/0002-oracle-separation-and-failure-identity.md), three concerns remain strictly separate:

1. **Runtime policy (`faulty` vs `fixed`)**:
   - Case A ([rover.hpp](../src/rover.hpp)): `RetryMachine` keeps `RoverRuntimeState` (`position`, `last_cmd_id`, `checkpoint`). Faulty `RESTART` clears `rt.last_cmd_id`; fixed restores `ckpt.last_cmd_id`.
   - Case B ([dispatch.hpp](../src/dispatch.hpp)): `DispatchMachine` keeps `DispatchRuntimeState` (`dispatcher`, `local_claims`, `delivered_releases`). Faulty `RELEASE` / `REDELIVER` clears `dispatcher[bay]` matching `actor` only; fixed requires `(actor, reservation_id)`.
2. **Independent observer**:
   - `RoverObserverState` tracks `expected_pos`, `last_cmd_id`, `has_checkpoint`, and `checkpoint_fresh` from canonical input events only. Faulty `RESTART` or repeated `SAVE` after faulty `RESTART` cannot corrupt legality checks.
   - `DispatchObserverState` tracks `seen_res_ids`, `ref_dispatcher`, `delivered_releases`, `dropped_release_ids`, `non_release_ids`, and `known_actors`/`known_bays`. `last_stale_clear_ref` is diagnostic metadata excluded from `FailureKey` and runtime equality.
3. **Generic reducer predicate**:
   - [reduce.hpp](../src/reduce.hpp) has zero includes from `rover.hpp`, `dispatch.hpp`, `trace.hpp`, or `engine.hpp`. It accepts arbitrary `ItemT` and `FailureKeyT` via lambdas (`predicate`, `key_to_json`, `id_of`) and an optional advisory `dependency_provider`.
   - Only `Verdict::kTargetReproduced` with exact `*failure_key == baseline_target` is accepted.

```mermaid
sequenceDiagram
  participant CLI as "replayfold CLI (main.cpp)"
  participant Red as "ReduceSequenceWithBaselineAndDependencies"
  participant Hint as "BuildDependencyHint"
  participant Cache as "PrefixCheckpointCache"
  participant Sim as "ReplayTrace / Machine"

  CLI->>Sim: "Baseline replay (policy=faulty)"
  Sim-->>CLI: "kTargetReproduced + baseline_target"
  CLI->>Red: "input events, baseline_pred, predicate, dep_provider"
  Red->>Hint: "Request advisory edges & priorities (kDependency only)"
  Hint-->>Red: "DependencyHint (sanitized before use)"
  loop "Candidate trials"
    Red->>Cache: "predicate(candidate) (if --checkpoint-cache)"
    Cache->>Sim: "Resume from longest exact prefix match (or cold)"
    Sim-->>Red: "Verdict + optional FailureKey"
  end
  Red->>Sim: "Exhaustive final single-deletion pass"
  Red-->>CLI: "ReductionResult (one_minimal_verified)"
  CLI->>Sim: "Write reduced JSONL + cold ParseTraceFile + cold ReplayTrace"
  CLI-->>CLI: "Emit verification.v1 JSON (cold_replay_verified)"
```

### Engineering Decision: Zero-Dependency Strict Parser & Separate Observer

- **Problem**: Traces must round-trip identically across C++20, Python, and JavaScript, while preventing mutated faulty state from masking bugs or turning valid histories into `invalid_history`.
- **Alternatives considered**: Using a third-party JSON library (`nlohmann/json`) and raw JSON integers; checking invariants against mutated runtime fields only.
- **Chosen trade-off**: Small zero-dependency parser (`src/json_strict.hpp`) with canonical decimal strings and a duplicated lightweight observer state (`RoverObserverState`, `DispatchObserverState`).
- **Remaining limitation**: Custom parser requires ongoing fuzz/robustness testing, and JSONL files are larger than binary formats.

## 5. `TimeTravelSession` & `PrefixCheckpointCache` Boundary

Implemented in [timetravel.hpp](../src/timetravel.hpp) and `src/timetravel.cpp`, outside `src/reduce.hpp`:

- **`TimeTravelSession`**: Canonicalizes the trace, runs `CheckSimulatedQueueLimit`, and stores periodic `Checkpoint` snapshots (default interval `16`, clamped to `>= 1`) containing the full `MachineVariant` (runtime **plus** observer state), `pending_queue_`, and `next_emit_idx_`. Supports `StepForward`, `StepBack`, `Seek`, `Reset`, and `UpdateTrace` (which immediately clears all checkpoints and rebuilds from scratch).
- **`PrefixCheckpointCache`**: Bounded LRU cache (default `max_entries = 64`) of clean, non-halted, non-error replay prefixes.
  - Cache key is exact `PrefixCacheKey` (`model`, `policy`, `queue_limit`, `validate_full_history`, `max_actors`, `max_bays`) **plus** full element-by-element `Event` vector equality (`std::equal`) — never a bare hash.
  - Stores a midpoint snapshot (`total / 2` when `total >= 16`) and the full clean trace snapshot (`total`).
  - On cache hit for `DispatchMachine`, refreshes `SetKnownTraceEvents(sorted_events, start_idx)` so `future_release_reference` vs `missing_release_reference` diagnostics match cold replay.
  - Bypasses reuse whenever `options.record_frames == true`.
  - Opt-in via `--checkpoint-cache` on `replayfold reduce` because linear scan and snapshot copying hurt small traces (see [LIMITATIONS.md](LIMITATIONS.md)).

## 6. Offline Viewer Data Flow

- `replayfold compare` invokes `CompareTrace` (lockstep `RetryMachine` or `DispatchMachine` stepping faulty and fixed policies together; `record_frames = false` keeps memory `O(actors + bays + delivered_releases)`).
- `SerializeComparisonJson` writes a `report.v1` JSON document with metadata, verdicts, `first_divergence`, `first_violation`, `failure_key`, diagnostic-only Case B fields (`stale_release_event_id`, `incumbent`, `challenger`), and per-event state snapshots.
- `replayfold report` (`BuildMinimalHtmlReport` in [main.cpp](../src/main.cpp)) embeds that JSON inside `<script id="replayfold-data" type="application/json">`, escapes `<`, `>`, `&`, `U+2028`, and `U+2029`, sets `Content-Security-Policy: default-src 'none'; img-src 'none'; style-src 'unsafe-inline'; script-src 'unsafe-inline';`, and renders exclusively via `textContent`.
- Rich interactive offline viewer files live under `web/`, [view.html](../tools/view.html), and [report.py](../tools/report.py), bundling real CLI output into [index.html](index.html) (`346,221` bytes, LF-only; verified via `--check-drift` and headless Chrome CDP prior to the final review patch).

## 7. Optional AI Adapter Boundary

[tools/ai_adapter.py](../tools/ai_adapter.py) sits completely outside the C++ engine and viewer:

- **Disabled by default**: Running without `--enable-ai` exits with status `2`.
- **External providers blocked by default**: `--provider external` requires both `--allow-external` and `REPLAYFOLD_AI_ENDPOINT`; no HTTP client is bundled in this offline build, so zero data is transmitted.
- **Built-in mock only**: `MockDeterministicAdapter` sets `real_model = False` and emits labeled unverified hypotheses alongside measured facts copied from simulator JSON.
- **Simulator authority**: `_validate_event_ids` rejects hypotheses lacking valid trace `event_id` values. `_validate_candidate_trace` writes any proposed trace to a temp file and validates it through the real `replayfold replay` CLI (`faulty` and `fixed` policies). Explanations never set verdicts or claim 1-minimality.
