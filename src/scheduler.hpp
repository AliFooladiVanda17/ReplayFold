#pragma once

#include "replayfold/engine.hpp"

#include <cstdint>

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

Trace GenerateGoldenRetryTrace();
GenerateResult GenerateRetryTrace(std::uint64_t seed, std::uint64_t event_count);

}  // namespace replayfold
