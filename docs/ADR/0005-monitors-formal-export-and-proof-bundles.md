# ADR-0005: Native Declarative Invariant Monitors, Formal Exporters, and `.rfbundle` Proof Bundles

- **Status**: Accepted
- **Date**: 2026-12-23

## Context
With `RFTB` v1 ([ADR-0003](0003-binary-causal-trace-and-clocks.md)), `RFTF` v1 folding, RFC 6962 Merkle commitments, and closure-preserving causal reduction ([ADR-0004](0004-folding-merkle-and-causal-reduction.md)) verified through Gate 3.5, ReplayFold needs a formal correctness-verification and interoperability layer that:
1. Evaluates composable safety, contract, bounded-liveness, past-time temporal, FIFO, conservation, monotonicity, and causal-version linearizability properties identically online and offline (raw or folded).
2. Never falsely certifies an invariant across a recorded `kDiscontinuityGap` or truncated payload/snapshot.
3. Exports deterministic, machine-checkable artifacts for external formal verification tools (TLA+/TLC and SMT-LIB2 solvers such as Z3) without introducing external runtime dependencies into C++20 core.
4. Packages trace, specification, Merkle commitment, formal exports, and verdict into a self-contained, tamper-evident archive (`.rfbundle` v1) that independently re-verifies every cryptographic digest and re-executes the monitor so forged verdicts cannot pass.

## Decision
1. **Declarative JSON `MonitorSpec` v1 (`core/include/replayfold/monitor.hpp`):**
   - Represent monitor rules as bounded, strict RFC 8259 JSON (reusing `ParseStrictJson`) so the same spec is deterministically hashed (`SHA256(0x07 || canonical_spec_json)`), embedded in `.rfbundle`, translated to TLA+/SMT-LIB2, and cross-checked by an independent Python reference evaluator.
   - Adopt conservative 3-valued trace semantics: `kSatisfied`, `kViolated`, `kInconclusiveDueToGap` (with API/parse failures returned via `Verdict` codes such as `kMalformedInput`, `kResourceExhaustion`, and `kInternalError`). Unambiguous witnessed violations return `kViolated`; gaps or relevant payload truncations poison affected obligations to `kInconclusiveDueToGap` instead of silently passing or fabricating false violations.
   - Support 10 composable rule kinds (`state_invariant`, `action_contract`, `always`, `eventually_within`, `since`, `precedes`, `monotonic`, `conservation`, `fifo`, `linearizable`) with checked `int64_t` arithmetic (zero UB).
2. **Deterministic TLA+ and SMT-LIB2 Exporters (`core/include/replayfold/formal_export.hpp`):**
   - TLA+ export produces deterministic `trace.ndjson`, `TraceSpec.tla`, and `TraceSpec.cfg` with sanitized injective TLA+ identifiers and explicit gap/truncation state markers.
   - SMT-LIB2 export targets `(set-logic QF_LIA)` with a scoped `(push 1) ... (check-sat) (pop 1)` happens-before integer position check (`(< pos_u pos_v)`), observed state/payload snapshot assertions, gap/truncation guard booleans, and negated safety violation queries ending in `(check-sat)` (omitting unconditional `(get-model)` so strict solvers do not error on `unsat`).
   - Neither exporter spawns external binaries; local availability of `z3`, `cvc5`, or `tlc` is probed separately and reported honestly.
3. **Self-Contained `.rfbundle` v1 Wire Format (`core/include/replayfold/proof_bundle.hpp`):**
   - Reuse little-endian framing, Castagnoli CRC32C per header/chunk/trailer, strict mandatory/optional flag validation, duplicate-chunk rejection, and symlink/reparse-point refusal (`"RFBD"` / `"RFBE"`).
   - Commit every artifact in an EOF trailer binding digest `SHA256(0x08 || manifest_sha256 || trace_payload_sha256 || trace_merkle_root || spec_sha256 || report_sha256)`.
   - `VerifyProofBundle` re-verifies the embedded `RFTB`/`RFTF` Merkle root, re-hashes the embedded `MonitorSpec`, checks the binding digest, and by default re-executes the native `MonitorEngine` over the embedded trace to defeat verdict forgery.
4. **Thin CLI Integration (`cli/main.cpp`):**
   - Add `check-cpg`, `export-tla`, `export-smt`, `bundle-create`, and `bundle-verify` while preserving all existing 11 CLI commands unchanged.

## Alternatives Considered
- **Embedded scripting language (Lua/WASM) for monitors:** Breaks zero-dependency portability, prevents direct SMT-LIB2/TLA+ translation, and introduces sandboxing risk.
- **TAR/ZIP container for `.rfbundle`:** Requires zlib/external archive libraries and loses strict zero-UB single-pass framing parity with `RFTB`/`RFTF`.
- **Two-valued pass/fail monitors ignoring gaps:** Unsound — silently certifies safety/liveness across dropped events.

## Trade-offs & Limitations
- Declarative expressions cover integer, boolean, and string snapshot fields encoded as strict RFC 8259 JSON objects; arbitrary opaque binary payloads are not introspected.
- `linearizable` checks recorded causal version monotonicity / no-stale-read / lost-update semantics on the captured trace; it does not solve NP-complete general linearizability search over unannotated histories.
- When `z3`/`cvc5`/`tlc` are absent locally, tests validate syntax, S-expression well-formedness, schema, and semantic alignment using independent Python oracles rather than claiming solver execution.
