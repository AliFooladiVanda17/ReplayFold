#include "replayfold/flight_recorder.hpp"

#include "replayfold/types.hpp"

#include <algorithm>
#include <limits>
#include <string>
#include <vector>

namespace replayfold {
namespace {

constexpr ActorId kGapActorId = 0xFFFFFF0000000001ULL;
constexpr EventId kWindowWrapGapEventId = 0x7FFFFFFFFFFFFFF0ULL;
constexpr std::size_t kMaxTraceCtxChunkEntries = 200000U;

Verdict WriteMeta(CpgStreamWriter& writer, std::string_view key, std::string_view val,
                  Diagnostic& err) {
  return writer.WriteMetadataEntry(
      CpgMetadataEntry{std::string(key), std::vector<std::uint8_t>(val.begin(), val.end())}, err);
}

}  // namespace

std::string_view TriggerReasonToString(ShmTriggerReason reason) noexcept {
  switch (reason) {
    case ShmTriggerReason::kMonitorViolated:
      return "monitor_violated";
    case ShmTriggerReason::kLatencySpike:
      return "latency_spike";
    case ShmTriggerReason::kHostApi:
      return "host_trigger";
    case ShmTriggerReason::kOperator:
      return "operator_trigger";
    case ShmTriggerReason::kNone:
    default:
      return "none";
  }
}

FlightRecorderWindow::FlightRecorderWindow(const FlightRecorderConfig& config) : config_(config) {
  if (config_.window_events == 0U) {
    config_.window_events = 1U;
  }
  if (config_.window_bytes < 64U) {
    config_.window_bytes = 64U;
  }
}

std::uint64_t FlightRecorderWindow::EstimateEventBytes(
    const CpgEvent& ev, const std::optional<TraceContext>& ctx) noexcept {
  auto SatAdd = [](std::uint64_t a, std::uint64_t b) noexcept {
    const std::uint64_t avail = std::numeric_limits<std::uint64_t>::max() - a;
    return a + std::min(b, avail);
  };
  std::uint64_t n = 96ULL;
  n = SatAdd(n, static_cast<std::uint64_t>(ev.causal_deps.size()) * 8ULL);
  n = SatAdd(n, static_cast<std::uint64_t>(ev.clock_bytes.size()));
  n = SatAdd(n, static_cast<std::uint64_t>(ev.op_descriptor.size()));
  n = SatAdd(n, static_cast<std::uint64_t>(ev.input_bytes.size()));
  n = SatAdd(n, static_cast<std::uint64_t>(ev.output_bytes.size()));
  n = SatAdd(n, static_cast<std::uint64_t>(ev.state_snapshot_bytes.size()));
  if (ctx.has_value()) {
    n = SatAdd(n, 56ULL);
  }
  return n;
}

std::uint64_t FlightRecorderWindow::Push(const CpgEvent& ev,
                                         const std::optional<TraceContext>& trace_ctx) {
  const std::uint64_t bytes = EstimateEventBytes(ev, trace_ctx);
  entries_.push_back(Entry{ev, trace_ctx, bytes});
  const std::uint64_t r_avail = std::numeric_limits<std::uint64_t>::max() - retained_bytes_;
  retained_bytes_ += std::min(bytes, r_avail);

  // Enforce both event-count and byte budgets (always keep at least 1 event if oversized alone
  // exceeds window_bytes, while marking wrap cleanly so history loss is never silent).
  while (entries_.size() > config_.window_events ||
         (entries_.size() > 1U && retained_bytes_ > config_.window_bytes)) {
    const Entry& old = entries_.front();
    retained_bytes_ =
        (retained_bytes_ >= old.approx_bytes) ? (retained_bytes_ - old.approx_bytes) : 0ULL;
    ++evicted_events_;
    const std::uint64_t avail = std::numeric_limits<std::uint64_t>::max() - evicted_bytes_;
    evicted_bytes_ += std::min(old.approx_bytes, avail);
    window_wrapped_ = true;
    entries_.pop_front();
  }
  return bytes;
}

Verdict FlightRecorderWindow::FreezeToRftb(const std::filesystem::path& out_path,
                                           std::uint64_t trace_id, std::string_view service_name,
                                           const FlightTriggerInfo& trigger, bool force_overwrite,
                                           FlightDumpSummary& out_summary,
                                           Diagnostic& error) const {
  out_summary = FlightDumpSummary{};
  out_summary.window_wrapped = window_wrapped_;
  out_summary.evicted_events = evicted_events_;
  out_summary.evicted_bytes = evicted_bytes_;
  out_summary.trigger = trigger;

  CpgWriterOptions wopts;
  wopts.header.trace_id = trace_id;
  wopts.header.created_unix_ns = 0ULL;
  wopts.force_overwrite = force_overwrite;
  wopts.write_index = true;

  CpgStreamWriter writer;
  Verdict v = writer.OpenFile(out_path, wopts, error);
  if (v != Verdict::kClean) {
    return v;
  }

  auto MustMeta = [&](std::string_view k, std::string_view val) -> Verdict {
    return WriteMeta(writer, k, val, error);
  };
  if ((v = MustMeta("node_id", std::to_string(trace_id))) != Verdict::kClean ||
      (!service_name.empty() && (v = MustMeta("service", service_name)) != Verdict::kClean) ||
      (v = MustMeta("flight_recorder", "1")) != Verdict::kClean ||
      (v = MustMeta("window_wrapped", window_wrapped_ ? "1" : "0")) != Verdict::kClean ||
      (v = MustMeta("evicted_events", std::to_string(evicted_events_))) != Verdict::kClean ||
      (v = MustMeta("trigger_reason", TriggerReasonToString(trigger.reason))) != Verdict::kClean ||
      (v = MustMeta("trigger_event_id", std::to_string(trigger.trigger_event_id))) !=
          Verdict::kClean) {
    return v;
  }
  if (trigger.observed_latency_us > 0ULL) {
    if ((v = MustMeta("trigger_latency_us", std::to_string(trigger.observed_latency_us))) !=
            Verdict::kClean ||
        (v = MustMeta("trigger_threshold_us", std::to_string(trigger.threshold_latency_us))) !=
            Verdict::kClean) {
      return v;
    }
  }

  std::uint64_t dumped = 0ULL;
  // SOUNDNESS GUARANTEE: When earlier history was evicted, emit an unforgeable leading
  // kDiscontinuityGap event (`DropReason::kWindowWrapped`) BEFORE any retained event so every
  // monitor, TLA+/SMT exporter, and .rfbundle verifier returns INCONCLUSIVE_DUE_TO_GAP rather than
  // falsely certifying history-dependent safety/temporal invariants over a truncated suffix.
  if (window_wrapped_) {
    CpgEvent wrap_gap;
    wrap_gap.event_id = kWindowWrapGapEventId;
    // Avoid colliding with any real event ID retained in entries_.
    bool collides = true;
    while (collides) {
      collides = false;
      for (const auto& e : entries_) {
        if (e.event.event_id == wrap_gap.event_id) {
          --wrap_gap.event_id;
          collides = true;
          break;
        }
      }
    }
    wrap_gap.actor_id = kGapActorId;
    wrap_gap.seq_in_actor = evicted_events_;
    wrap_gap.kind = CpgEventKind::kDiscontinuityGap;
    wrap_gap.op_descriptor = "window_wrapped";
    wrap_gap.gap =
        CpgGapMetadata{evicted_events_, 1ULL, evicted_events_, DropReason::kWindowWrapped};
    v = writer.WriteEvent(wrap_gap, error);
    if (v != Verdict::kClean) {
      return v;
    }
    ++dumped;
  }

  std::vector<CpgTraceContextEntry> trace_contexts;
  trace_contexts.reserve(entries_.size());
  for (const auto& entry : entries_) {
    v = writer.WriteEvent(entry.event, error);
    if (v != Verdict::kClean) {
      return v;
    }
    ++dumped;
    if (entry.trace_ctx.has_value()) {
      trace_contexts.push_back(CpgTraceContextEntry{entry.event.event_id, *entry.trace_ctx});
    }
  }

  for (std::size_t off = 0U; off < trace_contexts.size(); off += kMaxTraceCtxChunkEntries) {
    const std::size_t cnt =
        std::min<std::size_t>(kMaxTraceCtxChunkEntries, trace_contexts.size() - off);
    std::vector<std::uint8_t> tc_payload;
    v = EncodeTraceContextTable(
        std::span<const CpgTraceContextEntry>(trace_contexts.data() + off, cnt), tc_payload, error);
    if (v != Verdict::kClean) {
      return v;
    }
    v = writer.WriteRawChunk(static_cast<std::uint16_t>(CpgChunkType::kTraceContextTable),
                             kRftbChunkFlagOptional, static_cast<std::uint32_t>(cnt), tc_payload,
                             error);
    if (v != Verdict::kClean) {
      return v;
    }
  }

  v = writer.Finalize(true, error);
  if (v != Verdict::kClean) {
    return v;
  }

  out_summary.dumped_events = dumped;
  out_summary.dumped_trace_contexts = trace_contexts.size();
  return Verdict::kClean;
}

HopLatencyTracker::HopLatencyTracker(std::size_t max_entries) noexcept
    : max_entries_(max_entries == 0U ? 1U : max_entries) {}

std::optional<std::uint64_t> HopLatencyTracker::Observe(
    const CpgEvent& ev, const std::optional<TraceContext>& trace_ctx) {
  if (!trace_ctx.has_value() || trace_ctx->hlc_ns == 0ULL) {
    return std::nullopt;
  }
  const SendKey key{trace_ctx->trace_id_hi, trace_ctx->trace_id_lo, trace_ctx->origin_node_id,
                    trace_ctx->origin_event_id};
  if (ev.kind == CpgEventKind::kSend || ev.kind == CpgEventKind::kSyncSend) {
    if (sends_.find(key) == sends_.end()) {
      if (order_.size() >= max_entries_) {
        const SendKey& oldest = order_.front();
        sends_.erase(oldest);
        order_.pop_front();
      }
      order_.push_back(key);
    }
    sends_[key] = trace_ctx->hlc_ns;
    return std::nullopt;
  }
  if (ev.kind == CpgEventKind::kRecv || ev.kind == CpgEventKind::kSyncRecv) {
    const auto it = sends_.find(key);
    if (it != sends_.end() && trace_ctx->hlc_ns >= it->second) {
      return (trace_ctx->hlc_ns - it->second) / 1000ULL;
    }
  }
  return std::nullopt;
}

}  // namespace replayfold
