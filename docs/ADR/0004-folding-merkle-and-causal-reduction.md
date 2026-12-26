# ADR-0004: Lossless Hierarchical Trace Folding (`RFTF` v1), RFC 6962 Merkle Commitments, and Causal Fault Minimization

- **Status**: Accepted
- **Date**: 2026-12-22

## Context
ReplayFold's `RFTB` v1 binary format ([ADR-0003](0003-binary-causal-trace-and-clocks.md)) captures concurrent causal traces safely with CRC32C framing and lock-free per-thread recording. Real-world 1M-event traces still present three core engineering problems:
1. Repetitive loop and subtree structures inflate storage and obscure high-level investigation, yet naive compression destroys random access, crossing causal edge queries, and fault visibility.
2. Accidental-error checksums (CRC32C) cannot cryptographically commit causal segments, deduplicate identical blocks, produce tamper-evident inclusion proofs, or diff huge traces in sublinear time against passing baselines.
3. Generic ordered delta debugging (`core/src/reduce.hpp`) works well on Case A/B discrete-event logs, but applying naive `ddmin` to arbitrary `CpgEvent` DAGs produces impossible schedules with dangling causal parents or broken intra-actor sequences.

All existing JSONL v1, `RFTB` v1, `core/src/reduce.hpp`, CLI commands, and tests must remain 100% backward compatible.

## Decision
1. **Windowed RLE/Loop + Bounded Deterministic Re-Pair + Power-of-2 Block Tree (`core/include/replayfold/fold.hpp`):**
   - Factor each `CpgEvent` into an interned structural `EventTemplate` (verified by both `Digest256` and full byte equality) plus columnar unsigned-ZigZag/ULEB128 `EventResidual` streams (`event_id`, `seq_in_actor`, `gap`, variable payloads/clocks/deps).
   - Default `FoldMode::kBitIdentical` guarantees `Unfold(Fold(T)) == T` byte-for-byte on arbitrary (including invalid/adversarial) traces. `FoldMode::kObservationalEquivalence` is strictly opt-in, flags `kFoldFlagLossyCanonicalized`, requires a valid DAG, and reports `bit_identical: false`.
   - Use bounded windows (`W = 65,536`) aligned to power-of-2 leaf blocks (`B = 4,096`, only final leaf `< B`) with tandem-repeat loop folding (`period <= 64`) and deterministic bucketed Re-Pair (tie-broken by `(freq, a, b)`), feeding a left-to-right binary upper tree whose `state_hash` equals the flat RFC 6962 Merkle root of `T`.
   - Keep crossing causal edges queryable without unfolding via per-node `O(1)` summaries plus a bounded global leaf-level CSR table (`CrossEdge`).
   - Persist folded traces in standalone `RFTF` v1 (`"RFTF"` / `"RFTE"`, LE, CRC32C-framed, mandatory SHA-256 root trailer verification).
2. **Zero-Dep FIPS 180-4 SHA-256 & Domain-Separated RFC 6962 Merkle Commitments (`core/include/replayfold/merkle.hpp`):**
   - Pure portable ISO C++20 SHA-256 (cross-checkable against Python stdlib `hashlib.sha256`).
   - Distinct domain tags `0x00`..`0x06` for leaves, internal nodes, hash-chain init/step, empty root, `ChunkStore` payloads, and reducer `CandidateCache` keys.
   - Odd-node promotion (RFC 6962 `MTH`), eliminating Bitcoin CVE-2012-2459 duplicate-pair collisions; streaming `O(log N)` `MerkleBuilder` produces the exact same root as persisted `MerkleTree` for every `N >= 0`.
   - Sublinear `O(k log N)` `DiffMerkleTrees` via aligned power-of-2 prefix decomposition with explicit `node_comparisons` and `subtrees_pruned` counters.
3. **Trace-Aware Causal-Slice + Hierarchical `ddmin` (`core/include/replayfold/causal_reduce.hpp`):**
   - Dual `O(V + E)` CSR graph supporting `CloseBackward` (trigger-anchored slice) and `RemoveForward` (dropping a unit plus transitive dependents so every evaluated candidate remains happens-before closed).
   - Default `ClosureMode::kCausalAndProgramOrder` enforces both explicit `causal_deps` and contiguous intra-actor program-order prefixes.
   - Zero-copy `CausalIndexPredicate` interface, bounded collision-safe `CandidateCache`, exact non-empty `failure_signature` matching, explicit `provenance_incomplete` when gaps exist, and exact **causal 1-minimality** verification pass (frontier + interior removals via `Forward*_R(e)`).
   - Keep `core/src/reduce.hpp` untouched.
4. **Thin CLI Integration:**
   - Add `fold-cpg`, `unfold-cpg`, and `diff-cpg` without modifying existing 8 CLI commands. Defer `reduce-cpg` CLI until a real domain CPG oracle exists.

## Alternatives Considered
- **Sequitur (online digram uniqueness)**: High per-node memory and skewed rule trees that hurt random access and Merkle alignment.
- **Global Re-Pair over 1M symbols**: Unbounded working-set growth on random traces.
- **BLAKE3 in v1**: Faster with SIMD, but adds complex tree-hashing/SIMD portability code and lacks Python stdlib verification (`hashlib.sha256`). Reserved via `hash_algo` header field for future evaluation if profiling shows SHA-256 dominates.
- **Bitcoin odd-leaf duplication**: Vulnerable to CVE-2012-2459 second-preimage tree collisions.
- **Naive `ddmin` on `CpgEvent` arrays**: Produces invalid schedules with dangling parents and wasted evaluations.

## Trade-offs & Limitations
- Pure scalar SHA-256 trades SIMD peak speed for zero-dependency portability and stdlib verifiability.
- `ClosureMode::kCausalAndProgramOrder` enforces explicit `causal_deps` and intra-actor edges in `O(V + E)`, not implicit pairwise clock-order edges (`u.clock < v.clock` without an explicit edge).
- `kObservationalEquivalence` is intentionally lossy on incidental IDs/ordering/opted-out metadata and must never be reported as bit-identical.
- High-entropy traces with `E_c ~ N` leaf-crossing edges incur linear CSR edge storage capped by `FoldLimits::max_indexed_cross_edges`.
