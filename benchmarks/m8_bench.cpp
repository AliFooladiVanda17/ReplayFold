#include "pal.hpp"
#include "replayfold/causal_reduce.hpp"
#include "replayfold/cpg_format.hpp"
#include "replayfold/fold.hpp"
#include "replayfold/merkle.hpp"
#include "replayfold/monitor.hpp"
#include "replayfold/proof_bundle.hpp"
#include "replayfold/recorder.hpp"
#include "replayfold/replayfold_c.h"
#include "replayfold/types.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <memory>
#include <numeric>
#include <random>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#if defined(_MSC_VER)
#include <intrin.h>
#endif

extern "C" std::uint64_t rf_m8_run_disabled_loop(std::uint64_t iters, std::uint64_t seed);

namespace {

volatile std::uint64_t g_blackhole = 0ULL;

inline void DoNotOptimize(std::uint64_t v) noexcept {
#if defined(__clang__) || defined(__GNUC__)
  asm volatile("" : "+r"(v) : : "memory");
  g_blackhole = v;
#elif defined(_MSC_VER)
  g_blackhole = v;
  _ReadWriteBarrier();
#else
  g_blackhole = v;
#endif
}

struct Stats {
  std::size_t trials = 0U;
  double min = 0.0;
  double p50 = 0.0;
  double p95 = 0.0;
  double p99 = 0.0;
  double iqr = 0.0;
  double max = 0.0;
};

double PercentileSorted(const std::vector<double>& s, double pct) {
  if (s.empty()) {
    return 0.0;
  }
  const double pos = (pct / 100.0) * static_cast<double>(s.size() - 1U);
  const std::size_t lo = static_cast<std::size_t>(std::floor(pos));
  const std::size_t hi = std::min(lo + 1U, s.size() - 1U);
  const double frac = pos - static_cast<double>(lo);
  return s[lo] * (1.0 - frac) + s[hi] * frac;
}

Stats Summarize(std::vector<double> vals) {
  Stats st;
  st.trials = vals.size();
  if (vals.empty()) {
    return st;
  }
  std::sort(vals.begin(), vals.end());
  st.min = vals.front();
  st.p50 = PercentileSorted(vals, 50.0);
  st.p95 = PercentileSorted(vals, 95.0);
  st.p99 = PercentileSorted(vals, 99.0);
  st.iqr = PercentileSorted(vals, 75.0) - PercentileSorted(vals, 25.0);
  st.max = vals.back();
  return st;
}

std::string StatsToJson(const Stats& s) {
  std::ostringstream os;
  os << std::fixed << std::setprecision(3) << "{\"trials\":" << s.trials << ",\"min\":" << s.min
     << ",\"p50\":" << s.p50 << ",\"p95\":" << s.p95 << ",\"p99\":" << s.p99 << ",\"iqr\":" << s.iqr
     << ",\"max\":" << s.max << '}';
  return os.str();
}

using Clock = std::chrono::steady_clock;

double ElapsedNs(Clock::time_point t0, Clock::time_point t1) {
  return std::chrono::duration<double, std::nano>(t1 - t0).count();
}

double ElapsedMs(Clock::time_point t0, Clock::time_point t1) {
  return std::chrono::duration<double, std::milli>(t1 - t0).count();
}

class NullSink final : public replayfold::CpgSink {
public:
  replayfold::Verdict Write(std::span<const std::uint8_t> bytes,
                            replayfold::Diagnostic& /*error*/) override {
    bytes_written_.fetch_add(bytes.size(), std::memory_order_relaxed);
    return replayfold::Verdict::kClean;
  }
  replayfold::Verdict Flush(bool /*sync_storage*/, replayfold::Diagnostic& /*error*/) override {
    return replayfold::Verdict::kClean;
  }
  std::uint64_t Bytes() const noexcept {
    return bytes_written_.load(std::memory_order_relaxed);
  }

private:
  std::atomic<std::uint64_t> bytes_written_{0ULL};
};

// Workload generators producing deterministic synthetic CPG traces.
std::vector<replayfold::CpgEvent> GenWorkload(std::string_view kind, std::size_t n) {
  std::vector<replayfold::CpgEvent> evs;
  evs.reserve(n);
  std::uint64_t seq[8] = {};
  for (std::size_t i = 0U; i < n; ++i) {
    replayfold::CpgEvent ev;
    ev.event_id = static_cast<replayfold::EventId>(i + 1U);
    if (kind == "tight_loop") {
      ev.actor_id = 1ULL;
      ev.seq_in_actor = ++seq[0];
      ev.kind = replayfold::CpgEventKind::kOp;
      ev.op_descriptor = "tick";
      static constexpr std::string_view kIn = R"({"k":1})";
      static constexpr std::string_view kSt = R"({"c":1})";
      ev.input_bytes.assign(kIn.begin(), kIn.end());
      ev.state_snapshot_bytes.assign(kSt.begin(), kSt.end());
      ev.event_flags = replayfold::kCpgFlagHasStateSnapshot;
    } else if (kind == "rpc_messaging") {
      const std::size_t a = i & 3U;
      ev.actor_id = static_cast<replayfold::ActorId>(a + 1U);
      ev.seq_in_actor = ++seq[a];
      ev.kind = ((i & 1U) == 0U) ? replayfold::CpgEventKind::kSyncSend
                                 : replayfold::CpgEventKind::kSyncRecv;
      ev.op_descriptor = ((i & 1U) == 0U) ? "rpc_req" : "rpc_rsp";
      if ((i & 1U) == 1U && i > 0U) {
        ev.causal_deps.push_back(static_cast<replayfold::EventId>(i));
      }
      const std::string in =
          R"({"svc":)" + std::to_string(i & 7U) + R"(,"id":)" + std::to_string(i & 31U) + "}";
      ev.input_bytes.assign(in.begin(), in.end());
    } else {
      // concurrent_sm: 4 actors with periodic state snapshots and causal handoffs
      const std::size_t a = i & 3U;
      ev.actor_id = static_cast<replayfold::ActorId>(a + 1U);
      ev.seq_in_actor = ++seq[a];
      ev.kind = replayfold::CpgEventKind::kOp;
      static constexpr std::string_view kOps[4] = {"enqueue", "dequeue", "read", "commit"};
      ev.op_descriptor = std::string(kOps[(i / 4U) & 3U]);
      if (i >= 4U && (i % 7U == 0U)) {
        ev.causal_deps.push_back(static_cast<replayfold::EventId>(i - 2U));
      }
      const std::string st = R"({"size":)" + std::to_string(i % 4U) + R"(,"cap":4,"epoch":)" +
                             std::to_string(i / 256U) + "}";
      ev.state_snapshot_bytes.assign(st.begin(), st.end());
      ev.event_flags = replayfold::kCpgFlagHasStateSnapshot;
    }
    evs.push_back(std::move(ev));
  }
  return evs;
}

std::string CompilerTag() {
#if defined(__clang__)
  std::ostringstream os;
  os << "clang-" << __clang_major__ << "." << __clang_minor__ << "." << __clang_patchlevel__;
  return os.str();
#elif defined(_MSC_VER)
  return "msvc-" + std::to_string(_MSC_VER);
#elif defined(__GNUC__)
  return "gcc-" + std::to_string(__GNUC__) + "." + std::to_string(__GNUC_MINOR__);
#else
  return "unknown";
#endif
}

std::size_t EstimateRftbBytes(const std::vector<replayfold::CpgEvent>& evs) {
  std::size_t bytes = replayfold::kRftbHeaderBytes + replayfold::kRftbTrailerBytes;
  for (const auto& ev : evs) {
    bytes += replayfold::kRftbEventLenPrefixBytes + replayfold::kRftbEventFixedBodyBytes +
             ev.causal_deps.size() * 8U + ev.clock_bytes.size() + ev.op_descriptor.size() +
             ev.input_bytes.size() + ev.output_bytes.size() + ev.state_snapshot_bytes.size();
  }
  const std::size_t chunks = (evs.size() + 255U) / 256U;
  bytes += chunks * (replayfold::kRftbChunkHeaderBytes + replayfold::kRftbChunkCrcBytes);
  return bytes;
}

std::string RunHotPathBench() {
  constexpr std::uint64_t kItersFast = 1000000ULL;
  constexpr std::uint64_t kItersActive = 20000ULL;
  constexpr int kWarmups = 3;
  constexpr int kTrials = 15;

  std::vector<double> native_ns, disabled_ns, dormant_ns, active_c_ns, active_cpp_ns;
  // 1) Native baseline
  for (int w = 0; w < kWarmups; ++w) {
    std::uint64_t acc = 1ULL;
    for (std::uint64_t i = 0ULL; i < kItersFast; ++i) {
      acc = (acc * 6364136223846793005ULL) + 1442695040888963407ULL + i;
    }
    DoNotOptimize(acc);
  }
  for (int t = 0; t < kTrials; ++t) {
    const auto t0 = Clock::now();
    std::uint64_t acc = static_cast<std::uint64_t>(t + 1);
    for (std::uint64_t i = 0ULL; i < kItersFast; ++i) {
      acc = (acc * 6364136223846793005ULL) + 1442695040888963407ULL + i;
    }
    const auto t1 = Clock::now();
    DoNotOptimize(acc);
    native_ns.push_back(ElapsedNs(t0, t1) / static_cast<double>(kItersFast));
  }

  // 2) REPLAYFOLD_DISABLE=1 compile-out TU
  for (int w = 0; w < kWarmups; ++w) {
    DoNotOptimize(rf_m8_run_disabled_loop(kItersFast, static_cast<std::uint64_t>(w + 1)));
  }
  for (int t = 0; t < kTrials; ++t) {
    const auto t0 = Clock::now();
    const std::uint64_t r = rf_m8_run_disabled_loop(kItersFast, static_cast<std::uint64_t>(t + 1));
    const auto t1 = Clock::now();
    DoNotOptimize(r);
    disabled_ns.push_back(ElapsedNs(t0, t1) / static_cast<double>(kItersFast));
  }

  // 3) Runtime-disabled hot-toggle (dormant atomic check)
  rf_context_options_t copts;
  RF_INIT_STRUCT(&copts, rf_context_options_t);
  copts.start_active = 0U;
  rf_context_t* ctx = nullptr;
  if (rf_context_create(&copts, &ctx) != RF_OK) {
    std::abort();
  }
  for (int w = 0; w < kWarmups; ++w) {
    std::uint64_t acc = 1ULL;
    for (std::uint64_t i = 0ULL; i < kItersFast; ++i) {
      RF_PROBE_ENTER(ctx, nullptr, "dormant");
      acc = (acc * 6364136223846793005ULL) + 1442695040888963407ULL + i;
      RF_PROBE_EXIT(ctx, nullptr, "dormant", i);
    }
    DoNotOptimize(acc);
  }
  for (int t = 0; t < kTrials; ++t) {
    const auto t0 = Clock::now();
    std::uint64_t acc = static_cast<std::uint64_t>(t + 1);
    for (std::uint64_t i = 0ULL; i < kItersFast; ++i) {
      RF_PROBE_ENTER(ctx, nullptr, "dormant");
      acc = (acc * 6364136223846793005ULL) + 1442695040888963407ULL + i;
      RF_PROBE_EXIT(ctx, nullptr, "dormant", i);
    }
    const auto t1 = Clock::now();
    DoNotOptimize(acc);
    dormant_ns.push_back(ElapsedNs(t0, t1) / static_cast<double>(kItersFast));
  }

  // 4) Active C99 SDK record_op (with NullSink via file in temp dir for C SDK)
  std::uint64_t c_delivered = 0ULL;
  std::uint64_t c_dropped = 0ULL;
  const auto pid_str = std::to_string(replayfold::pal::CurrentProcessId());
  const auto tmp_rftb =
      std::filesystem::temp_directory_path() / ("rf_m8_hotpath_" + pid_str + ".rftb");
  for (int t = 0; t < kTrials; ++t) {
    std::error_code ec;
    std::filesystem::remove(tmp_rftb, ec);
    rf_recorder_config_t rcfg;
    RF_INIT_STRUCT(&rcfg, rf_recorder_config_t);
    rcfg.ring_capacity = 65536U;
    rcfg.backpressure_policy = RF_BACKPRESSURE_DROP_WITH_MARKER;
    rcfg.force_overwrite = 1U;
    rf_recorder_t* rec = nullptr;
    const std::string p_utf8 = replayfold::pal::PathToUtf8Safe(tmp_rftb);
    if (rf_recorder_open_file(ctx, p_utf8.c_str(), &rcfg, &rec) != RF_OK) {
      std::abort();
    }
    (void)rf_context_set_active(ctx, 1);
    static const std::uint8_t kIn[8] = {'{', '"', 'v', '"', ':', '1', '}', 0};
    const auto t0 = Clock::now();
    std::uint64_t ok_cnt = 0ULL;
    for (std::uint64_t i = 0ULL; i < kItersActive; ++i) {
      if (rf_recorder_record_op(rec, "op", kIn, 7U, nullptr, 0U, nullptr) == RF_OK) {
        ++ok_cnt;
      }
    }
    const auto t1 = Clock::now();
    DoNotOptimize(ok_cnt);
    (void)rf_recorder_flush(rec, 0);
    rf_recorder_stats_t rs;
    RF_INIT_STRUCT(&rs, rf_recorder_stats_t);
    (void)rf_recorder_get_stats(rec, &rs);
    if (rs.delivered_events + rs.dropped_events < kItersActive) {
      std::abort();
    }
    (void)rf_recorder_close(rec);
    c_delivered += rs.delivered_events;
    c_dropped += rs.dropped_events;
    active_c_ns.push_back(ElapsedNs(t0, t1) / static_cast<double>(kItersActive));
    std::filesystem::remove(tmp_rftb, ec);
  }
  rf_context_destroy(ctx);

  // 5) Active C++ Recorder::RecordOp to NullSink
  std::uint64_t cpp_delivered = 0ULL;
  std::uint64_t cpp_dropped = 0ULL;
  for (int t = 0; t < kTrials; ++t) {
    auto sink = std::make_shared<NullSink>();
    replayfold::RecorderConfig cfg;
    cfg.ring_capacity = 65536U;
    cfg.backpressure = replayfold::BackpressurePolicy::kDropWithMarker;
    std::unique_ptr<replayfold::Recorder> rec;
    replayfold::Diagnostic err;
    if (replayfold::Recorder::OpenSink(sink, cfg, rec, err) != replayfold::Verdict::kClean) {
      std::abort();
    }
    static constexpr std::uint8_t kIn[7] = {'{', '"', 'v', '"', ':', '1', '}'};
    const auto t0 = Clock::now();
    std::uint64_t ok_cnt = 0ULL;
    for (std::uint64_t i = 0ULL; i < kItersActive; ++i) {
      if (rec->RecordOp("op", kIn, {}) == replayfold::RecordStatus::kOk) {
        ++ok_cnt;
      }
    }
    const auto t1 = Clock::now();
    DoNotOptimize(ok_cnt);
    (void)rec->Stop(err);
    const auto rs = rec->Stats();
    cpp_delivered += rs.delivered_events;
    cpp_dropped += rs.dropped_events;
    active_cpp_ns.push_back(ElapsedNs(t0, t1) / static_cast<double>(kItersActive));
  }

  std::ostringstream os;
  os << "{\"samples_fast\":" << kItersFast << ",\"samples_active\":" << kItersActive
     << ",\"native_baseline_ns\":" << StatsToJson(Summarize(native_ns))
     << ",\"compile_out_disabled_ns\":" << StatsToJson(Summarize(disabled_ns))
     << ",\"runtime_disabled_hot_toggle_ns\":" << StatsToJson(Summarize(dormant_ns))
     << ",\"active_c_sdk_record_op_ns\":" << StatsToJson(Summarize(active_c_ns))
     << ",\"active_c_sdk_delivered\":" << c_delivered << ",\"active_c_sdk_dropped\":" << c_dropped
     << ",\"active_cpp_record_op_ns\":" << StatsToJson(Summarize(active_cpp_ns))
     << ",\"active_cpp_delivered\":" << cpp_delivered << ",\"active_cpp_dropped\":" << cpp_dropped
     << '}';
  return os.str();
}

std::string RunMtScalingBench() {
  static constexpr std::size_t kThreadCounts[] = {1U, 2U, 4U, 8U, 16U};
  constexpr std::size_t kEventsPerThread = 50000U;
  constexpr int kTrials = 5;

  std::ostringstream os;
  os << '[';
  for (std::size_t ti = 0U; ti < 5U; ++ti) {
    const std::size_t nthreads = kThreadCounts[ti];
    if (ti > 0U) {
      os << ',';
    }
    std::vector<double> eps_list;
    std::vector<double> all_lat_p99;
    std::uint64_t total_delivered = 0ULL;
    std::uint64_t total_dropped = 0ULL;
    std::uint64_t total_gaps = 0ULL;
    for (int trial = -1; trial < kTrials; ++trial) {
      auto sink = std::make_shared<NullSink>();
      replayfold::RecorderConfig cfg;
      cfg.ring_capacity = 65536U;
      cfg.backpressure = replayfold::BackpressurePolicy::kDropWithMarker;
      cfg.max_chunk_events = 1024U;
      cfg.drain_batch_size = 256U;
      std::unique_ptr<replayfold::Recorder> rec;
      replayfold::Diagnostic err;
      if (replayfold::Recorder::OpenSink(sink, cfg, rec, err) != replayfold::Verdict::kClean) {
        std::abort();
      }
      std::vector<double> thread_p99(nthreads, 0.0);
      std::atomic<bool> go{false};
      std::vector<std::thread> threads;
      threads.reserve(nthreads);
      for (std::size_t t = 0U; t < nthreads; ++t) {
        threads.emplace_back([&, t] {
          // Sample 1 in 16 event latencies into preallocated buffer to keep probe overhead low.
          std::vector<double> lats;
          lats.reserve(kEventsPerThread / 16U + 1U);
          static constexpr std::uint8_t kIn[7] = {'{', '"', 'x', '"', ':', '1', '}'};
          while (!go.load(std::memory_order_acquire)) {
            std::this_thread::yield();
          }
          for (std::size_t i = 0U; i < kEventsPerThread; ++i) {
            if ((i & 15U) == 0U) {
              const auto e0 = Clock::now();
              const auto st = rec->RecordOp("mt", kIn, {});
              const auto e1 = Clock::now();
              DoNotOptimize(static_cast<std::uint64_t>(st));
              lats.push_back(ElapsedNs(e0, e1));
            } else {
              DoNotOptimize(static_cast<std::uint64_t>(rec->RecordOp("mt", kIn, {})));
            }
          }
          std::sort(lats.begin(), lats.end());
          thread_p99[t] = PercentileSorted(lats, 99.0);
        });
      }
      const auto t0 = Clock::now();
      go.store(true, std::memory_order_release);
      for (auto& th : threads) {
        th.join();
      }
      const auto t1 = Clock::now();
      (void)rec->Stop(err);
      const auto rs = rec->Stats();
      if (trial >= 0) {
        total_delivered += rs.delivered_events;
        total_dropped += rs.dropped_events;
        total_gaps += rs.delivered_gap_events;
        const double sec = std::chrono::duration<double>(t1 - t0).count();
        eps_list.push_back(static_cast<double>(nthreads * kEventsPerThread) / sec);
        std::sort(thread_p99.begin(), thread_p99.end());
        all_lat_p99.push_back(thread_p99.back());
      }
    }
    os << "{\"threads\":" << nthreads << ",\"events_per_thread\":" << kEventsPerThread
       << ",\"throughput_eps\":" << StatsToJson(Summarize(eps_list))
       << ",\"worst_thread_p99_ns\":" << StatsToJson(Summarize(all_lat_p99))
       << ",\"sum_delivered\":" << total_delivered << ",\"sum_dropped\":" << total_dropped
       << ",\"sum_gap_events\":" << total_gaps << '}';
  }
  os << ']';
  return os.str();
}

std::string RunFoldingMerkleBench(const std::filesystem::path& artifact_dir) {
  static constexpr std::string_view kKinds[3] = {"tight_loop", "rpc_messaging", "concurrent_sm"};
  static constexpr std::size_t kSizes[2] = {100000U, 1000000U};
  std::ostringstream os;
  os << '[';
  bool first = true;
  for (std::string_view kind : kKinds) {
    for (std::size_t n : kSizes) {
      if (!first) {
        os << ',';
      }
      first = false;
      const int trials = (n == 1000000U) ? 3 : 5;
      auto events = GenWorkload(kind, n);
      const std::size_t est_raw_bytes = EstimateRftbBytes(events);

      std::vector<double> fold_ms, fold_eps, unfold_ms, unfold_eps, event_at_us, range_us, diff_ms;
      std::size_t folded_bytes = 0U;
      std::uint64_t diff_comps = 0ULL;
      std::uint64_t diff_pruned = 0ULL;

      replayfold::FoldedTrace base_ft;
      for (int t = 0; t < trials; ++t) {
        replayfold::FoldedTrace ft;
        replayfold::FoldOptions fopts;
        fopts.mode = replayfold::FoldMode::kBitIdentical;
        fopts.trace_id = 777ULL;
        replayfold::Diagnostic err;
        const auto t0 = Clock::now();
        if (replayfold::FoldedTrace::FoldEvents(events, fopts, ft, err) !=
            replayfold::Verdict::kClean) {
          std::abort();
        }
        const auto t1 = Clock::now();
        const double fm = ElapsedMs(t0, t1);
        fold_ms.push_back(fm);
        fold_eps.push_back(static_cast<double>(n) / (fm / 1000.0));

        if (t == 0) {
          std::vector<std::uint8_t> enc;
          if (ft.EncodeBytes(enc, err) != replayfold::Verdict::kClean) {
            std::abort();
          }
          folded_bytes = enc.size();
          if (kind == "concurrent_sm" && n == 1000000U && !artifact_dir.empty()) {
            std::filesystem::create_directories(artifact_dir);
            (void)ft.WriteFile(artifact_dir / "bench_1m.rftf", true, err);
          }
        }

        // Unfold
        std::vector<replayfold::CpgEvent> unfolded;
        const auto u0 = Clock::now();
        if (ft.Unfold(unfolded, err) != replayfold::Verdict::kClean) {
          std::abort();
        }
        const auto u1 = Clock::now();
        DoNotOptimize(static_cast<std::uint64_t>(unfolded.size()));
        const double um = ElapsedMs(u0, u1);
        unfold_ms.push_back(um);
        unfold_eps.push_back(static_cast<double>(n) / (um / 1000.0));

        // Random EventAt latency (us)
        std::mt19937_64 rng(12345ULL + static_cast<std::uint64_t>(t));
        for (int q = 0; q < 64; ++q) {
          const std::uint64_t idx = rng() % static_cast<std::uint64_t>(n);
          replayfold::CpgEvent ev;
          const auto q0 = Clock::now();
          if (ft.EventAt(idx, ev, err) != replayfold::Verdict::kClean) {
            std::abort();
          }
          const auto q1 = Clock::now();
          DoNotOptimize(ev.event_id);
          event_at_us.push_back(ElapsedNs(q0, q1) / 1000.0);
        }

        // Random RangeUnfold(128) latency (us)
        for (int q = 0; q < 16; ++q) {
          const std::uint64_t start = rng() % static_cast<std::uint64_t>(n - 128U);
          std::vector<replayfold::CpgEvent> sl;
          const auto r0 = Clock::now();
          if (ft.RangeUnfold(start, 128ULL, sl, err) != replayfold::Verdict::kClean) {
            std::abort();
          }
          const auto r1 = Clock::now();
          DoNotOptimize(static_cast<std::uint64_t>(sl.size()));
          range_us.push_back(ElapsedNs(r0, r1) / 1000.0);
        }

        if (t == 0) {
          base_ft = std::move(ft);
        }
      }

      // Single-event mutation diff against base_ft
      events[n / 2U].op_descriptor = "mutated_fault";
      replayfold::FoldedTrace mut_ft;
      replayfold::FoldOptions fopts;
      fopts.mode = replayfold::FoldMode::kBitIdentical;
      fopts.trace_id = 777ULL;
      replayfold::Diagnostic err;
      if (replayfold::FoldedTrace::FoldEvents(events, fopts, mut_ft, err) !=
          replayfold::Verdict::kClean) {
        std::abort();
      }
      for (int t = 0; t < 10; ++t) {
        replayfold::MerkleDiffResult dr;
        const auto d0 = Clock::now();
        if (replayfold::FoldedTrace::Diff(base_ft, mut_ft, {}, dr, err) !=
            replayfold::Verdict::kClean) {
          std::abort();
        }
        const auto d1 = Clock::now();
        DoNotOptimize(dr.node_comparisons);
        diff_ms.push_back(ElapsedMs(d0, d1));
        diff_comps = dr.node_comparisons;
        diff_pruned = dr.subtrees_pruned;
      }

      const double ratio =
          folded_bytes > 0U ? static_cast<double>(est_raw_bytes) / static_cast<double>(folded_bytes)
                            : 0.0;
      os << std::fixed << std::setprecision(3) << "{\"workload\":\"" << kind
         << "\",\"events\":" << n << ",\"est_raw_rftb_bytes\":" << est_raw_bytes
         << ",\"folded_rftf_bytes\":" << folded_bytes << ",\"compression_ratio\":" << ratio
         << ",\"fold_ms\":" << StatsToJson(Summarize(fold_ms))
         << ",\"fold_eps\":" << StatsToJson(Summarize(fold_eps))
         << ",\"unfold_ms\":" << StatsToJson(Summarize(unfold_ms))
         << ",\"unfold_eps\":" << StatsToJson(Summarize(unfold_eps))
         << ",\"event_at_us\":" << StatsToJson(Summarize(event_at_us))
         << ",\"range_128_us\":" << StatsToJson(Summarize(range_us))
         << ",\"diff_ms\":" << StatsToJson(Summarize(diff_ms))
         << ",\"diff_comparisons\":" << diff_comps << ",\"diff_pruned\":" << diff_pruned << '}';
    }
  }
  os << ']';
  return os.str();
}

std::string RunCausalReduceBench() {
  constexpr std::size_t kOrig = 1024U;
  constexpr int kTrials = 5;
  std::vector<replayfold::CpgEvent> evs;
  evs.reserve(kOrig);
  std::uint64_t seq[8] = {};
  std::vector<replayfold::EventId> chain = {100ULL, 250ULL, 410ULL, 620ULL, 810ULL, 950ULL};
  for (std::size_t i = 0U; i < kOrig; ++i) {
    replayfold::CpgEvent ev;
    ev.event_id = static_cast<replayfold::EventId>(i + 1U);
    const std::size_t a = i & 7U;
    ev.actor_id = static_cast<replayfold::ActorId>(a + 1U);
    ev.seq_in_actor = ++seq[a];
    ev.kind = replayfold::CpgEventKind::kOp;
    ev.op_descriptor = "work";
    for (std::size_t c = 0U; c < chain.size(); ++c) {
      if (ev.event_id == chain[c]) {
        ev.op_descriptor = "bug_step_" + std::to_string(c);
        if (c > 0U) {
          ev.causal_deps.push_back(chain[c - 1U]);
        }
      }
    }
    evs.push_back(std::move(ev));
  }

  auto pred = [&](std::span<const std::size_t> kept) -> replayfold::CausalPredicateResult {
    replayfold::CausalPredicateResult r;
    std::size_t matched = 0U;
    for (std::size_t idx : kept) {
      if (evs[idx].op_descriptor.rfind("bug_step_", 0U) == 0U) {
        ++matched;
      }
    }
    if (matched == chain.size()) {
      r.verdict = replayfold::Verdict::kTargetReproduced;
      r.failure_signature = "chain_bug_6";
      r.trigger_event_id = chain.back();
    }
    return r;
  };

  std::vector<double> reduce_ms;
  std::size_t retained = 0U;
  std::size_t evals = 0U;
  bool one_min = false;
  for (int t = -1; t < kTrials; ++t) {
    replayfold::CausalReduceOptions opts;
    opts.closure_mode = replayfold::ClosureMode::kCausalDepsOnly;
    const auto t0 = Clock::now();
    const auto res = replayfold::ReduceCausalTraceIndices(evs, pred, opts);
    const auto t1 = Clock::now();
    if (res.verdict != replayfold::Verdict::kTargetReproduced) {
      std::abort();
    }
    if (t >= 0) {
      reduce_ms.push_back(ElapsedMs(t0, t1));
      retained = res.retained_indices.size();
      evals = res.evals;
      one_min = res.causal_one_minimal;
    }
  }

  std::ostringstream os;
  os << std::fixed << std::setprecision(3) << "{\"original_events\":" << kOrig
     << ",\"retained_events\":" << retained
     << ",\"reduction_ratio\":" << (static_cast<double>(kOrig) / static_cast<double>(retained))
     << ",\"evals\":" << evals << ",\"causal_one_minimal\":" << (one_min ? "true" : "false")
     << ",\"elapsed_ms\":" << StatsToJson(Summarize(reduce_ms)) << '}';
  return os.str();
}

std::string RunFormalAndBundleBench() {
  const std::string_view spec_json =
      R"({"spec_version":1,"spec_id":"bench_q","rules":[{"id":"q_bounds","kind":"state_invariant","expr":{"op":"and","args":[{"op":"ge","args":[{"op":"field","scope":"state","key":"size"},{"op":"int","value":0}]},{"op":"le","args":[{"op":"field","scope":"state","key":"size"},{"op":"field","scope":"state","key":"cap"}]}]}},{"id":"q_cons","kind":"conservation","scope":"state","lhs_keys":["enqueued"],"rhs_keys":["dequeued","size"],"constant":0,"require_all_keys":true}]})";
  replayfold::MonitorSpec spec;
  replayfold::Diagnostic err;
  if (replayfold::ParseMonitorSpecJson(spec_json, spec, err) != replayfold::Verdict::kClean) {
    std::abort();
  }

  constexpr std::size_t kMonEvents = 100000U;
  std::vector<replayfold::CpgEvent> evs;
  evs.reserve(kMonEvents);
  std::int64_t sz = 0, enq = 0, deq = 0;
  for (std::size_t i = 0U; i < kMonEvents; ++i) {
    replayfold::CpgEvent ev;
    ev.event_id = static_cast<replayfold::EventId>(i + 1U);
    ev.actor_id = 1ULL;
    ev.seq_in_actor = static_cast<std::uint64_t>(i + 1U);
    ev.kind = replayfold::CpgEventKind::kOp;
    if (sz < 4) {
      ++sz;
      ++enq;
      ev.op_descriptor = "enqueue";
    } else {
      --sz;
      ++deq;
      ev.op_descriptor = "dequeue";
    }
    const std::string st = R"({"size":)" + std::to_string(sz) + R"(,"cap":4,"enqueued":)" +
                           std::to_string(enq) + R"(,"dequeued":)" + std::to_string(deq) + "}";
    ev.state_snapshot_bytes.assign(st.begin(), st.end());
    ev.event_flags = replayfold::kCpgFlagHasStateSnapshot;
    evs.push_back(std::move(ev));
  }

  std::vector<double> mon_eps;
  for (int t = -1; t < 5; ++t) {
    replayfold::MonitorReport rep;
    const auto t0 = Clock::now();
    if (replayfold::CheckTraceWithMonitor(evs, spec, {}, rep, err) != replayfold::Verdict::kClean ||
        rep.status != replayfold::MonitorStatus::kSatisfied) {
      std::abort();
    }
    const auto t1 = Clock::now();
    if (t >= 0) {
      mon_eps.push_back(static_cast<double>(kMonEvents) / (ElapsedMs(t0, t1) / 1000.0));
    }
  }

  // .rfbundle v1 create & verify latency on 1,000 events
  constexpr std::size_t kBundleEvents = 1000U;
  const auto tmp_rftb =
      std::filesystem::temp_directory_path() /
      ("rf_m8_bundle_src_" + std::to_string(replayfold::pal::CurrentProcessId()) + ".rftb");
  replayfold::CpgWriterOptions wopts;
  wopts.header.trace_id = 888ULL;
  wopts.force_overwrite = true;
  replayfold::CpgStreamWriter writer;
  if (writer.OpenFile(tmp_rftb, wopts, err) != replayfold::Verdict::kClean) {
    std::abort();
  }
  for (std::size_t i = 0U; i < kBundleEvents; ++i) {
    if (writer.WriteEvent(evs[i], err) != replayfold::Verdict::kClean) {
      std::abort();
    }
  }
  if (writer.Finalize(false, err) != replayfold::Verdict::kClean) {
    std::abort();
  }
  std::ifstream in(tmp_rftb, std::ios::binary);
  std::vector<std::uint8_t> rftb_bytes((std::istreambuf_iterator<char>(in)),
                                       std::istreambuf_iterator<char>());
  in.close();
  std::error_code ec;
  std::filesystem::remove(tmp_rftb, ec);

  std::vector<double> create_ms, verify_ms;
  std::size_t bundle_bytes = 0U;
  std::vector<std::uint8_t> bundle;
  for (int t = -1; t < 10; ++t) {
    replayfold::ProofBundleCreateOptions bopts;
    bopts.trace_format = replayfold::RfbdTraceFormat::kRftb;
    bopts.trace_bytes = rftb_bytes;
    bopts.spec = spec;
    bopts.monitor_options.enforce_causal_order = true;
    bopts.trace_id = 888ULL;
    bopts.include_tla = true;
    bopts.include_smt = true;
    replayfold::ProofBundleSummary sum;
    const auto c0 = Clock::now();
    if (replayfold::CreateProofBundleBytes(bopts, bundle, sum, err) !=
        replayfold::Verdict::kClean) {
      std::abort();
    }
    const auto c1 = Clock::now();
    bundle_bytes = bundle.size();

    replayfold::ProofBundleVerifyOptions vopts;
    vopts.recheck_monitor = true;
    vopts.require_causal_order_checked = true;
    const auto v0 = Clock::now();
    if (replayfold::VerifyProofBundleBytes(bundle, vopts, sum, err) !=
        replayfold::Verdict::kClean) {
      std::abort();
    }
    const auto v1 = Clock::now();
    if (t >= 0) {
      create_ms.push_back(ElapsedMs(c0, c1));
      verify_ms.push_back(ElapsedMs(v0, v1));
    }
  }

  std::ostringstream os;
  os << "{\"monitor_events\":" << kMonEvents
     << ",\"monitor_eps\":" << StatsToJson(Summarize(mon_eps))
     << ",\"bundle_events\":" << kBundleEvents << ",\"bundle_bytes\":" << bundle_bytes
     << ",\"bundle_create_ms\":" << StatsToJson(Summarize(create_ms))
     << ",\"bundle_verify_ms\":" << StatsToJson(Summarize(verify_ms)) << '}';
  return os.str();
}

}  // namespace

int main(int argc, char** argv) {
  std::filesystem::path artifact_dir;
  for (int i = 1; i < argc; ++i) {
    if (std::string_view(argv[i]) == "--artifact-dir" && i + 1 < argc) {
      artifact_dir = argv[++i];
    }
  }

  const std::string hot = RunHotPathBench();
  const std::string mt = RunMtScalingBench();
  const std::string fold = RunFoldingMerkleBench(artifact_dir);
  const std::string reduce = RunCausalReduceBench();
  const std::string formal = RunFormalAndBundleBench();

  std::cout << "{\"compiler\":\"" << CompilerTag() << "\",\"blackhole\":" << g_blackhole
            << ",\"hot_path\":" << hot << ",\"mt_scaling\":" << mt << ",\"folding_merkle\":" << fold
            << ",\"causal_reduce\":" << reduce << ",\"formal_bundle\":" << formal << "}\n";
  return 0;
}
