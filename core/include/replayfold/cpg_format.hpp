/**
 * @file cpg_format.hpp
 * @brief Portable little-endian RFTB v1 binary Causal Provenance Graph (CPG) codec and DAG
 * validator.
 *
 * Decoders guarantee zero undefined behavior on untrusted or truncated input bytes and enforce
 * all `CpgLimits` bounds before allocating. `CpgStreamWriter` and `CpgStreamReader` are
 * single-threaded objects; synchronize external access if shared across threads.
 */
#pragma once

#include "replayfold/causal_clock.hpp"
#include "replayfold/types.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <istream>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace replayfold {

inline constexpr std::array<std::uint8_t, 4> kRftbMagic = {'R', 'F', 'T', 'B'};
inline constexpr std::array<std::uint8_t, 4> kRftbEofMagic = {'R', 'F', 'T', 'E'};

inline constexpr std::uint16_t kRftbFormatMajor = 1U;
inline constexpr std::uint16_t kRftbFormatMinor = 0U;
inline constexpr std::uint16_t kRftbSchemaMajor = 1U;
inline constexpr std::uint16_t kRftbSchemaMinor = 0U;

inline constexpr std::size_t kRftbHeaderBytes = 64U;
inline constexpr std::size_t kRftbChunkHeaderBytes = 16U;
inline constexpr std::size_t kRftbChunkCrcBytes = 4U;
inline constexpr std::size_t kRftbTrailerBytes = 64U;
inline constexpr std::size_t kRftbTrailerPayloadBytes = 44U;
inline constexpr std::size_t kRftbIndexEntryBytes = 40U;
inline constexpr std::size_t kRftbEventLenPrefixBytes = 4U;
inline constexpr std::size_t kRftbEventFixedBodyBytes = 48U;
inline constexpr std::size_t kRftbGapBlockBytes = 32U;

inline constexpr std::uint16_t kRftbChecksumCrc32c = 1U;
inline constexpr std::uint16_t kRftbCompressionNone = 0U;

inline constexpr std::uint32_t kRftbMandatoryFeatureMask = 0x0000FFFFU;
inline constexpr std::uint32_t kRftbOptionalFeatureMask = 0xFFFF0000U;
inline constexpr std::uint32_t kRftbFeatVectorClock = 0x00000001U;
inline constexpr std::uint32_t kRftbFeatIntervalTreeClock = 0x00000002U;
inline constexpr std::uint32_t kRftbKnownMandatoryFeatures =
    kRftbFeatVectorClock | kRftbFeatIntervalTreeClock;
inline constexpr std::uint32_t kRftbOptHasChunkIndex = 0x00010000U;
inline constexpr std::uint32_t kRftbOptHasStateSnapshots = 0x00020000U;
inline constexpr std::uint32_t kRftbOptHasMetadataChunks = 0x00040000U;

inline constexpr std::uint16_t kRftbChunkFlagOptional = 0x0001U;

inline constexpr std::uint8_t kCpgFlagHasStateSnapshot = 0x01U;
inline constexpr std::uint8_t kCpgFlagInputTruncated = 0x02U;
inline constexpr std::uint8_t kCpgFlagOutputTruncated = 0x04U;
inline constexpr std::uint8_t kCpgFlagSnapshotTruncated = 0x08U;
inline constexpr std::uint8_t kCpgKnownEventFlags =
    kCpgFlagHasStateSnapshot | kCpgFlagInputTruncated | kCpgFlagOutputTruncated |
    kCpgFlagSnapshotTruncated;

enum class CpgChunkType : std::uint16_t {
  kEvents = 0x0001U,
  kActorTable = 0x0002U,
  kMetadata = 0x0003U,
  kChunkIndex = 0x0004U,
  kTraceContextTable = 0x0005U,
  kEofTrailer = 0xFFFFU,
};

enum class CpgEventKind : std::uint8_t {
  kOp = 1U,
  kSpawn = 2U,
  kJoin = 3U,
  kSyncSend = 4U,
  kSyncRecv = 5U,
  kCheckpoint = 6U,
  kDiscontinuityGap = 7U,
  kThreadExit = 8U,
  kMetadata = 9U,
  kSend = 10U,
  kRecv = 11U,
  kTrigger = 12U,
};

