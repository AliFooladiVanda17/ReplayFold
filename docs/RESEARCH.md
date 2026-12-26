# ReplayFold Research Context & Literature Survey

This document connects ReplayFold to peer-reviewed research in delta debugging, weighted and probabilistic reduction, isolation-bug trace minimization, and deterministic simulation testing. Every citation below is restricted to verified bibliographic entries; no external numbers, DOIs, or URLs are extrapolated.

See [ALGORITHMS.md](ALGORITHMS.md) for implemented strategy internals, [DESIGN.md](DESIGN.md) for state machines and verdict semantics, and [benchmarks/RESULTS.md](benchmarks/RESULTS.md) for measured ReplayFold results.

## 1. Implementation & Measurement Honesty Note

- **Implemented in [reduce.hpp](../core/src/reduce.hpp)**: `ReductionStrategy` provides `single_delete`, `ddmin`, `hierarchical`, `dependency`, `probdd`, and `wprobdd` (all deterministic, model-independent, and verified by an exhaustive final `final_verify` single-deletion pass).
- **Measured on ReplayFold workloads**: See [benchmarks/RESULTS.md](benchmarks/RESULTS.md) for head-to-head Release measurements (`wprobdd`: `712` evals / `117.56 ms` / **`7.66x`** vs `ddmin` on dense coupled `dispatch_interdep_512`; `probdd`: `868` evals / `138.22 ms` / **`6.52x`** vs `ddmin`; both trail `ddmin`/`hierarchical`/`dependency` on sparse `N=2048` with fixed `p_init=0.1`). Reported paper figures below apply only to those papers' own benchmarks and assumptions.
- **Not implemented**: Pisco-style interleaved transaction reduction, LLM prompt/fragment delta debugging (`DDOR`), and mobile GUI event-aware dynamic slicing are future research directions only.

## 2. Core Reduction Contract Shared With Prior Work

Every ReplayFold reducer operates on strictly ordered subsequences of `input` while preserving immutable `EventId` values:

- **Strict acceptance gate**: A candidate is accepted iff `status == Verdict::kTargetReproduced`, `failure_key.has_value()`, and `*failure_key == baseline_target`.
- **Distinct rejected outcomes**: Rejected candidates do not mean the same thing. `kClean` means the trace stayed legal and avoided the bug. `kInvalidHistory` and `kMalformedInput` mean the subsequence broke model legality or input parsing. `kDifferentFailure` (or a mismatched `FailureKey`) means a different violation fired. `kResourceExhaustion` and missing `failure_key` are also rejected. `kInternalError`, `kCancelled`, and `kBudgetExhausted` abort immediately.
- **1-minimality, not global minimum**: `one_minimal_verified = true` is set only after an uninterrupted exhaustive single-deletion pass rejects every single-element removal from the exact returned `reduced_items`. Removing two or more coupled elements together can still produce a strictly shorter valid trace.
- **Cold confirmation**: `cold_replay_verified` is set by [main.cpp](../cli/main.cpp) only after writing the reduced trace to disk, re-parsing it, and replaying it cold.

## 3. Verified Literature Survey

### 3.1 Classic Baseline — Ordered Complement Delta Debugging (`ddmin`)

- **Reference**: Debugging Book Delta Debugger (`https://www.debuggingbook.org/html/DeltaDebugger.html`).
- **Core idea**: Partition the failing input into `n` chunks (starting at `n = 2`), test removing each chunk, shrink the chunk count on acceptance, and double `n` on full rejection up to single-element granularity.
- **Connection to ReplayFold**: ReplayFold's `ddmin` strategy (`ReductionStrategy::kDdmin`) implements ordered complement-based delta debugging in [reduce.hpp](../core/src/reduce.hpp), followed by an explicit exhaustive `final_verify` single-deletion pass. Worst-case complexity is `O(N^2)` predicate calls.

### 3.2 ProbDD — Probabilistic Delta Debugging

