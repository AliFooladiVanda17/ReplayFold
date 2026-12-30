# Portable Causal Trace Format (`RFTB` v1) & Recording Core Specification

Status: Authoritative specification for `core/include/replayfold/causal_clock.hpp`, `core/include/replayfold/cpg_format.hpp`, and `core/include/replayfold/recorder.hpp`. See also [ADR-0003](ADR/0003-binary-causal-trace-and-clocks.md).

ReplayFold's existing JSONL v1 format (`replayfold.trace`, [TRACE.md](TRACE.md)) remains completely unchanged and 100% backward compatible.

---

## 1. Endianness, Alignment, and Checksum

- All multi-byte integers on the wire are **little-endian (LE)**.
- All encode/decode helpers use unsigned byte shifts and `std::memcpy` only. Zero unaligned pointer casts, zero packed structs, zero strict-aliasing casts.
- **Checksum:** CRC32C (Castagnoli): normal polynomial `0x1EDC6F41`, reflected `0x82F63B78`, initial `0xFFFFFFFF`, xorout `0xFFFFFFFF`. Standard vectors: `"" -> 0x00000000`, `"123456789" -> 0xE3069283`.
- Implemented as pure portable ISO C++20 `constexpr` slice-by-8 (`8 KiB` ROM table, zero runtime init race, zero third-party deps).
- CRC32C protects against accidental corruption and crash truncation; it is **not** a cryptographic MAC.

---

## 2. Binary Wire Format (`RFTB` v1)

### 2.1 File Header (`64` bytes in v1.0)

| Offset | Size | Field | Type | Rule |
| ---: | ---: | --- | --- | --- |
| `[0..4)` | 4 | `magic` | bytes | Exact `"RFTB"` (`52 46 54 42`) |
| `[4..6)` | 2 | `format_major` | `uint16_t` | Must equal `1` |
| `[6..8)` | 2 | `format_minor` | `uint16_t` | `> 0` accepted if no unknown mandatory flags |
| `[8..10)` | 2 | `schema_major` | `uint16_t` | Must equal `1` |
| `[10..12)` | 2 | `schema_minor` | `uint16_t` | Informational |
| `[12..14)` | 2 | `header_len` | `uint16_t` | `== 64` for `format_minor == 0`; else `[64, max_header_bytes]` |
| `[14..16)` | 2 | `reserved0` | `uint16_t` | `0` for `format_minor == 0` |
| `[16..20)` | 4 | `feature_flags` | `uint32_t` | `[0..15]` mandatory, `[16..31]` optional |
| `[20..22)` | 2 | `checksum_algo` | `uint16_t` | `1 = CRC32C` (reject others) |
| `[22..24)` | 2 | `compression_algo` | `uint16_t` | `0 = none` (reject non-zero) |
| `[24..32)` | 8 | `trace_id` | `uint64_t` | Provenance trace ID |
| `[32..40)` | 8 | `seed` | `uint64_t` | `0` for live capture; generator seed otherwise |
| `[40..48)` | 8 | `created_unix_ns` | `uint64_t` | Diagnostic only; **never** used for causal ordering |
| `[48..52)` | 4 | `max_chunk_hint` | `uint32_t` | Informational; reader enforces `CpgLimits` |
| `[52..60)` | 8 | `reserved1` | bytes | Zero for `format_minor == 0` |
| `[60..64)` | 4 | `header_crc32c` | `uint32_t` | Over `[0 .. header_len - 4)` |

**Feature flags:**
- Mandatory (`0x0000FFFFU`, unknown bit rejected):
  - `0x00000001U` `kFeatVectorClock`
  - `0x00000002U` `kFeatIntervalTreeClock`
- Optional (`0xFFFF0000U`, unknown bit ignored):
  - `0x00010000U` `kOptHasChunkIndex`
  - `0x00020000U` `kOptHasStateSnapshots`
  - `0x00040000U` `kOptHasMetadataChunks`

### 2.2 Chunk Framing (`20 + payload_len` bytes)

| Offset | Size | Field | Type | Rule |
| ---: | ---: | --- | --- | --- |
| `[0..2)` | 2 | `chunk_type` | `uint16_t` | `0x0001 kEvents`, `0x0002 kActorTable`, `0x0003 kMetadata`, `0x0004 kChunkIndex`, `0x0005 kTraceContextTable`, `0xFFFF kEofTrailer` |
| `[2..4)` | 2 | `chunk_flags` | `uint16_t` | Bit `0` = `kChunkFlagOptional`; bits `1..15` must be `0` on known types |
| `[4..8)` | 4 | `payload_len` | `uint32_t` | Must be `<= limits.max_payload_bytes` |
| `[8..12)` | 4 | `record_count` | `uint32_t` | Record count in payload (`0` for `kEofTrailer`) |
| `[12..16)` | 4 | `reserved` | `uint32_t` | `0` for known v1.0 chunk types |
| `[16..16+L)` | `L` | `payload` | bytes | Chunk body |
| `[16+L..20+L)` | 4 | `chunk_crc32c` | `uint32_t` | CRC32C over `[0 .. 16 + L)` |

