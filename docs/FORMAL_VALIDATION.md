# Formal Trace Validation, Invariant Monitors & `.rfbundle` Proof Bundles

Status: Authoritative specification for [monitor.hpp](../core/include/replayfold/monitor.hpp), [formal_export.hpp](../core/include/replayfold/formal_export.hpp), and [proof_bundle.hpp](../core/include/replayfold/proof_bundle.hpp). See [ADR-0005](ADR/0005-monitors-formal-export-and-proof-bundles.md).

All existing JSONL v1, `RFTB` v1 ([CAUSAL_TRACE.md](CAUSAL_TRACE.md)), `RFTF` v1 ([FOLDING.md](FOLDING.md)), `core/src/reduce.hpp`, and prior 11 CLI commands remain unchanged.

---

## 1. Domain Tags (Non-Overlapping with `merkle.hpp`)

- `0x00`..`0x06`: Defined in [merkle.hpp](../core/include/replayfold/merkle.hpp).
- `0x07`: `kDomainMonitorSpec` — `SHA256(0x07 || canonical_spec_json_bytes)`
- `0x08`: `kDomainProofBundle` — `SHA256(0x08 || manifest_sha256 || trace_payload_sha256 || trace_merkle_root || spec_sha256 || report_sha256)`

---

## 2. Declarative Monitor Engine (`monitor.hpp`)

### 2.1 Snapshot & Payload Representation
- When present and non-empty, `state_snapshot_bytes`, `input_bytes`, and `output_bytes` are decoded with `ParseStrictJson` as RFC 8259 UTF-8 JSON objects whose values are exact signed 64-bit integers (`int64_t`), booleans, or strings (duplicate keys rejected).
- Truncation flags (`kCpgFlagInputTruncated`, `kCpgFlagOutputTruncated`, `kCpgFlagSnapshotTruncated`) mark the corresponding scope tainted; rules reading a tainted scope (or any rule across a `kDiscontinuityGap`) never silently certify pass.

### 2.2 Three-Valued Trace Status & Gap Honesty
| Status | Meaning |
| --- | --- |
| `satisfied` | Zero violations, zero gaps/relevant truncations, and all bounded `eventually_within` obligations resolved. |
| `violated` | Concrete counterexample witnessed at an untainted event (or unresolved `eventually_within` at end with no obstructing gap). |
| `inconclusive_due_to_gap` | No unambiguous violation witnessed, and at least one `kDiscontinuityGap` or relevant truncation prevents proof. |

For past-time rules (`since`, `precedes`, `monotonic`, `action_contract`, `fifo`, `linearizable`), a gap resets prior history/expectations so an event dropped inside a gap cannot cause either a false pass **or** a false violation. Overall verdict is `violated` if any rule is `violated`, else `inconclusive_due_to_gap` if any rule is `inconclusive_due_to_gap` (or `saw_gap`), else `satisfied`.

### 2.3 Supported Composable Rule Kinds
1. `state_invariant` — evaluates `expr` on every event carrying a `state_snapshot`.
2. `action_contract` — for events matching `op` (or `"*"`), evaluates optional `pre` against the previous intact state (global or per-actor) and `post` against the current event.
3. `always` — safety `G(expr)` evaluated at every event (skipping pure `kDiscontinuityGap` markers while tainting affected rules).
4. `eventually_within` — bounded liveness `G(trigger => F_{<= window_steps} target)` with explicit `window_steps >= 0` (`per_actor` optional). Unresolved obligations at trace end yield `violated` when no gap intervened after the trigger, else `inconclusive_due_to_gap`.
5. `since` — past-time LTL `p S q`: whenever `assert_when` holds (or on every step if omitted), `q` must have occurred previously and `p` must have held strictly since the most recent `q` without an intervening gap.
6. `precedes` — past-time safety `G(target => P trigger)`: `target` requires an earlier (or same-step if `allow_same_step`) `trigger` with no gap obscuring it.
7. `monotonic` — `key` in `scope` (`state`|`input`|`output`) satisfies `cur >= prev` (or `cur > prev` when `strict = true`), globally or per actor.
8. `conservation` — `sum(lhs_keys) - sum(rhs_keys) == constant` (checked `int64_t` arithmetic) on every payload matching `scope` (`state`, `input`, or `output`) containing all referenced keys (or all non-empty payloads in `scope` when `require_all_keys = true`).
9. `fifo` — tracks FIFO queue of `value_key` values pushed on `enqueue_op` (`input`) and popped on `dequeue_op` (`output`), detecting empty dequeue, head mismatch, and out-of-order entries (`per_actor` must be `false`; un-dequeued tail items at EOF are not violations).
10. `linearizable` — per-`key` causal version consistency across `write_op` and `read_op` (supports `"scope": "input"` [JSON default: writes from `input`, reads from `output`] or `"scope": "state"`; `per_actor` must be `false`): writes advance monotonic version (`version_key`, optional `value_key`; missing `value_key` on a newer version clears the stored value, and missing `key`/`version_key` taints the rule); reads must observe `version >= max_known_version` (detecting stale reads and lost updates) and matching committed value when present.