- **Authors**: Guancheng Wang, Ruobing Shen, Junjie Chen, Yingfei Xiong, Lu Zhang
- **Venue**: ESEC/FSE 2021
- **Core idea**: Replaces rigid `ddmin` partitioning with a per-element essentiality probability `p_i`. At each step, it chooses a prefix of lowest-`p_i` items maximizing Expected Reduction Gain:
  - `E(s) = s * prod_{j=1..s} (1 - p_j)` (uniform approximation: `s * (1 - p)^s`).
  - On successful deletion of candidate set `D`, it removes `D` (equivalently setting `p_i = 0` for deleted elements).
  - On failed deletion of `D`, it applies a Bayesian posterior update: `p_i <- p_i / (1 - prod_{j in D} (1 - p_j))`.
- **Reported complexity & results**: Reduces worst-case asymptotic test count from `O(n^2)` to `O(n)` under the paper's assumptions. On HDD and CHISEL benchmarks, the paper reported 59.48% smaller tree results, 11.51% smaller C program results, and 63.22% / 45.27% time reductions on completed subjects.
- **Connection to ReplayFold**: Implemented as `ReductionStrategy::kProbdd` (`--strategy probdd`, `ReduceOptions::probdd_initial_prob = 0.1`) in [reduce.hpp](../core/src/reduce.hpp). Deterministic tie-breaking avoids ambient randomness, every accepted deletion is replay-verified against exact `baseline_target`, and the strategy keeps the mandatory exhaustive `final_verify` single-deletion pass. ReplayFold tracks observed non-monotonicity via `NonMonotonicityTracker`; see [benchmarks/RESULTS.md](benchmarks/RESULTS.md) for real measured strengths and trade-offs.

### 3.3 WDD — Weighted Delta Debugging (`Wddmin`, `WProbDD`)

- **Authors**: Xintong Zhou, Zhenyang Xu, Mengxiao Zhang, Yongqiang Tian, Chengnian Sun (University of Waterloo & HKUST)
- **Venue**: ICSE 2025
- **Core idea**: Removes the uniform-element-cost assumption by assigning each element a weight `w_i` (such as size, token count, or cost). `WProbDD` selects the prefix maximizing weighted expected reduction gain:
  - `Gain(m) = (sum_{i=1..m} w_i) * prod_{j=1..m} (1 - p_j)`.
  - Evaluated across 62 benchmarks on HDD and Perses.
- **Connection to ReplayFold**: Implemented as `ReductionStrategy::kWprobdd` (`--strategy wprobdd`, `ReduceOptions::element_weights`) in [reduce.hpp](../core/src/reduce.hpp). The CLI ([main.cpp](../cli/main.cpp)) supplies per-event serialized JSONL byte lengths as weights while [reduce.hpp](../core/src/reduce.hpp) stays completely independent of rover, bay, or trace-file types. As with `probdd`, acceptance requires exact `FailureKey` matching and concludes with an exhaustive `final_verify` pass.

### 3.4 Pisco — Isolation Bug Case Reduction and Deduplication

- **Authors**: Siyang Weng, Hongyu Yang, Zirui Hu, Rong Zhang, Zhicheng Pan, Chengcheng Yang, Xuan Zhou, Yuxing Chen, Xiaolong He, Anqun Pan
- **Venue**: PVLDB 2026, Vol. 19, No. 6, pp. 1413–1426
- **Core idea**: Combines dependency-aware divide-and-conquer reduction with failure deduplication for interleaved database transaction and event histories.
- **Connection to ReplayFold**: Directly parallels two ReplayFold mechanisms:
  - **Failure deduplication / identity preservation**: ReplayFold's canonical `FailureKey` ([types.hpp](../core/include/replayfold/types.hpp), [ADR-0002](ADR/0002-oracle-separation-and-failure-identity.md)) sorts both conflicting `{actor, reservation_id}` pairs in Case B (`dispatch`) so substituting a competing incumbent yields `kDifferentFailure` and is rejected.
  - **Advisory causal-edge reduction**: ReplayFold's `dependency` strategy consumes optional, strictly advisory `DependencyHint` edges and priorities produced by `BuildDependencyHint` ([main.cpp](../cli/main.cpp)). Because hints are advisory, ReplayFold still verifies every deletion by replay and falls back to `ddmin` plus `final_verify`.

