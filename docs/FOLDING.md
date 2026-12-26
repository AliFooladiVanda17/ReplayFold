# Equivalence-Preserving Trace Folding (`RFTF` v1), Merkle Commitments & Causal Fault Minimization

Status: Authoritative specification for [merkle.hpp](../core/include/replayfold/merkle.hpp), [fold.hpp](../core/include/replayfold/fold.hpp), and [causal_reduce.hpp](../core/include/replayfold/causal_reduce.hpp). See [ADR-0004](ADR/0004-folding-merkle-and-causal-reduction.md).

All existing JSONL v1, `RFTB` v1 ([CAUSAL_TRACE.md](CAUSAL_TRACE.md)), `core/src/reduce.hpp`, and CLI commands remain unchanged.

---

## 1. Domain-Separated SHA-256 & RFC 6962 Merkle Commitments

### 1.1 Cryptographic Hash & Domain Tags
- **Algorithm:** FIPS 180-4 SHA-256 (`Digest256 = std::array<uint8_t, 32>`, `hash_algo = 1`), zero external dependencies, pure portable ISO C++20.
- **Constant-time comparison:** `DigestEqual(a, b)` uses a bitwise-OR accumulator.
- **Domain separation (single leading byte):**
  - `0x00`: Leaf — `SHA256(0x00 || canonical_leaf_bytes)`
  - `0x01`: Internal node — `SHA256(0x01 || left_digest || right_digest)` (65 B)
  - `0x02`: Hash-chain init — `SHA256(0x02 || u32(|domain|) || domain || u32(|init|) || init)`
  - `0x03`: Hash-chain step — `SHA256(0x03 || prev_digest || leaf_digest)` (65 B)
  - `0x04`: Empty tree root — `SHA256(0x04)`
  - `0x05`: `ChunkStore` payload — `SHA256(0x05 || payload_bytes)`
  - `0x06`: Causal reducer cache key — `SHA256(0x06 || u64(k) || u64(idx_0) || ... || u64(idx_{k-1}))`

### 1.2 Canonical Event Leaf Encoding (`EncodeCanonicalEventLeaf`)
Injective little-endian serialization preserving every raw byte (including invalid traces):
`u8 version=1 | u64 event_id | u64 actor_id | u64 seq_in_actor | u8 kind | u8 event_flags | u8 clock_tag | u8 has_gap | [u64 dropped_count | u64 first_dropped_seq | u64 last_dropped_seq | u8 drop_reason] | u32 dep_count | dep_count * u64 deps | u32 clock_len | clock_bytes | u32 op_len | op_descriptor | u32 input_len | input_bytes | u32 output_len | output_bytes | u32 snapshot_len | state_snapshot_bytes`.

### 1.3 Odd-Node Promotion & Streaming Equivalence
- Unpaired rightmost nodes promote unchanged (RFC 6962 `MTH`: split at largest power of 2 strictly less than `n`). Duplicate-pair hashing (CVE-2012-2459) is **forbidden**.
- `MerkleBuilder` maintains an `O(log N)` stack of `(Digest256, level)`. `FinalizeRoot()` folds remaining stack entries right-to-left, producing the **identical** digest as `MerkleTree::Build` for all `N >= 0`.
- `MerkleInclusionProof` carries `{leaf_index, leaf_count, siblings}` with direction implied canonically from `(leaf_index, leaf_count)`. Verifier enforces `leaf_count > 0 && leaf_index < leaf_count`, `0x00` leaf hashing, and exact sibling consumption.
- `DiffMerkleTrees` decomposes `[0, min(N1, N2))` into `<= popcount(min(N1, N2))` maximal aligned power-of-2 subtrees directly addressable in both trees, skipping equal subtrees and counting `node_comparisons` and `subtrees_pruned`. Trailing unequal leaves are emitted as a single diff range.

---

## 2. Structural & Grammar-Based Trace Folding (`RFTF` v1)