enum class ClockTag : std::uint8_t {
  kNone = 0U,
  kVectorClock = 1U,
  kIntervalTreeClock = 2U,
};

enum class DropReason : std::uint8_t {
  kNone = 0U,
  kRingFull = 1U,
  kPayloadOversize = 2U,
  kMixed = 3U,
  kShutdownFlush = 4U,
  kConsumerError = 5U,
  kWindowWrapped = 6U,
};

enum class CpgEofStatus : std::uint8_t {
  kNone,
  kEofComplete,
  kEofTruncatedCleanBoundary,
  kEofTruncatedMidRecord,
  kEofError,
};

enum class CpgReadStatus : std::uint8_t {
  kEvent,
  kChunk,
  kEndOfFile,
  kError,
};

std::string_view ToString(CpgEventKind kind) noexcept;
std::string_view ToString(ClockTag tag) noexcept;
std::string_view ToString(DropReason reason) noexcept;
std::string_view ToString(CpgEofStatus status) noexcept;

struct CpgLimits {
  std::uint64_t max_file_bytes = 512ULL * 1024ULL * 1024ULL;
  std::size_t max_header_bytes = 1024U;
  std::size_t max_chunk_bytes = 16ULL * 1024ULL * 1024ULL;
  std::size_t max_payload_bytes = (16ULL * 1024ULL * 1024ULL) - 20ULL;
  std::size_t max_record_bytes = 1ULL * 1024ULL * 1024ULL;
  std::size_t max_events = 1000000U;
  std::size_t max_deps = 64U;
  std::size_t max_actors = 4096U;
  std::size_t max_op_bytes = 256U;
  std::size_t max_clock_bytes = 64ULL * 1024ULL;
  std::size_t max_input_bytes = 64ULL * 1024ULL;
  std::size_t max_output_bytes = 64ULL * 1024ULL;
  std::size_t max_snapshot_bytes = 256ULL * 1024ULL;
  std::size_t max_label_bytes = 256U;
  std::size_t max_metadata_key_bytes = 128U;
  std::size_t max_metadata_val_bytes = 16ULL * 1024ULL;
  std::size_t max_metadata_entries = 4096U;
  std::size_t max_index_entries = 65536U;
  ItcLimits itc_limits{};
};

struct CpgFileHeader {
  std::uint16_t format_major = kRftbFormatMajor;
  std::uint16_t format_minor = kRftbFormatMinor;
  std::uint16_t schema_major = kRftbSchemaMajor;
  std::uint16_t schema_minor = kRftbSchemaMinor;
  std::uint16_t header_len = static_cast<std::uint16_t>(kRftbHeaderBytes);
  std::uint16_t reserved0 = 0U;
  std::uint32_t feature_flags = 0U;
  std::uint16_t checksum_algo = kRftbChecksumCrc32c;
  std::uint16_t compression_algo = kRftbCompressionNone;
  std::uint64_t trace_id = 0U;
  std::uint64_t seed = 0U;
  std::uint64_t created_unix_ns = 0U;
  std::uint32_t max_chunk_hint = 256U * 1024U;
};

struct CpgChunkHeader {
  std::uint16_t chunk_type = 0U;
  std::uint16_t chunk_flags = 0U;
  std::uint32_t payload_len = 0U;
  std::uint32_t record_count = 0U;
  std::uint32_t reserved = 0U;
};

struct CpgGapMetadata {
  std::uint64_t dropped_count = 0U;
  std::uint64_t first_dropped_seq = 0U;
  std::uint64_t last_dropped_seq = 0U;
  DropReason drop_reason = DropReason::kNone;

  bool operator==(const CpgGapMetadata&) const = default;
};

struct CpgEvent {
  EventId event_id = 0U;
  ActorId actor_id = 0U;
  std::uint64_t seq_in_actor = 0U;
  CpgEventKind kind = CpgEventKind::kOp;
  std::uint8_t event_flags = 0U;
  ClockTag clock_tag = ClockTag::kNone;
  std::optional<CpgGapMetadata> gap;
  std::vector<EventId> causal_deps;
  std::vector<std::uint8_t> clock_bytes;
  std::string op_descriptor;
  std::vector<std::uint8_t> input_bytes;
  std::vector<std::uint8_t> output_bytes;
  std::vector<std::uint8_t> state_snapshot_bytes;

