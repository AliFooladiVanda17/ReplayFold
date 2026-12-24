#include "replayfold/causal_clock.hpp"
#include "replayfold/legacy_shims.h"
#include "replayfold/merkle.hpp"
#include "replayfold/replayfold.hpp"

#include <algorithm>
#include <cstdio>
#include <span>
#include <string_view>

/* NOMINMAX in legacy_shims.h must keep std::min / std::max intact on Windows. */
#if defined(min) || defined(max)
#error "min/max macro leaked through public headers"
#endif

int main() {
  volatile int x = 3;
  volatile int y = 7;
  const int lo = std::min(static_cast<int>(x), static_cast<int>(y));
  const int hi = std::max(static_cast<int>(x), static_cast<int>(y));
  if (lo != 3 || hi != 7) {
    return 1;
  }

  replayfold::VectorClock a;
  replayfold::VectorClock b;
  if (a.Tick(1U) != replayfold::ClockStatus::kOk) {
    return 2;
  }
  if (b.Merge(a) != replayfold::ClockStatus::kOk) {
    return 3;
  }
  if (b.Tick(2U) != replayfold::ClockStatus::kOk) {
    return 4;
  }
  if (!replayfold::VectorClock::HappensBefore(a, b)) {
    return 5;
  }

  const std::string_view payload = "replayfold-consumer-check";
  const replayfold::Digest256 d1 = replayfold::Sha256(std::span<const std::uint8_t>(
      reinterpret_cast<const std::uint8_t*>(payload.data()), payload.size()));
  const replayfold::Digest256 d2 = replayfold::Sha256(std::span<const std::uint8_t>(
      reinterpret_cast<const std::uint8_t*>(payload.data()), payload.size()));
  if (!replayfold::DigestEqual(d1, d2)) {
    return 6;
  }

  std::printf("consumer_cpp20 PASSED\n");
  return 0;
}