Unknown `chunk_type` without `kChunkFlagOptional` is rejected. Unknown `chunk_type` with `kChunkFlagOptional` is stream-skipped in a fixed 64 KiB scratch buffer while still verifying `chunk_crc32c`.

- **`kActorTable` (`0x0002`):** `record_count` entries of `(actor_id u64, label_len u16, utf8_label)`.
- **`kMetadata` (`0x0003`):** `record_count` entries of `(key_len u16, utf8_key, val_len u32, val_bytes)`.
- **`kChunkIndex` (`0x0004`):** `record_count` fixed 40-byte entries `(chunk_offset u64, payload_len u32, record_count u32, chunk_type u16, chunk_flags u16, first_event_id u64, last_event_id u64, reserved u32=0)`. Offsets must strictly increase and precede the index chunk offset.

### 2.3 EOF Trailer (`kEofTrailer`, exact `64` bytes)

`chunk_type = 0xFFFF`, `chunk_flags = 0`, `payload_len = 44`, `record_count = 0`, `reserved = 0`:
- `[16..24)` `total_events` (`uint64_t`)
- `[24..32)` `total_gap_events` (`uint64_t`)
- `[32..40)` `total_chunks` (`uint64_t`, excluding `kEofTrailer`)
- `[40..48)` `index_chunk_offset` (`uint64_t`, `0` if absent)
- `[48..56)` `trailer_offset` (`uint64_t`, byte offset of this trailer)
- `[56..60)` `eof_magic` (`"RFTE"`, `52 46 54 45`)
- `[60..64)` `chunk_crc32c` (`uint32_t`, over `[0..60)`)

EOF classification:
- `kEofComplete`: trailer verified, counters/offsets match, zero trailing bytes.
- `kEofTruncatedCleanBoundary`: EOF cleanly between chunks after `>= 0` CRC-verified chunks, no trailer.
- `kEofTruncatedMidRecord`: EOF inside header, chunk header, payload, CRC, or record.
- Trailing bytes after `kEofTrailer` are rejected as `kMalformedInput`.

### 2.4 CPG Event Record (inside `kEvents`)

Each record begins with `record_len` (`uint32_t` LE, bytes strictly after `record_len`, `48 <= record_len <= limits.max_record_bytes`), followed by a 48-byte fixed body header:

- `[0..8)` `event_id` (`>= 1`, globally unique opaque ID; parent IDs need not be numerically smaller than child IDs)
- `[8..16)` `actor_id` (`>= 1`; `0` reserved for global `kMetadata`)
- `[16..24)` `seq_in_actor` (`>= 1`, strictly monotonic per actor)
- `[24..25)` `kind`: `1=kOp, 2=kSpawn, 3=kJoin, 4=kSyncSend, 5=kSyncRecv, 6=kCheckpoint, 7=kDiscontinuityGap, 8=kThreadExit, 9=kMetadata, 10=kSend, 11=kRecv, 12=kTrigger`
- `[25..26)` `event_flags`: `0x01 kHasStateSnapshot`, `0x02 kInputTruncated`, `0x04 kOutputTruncated`, `0x08 kSnapshotTruncated`
- `[26..27)` `clock_tag`: `0=kNone`, `1=kVectorClock` (requires `kFeatVectorClock`), `2=kIntervalTreeClock` (requires `kFeatIntervalTreeClock`)
- `[27..28)` `reserved` (`0`)
- `[28..30)` `dep_count` (`uint16_t <= limits.max_deps`)
- `[30..32)` `op_len` (`uint16_t <= limits.max_op_bytes`)
- `[32..36)` `clock_len` (`uint32_t <= limits.max_clock_bytes`)
- `[36..40)` `input_len` (`uint32_t <= limits.max_input_bytes`)
- `[40..44)` `output_len` (`uint32_t <= limits.max_output_bytes`)
- `[44..48)` `snapshot_len` (`uint32_t <= limits.max_snapshot_bytes`, `0` unless `kHasStateSnapshot`)

Variable body sections in exact order:
1. Optional 32-byte gap block (present iff `kind == kDiscontinuityGap`): `dropped_count u64 (>= 1)`, `first_dropped_seq u64 (>= 1)`, `last_dropped_seq u64 (>= first, last - first == count - 1, == seq_in_actor)`, `drop_reason u8 (1..6, 6=kWindowWrapped)`, 7 zero reserved bytes.
2. `causal_deps` (`dep_count * 8` bytes; non-zero, no self-edge, no duplicates in record).
3. `clock_bytes` (`clock_len` bytes, strictly decoded with zero trailing bytes).
4. `op_descriptor` (`op_len` bytes, valid UTF-8, no control bytes `< 0x20` or `0x7F`).
5. `input_bytes`, `output_bytes`, `state_snapshot_bytes`.

