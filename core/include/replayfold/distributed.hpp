/**
 * @file distributed.hpp
 * @brief Distributed causal context, HLC helpers, 32-byte binary wire header, and W3C codec.
 *
 * All encoders/decoders are zero-allocation, zero-UB, and endian-independent.
 *
 * Information-theoretic note on the compact 32-byte wire header:
 * A full 128-bit `trace_id` (16 B) + 64-bit `origin_node_id` (8 B) + 64-bit
 * `origin_event_id` (8 B) already fills 32 bytes with zero room for magic,
 * version, flags, HLC, or checksum. Therefore the 32-byte binary header encodes:
 *   - `[0]`     magic `0x52` (`'R'`)
 *   - `[1]`     `(version << 4) | (flags & 0x0F)` (version = 1)
 *   - `[2..3]`  low 16 bits of Castagnoli CRC32C (LE) over bytes `[0..1, 4..31]`
 *   - `[4..11]` `trace_id_lo` (LE; encoder rejects `trace_id_hi != 0`)
 *   - `[12..15]` `origin_node_id` (LE u32; encoder rejects values `> UINT32_MAX`)
 *   - `[16..23]` `origin_event_id` (LE u64)
 *   - `[24..31]` `hlc_packed` (LE u64: 52-bit microseconds | 12-bit logical)
 *
 * Use the W3C `traceparent` + `tracestate` codec whenever full 128-bit
 * `trace_id` or 64-bit `origin_node_id` fidelity is required.
 */
#pragma once

#include "replayfold/cpg_format.hpp"
#include "replayfold/types.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace replayfold {

inline constexpr std::size_t kWireHeader32Bytes = 32U;
inline constexpr std::uint8_t kWireHeader32Magic = 0x52U;
inline constexpr std::uint8_t kWireHeader32Version = 1U;
inline constexpr std::uint8_t kTraceCtxFlagSampled = 0x01U;
inline constexpr std::uint8_t kTraceCtxFlagHasHlc = 0x02U;
inline constexpr std::uint8_t kTraceCtxFlagRetransmit = 0x04U;
inline constexpr std::uint8_t kTraceCtxKnownFlags = 0x07U;

inline constexpr std::uint64_t kHlcLogicalBits = 12U;
inline constexpr std::uint64_t kHlcLogicalMask = (1ULL << kHlcLogicalBits) - 1ULL;
inline constexpr std::uint64_t kHlcMaxUs = (1ULL << (64U - kHlcLogicalBits)) - 1ULL;

inline constexpr std::size_t kW3cTraceparentLen = 55U;
inline constexpr std::size_t kW3cTracestateMaxBytes = 512U;
inline constexpr std::size_t kTraceContextEntryBytes = 56U;

/** @brief In-memory distributed causal propagation context. */
struct TraceContext {
  std::uint64_t trace_id_hi = 0ULL;
  std::uint64_t trace_id_lo = 0ULL;
  std::uint64_t origin_node_id = 0ULL;
  std::uint64_t origin_event_id = 0ULL;
  std::uint64_t hlc_ns = 0ULL;
  std::uint16_t hlc_logical = 0U;
  std::uint32_t flags = kTraceCtxFlagSampled;

  bool operator==(const TraceContext&) const noexcept = default;
};

/** @brief Optional RFTB chunk `0x0005` row binding a local `event_id` to a `TraceContext`. */
struct CpgTraceContextEntry {
  EventId event_id = 0ULL;
  TraceContext ctx{};

  bool operator==(const CpgTraceContextEntry&) const noexcept = default;
};

/** @brief Packs `(hlc_ns / 1000, logical)` into `(us << 12) | logical`; false on overflow. */
bool PackHlc64(std::uint64_t hlc_ns, std::uint16_t hlc_logical, std::uint64_t& out) noexcept;
/** @brief Unpacks `(us << 12) | logical` into `(hlc_ns, hlc_logical)`. */
void UnpackHlc64(std::uint64_t packed, std::uint64_t& out_hlc_ns,
                 std::uint16_t& out_logical) noexcept;

/**
 * @brief Advances a Hybrid Logical Clock `(local_ns, local_logical)` monotonically.
 *
 * Incorporates `wall_ns` and optional remote `(remote_ns, remote_logical)`.
 * Saturates `logical` at `kHlcLogicalMask` if all 4096 ticks in one microsecond are consumed.
 */
void AdvanceHlc(std::uint64_t wall_ns, std::uint64_t& local_ns, std::uint16_t& local_logical,
                bool has_remote = false, std::uint64_t remote_ns = 0ULL,
                std::uint16_t remote_logical = 0U) noexcept;

/** @brief Encodes `ctx` into a 32-byte little-endian checksummed wire header (zero alloc). */
Verdict EncodeWireHeader32(const TraceContext& ctx, std::span<std::uint8_t, 32> out,
                           Diagnostic& error) noexcept;
/** @brief Decodes and checksum-validates a 32-byte wire header (zero alloc, zero UB). */
Verdict DecodeWireHeader32(std::span<const std::uint8_t, 32> bytes, TraceContext& out,
                           Diagnostic& error) noexcept;

/**
 * @brief Formats `ctx` as W3C `traceparent` (55 bytes) and ReplayFold `tracestate` entry.
 *
 * Caller provides output buffers (`tp_out.size() >= 56` for NUL termination if desired, or `>= 55`
 * for exact length written via `tp_len`). Rejects all-zero `trace_id` and `origin_event_id == 0`
 * symmetrically with `ParseW3cTraceHeaders`. Zero heap allocations.
 */
Verdict FormatW3cTraceHeaders(const TraceContext& ctx, char* tp_buf, std::size_t tp_cap,
                              std::size_t* tp_len, char* ts_buf, std::size_t ts_cap,
                              std::size_t* ts_len, Diagnostic& error) noexcept;

/**
 * @brief Strictly parses W3C `traceparent` (version `00`) and optional `tracestate` (`rf=v1.*`).
 *
 * Rejects uppercase hex, all-zero trace/parent IDs, malformed lengths, and control bytes.
 * If `tracestate` contains a single valid `rf=v1.<node>.<event>.<hlc>` vendor entry (with
 * non-zero `event`), restores full 64-bit `origin_node_id`, 64-bit `origin_event_id`, and 64-bit
 * packed HLC. Rejects duplicate `rf=v1.` entries and `origin_event_id == 0`.
 */
Verdict ParseW3cTraceHeaders(std::string_view traceparent, std::string_view tracestate,
                             TraceContext& out, Diagnostic& error) noexcept;

/** @brief Encodes `entries` into fixed 56-byte rows for optional RFTB chunk `0x0005`. */
Verdict EncodeTraceContextTable(std::span<const CpgTraceContextEntry> entries,
                                std::vector<std::uint8_t>& out, Diagnostic& error);
/** @brief Decodes optional RFTB chunk `0x0005` rows with strict bounds and duplicate checks. */
Verdict DecodeTraceContextTable(std::span<const std::uint8_t> payload, std::uint32_t record_count,
                                std::size_t max_entries, std::vector<CpgTraceContextEntry>& out,
                                Diagnostic& error);

}  // namespace replayfold