### 2.1 Algorithm: Windowed RLE/Loop + Bounded Deterministic Re-Pair + Power-of-2 Block Tree
1. Partition input into bounded windows (`window_events = 65,536`, multiple of power-of-2 `block_events = 4,096` in `[64, 65536]`; only the final leaf may hold `< block_events`).
2. Factor each `CpgEvent` into an interned `EventTemplate` (keyed by `Digest256` **and** full byte equality) + columnar `EventResidual`:
   - Structural template: `actor_id`, raw `kind`, `event_flags`, raw `clock_tag`, `op_descriptor` handle, independent `PayloadMode::{kInTemplate, kInResidual}` for `input`/`output`/`state_snapshot` (`ChunkStore`-deduped), `DepMode::{kTemplateDeltas, kResidualLiterals}` using wrapping unsigned `dep_id - ev.event_id`, and `ClockMode::{kNone, kLiteralResidual, kVcSingleActorTick}` (using `kVcSingleActorTick` only for canonical `VectorClock` advancing *solely* `ev.actor_id` by `+1`, with per-actor checkpoints every `checkpoint_stride = 256` events).
   - Exact residuals: unsigned ZigZag `(d << 1) ^ (0ULL - (d >> 63))` + ULEB128 for `event_id` and `seq_in_actor` strides/exceptions; `gap` metadata always stored verbatim; non-uniform deps/clocks/payloads stored verbatim.
3. Within each leaf block:
   - Pass 1: tandem-repeat / loop RLE (`period in [1, max_loop_period = 64]`) creating `RepeatNode(body_sym, repeat_count, stride)`.
   - Pass 2: bounded deterministic Re-Pair replacing most frequent adjacent digram `(a, b)` with `freq >= 2` (tie-break lexicographically smallest `(a, b)`), capped by `max_repair_steps_per_block` and `max_rule_depth = 64`, followed by a second tandem-repeat pass over non-terminals to fold nested loops.
   - Dictionary saturation (`max_templates`, `max_rules`) freezes table growth and emits literal leaves (bounded memory, never fails valid input).
4. Pair leaf blocks strictly left-to-right into a complete binary RFC 6962 upper tree so `root.state_hash == MerkleTree::Build(T).Root()` identically.

### 2.2 Semantic Folding Soundness Theorem
For any finite `CpgEvent` sequence `T` (valid or invalid) within `FoldLimits`, let `F = Fold(T, FoldMode::kBitIdentical)`. Then:
1. **Exactness:** `Unfold(F) == T` (identical length, order, and element-wise `CpgEvent::operator==`).
2. **Oracle & Validator Preservation:** For every pure deterministic function `P` on `std::span<const CpgEvent>` (`ValidateCpgDag`, `CheckConsistentCut`, any invariant checker), `P(Unfold(F)) == P(T)`.
3. **Monotone Rollups:** Every node `u` over `[l_u, r_u)` satisfies:
   - `u.event_count == r_u - l_u`
   - `u.state_hash == MerkleRoot(CanonicalLeaf(T[l_u..r_u)))`
   - `u.has_gap == any gap in S_u`; `u.dropped_event_count == sat_sum(dropped_count in S_u)`
   - `u.has_fault == any fault in S_u`; `u.fault_flags == OR(flags in S_u)`
   - Crossing-edge counts match exact `causal_deps` edges crossing `S_u`.
4. **Representation Independence:** `F.root.state_hash` depends solely on `T`, never on window size, aligned power-of-2 block size, rule IDs, or `ChunkStore` order.

`FoldMode::kObservationalEquivalence` is strictly opt-in (`kFoldFlagLossyCanonicalized = 0x0001`), requires `ValidateCpgDag == kClean`, re-numbers `event_id`s densely in canonical Kahn `(actor_id, seq_in_actor)` order, and drops `kMetadata` events (bridging transitive `causal_deps` across dropped metadata nodes) or `state_snapshot_bytes` only under explicit sub-flags. Reports `bit_identical: false`.

### 2.3 Crossing-Edge Index & Block Summaries
- Per-node `O(1)` summaries: `inbound_cross_count`, `outbound_cross_count`, `dangling_dep_count`, min/max external `src_pos`/`dst_pos`, 128-bit advisory peer-actor Bloom filter, `min_seq`/`max_seq`, `min_event_id`/`max_event_id`, `ClockSummary` (synthetic lattice `vc_min`/`vc_max` only for homogeneous valid VC with `<= 64` actors; `has_comparable_bounds = false` for ITC/mixed clocks), `has_gap`, `dropped_event_count`, `has_fault`, `fault_flags` (`[0..15]` structural, `[16..31]` caller-supplied), inline sorted actors (`<= 16`).
- Global leaf-level CSR table of cross-leaf edges (`<= max_indexed_cross_edges = 2,000,000`; sets `cross_index_complete = false` / `kResourceExhaustion` if exceeded — never silently drops).
- `HasExternalCausalEdge` and `QueryCrossingEdges` execute strictly without materializing event payloads.