### 3.5 FoundationDB — Deterministic Simulation Testing

- **Authors**: Jingyu Zhou, Meng Xu, Alexander Shraer, Bala Namasivayam, Alex Miller, Evan Tschannen, Steve Atherton, Andrew J. Beamon, Rusty Sears, John Leach, Dave Rosenthal, Xin Dong, Will Wilson, Ben Collins, David Scherer, Alec Grieser, Young Liu, Alvin Moore, Bhaskar Muppana, Xiaoge Su, Vishesh Yadav
- **Venue**: SIGMOD 2021 (*"FoundationDB: A Distributed Unbundled Transactional Key Value Store"*)
- **Core idea & industry context**: Single-threaded, seed-driven deterministic simulation replaces wall clocks, OS threads, networking, and disk I/O with controlled simulated equivalents. Deterministic simulation testing was subsequently adopted by TigerBeetle and commercialized by Antithesis (2024–2025).
- **Connection to ReplayFold**: ReplayFold applies deterministic single-process simulation at a small synthetic scale using `SplitMix64` ([scheduler.hpp](../core/src/scheduler.hpp)), numeric `(tick, event_id)` ordering, persisted fault schedules, and `CheckSimulatedQueueLimit`. It focuses on the **post-discovery bottleneck**: turning a large failing seed or trace into a minimal, 1-minimal-verified, cold-replayed, and human-explainable reproducer with lockstep faulty-versus-fixed comparison. ReplayFold does not replace full-system deterministic simulators (see [LIMITATIONS.md](LIMITATIONS.md)).

### 3.6 Emerging & Future Work (Explicitly Not Implemented in ReplayFold)

- ***Delta Debugging for LLM-Integrated Systems*** (ICSE-SEIP 2026) and ***DDOR: Delta Debugging for Explainable Overrefusal Testing and Repair*** (2026): Apply delta debugging to prompt and fragment isolation in LLM workflows. ReplayFold's optional [ai_adapter.py](../tools/ai_adapter.py) currently ships only an offline deterministic mock and does not perform LLM prompt minimization.
- ***Event-Aware Precise Dynamic Slicing for Mobile Apps*** (2023): Uses segment-based delta debugging on asynchronous GUI event sequences. ReplayFold models synthetic discrete-event command/reservation histories only and has no GUI event slicer.

## 4. Algorithm Comparison Matrix

