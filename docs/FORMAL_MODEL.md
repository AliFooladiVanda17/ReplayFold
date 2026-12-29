# ReplayFold Formal Model & Correctness Contracts

This document provides a concise cross-module reference to the formal structures implemented in ReplayFold. Full wire-format and API specifications live in [CAUSAL_TRACE.md](CAUSAL_TRACE.md), [FOLDING.md](FOLDING.md), [FORMAL_VALIDATION.md](FORMAL_VALIDATION.md), and [DESIGN.md](DESIGN.md).

---

## 1. Causal Provenance Graph (`RFTB` v1)

An execution trace is a finite append-only sequence of events $E = (e_0, e_1, \dots, e_{n-1})$, where each event carries:
- Globally unique `event_id` (`u64`), `actor_id` (`u64`), and strictly increasing per-actor `seq_in_actor` (`u64`).
- Event kind (`kOp`, `kSpawn`, `kJoin`, `kSyncSend`, `kSyncRecv`, `kCheckpoint`, `kDiscontinuityGap`, `kThreadExit`, `kMetadata`, `kSend`, `kRecv`, `kTrigger`).
- Explicit causal dependencies `causal_deps` (finite set of predecessor `event_id`s).
- Optional logical clock payload (`VectorClock` for small/fixed actor sets, or Almeida–Shoker–Baquero `IntervalTreeClock` for dynamic spawn/join).
- Bounded UTF-8 `op_descriptor` and byte payloads (`input_bytes`, `output_bytes`, `state_snapshot_bytes`) with explicit truncation flags (`kCpgFlagInputTruncated`, `kCpgFlagOutputTruncated`, `kCpgFlagSnapshotTruncated`).

The **happens-before** relation $\prec$ is the transitive closure of explicit `causal_deps` edges plus intra-actor program order (`seq_in_actor` ordering). `ValidateCpgDag` verifies uniqueness, acyclicity (iterative Kahn sort), clock monotonicity along edges, and gap-sequence contiguity. `IsConsistentCut` returns a 3-valued result: `kConsistent`, `kConsistentWithGap`, or `kInconsistent`.

Every `RFTB` v1 header, chunk, and mandatory EOF trailer is protected by Castagnoli CRC32C. Missing trailers distinguish clean-boundary crashes (`kEofTruncatedCleanBoundary`) from mid-record tears (`kEofTruncatedMidRecord`).

## 2. Equivalence-Preserving Trace Folding (`RFTF` v1)

`FoldedTrace` transforms an event stream $T$ into a hierarchical representation using:
- Content-addressed chunk deduplication (`ChunkStore`, SHA-256 domain `0x05`).
- Tandem-repeat loop run-length encoding and bounded deterministic Re-Pair grammar compression per power-of-two leaf block ($B \in [64, 65536]$, default `4096`).
- Summary rollups per block (event count, state-hash digest, min/max sequence & event ID, gap/truncation/fault flags, and inline actor sets when `distinct_actor_count <= 16`).
- Global CSR crossing-edge index enabling `HasExternalCausalEdge` and `QueryCrossingEdges` without materializing folded interiors.

**Soundness Contract:** In `FoldMode::kBitIdentical`, `unfold(fold(T)) == T` bit-for-bit across all fields, flags, clocks, and payloads. Lossy modes (`kFoldFlagLossyCanonicalized | kFoldFlagDropMetadata | kFoldFlagDropSnapshots`) are opt-in and **explicitly refused** by the invariant monitor engine (`lossy_folded_trace`).

## 3. RFC 6962 Merkle Tree & Domain-`0x08` Bundle Binding

Domain tags (`0x00`–`0x08`) are strictly disjoint:

| Tag | Commitment |
| --- | --- |
| `0x00` | `HashLeaf(canonical_event_bytes)` |
| `0x01` | `HashNode(left, right)` (RFC 6962 odd-node promotion; no leaf duplication) |
| `0x02` / `0x03` | `HashChain` init / step |
| `0x04` | Empty Merkle root |
| `0x05` | `ChunkStore` content-addressed payload |
| `0x06` | Causal-reducer `CandidateCache` key |
| `0x07` | `kDomainMonitorSpec = SHA256(0x07 \|\| canonical_spec_json)` |
| `0x08` | `kDomainProofBundle = SHA256(0x08 \|\| manifest_sha256 \|\| trace_payload_sha256 \|\| trace_merkle_root \|\| spec_sha256 \|\| report_sha256)` |

Because RFC 6962 Merkle Tree Hash roots do not internally commit `leaf_count`, verifiers MUST bind `proof.leaf_count == expected_leaf_count` externally (enforced by `FoldedTrace` and `VerifyProofBundleBytes`). `.rfbundle` v1 manifests also commit `tla_sha256` and `smt_sha256` when optional formal exports are attached.

## 4. Three-Valued Finite-Trace Monitors

Monitors evaluate 10 composable rule kinds (`state_invariant`, `action_contract`, `always`, `eventually_within`, `since`, `precedes`, `monotonic`, `conservation`, `fifo`, `linearizable`) using checked `int64_t` arithmetic and strict RFC 8259 JSON payloads:

- **`satisfied`:** zero violations, zero gaps, zero relevant scope truncations, and all bounded `eventually_within` obligations resolved.
- **`violated`:** concrete counterexample witnessed at an untainted step (or unresolved `eventually_within` obligation unobstructed by a gap). Takes precedence over `inconclusive_due_to_gap`.
- **`inconclusive_due_to_gap`:** no unambiguous violation witnessed, and at least one `kDiscontinuityGap` or relevant truncated scope prevents certification.

Past-time history resets conservatively on gaps so missing events never induce false passes *or* false failures. When `enforce_causal_order = true`, unobserved dependencies after a gap yield `inconclusive_due_to_gap` rather than falsely accusing the event.

## 5. Causal-Closure Fault Minimization

Given a failing trace $T$ and a deterministic predicate $P$ matching a target signature, `ReduceCausalTraceIndices`:
1. Builds a dual $O(V + E)$ CSR graph (`ClosureMode::kCausalAndProgramOrder` or `kCausalDepsOnly`).
2. Computes the backward causal slice from the trigger event.
3. Applies folded-block hierarchical `ddmin` (when a folded hint is available) and event-level complement-first `ddmin`, where every candidate deletion removes `e` together with its forward dependents $\text{Forward}^*_R(e)$ so every candidate schedule remains happens-before closed.
4. Caches evaluated index sets by domain-`0x06` SHA-256 digest and runs a final exhaustive causal 1-minimality check (never testing the empty candidate).

## 6. Formal Interoperability (TLA+ & SMT-LIB2)

- **TLA+ / TLC (`ExportTlaTrace`):** Emits compact canonical `trace.ndjson` plus self-contained `TraceSpec.tla` / `TraceSpec.cfg` checking step progression, causal `seen_ids` prerequisites, `NoGapCertified`, and `NoTruncationCertified` (snapshot truncations assign `"__unset__"` instead of stuttering stale values).
- **SMT-LIB2 (`ExportSmtLib2`):** Emits `(set-logic QF_LIA)` with a scoped `(push 1) ... (check-sat) (pop 1)` causal-order check (so cyclic DAGs cannot mask invariant violations with false `unsat`), plus per-step `is_gap_<i>` / `is_trunc_<i>` disjuncts in the negated invariant query so gaps/truncations yield `sat` (obstructed) rather than false `unsat`. Non-grounded rule kinds are honestly documented via sanitized `; skipped_rule:` comments.
