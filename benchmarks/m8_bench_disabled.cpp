#define REPLAYFOLD_DISABLE 1
#include "replayfold/replayfold_c.h"

#include <cstdint>

extern "C" std::uint64_t rf_m8_run_disabled_loop(std::uint64_t iters, std::uint64_t seed) {
  std::uint64_t acc = seed;
  for (std::uint64_t i = 0ULL; i < iters; ++i) {
    RF_PROBE_ENTER(nullptr, nullptr, "disabled_op");
    acc = (acc * 6364136223846793005ULL) + 1442695040888963407ULL + i;
    RF_PROBE_EXIT(nullptr, nullptr, "disabled_op", i);
  }
  return acc;
}