| Strategy / Direction | Status in ReplayFold | Core Mechanism | Ordering / Weights / Hints | Worst-Case Calls (`N` = input size) | Guarantee in ReplayFold | Model-Independent? |
| --- | --- | --- | --- | --- | --- | --- |
| `single_delete` | Implemented ([reduce.hpp](../core/src/reduce.hpp)) | Repeated left-to-right 1-element deletion passes | None | `O(N^2)` (`<= 1 + N(N + 1)/2`) | Verified 1-minimal (final pass is exhaustive) | Yes |
| `ddmin` | Implemented ([reduce.hpp](../core/src/reduce.hpp)) | Ordered complement partitioning (`n = 2`, doubling on reject) | None | `O(N^2)` (incl. `final_verify`) | Verified 1-minimal (`final_verify`) | Yes |
| `hierarchical` | Implemented ([reduce.hpp](../core/src/reduce.hpp)) | Power-of-two halving sweeps + even/odd adjacent-pair sweeps | None (locality-based blocks) | `O(N^2)` (incl. `final_verify`) | Verified 1-minimal (`final_verify`) | Yes |
| `dependency` | Implemented ([reduce.hpp](../core/src/reduce.hpp)) | Backward-cone slice, DSU components, forward closures, `ddmin` fallback | Optional advisory `DependencyHint` (edges + priorities) | `O(N^2)` (incl. `final_verify`) | Verified 1-minimal (`final_verify`) | Yes (hints built in [main.cpp](../cli/main.cpp)) |
| `probdd` (`ProbDD`, ESEC/FSE 2021) | Implemented ([reduce.hpp](../core/src/reduce.hpp)) | Lowest-`p_i` prefix maximizing `E(s)`, Bayesian posterior update on fail | `ReduceOptions::probdd_initial_prob` (default `0.1`, deterministic) | `O(N)` loop bound for fixed `p_0` + `final_verify` (`O(N^2)` worst case) | Verified 1-minimal (`final_verify`) | Yes |
| `wprobdd` (`WProbDD`, ICSE 2025) | Implemented ([reduce.hpp](../core/src/reduce.hpp)) | Lowest-`p_i/w_i` prefix maximizing weighted `Gain(m)`, Bayesian update on fail | `p_i` + `ReduceOptions::element_weights` (CLI: serialized JSONL bytes) | `O(N)` loop bound for fixed `p_0` + `final_verify` (`O(N^2)` worst case) | Verified 1-minimal (`final_verify`) | Yes |
| `Pisco` (PVLDB 2026) | Not implemented (future direction) | Dependency-aware divide-and-conquer + transaction failure deduplication | Transaction/event dependencies + failure signature | Not implemented | N/A (`FailureKey` & `dependency` cover analogous ideas) | N/A |
| `DDOR` / LLM-integrated DD (2026) | Not implemented (future direction) | Delta debugging for prompt/fragment isolation and overrefusal repair | Prompt/fragment units | Not implemented | N/A | N/A |

## 5. Why ReplayFold Complements Empirical Benchmarks With Literature Grounding

- **Avoiding easy-demo bias**: On the standard 512-event Case A fixture (`retry_std_512`), naive `actor == "0"` filtering keeps only the 4 golden events. Same-actor noise (`retry_same_actor_512`) and multi-actor Case B conflicts defeat naive actor filtering, which is why model-independent and dependency-verified reducers remain necessary (see [ALGORITHMS.md](ALGORITHMS.md)).
- **Separating theory from measured evidence**: Asymptotic bounds from `ProbDD` and `WProbDD` rely on assumptions that can break under non-monotonicity, coupled `REQUEST`/`RELEASE` pairs, and invalid intermediate histories. Any claim about `probdd` or `wprobdd` speed or output size on ReplayFold workloads waits for reproducible release-mode measurements in [benchmarks/RESULTS.md](benchmarks/RESULTS.md).
- **Engineering trade-off for deterministic adaptation**:
  - **Problem**: Published probabilistic reducers improve reduction efficiency, while ReplayFold requires reproducible cross-compiler output and exact failure preservation.
  - **Alternatives considered**: Randomized sampling with ambient RNG; trusting learned probabilities or dependency edges without exhaustive verification.
  - **Chosen trade-off**: Deterministic probability/weight selection with replay-verified acceptance and a mandatory `final_verify` pass across all six strategies (`single_delete`, `ddmin`, `hierarchical`, `dependency`, `probdd`, `wprobdd`).
  - **Remaining limitation**: ReplayFold still guarantees 1-minimality rather than global minimum length, and extra `final_verify` checks add bounded evaluation overhead on irreducible elements.

## 6. Related ReplayFold Documents

- [ARCHITECTURE.md](ARCHITECTURE.md) — component boundaries, three-way separation, and `PrefixCheckpointCache`
- [ALGORITHMS.md](ALGORITHMS.md) — current reducer complexity bounds, `SplitMix64`, `CheckSimulatedQueueLimit`, and `NonMonotonicityTracker`
- [DESIGN.md](DESIGN.md) — Case A (`retry`) and Case B (`dispatch`) contracts, `FailureKey`, and verdict exit codes
- [LIMITATIONS.md](LIMITATIONS.md) — synthetic scope, resource caps, cache trade-offs, and unverified environments
- [benchmarks/RESULTS.md](benchmarks/RESULTS.md) — measured release-mode benchmarks and provenance