  bool operator==(const CpgEvent&) const = default;
};

struct CpgActorEntry {
  ActorId actor_id = 0U;
  std::string label;
};

struct CpgMetadataEntry {
  std::string key;
  std::vector<std::uint8_t> value;
};

struct CpgChunkIndexEntry {
  std::uint64_t chunk_offset = 0U;
  std::uint32_t payload_len = 0U;
  std::uint32_t record_count = 0U;
  std::uint16_t chunk_type = 0U;
  std::uint16_t chunk_flags = 0U;
  EventId first_event_id = 0U;
  EventId last_event_id = 0U;
};

struct CpgEofTrailer {
  std::uint64_t total_events = 0U;
  std::uint64_t total_gap_events = 0U;
  std::uint64_t total_chunks = 0U;
  std::uint64_t index_chunk_offset = 0U;
  std::uint64_t trailer_offset = 0U;
};

struct CpgStreamSummary {
  std::uint64_t bytes_read = 0U;
  std::uint64_t total_chunks = 0U;
  std::uint64_t event_chunks = 0U;
  std::uint64_t unknown_optional_chunks_skipped = 0U;
  std::uint64_t total_events = 0U;
  std::uint64_t total_gap_events = 0U;
  std::uint64_t total_dropped_events = 0U;
  std::uint64_t unique_actors = 0U;
  CpgEofStatus eof_status = CpgEofStatus::kNone;
};

struct CpgDagValidationResult {
  Verdict verdict = Verdict::kClean;
  Diagnostic error;
  std::size_t node_count = 0U;
  std::size_t edge_count = 0U;
  bool has_gaps = false;
  bool missing_dep_with_trace_gap = false;
};

// Pure portable Castagnoli CRC32C (reflected polynomial 0x82F63B78U).
// CpgUpdateCrc32c takes and returns the finalized rolling CRC (seed with 0U).
std::uint32_t CpgUpdateCrc32c(std::uint32_t crc, std::span<const std::uint8_t> data) noexcept;
std::uint32_t CpgComputeCrc32c(std::span<const std::uint8_t> data) noexcept;

// Low-level zero-UB header and record codecs.
// EncodeCpgEventRecord/DecodeCpgEventRecord operate on record_body without the
// 4-byte record_len chunk prefix (CpgStreamWriter/Reader handle framing).
Verdict EncodeCpgFileHeader(const CpgFileHeader& header, std::array<std::uint8_t, 64>& out,
                            Diagnostic& error);
Verdict DecodeCpgFileHeader(std::span<const std::uint8_t> bytes, CpgFileHeader& out,
                            const CpgLimits& limits, Diagnostic& error);

Verdict EncodeCpgEventRecord(const CpgEvent& event, std::uint32_t feature_flags,
                             const CpgLimits& limits, std::vector<std::uint8_t>& out,
                             Diagnostic& error);
Verdict DecodeCpgEventRecord(std::span<const std::uint8_t> record_body, std::uint32_t feature_flags,
                             const CpgLimits& limits, CpgEvent& out, Diagnostic& error);

// Encodes a complete framed chunk (16-byte header + payload + 4-byte CRC32C).
Verdict EncodeCpgChunk(std::uint16_t chunk_type, std::uint16_t chunk_flags,
                       std::uint32_t record_count, std::span<const std::uint8_t> payload,
                       const CpgLimits& limits, std::vector<std::uint8_t>& out, Diagnostic& error);

struct CpgWriterOptions {
  CpgFileHeader header{};
  CpgLimits limits{};
  std::size_t max_chunk_events = 256U;
  std::size_t max_chunk_bytes = 256ULL * 1024ULL;
  bool write_index = true;
  bool force_overwrite = false;
};

/**
 * @brief Streaming writer for CRC32C-framed RFTB v1 files or custom sink callbacks.
 *
 * Non-copyable and single-threaded; call `Finalize()` before destruction to flush pending chunks
 * and emit the mandatory `kEofTrailer`.
 */
class CpgStreamWriter {
public:
  using WriteCallback =
      std::function<Verdict(std::span<const std::uint8_t> bytes, Diagnostic& error)>;
  using FlushCallback = std::function<Verdict(bool sync_storage, Diagnostic& error)>;

