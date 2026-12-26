#pragma once

#include "replayfold/engine.hpp"

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

namespace replayfold {

// Deterministic SplitMix64 PRNG with unbiased bounded sampling.
// Produces identical sequences across MSVC, Clang, and GCC on all platforms.
class SplitMix64 {
public:
  explicit constexpr SplitMix64(std::uint64_t seed) noexcept : state_(seed) {}

  constexpr std::uint64_t Next() noexcept {
    std::uint64_t z = (state_ += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30U)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27U)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31U);
  }

  constexpr std::uint64_t NextBounded(std::uint64_t bound) noexcept {
    if (bound <= 1ULL) {
      return 0ULL;
    }
    const std::uint64_t threshold = (0ULL - bound) % bound;
    for (;;) {
      const std::uint64_t r = Next();
      if (r >= threshold) {
        return r % bound;
      }
    }
  }

private:
  std::uint64_t state_;
};

// Deterministic simulated in-flight queue limit check over delayed events
// spanning half-open intervals [emit_tick, tick). Delivers at `tick` before
// admitting new emissions at `emit_tick == tick`. Allocates memory strictly
// proportional to delayed event count (never queue_limit or tick span).
Verdict CheckSimulatedQueueLimit(const std::vector<Event>& events,
                                 std::size_t effective_queue_limit, Diagnostic& out_diag);

Trace GenerateGoldenRetryTrace();
Trace GenerateGoldenDispatchTrace();

GenerateResult GenerateRetryTrace(std::uint64_t seed, std::uint64_t event_count);
GenerateResult GenerateDispatchTrace(std::uint64_t seed, std::uint64_t event_count,
                                     std::size_t rover_count = 0U);

// Profile-aware deterministic synthetic trace generator.
// Supported profiles: "standard", "competing", "clean", "drop", "interrupted"
// (retry only), and "overflow".
GenerateResult GenerateWithProfile(Model model, std::uint64_t seed, std::uint64_t event_count,
                                   std::size_t rover_count = 0U,
                                   std::string_view profile = "standard");

// Streaming event emitter callback; return false to abort generation early.
using StreamEventSink = bool (*)(void* ctx, const Event& ev);

struct StreamGenerateParams {
  Model model = Model::kRetry;
  std::uint64_t seed = 0;
  std::uint64_t event_count = 0;
  std::size_t rover_count = 0;
  std::string_view profile = "standard";
  std::size_t max_events = 1000000U;
};

// Validates streaming generation parameters and builds header metadata without
// allocating a full Event vector. Supports "clean" and "standard" profiles.
Verdict PrepareStreamTraceHeader(const StreamGenerateParams& params, TraceHeader& out_header,
                                 Diagnostic& out_error);

// Streams deterministic, strictly monotonic (tick, event_id) events directly to
// `sink` in O(actors + bays) memory. Returns Verdict::kClean when all events
// were emitted, or kInternalError if `sink` returned false to abort early.
Verdict StreamGenerateEvents(const StreamGenerateParams& params, StreamEventSink sink, void* ctx,
                             Diagnostic& out_error);

}  // namespace replayfold
