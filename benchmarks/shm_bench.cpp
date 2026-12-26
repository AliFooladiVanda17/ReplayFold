#include "pal.hpp"
#include "replayfold/distributed.hpp"
#include "replayfold/shm_ring.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

namespace {

template <typename T>
void DoNotOptimize(const T& val) noexcept {
#if defined(_MSC_VER) && !defined(__clang__)
  volatile const T* sink = &val;
  (void)*sink;
#else
  asm volatile("" : : "r,m"(val) : "memory");
#endif
}

double Percentile(std::vector<double>& sorted, double p) {
  if (sorted.empty()) {
    return 0.0;
  }
  const double idx = (p / 100.0) * static_cast<double>(sorted.size() - 1U);
  const std::size_t lo = static_cast<std::size_t>(std::floor(idx));
  const std::size_t hi = std::min(lo + 1U, sorted.size() - 1U);
  const double frac = idx - static_cast<double>(lo);
  return sorted[lo] * (1.0 - frac) + sorted[hi] * frac;
}

}  // namespace

int main() {
  constexpr std::size_t kTrials = 15U;
  constexpr std::size_t kWarmup = 50000U;
  constexpr std::size_t kOpsPerTrial = 200000U;

  replayfold::ShmRingConfig cfg;
  cfg.slot_count = 65536U;
  cfg.slot_payload_bytes = 256U;
  cfg.node_id = 1ULL;
  cfg.service_name = "shm_bench";

  std::unique_ptr<replayfold::ShmRing> prod;
  std::unique_ptr<replayfold::ShmRing> cons;
  replayfold::Diagnostic err;
  const std::string name = "bench_m12_" + std::to_string(replayfold::pal::CurrentProcessId());
  if (replayfold::ShmRing::Create(name, cfg, prod, err) != replayfold::Verdict::kClean ||
      replayfold::ShmRing::Open(name, cons, err) != replayfold::Verdict::kClean) {
    std::cerr << "failed to create/open bench ring: " << err.message << "\n";
    return 1;
  }
  prod->AttachProducer();

  std::atomic<bool> stop_cons{false};
  std::atomic<std::uint64_t> consumed{0ULL};
  std::thread consumer([&]() {
    replayfold::ShmConsumedEvent ce;
    while (!stop_cons.load(std::memory_order_acquire)) {
      if (cons->TryConsume(ce) == replayfold::ShmPollStatus::kEvent) {
        consumed.fetch_add(1ULL, std::memory_order_relaxed);
      } else {
        std::this_thread::yield();
      }
    }
    while (cons->TryConsume(ce) == replayfold::ShmPollStatus::kEvent) {
      consumed.fetch_add(1ULL, std::memory_order_relaxed);
    }
  });

  replayfold::TraceContext tc;
  tc.trace_id_lo = 12345ULL;
  tc.origin_node_id = 1ULL;
  tc.origin_event_id = 1ULL;
  tc.hlc_ns = 1798000000000000ULL;
  tc.flags = replayfold::kTraceCtxFlagSampled | replayfold::kTraceCtxFlagHasHlc;

  replayfold::ShmPublishInput ev;
  ev.actor_id = 1ULL;
  ev.kind = replayfold::CpgEventKind::kSend;
  ev.op_descriptor = "ord";
  ev.trace_ctx = &tc;

  std::uint64_t seq = 1ULL;
  std::uint64_t ok_warmup = 0ULL;
  for (std::size_t i = 0U; i < kWarmup; ++i) {
    ev.seq_in_actor = seq++;
    if (prod->TryPublish(ev) == replayfold::RecordStatus::kOk) {
      ++ok_warmup;
    }
  }
  DoNotOptimize(ok_warmup);

  std::vector<double> ns_per_op;
  ns_per_op.reserve(kTrials);
  std::uint64_t total_ok = 0ULL;
  for (std::size_t t = 0U; t < kTrials; ++t) {
    std::uint64_t ok = 0ULL;
    const auto t0 = std::chrono::steady_clock::now();
    for (std::size_t i = 0U; i < kOpsPerTrial; ++i) {
      ev.seq_in_actor = seq++;
      const auto rs = prod->TryPublish(ev);
      if (rs == replayfold::RecordStatus::kOk) {
        ++ok;
      }
    }
    const auto t1 = std::chrono::steady_clock::now();
    DoNotOptimize(ok);
    total_ok += ok;
    const double ns = std::chrono::duration<double, std::nano>(t1 - t0).count() /
                      static_cast<double>(kOpsPerTrial);
    ns_per_op.push_back(ns);
  }

  prod->MarkProducerExit();
  stop_cons.store(true, std::memory_order_release);
  consumer.join();

  std::sort(ns_per_op.begin(), ns_per_op.end());
  const auto st = cons->Stats();
  std::cout << "{\"trials\":" << kTrials << ",\"ops_per_trial\":" << kOpsPerTrial
            << ",\"p50_ns_per_op\":" << Percentile(ns_per_op, 50.0)
            << ",\"p95_ns_per_op\":" << Percentile(ns_per_op, 95.0)
            << ",\"p99_ns_per_op\":" << Percentile(ns_per_op, 99.0)
            << ",\"iqr_ns_per_op\":" << (Percentile(ns_per_op, 75.0) - Percentile(ns_per_op, 25.0))
            << ",\"min_ns_per_op\":" << ns_per_op.front()
            << ",\"max_ns_per_op\":" << ns_per_op.back()
            << ",\"published_ok\":" << (ok_warmup + total_ok) << ",\"consumed\":" << consumed.load()
            << ",\"dropped_full\":" << st.dropped_full
            << ",\"dropped_oversize\":" << st.dropped_oversize << "}\n";
  replayfold::ShmRing::UnlinkIfPosix(name);
  return 0;
}
