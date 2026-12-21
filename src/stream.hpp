#pragma once

#include "replayfold/engine.hpp"

#include <filesystem>
#include <string_view>

namespace replayfold {

struct StreamReplayResult {
  Model model = Model::kRetry;
  bool has_model = false;
  // True when failure came from file I/O, JSONL syntax/schema, ordering,
  // duplicate event_id, event_count mismatch, or file/line/event limits
  // (matching ParseTraceFile failures in the non-streaming CLI).
  bool input_error = false;
  ReplayResult result;
};

// Returns documented opt-in streaming resource limits (docs/TRACE.md Section 4):
// 512 MiB file, 1,000,000 events, 16 KiB line, depth 16, 32 keys, 256 B string,
// 4,096 actors/bays, 4,096 queue limit.
Limits StreamingLimits() noexcept;

// Single-pass bounded-memory trace replay over an ordered JSONL trace file.
//
// Behavioral notes vs. in-memory ReplayTrace:
// - Requires header "ordered": true (rejects "ordered": false with
//   kMalformedInput / "streaming_requires_ordered_trace").
// - Enforces strict monotonic numeric (tick, event_id) order and unique
//   event_id via a compact open-addressed hash set (~16 MiB max at 1M events).
// - Enforces simulated queue_limit using a min-heap of delayed event delivery
//   ticks (`emit_tick < tick`): pops entries `<= *ev.emit_tick` before pushing
//   `ev.tick` and checking heap size. By 1D interval geometry this has zero
//   false positives and matches CheckSimulatedQueueLimit whenever emit_tick is
//   non-decreasing or later delayed intervals do not retroactively straddle
//   already-retired intervals across an intervening non-overlapping event.
// - Always forces record_frames = false.
// - In DispatchMachine, future RELEASE IDs are unknown ahead of time in a
//   single pass, so a REDELIVER referencing a future unseen RELEASE reports
//   missing_release_reference (still Verdict::kInvalidHistory with identical
//   events_processed and failure_key).
// - Continues validating tail lines and final event_count after an early
//   simulation halt so malformed tails match ParseTraceFile + ReplayTrace.
StreamReplayResult ReplayStreamFileWithModel(const std::filesystem::path& path,
                                             const ReplayOptions& options,
                                             const Limits& limits = StreamingLimits());

ReplayResult ReplayStreamFile(const std::filesystem::path& path, const ReplayOptions& options,
                              const Limits& limits = StreamingLimits());

// Generates a deterministic synthetic JSONL trace directly to disk via an
// exclusive atomic temporary file in O(actors + bays) memory (no full Event
// vector). Supports profile == "clean" and "standard" up to 1,000,000 events.
Verdict GenerateStreamFile(Model model, std::uint64_t seed, std::uint64_t event_count,
                           std::size_t rover_count, std::string_view profile,
                           const std::filesystem::path& out_path, bool force, Diagnostic& error);

}  // namespace replayfold