### 2.4 Standalone Binary Wire Format (`RFTF` v1, Little-Endian + CRC32C)
- **Header (`64` bytes):** `[0..4)` `"RFTF"`, `[4..6)` `format_major=1`, `[6..8)` `format_minor=0`, `[8..10)` `schema_major=1`, `[10..12)` `schema_minor=0`, `[12..14)` `header_len=64`, `[14..15)` `fold_mode`, `[15..16)` `hash_algo=1`, `[16..18)` `checksum_algo=1`, `[18..20)` `reserved0=0`, `[20..24)` `feature_flags` (`[0..15]` mandatory, `[16..31]` optional), `[24..32)` `original_event_count`, `[32..36)` `block_events`, `[36..44)` `trace_id`, `[44..60)` reserved zeros, `[60..64)` `header_crc32c`.
- **Chunks (`16 B header + payload + 4 B CRC32C`):** `0x0101 kRftfChunkStore`, `0x0102 kRftfTemplates`, `0x0103 kRftfRules`, `0x0104 kRftfBlocks`, `0x0105 kRftfMerkleTree` (optional), `0x0106 kRftfCrossEdges` (optional), `0xFFFF kRftfEofTrailer`.
- **EOF Trailer (`96` bytes, payload `76` bytes):** `total_events (u64)`, `total_blocks (u64)`, `total_chunks (u64)`, `root_state_hash (32 B)`, `trailer_offset (u64)`, `"RFTE" (4 B)`, `reserved (8 B)` — `chunk_crc32c (4 B)` at `[92..96)`.
- Decoder strictly rejects unknown mandatory flags/chunks, non-power-of-2 `block_events`, cyclic rule references (`lhs >= r_id || rhs >= r_id`), depth `> max_rule_depth`, overflowed `event_count`, unconsumed residual bytes, corrupted `ChunkStore` entries, and mismatched `root_state_hash` when `verify_merkle = true` (default).

---

## 3. Causal Fault Minimization (`causal_reduce.hpp`)

- **Dual CSR Graph (`O(V + E)`):** `CloseBackward(seed)` returns transitive parents; `RemoveForward(cur_keep, drop_seed)` removes `drop_seed` plus transitive dependents in `cur_keep`. Under default `ClosureMode::kCausalAndProgramOrder`, every retained actor maintains an unbroken `seq_in_actor` prefix from `1` and preserves every `kDiscontinuityGap` inside that prefix.
- **Explicit limitation:** `ClosureMode::kCausalAndProgramOrder` enforces explicit `causal_deps` and intra-actor edges in `O(V + E)`, not implicit pairwise clock edges without an explicit dependency (`IsConsistentCut` rule 4).
- **Five Stages:** (1) Baseline check (requiring `kTargetReproduced` + non-empty `failure_signature`); (2) Trigger-anchored backward causal slice (falls back cleanly if predicate depends on unreferenced global events); (3) Hierarchical folded-block `ddmin` (prioritizing `!has_fault` blocks as a verified heuristic); (4) Event-level complement-first causal `ddmin` with bounded collision-safe `CandidateCache` (`Digest256` `0x06` + exact sorted index vector); (5) Exact **causal 1-minimality** pass verifying `R \ Forward*_R(e)` stops reproducing `target_signature` for every frontier and interior event `e in R` (sets `causal_one_minimal = true` only if uninterrupted pass completes inside `eval_budget`).
- **Gap honesty:** Always sets `input_had_gaps`, `retained_has_gaps`, `baseline_dag_valid`, and `provenance_incomplete`.

---

## 4. Formal Complexity Table

Notation: `N` events, `W = 65,536` window, `B = 4,096` leaf block (`L = ceil(N / B)`), `P = 64` max loop period, `D` max grammar+tree depth, `E` explicit `causal_deps`, `E_c <= E` leaf-crossing edges, `k` diff/output size.

| Operation | Time | Space | Notes |
| --- | --- | --- | --- |
| `Fold` | `O(N * (P + bytes_avg) + E)` | `O(W)` working + `O(|G| + L + E_c)` | Windowed Re-Pair capped per block |
| `Unfold` | `O(N + bytes(T))` | `O(D)` stack + `O(N)` output | Iterative descent |
| `EventAt(i)` | `O(log L + D)` (`<= checkpoint_stride` VC steps) | `O(D)` fixed stack | Zero recursion |
| `RangeUnfold(s, c)` | `O(log L + D + c)` | `O(D + c)` | Persistent cursor |
| `QueryCrossingEdges` | `O(L_overlap + k)` (`HasExternalCausalEdge` fast path `O(log L)`) | `O(k)` out (`O(E_c)` CSR) | Zero payload unfolding |
| `MerkleBuild` | `O(N * bytes_avg)` | `O(log N)` streaming / `O(N)` persisted | Exact RFC 6962 root |
| `MerkleDiff` | `O(k log N)` (`O(log N)` identical) | `O(log N + r)` | Aligned `2^L` prefixes |
| `MerkleProofVerify` | `O(log N + |leaf_bytes|)` | `O(1)` aux (`<= 640 B` at `N = 1M`) | Canonical path direction |
| `CausalSlice` | `O(V + E)` | `O(V + E)` CSR + `O(V)` stamps | Iterative, cycle-safe |
| `CausalHddDdmin` | Setup `O(V + E)`; typical `O(s log(N/s))` evals; worst `O(N^2)` (budgeted) | `O(V + E)` + bounded cache | Zero-copy index predicate |

