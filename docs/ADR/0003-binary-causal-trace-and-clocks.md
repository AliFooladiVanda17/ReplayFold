# ADR-0003: Portable Binary Causal Trace (`RFTB` v1), Vector/ITC Clocks, and Lock-Free Recording

- **Status**: Accepted
- **Date**: 2026-12-22

## Context
ReplayFold's JSONL v1 format (`replayfold.trace`, [ADR-0001](0001-trace-format-and-strict-json.md)) excels for human auditing, Python/browser interoperability, and deterministic fixture replay. Live concurrent recording and causal provenance require additional capabilities:
1. Low-overhead, allocation-free, mutex-free per-thread event capture with explicit backpressure and lossless gap accounting.
2. Dynamic causal ordering across arbitrary thread spawn/join lifetimes without unbounded vector-clock metadata growth.
3. A compact, endian-normalized, self-describing, forward-compatible binary wire format that distinguishes clean completion from crash truncation and guarantees zero undefined behavior (UB) on untrusted or corrupted inputs.

JSONL v1 (`replayfold.trace`, `schema_version = 1`), existing `replayfold_core` APIs, CLI commands, and tests must remain 100% backward compatible.

## Decision
1. **Binary Wire Format (`RFTB` v1, `docs/CAUSAL_TRACE.md`):**
   - Fixed 64-byte little-endian header (`"RFTB"`, format/schema major/minor, header length, mandatory `[0..15]` vs. optional `[16..31]` `feature_flags`, checksum/compression IDs, provenance metadata, header CRC32C).
   - Framed chunks with 16-byte header + payload + 4-byte CRC32C (Castagnoli `0x82F63B78` reflected, pure portable `constexpr` slice-by-8). Unknown chunks with `kOptional` are CRC-verified and stream-skipped in fixed scratch buffers; unknown mandatory chunks/flags are rejected.
   - Mandatory 64-byte `kEofTrailer` (`0xFFFF`, `"RFTE"`, exact counts, optional `kChunkIndex` offset, `trailer_offset`, CRC32C) so clean completion (`kEofComplete`) is cleanly distinguished from chunk-boundary crash truncation (`kEofTruncatedCleanBoundary`) and mid-record truncation (`kEofTruncatedMidRecord`).
   - All multi-byte fields decoded/encoded solely via byte shifts / `std::memcpy` with overflow-safe bounds checks and zero aliasing casts.
2. **Dual Causal Clocks (`core/include/replayfold/causal_clock.hpp`):**
   - `VectorClock`: canonical sparse sorted `(actor_id, counter)` pairs for fixed/small actor sets with bounded `max_actors`.
   - `IntervalTreeClock` (ITC, Almeida, Shoker, Baquero 2008): flat index-based `(Id, Event)` binary trees with mandatory canonical `Norm`, explicit `Peek` (zero `Id` consumed), `kOverlappingIds` detection on `Join`, lexicographic `GrowCost`, and iterative canonical ULEB128 codec bounded by `max_itc_depth` / `max_itc_nodes`.
   - `IsConsistentCut`: tri-state (`kConsistent`, `kConsistentWithGap`, `kInconsistent`) verifying causal-edge closure, program-order closure, and pairwise clock happens-before closure (avoiding the false-positive `join(C)` shortcut).
3. **Wait-Free/Lock-Free Per-Thread Recorder (`core/include/replayfold/recorder.hpp`):**
   - Power-of-2 bounded SPSC ring buffer per thread with explicit `alignas(64)` cache-line separation and preallocated 512-byte inline slots (zero hot-path heap allocation, zero global mutex).
   - Explicit `BackpressurePolicy::{kBlock, kDropWithMarker, kFlushAsync}`. Never silently drops events: `kDropWithMarker` (and overflow under `kFlushAsync`) records gaps in producer-local counters and a Boehm C++20 UB-free atomic seqlock mailbox with `snap_head` ordering gate so even final drops before thread exit or idle `Flush()` emit explicit `kDiscontinuityGap` records.
   - Thread retirement and `Recorder::~Recorder()` lifetime safety via `std::shared_ptr<ProducerRing>` + `std::shared_ptr<WakeState>` keyed by monotonic `recorder_id_` with zero `Recorder*` back-pointers.
   - Dedicated `block_epoch_` atomic counter incremented before every `notify_all()` on `kBlock` drain, `Stop()`, and fatal consumer errors to prevent lost-wakeup deadlocks.
4. **Minimal CLI Integration:**
   - Add read-only `verify-cpg` and `inspect-cpg` commands without altering existing CLI subcommands or JSONL v1 behavior.

## Alternatives Considered
- **JSONL v1 for live concurrent capture**: Too large and allocation-heavy on the hot path; no native CRC-protected chunk framing or EOF trailer.
- **Dense vector clocks only**: Unbounded memory across dynamic thread spawn/join churn unless retired actor IDs are recycled (which breaks causal immutability).
- **Hardware SSE4.2 / ARMv8 CRC intrinsics in v1**: Adds CPUID and cross-compiler target-flag complexity for little v1 benefit over portable `constexpr` slice-by-8 CRC32C.
- **Raw `ProducerRing*` in `thread_local` storage**: Risks use-after-free when a worker exits after `~Recorder()` and ABA when a new `Recorder` reuses an address.
- **`std::condition_variable` on the producer hot path**: Introduces global lock contention on every recorded event.

## Trade-offs & Limitations
- CRC32C detects accidental corruption and truncation, not malicious tampering (not a cryptographic MAC).
- Fixed 512-byte inline slots bound zero-alloc payload capacity per event; oversize payloads either emit explicit `kPayloadOversize` gap markers (default) or explicitly flag truncated byte payloads (`kTruncateWithFlag`).
- Cross-thread emission order is consumer drain order (not a fabricated global wall-clock total order); deterministic total ordering requires offline topological sorting of a complete trace.
- ThreadSanitizer (TSan) is not available on Windows LLVM 21; a separate `linux-clang-tsan` preset and CI job must execute on Linux before TSan is claimed verified.
