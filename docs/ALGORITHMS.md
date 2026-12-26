# ReplayFold Algorithms & Complexity

This document covers deterministic sampling, simulated queue-limit checking, generic trace reduction strategies, advisory dependency hints, complexity bounds, and the relationship to measured release-mode results in [RESULTS.md](benchmarks/RESULTS.md).

## 1. Deterministic Sampling (`SplitMix64`)

Defined in [scheduler.hpp](../core/src/scheduler.hpp) with fixed constants so MSVC, Clang, and GCC emit identical sequences:

- `Next()` increments state by `0x9E3779B97F4A7C15ULL`, applies two xorshift-multiply mixes (`0xBF58476D1CE4E5B9ULL`, `0x94D049BB133111EBULL`), and returns `z ^ (z >> 31U)`.
- `NextBounded(bound)` eliminates modulo bias via rejection sampling: it computes `threshold = (0ULL - bound) % bound` (i.e., `2^64 mod bound`) and rejects draws `< threshold` before returning `r % bound`. For `bound <= 1`, it returns `0`.

Expected draws per sample are strictly `< 2` (and near `1` when `bound << 2^64`). Time is `O(1)` expected; memory is `8` bytes of state.

## 2. Simulated Queue-Limit Sweep (`CheckSimulatedQueueLimit`)

Implemented in `core/src/scheduler.cpp` (declared in [scheduler.hpp](../core/src/scheduler.hpp)):

- Each delayed event with `emit_tick < tick` contributes two half-open `[emit_tick, tick)` transitions:
  - admission: `{at = emit_tick, is_emit = true, event_id}`
  - delivery: `{at = tick, is_emit = false, event_id}`
- `QueueTransition::operator<` sorts by `(at, is_emit_delivery_first, event_id)`. Deliveries (`false`) execute before admissions (`true`) at equal ticks so back-to-back `[t0, t1)` and `[t1, t2)` intervals occupy one slot, not two.
- A single scan maintains `in_flight`; if `in_flight > effective_queue_limit`, it returns `Verdict::kResourceExhaustion` (`simulated_queue_overflow`) with the offending `event_id`.
- **Complexity**: `O(D log D)` time and `O(D)` memory where `D` is the count of delayed events — independent of `queue_limit` value and tick span (e.g., ticks near `UINT64_MAX` allocate zero tick-indexed arrays).

## 3. Generic Reduction Contract ([reduce.hpp](../core/src/reduce.hpp))

Every strategy operates on strictly ordered subsequences of `input` (length `N`), preserving original `event_id` values:

- **Acceptance gate**: A trial is accepted iff `pred.status == Verdict::kTargetReproduced && pred.failure_key.has_value() && *pred.failure_key == baseline_target`.
- **Rejected verdicts**: `kClean`, `kInvalidHistory`, `kMalformedInput`, `kDifferentFailure` (or mismatched `failure_key`), `kResourceExhaustion`, and missing `failure_key`.
- **Immediate abort verdicts**: `kInternalError`, `kCancelled`, `kBudgetExhausted`.
- **Guarantee**: `one_minimal_verified = true` is set **only** after an uninterrupted exhaustive single-deletion pass over every item in the exact returned `reduced_items` rejects every deletion. `cold_replay_verified` is set by the caller (`cli/main.cpp`) only after writing to disk, re-parsing, and replaying cold.

## 4. Reduction Strategies

### `single_delete` (`ReductionStrategy::kSingleDelete`)
- Repeatedly tries deleting one element at a time (left to right). If any deletion succeeds, it removes the element and restarts from index `0`.
- Its final zero-accept pass doubles as the exhaustive `single_deletion_checks` pass (avoiding `N` duplicate checks).

### `ddmin` (`ReductionStrategy::kDdmin`)
- Ordered complement-based delta debugging with chunk count `n` starting at `2`.
- Tests dropping each of `n` contiguous chunks (`cur_size / n` with remainder distributed across early chunks). On acceptance, removes the chunk and sets `n = min(max(n - 1, 2), cur_size)`. On rejection of all chunks, doubles `n` (clamped to `cur_size`).
- Follows up with an explicit exhaustive `final_verify` single-deletion pass.

### `hierarchical` (`ReductionStrategy::kHierarchical`)
1. **Top-down halving sweeps**: For `m >= 4`, starts at `chunk_size = LargestPow2AtMost(m / 2)` and sweeps right-to-left dropping contiguous blocks (skipping full drop and trailing size-1 block when `chunk_size == 2`). Halves `chunk_size = min(chunk_size / 2, LargestPow2AtMost(m / 2))` down to `2`.
2. **Adjacent-pair sweeps**: Repeats right-to-left even-aligned then odd-aligned 2-element block deletions until a full pass accepts none (skipping the initial even pass if `chunk_size == 2` just failed with zero acceptances). Breaks coupled setup/teardown pairs that single-element deletion cannot break.
3. **Final verification**: Explicit exhaustive `final_verify` single-deletion pass.