Optional `enforce_causal_order = true` runs **streaming** causal-order checks during `FeedEvent`: unique `event_id`, strictly increasing intra-actor `seq_in_actor`, no self-referential deps, and prior observation of explicit `causal_deps` (unobserved deps after a `kDiscontinuityGap` yield `inconclusive_due_to_gap` rather than a false violation). Full 2-pass acyclicity, vector-clock/ITC monotonicity, and gap-contiguity validation are performed by `ValidateCpgDag` (`verify-cpg --check-dag`). Lossy `RFTF` v1 traces (`kFoldFlagLossyCanonicalized`, `kFoldFlagDropMetadata`, `kFoldFlagDropSnapshots`) are explicitly rejected with `lossy_folded_trace` (`kMalformedInput`) because stripped snapshots/metadata prevent honest certification. Unknown keys in spec JSON are rejected.

---

## 3. Formal Methods Interoperability (`formal_export.hpp`)

- **TLA+ / TLC Exporter (`ExportTlaTrace`):**
  - `trace.ndjson`: deterministic single-line UTF-8 NDJSON (one canonical compact JSON record per event; 64-bit IDs formatted as decimal strings; strict JSON parse required for non-empty payloads).
  - `TraceSpec.tla` & `TraceSpec.cfg`: self-contained TLA+ structural trace-validation harness encoding `VARIABLES` (all captured state keys plus `step`, `last_op`, `saw_gap`, `saw_trunc`, `seen_ids`), `Init`, `Next` disjuncts enforcing step progression and causal `seen_ids` prerequisites, `NoGapCertified`, `NoTruncationCertified`, and structural `TypeOK` / `TraceValidated` invariants. Snapshot truncations clear state variables to `"__unset__"` instead of stuttering stale values. Rule IDs from `optional_spec` are recorded as sanitized metadata comments; semantic evaluation of all 10 `MonitorSpec` rule kinds is performed by ReplayFold's native `MonitorEngine` (and grounded arithmetic/boolean subsets are exported to SMT-LIB2).
- **SMT-LIB2 Exporter (`ExportSmtLib2`):**
  - `(set-logic QF_LIA)` script encoding:
    1. A scoped `(push 1) ... (pop 1)` causal happens-before consistency check (`(< pos_u pos_v)` for explicit `causal_deps` and strictly increasing intra-actor `seq_in_actor`) so cyclic DAGs cannot mask invariant violations with false `unsat`.
    2. Per-step `is_gap_<i>`, `is_trunc_<i>`, sort-checked observed snapshot variables (respecting `r.scope` for `conservation`), and a negated invariant query covering grounded integer/boolean `state_invariant`, `always`, and `conservation` rules (including missing `require_all_keys` violations), with `is_gap_<i>` and `is_trunc_<i>` disjuncted into the query so gaps and truncations yield `sat` (inconclusive/obstructed) instead of false `unsat`.
    3. Comments documenting every skipped rule ID/expression (string predicates, `meta` scope, temporal/stateful rule kinds `action_contract`, `eventually_within`, `since`, `precedes`, `monotonic`, `fifo`, `linearizable`). Negative `int64_t` literals are emitted as `(- abs)` (including `INT64_MIN`). Comments sanitize control/newline characters to prevent injection. `(get-model)` is intentionally omitted from unconditional execution (strict solvers error on `(get-model)` after `unsat`).

---

## 4. Tamper-Evident Proof Bundles (`.rfbundle` v1, `proof_bundle.hpp`)

