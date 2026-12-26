/**
 * @file recorder.hpp
 * @brief Multi-producer, single-consumer lock-free causal trace recorder.
 *
 * Producers write to per-thread bounded SPSC rings with zero heap allocations and zero global
 * mutexes on the hot path after one-time thread registration. Drops emit explicit
 * `kDiscontinuityGap` markers so downstream proofs never silently claim completeness.
 */
#pragma once

#include "replayfold/cpg_format.hpp"
#include "replayfold/types.hpp"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

namespace replayfold {

inline constexpr std::size_t kRecorderMaxInlineDeps = 8U;
inline constexpr std::size_t kRecorderMaxInlineBytes = 384U;

enum class BackpressurePolicy : std::uint8_t {
  kBlock,
  kDropWithMarker,
  kFlushAsync,
};

enum class OversizePolicy : std::uint8_t {
  kDropWithMarker,
  kTruncateWithFlag,
};

enum class RecordStatus : std::uint8_t {
  kOk,
  kDroppedRingFull,
  kDroppedOversize,
  kStopped,
  kConsumerError,
  kInvalidInput,
};

std::string_view ToString(BackpressurePolicy policy) noexcept;
std::string_view ToString(OversizePolicy policy) noexcept;
std::string_view ToString(RecordStatus status) noexcept;

struct RecorderConfig {
  std::size_t ring_capacity = 4096U;  // Power of 2, >= 2, <= 1048576
  std::size_t high_watermark_percent = 50U;
  BackpressurePolicy backpressure = BackpressurePolicy::kDropWithMarker;
  OversizePolicy oversize = OversizePolicy::kDropWithMarker;
  std::uint32_t flush_interval_ms = 10U;
  std::size_t max_chunk_events = 256U;
  std::size_t max_chunk_bytes = 256ULL * 1024ULL;
  std::uint64_t trace_id = 1U;
  std::uint64_t seed = 0U;
  std::uint32_t feature_flags = 0U;
  bool write_index = true;
  bool force_overwrite = false;
  CpgLimits cpg_limits{};
  std::uint64_t id_block_size = 4096U;
  std::size_t drain_batch_size = 64U;
};

struct RecorderStats {
  std::uint64_t produced = 0U;
  std::uint64_t delivered_events = 0U;      // Total emitted events (non-gap + gap)
  std::uint64_t delivered_gap_events = 0U;  // Subset that are kDiscontinuityGap
  std::uint64_t dropped_events = 0U;
  std::uint64_t dropped_ring_full = 0U;
  std::uint64_t dropped_oversize = 0U;
  std::uint64_t consumer_io_errors = 0U;
  std::uint64_t chunks_written = 0U;
  std::uint64_t registered_threads = 0U;
  std::uint64_t active_threads = 0U;
};

/**
 * @brief Consumer-side sink interface (invoked exclusively from the background drain thread).
 *
 * Implementations do not need to be re-entrant across producer threads, but must outlive the
 * `Recorder` (guaranteed via `std::shared_ptr<CpgSink>`).
 */
class CpgSink {
public:
  virtual ~CpgSink() = default;

  virtual Verdict Write(std::span<const std::uint8_t> bytes, Diagnostic& error) = 0;
  virtual Verdict Flush(bool sync_storage, Diagnostic& error) = 0;
  virtual Verdict Close(Diagnostic& /*error*/) {
    return Verdict::kClean;
  }
};

struct EventInput {
  CpgEventKind kind = CpgEventKind::kOp;
  ClockTag clock_tag = ClockTag::kNone;
  std::span<const EventId> causal_deps{};
  std::span<const std::uint8_t> clock_bytes{};
  std::string_view op_descriptor{};
  std::span<const std::uint8_t> input_bytes{};
  std::span<const std::uint8_t> output_bytes{};
  std::span<const std::uint8_t> state_snapshot_bytes{};
  bool has_state_snapshot = false;
};

/**
 * @brief Multi-producer, single-consumer causal trace recorder writing RFTB v1 streams.
 *
 * Thread safety: `Record`, `RecordOp`, `CurrentActorId`, `Flush`, `Stop`, `Stats`, `LastError`,
 * and `IsRunning` are safe to call concurrently from multiple threads. Call `Stop()` to obtain
 * final flush/close errors; the destructor also performs idempotent shutdown.
 */
class Recorder {
public:
  static Verdict OpenFile(const std::filesystem::path& path, const RecorderConfig& config,
                          std::unique_ptr<Recorder>& out, Diagnostic& error);
  static Verdict OpenSink(std::shared_ptr<CpgSink> sink, const RecorderConfig& config,
                          std::unique_ptr<Recorder>& out, Diagnostic& error);

  ~Recorder();

  Recorder(const Recorder&) = delete;
  Recorder& operator=(const Recorder&) = delete;

  // Hot path: zero heap allocations, zero global mutexes after one-time thread
  // registration. Caller-supplied kDiscontinuityGap is rejected (kInvalidInput).
  // Clock byte content is decoded on the consumer thread (not the hot path).
  RecordStatus Record(const EventInput& input, EventId* out_event_id = nullptr);
  RecordStatus RecordOp(std::string_view op_descriptor, std::span<const std::uint8_t> input = {},
                        std::span<const std::uint8_t> output = {}, EventId* out_event_id = nullptr);

  // Returns the monotonic actor_id assigned to the calling thread, registering
  // it if needed (returns 0 if the recorder has already stopped).
  ActorId CurrentActorId() const;

  // Drains all currently queued events and quiescent seqlock gap markers, then
  // flushes the underlying RFTB writer and sink.
  Verdict Flush(bool sync_storage, Diagnostic& error);

  /**
   * @brief Queues an optional RFTB chunk (e.g. `kTraceContextTable`) flushed before EOF trailer.
   *
   * Never touched by `Record()`/`RecordOp()` hot paths; written on the consumer thread before
   * `Finalize()` inside `Stop()`.
   */
  Verdict QueueOptionalChunk(std::uint16_t chunk_type, std::uint32_t record_count,
                             std::vector<std::uint8_t> payload, Diagnostic& error);

  // Idempotent graceful shutdown: stops accepting new records, wakes all kBlock
  // producers, drains every ring (including retired threads) and pending gaps,
  // writes optional chunk index + mandatory kEofTrailer, flushes/closes sink,
  // and joins the background consumer thread.
  Verdict Stop(Diagnostic& error);

  RecorderStats Stats() const noexcept;
  Verdict LastError(Diagnostic& out_error) const;
  bool IsRunning() const noexcept;

private:
  struct Impl;
  explicit Recorder(std::unique_ptr<Impl> impl);

  std::unique_ptr<Impl> impl_;
};

}  // namespace replayfold
