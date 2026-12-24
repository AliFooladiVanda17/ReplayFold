#ifndef LEGACY_WORKER_HPP
#define LEGACY_WORKER_HPP

/*
 * C++11 no-exceptions / no-RTTI worker module invoking raw OS threads.
 */

#include "replayfold/replayfold.hpp"

#include <cstdint>

namespace legacy_demo {

std::int32_t RunRawOsWorkers(std::int32_t num_threads, std::int32_t transfers_per_thread,
                             std::int32_t amount, std::int32_t inject_bug);

std::uint64_t BenchDormantCppProbe(replayfold_sdk::Context& ctx, replayfold_sdk::Recorder& rec,
                                   std::uint64_t iterations);

} /* namespace legacy_demo */

#endif /* LEGACY_WORKER_HPP */