  CpgStreamWriter();
  ~CpgStreamWriter();

  CpgStreamWriter(const CpgStreamWriter&) = delete;
  CpgStreamWriter& operator=(const CpgStreamWriter&) = delete;

  Verdict OpenFile(const std::filesystem::path& path, const CpgWriterOptions& options,
                   Diagnostic& error);
  Verdict OpenCallback(WriteCallback write_cb, FlushCallback flush_cb,
                       const CpgWriterOptions& options, Diagnostic& error);

  Verdict WriteActorEntry(const CpgActorEntry& entry, Diagnostic& error);
  Verdict WriteMetadataEntry(const CpgMetadataEntry& entry, Diagnostic& error);
  Verdict WriteEvent(const CpgEvent& event, Diagnostic& error);

  // Writes an arbitrary chunk (used for forward-compatibility tests and extensions).
  Verdict WriteRawChunk(std::uint16_t chunk_type, std::uint16_t chunk_flags,
                        std::uint32_t record_count, std::span<const std::uint8_t> payload,
                        Diagnostic& error);

  Verdict FlushPending(bool sync_storage, Diagnostic& error);
  Verdict Finalize(bool sync_storage, Diagnostic& error);

  bool IsOpen() const noexcept;
  std::uint64_t TotalEvents() const noexcept;
  std::uint64_t TotalGapEvents() const noexcept;
  std::uint64_t TotalChunks() const noexcept;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

/**
 * @brief Streaming zero-UB reader for RFTB v1 files and borrowed `std::istream` sources.
 *
 * Non-copyable and single-threaded. `NextEvent()` and `NextChunk()` cannot be interleaved.
 */
class CpgStreamReader {
public:
  CpgStreamReader();
  ~CpgStreamReader();

  CpgStreamReader(const CpgStreamReader&) = delete;
  CpgStreamReader& operator=(const CpgStreamReader&) = delete;

  // validate_unique_ids enforces unique event_id and monotonic per-actor seq
  // across the whole stream (bounded by limits.max_events and limits.max_actors).
  Verdict OpenFile(const std::filesystem::path& path, const CpgLimits& limits = {},
                   bool validate_unique_ids = true, Diagnostic* error = nullptr);
  // Borrows stream for the lifetime of this reader (caller owns stream).
  Verdict OpenStream(std::istream& stream, const CpgLimits& limits = {},
                     bool validate_unique_ids = true, Diagnostic* error = nullptr);

  // Streams the next validated CPG event across chunks. Unknown kOptional
  // chunks are CRC-verified and skipped transparently.
  Verdict NextEvent(CpgEvent& out, CpgReadStatus& status, Diagnostic& error);

  // Low-level chunk streaming (verifies CRC32C; skips unknown kOptional payload
  // with empty out_payload). Cannot be interleaved after NextEvent().
  Verdict NextChunk(CpgChunkHeader& out_header, std::vector<std::uint8_t>& out_payload,
                    CpgReadStatus& status, Diagnostic& error);

  const CpgFileHeader& Header() const noexcept;
  const CpgStreamSummary& Summary() const noexcept;
  const std::vector<CpgActorEntry>& Actors() const noexcept;
  const std::vector<CpgMetadataEntry>& Metadata() const noexcept;
  const std::vector<CpgChunkIndexEntry>& ChunkIndex() const noexcept;
  const std::optional<CpgEofTrailer>& Trailer() const noexcept;
  CpgEofStatus EofStatus() const noexcept;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

/**
 * @brief Two-pass full-trace DAG validator (tolerant of cross-thread drain order).
 *
 * Verifies ID uniqueness, missing causal deps, iterative Kahn acyclicity, clock-edge
 * monotonicity, and per-actor sequence/gap contiguity within `limits`.
 */
CpgDagValidationResult ValidateCpgDag(std::span<const CpgEvent> events,
                                      const CpgLimits& limits = {});

/** @brief Convenience wrapper adapting `CpgEvent` records into `IsConsistentCut`. */
CutCheckResult CheckConsistentCut(std::span<const CpgEvent> events,
                                  std::span<const EventId> cut_ids,
                                  const ItcLimits& itc_limits = {});

}  // namespace replayfold