### `dependency` (`ReductionStrategy::kDependency`)
Consumes an optional, **strictly advisory** `DependencyHint` (`edges` of `{from_idx, to_idx}` and `removal_priority` per original index). `SanitizeDependencyHint` drops out-of-bounds indices, self-loops, and duplicates, and defaults missing priorities to `0`.

- **With advisory hints**:
  1. **Stage 1 (`dependency_slice`)**: Builds forward CSR `CompactGraph` (`from -> to`), marks the backward dependency cone from all active items with `priority > min_priority`, and tries dropping all unreached items in 1 trial. If rejected and `|unreached| >= 2`, sweeps power-of-two sub-chunks from `LargestPow2AtMost(|unreached| - 1)` down to `1`.
  2. **Stage 2a (`dependency_group`, DSU components)**: Uses `DeterministicDisjointSet` (lower-index root tie-break) over active nodes to find weakly connected components with `2 <= |C| < m`. Tries dropping them in ascending `(max_prio, -min_orig)` order.
  3. **Stage 2b (`dependency_group`, forward closures)**: Builds reverse CSR graph (`to -> from`) and computes BFS forward-closed dependent subsets `F(u)` for active roots ordered by `(priority, orig_index)`. Skips closures touching `max_priority` (when priorities vary), deduplicates via `ExactSetDedup` (capped at `256` sets / `32,768` indices), and caps total edge visits at `max(4096, 16 * (m + E))`.
  4. **Stage 3 (`dependency_fallback`)**: If `m > kDependencyFallbackThreshold` (`16`), runs right-to-left complement `ddmin`.
  5. **Stage 4 (`final_verify`)**: Runs priority-ordered exhaustive single-deletion verification (ascending `(priority, -orig_index)`) while emitting `single_deletion_checks` in canonical source order.
- **Without advisory hints**: Runs right-to-left `ddmin`, adjacent-pair sweeps (`dependency_group`), and reverse-order exhaustive `final_verify`.

### CLI Model-Rule `BuildDependencyHint` ([main.cpp](../cli/main.cpp))