---

## 5. Empirical Scaling Results (`N = 100,000` and `N = 1,000,000`)

Single-run Release measurement (`MSVC 19.44.35229.0`, `/std:c++20 /O2 /EHsc /MD /utf-8`, linked against `build/win-msvc-release/replayfold_core.lib`, Windows 11 `10.0.26300` AMD64, `13th Gen Intel Core i7-13650HX`, `block_events = 4,096`, `window_events = 65,536`, `1,000` deterministic `EventAt` probes). Synthetic workloads only; single run without multi-rep confidence intervals.

### 5.1 Folding, Unfolding, Size Ratio & Random Access (`FoldedTrace`)

| Workload | `N` | Fold (ms) | Unfold (ms) | `RFTB` (B) | `RFTF` (B) | Ratio (`RFTB/RFTF`) | Templates | Rules | Repeats | Cross Edges | `EventAt` p50 / p99 (µs) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `tight_loop_10` | 100,000 | 365.75 | 53.66 | 7,423,608 | 10,725 | `692.18x` | 10 | 250 | 25 | 0 | 0.6 / 1.0 |
| `nested_sync` | 100,000 | 251.79 | 33.03 | 6,413,608 | 155,191 | `41.33x` | 10 | 250 | 25 | 20 | 0.4 / 0.9 |
| `random_8actor` | 100,000 | 792.78 | 26.31 | 6,592,511 | 9,210,134 | `0.72x` | 65,536 | 0 | 0 | 0 | 0.8 / 1.5 |
| `tight_loop_10` | 1,000,000 | 7,264.54 | 1,571.09 | 74,234,568 | 94,105 | `788.85x` | 10 | 2,450 | 245 | 0 | 1.5 / 2.3 |
| `nested_sync` | 1,000,000 | 5,938.28 | 942.55 | 64,134,568 | 1,614,443 | `39.73x` | 10 | 2,450 | 245 | 196 | 0.9 / 2.2 |
| `random_8actor` | 1,000,000 | 4,437.85 | 57.78 | 65,922,376 | 74,610,166 | `0.88x` | 65,536 | 0 | 0 | 0 | 0.7 / 1.8 |

*Honest worst-case note:* `random_8actor` carries 8 pseudo-random payload bytes per event, saturating the bounded `65,536`-template dictionary (`rules = 0`, `repeats = 0`), resulting in `1.40x` (`N = 100k`) / `1.13x` (`N = 1M`) byte overhead relative to flat `RFTB` while preserving `0.7 / 1.8 µs` indexed `EventAt` lookup.

### 5.2 Sublinear Merkle Tree Diff (`MerkleTree::Diff`)

| `N` | Build (ms) | 1-leaf diff (ms) | 1-leaf comps / pruned | 100-leaf diff (ms) | 100-leaf comps / pruned |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 100,000 | 39.35 | 0.0051 | 39 / 21 | 0.1069 | 2,189 / 997 |
| 1,000,000 | 396.91 | 0.0152 | 46 / 25 | 0.2863 | 2,842 / 1,324 |

### 5.3 Causal Fault Minimization (`ReduceCausalTraceIndices`)

Synthetic 50-event causal chain appended after `N - 50` unrelated noise events across 8 actors:

| `N` | Wall (ms) | Verdict | Retained | Slice Removed | Evals | `causal_one_minimal` |
| ---: | ---: | --- | ---: | ---: | ---: | --- |
| 100,000 | 55.54 | `target_reproduced` | 50 | 99,950 | 51 | `true` |
| 1,000,000 | 1,196.18 | `target_reproduced` | 50 | 999,950 | 51 | `true` |

`51` evaluations equals the exact non-empty minimum (`1` baseline + `1` backward causal slice + `49` non-empty causal 1-minimality checks; Stage 5 skips evaluating the empty candidate `{}`).
