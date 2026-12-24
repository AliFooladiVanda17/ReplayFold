#pragma once

#include <cstddef>
#include <cstdint>

namespace replayfold::fuzz {

// All targets accept arbitrary untrusted bytes, enforce bounded memory/CPU caps,
// return 0 cleanly on malformed/truncated/resource-limited inputs, and abort only
// on contract violations (invalid verdict enum, post-error populated output, crash,
// sanitizer error, or allocator leak).
int RunFuzzCpg(const std::uint8_t* data, std::size_t size);
int RunFuzzRftf(const std::uint8_t* data, std::size_t size);
int RunFuzzRfbundle(const std::uint8_t* data, std::size_t size);
int RunFuzzMonitor(const std::uint8_t* data, std::size_t size);
int RunFuzzCSdk(const std::uint8_t* data, std::size_t size);

}  // namespace replayfold::fuzz