- **Case A (`retry`)**: Links each event to the actor's previous event, each `RESTART` to the actor's most recent non-faulty `SAVE`, and each `STEP` to the previous `STEP` with the same `(actor, command_id)`. Sets `removal_priority = 2` for `target.actor` up to `trigger_idx`, `1` for `target.actor` after `trigger_idx`, and `0` for other actors.
- **Case B (`dispatch`)**: Links `RELEASE` to the prior matching `(actor, bay, reservation_id)` `REQUEST`, and `REDELIVER` to its `causal_ref` event (inheriting the referenced `RELEASE`'s bay). Propagates `removal_priority = 2` backward across those edges from all `target.bay` events up to `trigger_idx`; `target.bay` events after `trigger_idx` get `1`; unrelated bays get `0`.

## 5. Worst-Case Calls, Memory, and Termination

From [reduce.hpp](../core/src/reduce.hpp) (`N = input.size()`, `m = current.size()`, `E` = sanitized unique advisory edges):

| Strategy | Termination Variant | Worst-Case Predicate Calls | Typical Monotone Calls (core `k`) | Extra Working Memory |
| --- | --- | --- | --- | --- |
| `single_delete` | `m` strictly decreases per accepted pass | `<= 1 + N(N + 1)/2` (`O(N^2)`) | `O(N * (N - k))` | `O(N)` |
| `ddmin` | Lexicographic `(m, m - n)` (`2 <= n <= m`) + `final_verify` | `1 + (N^2 + 2N - 4) + final_verify` (`<= N` irreducible, `<= N(N+1)/2` with restarts); `O(N^2)` | `O(k log(N/k))` | `O(N)` |
| `hierarchical` | `<= floor(log2(N))` levels + pair sweep dropping `>= 2` + `final_verify` | `1 + (N + floor(log2(N))) + floor(N^2/4) + final_verify`; `O(N^2)` | Fewer than `ddmin` on isolated & paired histories | `O(N)` |
| `dependency` (with hints) | Bounded Stage 1 + single Stage 2 + `(m, m - n)` Stage 3 + `final_verify` | `1 + (2N + floor(log2(max(N,1)))) + (floor(N/2) + N) + (N^2 + 2N - 4) + final_verify`; `O(N^2)` | Near `O(k)` when disconnected noise drops in 1 trial | `O(N + E)` + capped dedup (`<= 256` sets, `<= 32,768` indices) |
| `dependency` (no hints) | `(m, m - n)` + pair sweep + `final_verify` | `1 + (N^2 + 2N - 4) + floor(N^2/4) + N(N+1)/2`; `O(N^2)` | Same order as `ddmin` + pair sweep | `O(N)` |

Per evaluation cost: `O(m)` candidate materialization + 1 predicate invocation + `O(N)` bounded monotonicity bookkeeping while `!non_monotonic_observed`. Trial records are capped by `options.max_trial_log_entries` (`2000` default in `core/src/reduce.hpp`; `256` in CLI `HandleReduce`).

## 6. 1-Minimality vs Global Minimum

- **1-minimality**: No single element can be removed from the retained sequence while still reproducing the exact `baseline_target`.
- **Not a global minimum**: Removing **two or more** elements simultaneously (or taking a different earlier branch on a coupled trace) can yield a strictly shorter valid trace.
- Measured example in [RESULTS.md](benchmarks/RESULTS.md) (`retry_same_actor_512`): all five variants produce 1-minimal 4-event traces, yet find **4 distinct valid 1-minimal sets** (e.g., `['337', '339', '493', '496']` for `single_delete`, `['337', '338', '493', '496']` for `ddmin`, `['260', '489', '490', '496']` for `hierarchical`, `['251', '252', '490', '496']` for `dependency`).
- Measured example (`dispatch_interdep_512`): `single_delete` stops at **289** events, `ddmin` at **217**, `hierarchical` at **135**, and `dependency` at **113** — all verified 1-minimal, proving 1-minimality does not imply uniqueness or global shortest length.

## 7. Why Naive Actor Filtering Fails Outside the Easy Demo

- In the standard Case A 512-event synthetic fixture (`retry_std_512`), actor `"0"` has exactly the 4 golden events while 7 independent noise actors consume the remaining 508 events. A naive `actor == "0"` filter therefore retains `4/512` events (and `4/2,048` on `retry_std_2048`).
- **Why that is misleading**:
  - In `retry_same_actor_512`, all 512 events belong to actor `"0"`. Naive actor filtering retains `512/512` events (**0% reduction**).
  - In Case B (`dispatch`), the conflict involves two distinct actors (`A` and `B`) sharing bay `X`, so filtering to one actor drops the challenger or incumbent and destroys the failure.
  - In `dispatch_interdep_512`, `496/512` events touch bay `X`, so even bay-based scoping leaves almost the entire trace coupled.

## 8. Non-Monotonicity Tracking

`NonMonotonicityTracker` ([reduce.hpp](../core/src/reduce.hpp)) witnesses non-monotonicity whenever a candidate `A` is accepted after a strict superset `B` (`A ⊆ B`, equivalently `Removed(B) ⊆ Removed(A)`) was previously rejected:

- Single-element rejections from the original input are tracked unboundedly in `O(N)` bytes (`rejected_single_removal_`).
- Multi-element rejections are capped at `kMaxTrackedRejectedSets = 4096` sets and `kMaxTrackedRejectedIndices = 262144` indices.
- Once a witness is observed, `non_monotonic_observed = true` and recording stops. Detection is **sound** (zero false positives) but **not exhaustive** past the cap or over unevaluated subsequences.

## 9. Cross-Reference to Measured Benchmark Numbers

Measured on Windows 11, MSVC `19.44.35229.0` Release, `seed=17` (includes **~18.21 ms** CLI process-spawn floor; see full provenance and caveats in [RESULTS.md](benchmarks/RESULTS.md)):

| Workload | `single_delete` | `ddmin` | `hierarchical` | `dependency` | `ddmin_cached` |
| --- | ---: | ---: | ---: | ---: | ---: |
| `retry_std_512` (evals / med ms) | 529 / 51.66 ms | 136 / 23.45 ms | 73 / 23.25 ms | 6 / 20.89 ms | 136 / 29.28 ms |
| `retry_std_2048` (evals / med ms) | 2,065 / 339.76 ms | 140 / 36.69 ms | 75 / 32.78 ms | 6 / 36.54 ms | 140 / 35.43 ms |
| `retry_same_actor_512` (evals / med ms) | 522 / 64.92 ms | 54 / 36.15 ms | 46 / 33.00 ms | 57 / 29.23 ms | 54 / 32.69 ms |
| `dispatch_std_512` (evals / med ms) | 518 / 105.43 ms | 162 / 47.90 ms | 90 / 36.21 ms | 8 / 26.97 ms | 162 / 57.43 ms |
| `dispatch_std_2048` (evals / med ms) | 2,054 / 1059.20 ms | 206 / 76.11 ms | 110 / 68.27 ms | 8 / 51.19 ms | 206 / 147.01 ms |
| `dispatch_competing_512` (evals / med ms) | 520 / 144.12 ms | 144 / 38.77 ms | 87 / 36.14 ms | 9 / 29.84 ms | 144 / 53.79 ms |
| `dispatch_interdep_512` (evals / kept / ms) | 802 / 289 / 226.35 ms | 15,010 / 217 / 1197.46 ms | 1,473 / 135 / 239.23 ms | 6,116 / 113 / 503.40 ms | 15,010 / 217 / 1505.25 ms |

Clean controls (`retry_clean_512`, `dispatch_clean_512`) exit in `1` evaluation across all five variants (`baseline_not_reproduced`).
