/**
 * @file flight_recorder.hpp
 * @brief Bounded circular 24/7 Flight-Recorder window, latency tracker, and trigger dumper.
 *
 * Keeps only the most recent causal window in RAM (`window_events` / `window_bytes`) with zero
 * steady-state disk writes. Whenever rolling eviction drops earlier events, `FreezeToRftb()`
 * writes an unforgeable leading `kDiscontinuityGap` event (`DropReason::kWindowWrapped`) plus
 * `window_wrapped="1"` metadata so monitors, formal exporters, and `.rfbundle` verifiers honestly
 * report `INCONCLUSIVE_DUE_TO_GAP` instead of falsely certifying history-dependent properties.
 *
 * Thread safety: single-owner collector object (drained by `replayfold-agent` off-path; producers
 * never block on this object).
 */
#pragma once

#include "replayfold/cpg_format.hpp"
#include "replayfold/distributed.hpp"
#include "replayfold/shm_ring.hpp"
#include "replayfold/types.hpp"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

namespace replayfold {

inline constexpr std::size_t kDefaultFlightWindowEvents = 8192U;
inline constexpr std::uint64_t kDefaultFlightWindowBytes = 16ULL * 1024ULL * 1024ULL;
inline constexpr std::size_t kMaxSendTimestampCacheEntries = 65536U;

/** @brief Human-readable trigger reason label matching `ShmTriggerReason` codes `1..4`. */
std::string_view TriggerReasonToString(ShmTriggerReason reason) noexcept;

struct FlightRecorderConfig {
  std::size_t window_events = kDefaultFlightWindowEvents;
  std::uint64_t window_bytes = kDefaultFlightWindowBytes;
  std::size_t post_trigger_events = 0U;
  std::uint64_t trigger_latency_us = 0ULL;  // 0 = disabled
};

struct FlightTriggerInfo {
  ShmTriggerReason reason = ShmTriggerReason::kNone;
  EventId trigger_event_id = 0ULL;
  std::uint64_t observed_latency_us = 0ULL;
  std::uint64_t threshold_latency_us = 0ULL;
  std::string detail;
};

struct FlightDumpSummary {
  bool window_wrapped = false;
  std::uint64_t evicted_events = 0ULL;
  std::uint64_t evicted_bytes = 0ULL;
  std::uint64_t dumped_events = 0ULL;
  std::uint64_t dumped_trace_contexts = 0ULL;
  FlightTriggerInfo trigger;
};

/**
 * @brief Bounded circular buffer retaining the latest causal suffix in memory.
 */
class FlightRecorderWindow {
public:
  explicit FlightRecorderWindow(const FlightRecorderConfig& config = {});

  /**
   * @brief Appends `ev` (and optional `trace_ctx`), evicting oldest entries when over budget.
   * @return Estimated byte size stored for this entry.
   */
  std::uint64_t Push(const CpgEvent& ev, const std::optional<TraceContext>& trace_ctx = {});

  /** @brief Returns true once at least one event has been evicted from the rolling window. */
  [[nodiscard]] bool WindowWrapped() const noexcept {
    return window_wrapped_;
  }
  [[nodiscard]] std::uint64_t EvictedEvents() const noexcept {
    return evicted_events_;
  }
  [[nodiscard]] std::uint64_t EvictedBytes() const noexcept {
    return evicted_bytes_;
  }
  [[nodiscard]] std::size_t RetainedEvents() const noexcept {
    return entries_.size();
  }
  [[nodiscard]] std::uint64_t RetainedBytes() const noexcept {
    return retained_bytes_;
  }

  /**
   * @brief Atomically serializes the current rolling window into an `RFTB` v1 trace file.
   *
   * When `window_wrapped_` is true, emits a leading `kDiscontinuityGap` record with
   * `DropReason::kWindowWrapped` and `op_descriptor = "window_wrapped"`, plus metadata keys
   * `window_wrapped="1"` and `evicted_events="<N>"`.
   */
  Verdict FreezeToRftb(const std::filesystem::path& out_path, std::uint64_t trace_id,
                       std::string_view service_name, const FlightTriggerInfo& trigger,
                       bool force_overwrite, FlightDumpSummary& out_summary,
                       Diagnostic& error) const;

  static std::uint64_t EstimateEventBytes(const CpgEvent& ev,
                                          const std::optional<TraceContext>& ctx) noexcept;

private:
  struct Entry {
    CpgEvent event;
    std::optional<TraceContext> trace_ctx;
    std::uint64_t approx_bytes = 0ULL;
  };

  FlightRecorderConfig config_;
  std::deque<Entry> entries_;
  std::uint64_t retained_bytes_ = 0ULL;
  std::uint64_t evicted_events_ = 0ULL;
  std::uint64_t evicted_bytes_ = 0ULL;
  bool window_wrapped_ = false;
};

/**
 * @brief Bounded `SEND -> RECV` hop latency tracker using HLC timestamps from `TraceContext`.
 */
class HopLatencyTracker {
public:
  explicit HopLatencyTracker(std::size_t max_entries = kMaxSendTimestampCacheEntries) noexcept;

  /**
   * @brief Records a `kSend` HLC timestamp or returns hop latency in microseconds on `kRecv`.
   * @return Latency in microseconds when a matching send timestamp exists and `recv_ns >= send_ns`.
   */
  std::optional<std::uint64_t> Observe(const CpgEvent& ev,
                                       const std::optional<TraceContext>& trace_ctx);

private:
  struct SendKey {
    std::uint64_t trace_id_hi = 0ULL;
    std::uint64_t trace_id_lo = 0ULL;
    std::uint64_t origin_node_id = 0ULL;
    std::uint64_t origin_event_id = 0ULL;

    bool operator==(const SendKey&) const = default;
  };

  struct SendKeyHash {
    std::size_t operator()(const SendKey& k) const noexcept {
      std::uint64_t h = k.trace_id_hi ^ (k.trace_id_lo * 0x9E3779B97F4A7C15ULL);
      h ^= (k.origin_node_id + 0x517CC1B727220A95ULL + (h << 6U) + (h >> 2U));
      h ^= (k.origin_event_id * 0xBF58476D1CE4E5B9ULL);
      return static_cast<std::size_t>(h);
    }
  };

  std::size_t max_entries_;
  std::unordered_map<SendKey, std::uint64_t, SendKeyHash> sends_;
  std::deque<SendKey> order_;
};

}  // namespace replayfold
