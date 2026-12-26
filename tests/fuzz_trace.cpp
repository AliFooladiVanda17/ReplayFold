// Standalone libFuzzer harness for ReplayFold trace parsing and replay.
//
// NOT linked into default CTest builds. Compile and run with Clang + libFuzzer:
//
//   clang++ -std=c++20 -O1 -g -fsanitize=fuzzer,address,undefined \
//     -Icore/include -Icore/src tests/fuzz_trace.cpp \
//     core/src/types.cpp core/src/json_strict.cpp core/src/trace.cpp \
//     core/src/scheduler.cpp core/src/rover.cpp core/src/dispatch.cpp \
//     core/src/compare.cpp core/src/export_test.cpp core/src/timetravel.cpp \
//     -o fuzz_trace
//
//   ./fuzz_trace -max_len=65536 -runs=100000

#include "replayfold/engine.hpp"
#include "replayfold/trace.hpp"
#include "replayfold/types.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <string_view>

namespace {

constexpr std::size_t kMaxFuzzInputBytes = 64U * 1024U;

bool IsValidParseVerdict(replayfold::Verdict v) noexcept {
  return v == replayfold::Verdict::kClean || v == replayfold::Verdict::kMalformedInput ||
         v == replayfold::Verdict::kResourceExhaustion;
}

bool IsValidReplayVerdict(replayfold::Verdict v) noexcept {
  return v == replayfold::Verdict::kClean || v == replayfold::Verdict::kTargetReproduced ||
         v == replayfold::Verdict::kInvalidHistory || v == replayfold::Verdict::kResourceExhaustion;
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const std::uint8_t* data, std::size_t size) {
  if (data == nullptr || size > kMaxFuzzInputBytes) {
    return 0;
  }

  replayfold::Limits limits;
  limits.max_file_bytes = kMaxFuzzInputBytes;
  limits.max_line_bytes = 16U * 1024U;
  limits.max_nesting_depth = 16U;
  limits.max_object_keys = 32U;
  limits.max_string_bytes = 256U;
  limits.max_events = 256U;
  limits.max_actors = 64U;
  limits.max_bays = 64U;
  limits.default_queue_limit = 4096U;
  limits.max_queue_limit = 4096U;

  const std::string_view input(reinterpret_cast<const char*>(data), size);
  const replayfold::ParseResult parsed = replayfold::ParseTraceJsonl(input, limits);
  if (!IsValidParseVerdict(parsed.verdict)) {
    std::abort();
  }

  if (parsed.verdict != replayfold::Verdict::kClean) {
    if (parsed.trace.has_value()) {
      std::abort();
    }
    return 0;
  }

  if (!parsed.trace.has_value()) {
    std::abort();
  }

  replayfold::ReplayOptions opts;
  opts.validate_full_history = false;
  opts.record_frames = false;
  opts.queue_limit = std::min<std::size_t>(parsed.trace->header.queue_limit, 4096U);
  opts.max_actors = 64U;
  opts.max_bays = 64U;

  opts.policy = replayfold::Policy::kFaulty;
  const replayfold::ReplayResult faulty = replayfold::ReplayTrace(*parsed.trace, opts);
  if (!IsValidReplayVerdict(faulty.verdict)) {
    std::abort();
  }

  opts.policy = replayfold::Policy::kFixed;
  const replayfold::ReplayResult fixed = replayfold::ReplayTrace(*parsed.trace, opts);
  if (!IsValidReplayVerdict(fixed.verdict)) {
    std::abort();
  }

  return 0;
}