Exact length check subtracts each field from `remaining = record_len - 48` and requires `remaining == 0`.

---

## 3. Causal Ordering, Clocks, and Consistent Cuts

### 3.1 `VectorClock`
Sparse sorted `std::vector<std::pair<ActorId, uint64_t>>` omitting zero counters (`actor_id >= 1`, `counter >= 1`). Bounded by `max_actors`. Binary form: `count u32 LE` + `count * (actor_id u64 LE, counter u64 LE)` with strict ascending `actor_id` validation.

Partial order: `a <= b` iff every `(id, c)` in `a` exists in `b` with `c <= b[id]`; `a < b` iff `a <= b && a != b`; `a || b` iff `!(a <= b) && !(b <= a)`.

### 3.2 `IntervalTreeClock` (ITC, Almeida, Shoker, Baquero 2008)
Flat index-based binary trees `(Id, Event)` with child `Event` values stored as relative offsets above their parent's `val` (every root-to-leaf sum fits in `uint64_t`). Canonical `Norm` is enforced after every mutation and verified during iterative, non-recursive decoding:
- `Id`: `Split(0,0) -> 0`, `Split(1,1) -> 1`.
- `Event`: `Split(n, Leaf(m), Leaf(m)) -> Leaf(n + m)`; `Split(n, l, r) -> Split(n + min(l.val, r.val), sink(l, m), sink(r, m))`.
- `Peek` returns `(Id::0, event)` (zero `Id` consumed).
- `Join` detects overlapping `Id` intervals explicitly (`kOverlappingIds`).
- `Event` computes `Fill`; if unchanged, applies `Grow` minimizing lexicographic `(splits, depth)`.
- Canonical binary form: version byte `0x01`, pre-order `Id` tree (`0/1/2`), pre-order `Event` tree (`0/1` + canonical ULEB128 offsets, `<= 10` bytes, no overlong encoding).

### 3.3 Consistent Cut Definition
Given event set $E$ and subset $C \subseteq E$:
1. No duplicate or unknown IDs in $C$ (and no duplicate IDs in $E$).
2. **Causal-edge closure:** $\forall e \in C, \forall p \in e.\text{causal\_deps}: p \in C$.
3. **Program-order closure:** $\forall e \in C, \forall e' \in E: (e'.\text{actor\_id} = e.\text{actor\_id} \land e'.\text{seq\_in\_actor} < e.\text{seq\_in\_actor}) \implies e' \in C$.
4. **Clock happens-before closure:** $\forall e \in C, \forall e' \in E$ sharing the same non-empty clock tag: $e'.\text{clock} < e.\text{clock} \implies e' \in C$.

Tri-state outcome:
- `kConsistent`: rules 1–4 hold, zero gaps in $C$, every actor in $C$ starts cleanly at `seq = 1` with no missing prefix, and no `kDiscontinuityGap` exists anywhere in $E$.
- `kConsistentWithGap`: rules 1–4 hold over recorded events, but a gap exists in $C$, an actor in $C$ lacks its leading prefix, or an unscoped gap exists in $E$ that could conceal an unobserved causal edge into $C$.
- `kInconsistent`: rules 1–4 violated (including any missing `causal_dep`).

---

## 4. Lock-Free Per-Thread Recording Core

- Each thread lazily registers a `std::shared_ptr<ProducerRing>` (power-of-2 capacity, explicit `alignas(64)` cache-line separation, preallocated 512-byte inline slots) keyed by monotonic `recorder_id_` (zero `Recorder*` back-pointer).
- Hot path performs **zero heap allocations** and acquires **zero global mutexes**.
- `BackpressurePolicy`:
  - `kBlock`: brief spin, then `block_epoch_.wait(e, acquire)` with `e` read before re-checking full/`stop_requested_`/`accepting_`/`consumer_failed_`. `block_epoch_` increments before every `notify_all()` to prevent lost wakeups.
  - `kDropWithMarker`: wait-free drop into producer-local gap counters and a Boehm C++20 UB-free atomic seqlock mailbox with `snap_head` ordering gate. Emits `kDiscontinuityGap` on the next pushed slot or via quiescent seqlock drain on idle `Flush()`, thread retirement, or `Stop()`.
  - `kFlushAsync`: edge-triggered non-blocking wake of the background consumer at `high_watermark_percent`; overflows behave identically to `kDropWithMarker` (never silently drop).
- Conservation invariant per actor: `delivered_non_gap + sum(gap.dropped_count) == produced`.
- Multi-thread emission order is consumer drain order (never fabricated wall-clock total order).
- **Platform verification note:** ThreadSanitizer (TSan) is configured for Linux CI (`linux-clang-tsan`) and is not available locally on Windows LLVM 21.