Little-endian binary wire format with Castagnoli CRC32C per header, chunk, and trailer:

- **Header (`64` bytes):**
  `[0..4)` `"RFBD"`, `[4..6)` `format_major=1`, `[6..8)` `format_minor=0`, `[8..10)` `schema_major=1`, `[10..12)` `schema_minor=0`, `[12..14)` `header_len=64`, `[14..16)` `checksum_algo=1`, `[16..18)` `hash_algo=1`, `[18..20)` `reserved0=0`, `[20..24)` `feature_flags` (`0x00010000` has TLA+, `0x00020000` has SMT, `0x00040000` minimized), `[24..25)` `trace_format` (`1=RFTB`, `2=RFTF`), `[25..26)` `bundle_verdict` (`0=satisfied`, `1=violated`, `2=inconclusive_due_to_gap`), `[26..28)` reserved0, `[28..32)` reserved1, `[32..40)` `trace_id`, `[40..60)` reserved zeros, `[60..64)` `header_crc32c`.
- **Chunks (`16 B header + payload + 4 B CRC32C`):**
  - `0x0201 kRfbdManifest` (mandatory, `cflags=0`)
  - `0x0202 kRfbdTracePayload` (mandatory, `cflags=0`, raw `RFTB` v1 or `RFTF` v1)
  - `0x0203 kRfbdMonitorSpec` (mandatory, `cflags=0`, canonical `MonitorSpec` JSON)
  - `0x0204 kRfbdVerdictReport` (mandatory, `cflags=0`, canonical `MonitorReport` JSON)
  - `0x0205 kRfbdTlaExport` (optional, `cflags=0x0001`, SHA-256 committed via `manifest.tla_sha256`)
  - `0x0206 kRfbdSmtExport` (optional, `cflags=0x0001`, SHA-256 committed via `manifest.smt_sha256`)
  - `0xFFFF kRfbdEofTrailer` (`168` bytes total, `148` B payload): `total_chunks (u64)`, `manifest_sha256 (32 B)`, `trace_merkle_root (32 B)`, `spec_sha256 (32 B)`, `bundle_binding_sha256 (32 B)`, `trailer_offset (u64)`, `"RFBE" (4 B)` + `chunk_crc32c (4 B)`.

`VerifyProofBundle` validates every header, trailer, chunk, and manifest field (including `bundle_format_version`, `trace_format`, `trace_id`, `trace_event_count`, `spec_id`, `tla_attached`/`tla_sha256`, `smt_attached`/`smt_sha256`, `original_merkle_root`, and `minimized`), rejects bad magic/version/flags/reserved bytes, duplicate chunks, CRC mismatches, truncations, trailing bytes, invalid/lossy embedded `RFTB`/`RFTF` payloads and Merkle roots, `spec_hash` mismatches, `bundle_binding_sha256` mismatches, and (unless explicitly disabled with `--no-recheck-monitor`) any discrepancy between embedded verdict metadata and fresh re-execution of `MonitorEngine`. Optional `--require-causal-order` prevents silent downgrade of `causal_order_checked`. File I/O uses handle-based no-follow/no-reparse-point reads and atomic temp-file-and-rename writes.

---

## 5. CLI Contracts

1. `replayfold check-cpg <trace.rftb|trace.rftf> --spec <spec.json> [--enforce-causal-order] [--out <report.json>] [--force]`
2. `replayfold export-tla <trace.rftb|trace.rftf> [--spec <spec.json>] --out-dir <dir> [--force]`
3. `replayfold export-smt <trace.rftb|trace.rftf> --spec <spec.json> --out <path.smt2> [--force]`
4. `replayfold bundle-create <trace.rftb|trace.rftf> --spec <spec.json> --out <path.rfbundle> [--include-tla] [--include-smt] [--minimized] [--original-root <hex>] [--enforce-causal-order] [--force]`
5. `replayfold bundle-verify <path.rfbundle> [--expected-spec-hash <hex>] [--expected-root <hex>] [--require-causal-order] [--no-recheck-monitor]`

Exit codes: `0` when satisfied / verified / exported cleanly; `1` when `check-cpg` reports `violated`; `2` on malformed input / tamper / hash mismatch / CLI error; `3` on `inconclusive_due_to_gap` or invalid history; `4` on resource exhaustion; `5` on internal error.
