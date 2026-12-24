#include "legacy_store.h"
#include "legacy_worker.hpp"
#include "replayfold/replayfold.hpp"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace {

std::atomic<std::uint64_t> g_io_hook_events{0U};

void RF_CALL CountIoHook(void*, const char*, uint64_t, const uint8_t*, size_t, int32_t) {
  g_io_hook_events.fetch_add(1U, std::memory_order_relaxed);
}

int FailAt(int line, const char* msg) {
  std::fprintf(stderr, "legacy_integration FAILED at line %d: %s\n", line, msg);
  return 1;
}

#define DEMO_CHECK(expr)              \
  do {                                \
    if (!(expr)) {                    \
      return FailAt(__LINE__, #expr); \
    }                                 \
  } while (0)

int RunBenchmark(const std::filesystem::path& tmp_dir) {
  constexpr std::uint64_t kDormantIters = 2000000ULL;

  replayfold_sdk::Context ctx;
  DEMO_CHECK(ctx.init() == RF_OK);
  replayfold_sdk::Recorder rec;

  const auto bench_trace = (tmp_dir / "bench_active.rftb").string();
#if defined(REPLAYFOLD_DISABLE)
  (void)bench_trace;
  auto t0 = std::chrono::steady_clock::now();
  volatile std::uint64_t sum = legacy_demo::BenchDormantCppProbe(ctx, rec, kDormantIters);
  auto t1 = std::chrono::steady_clock::now();
  const double ns_per_op =
      static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count()) /
      static_cast<double>(kDormantIters);
  DEMO_CHECK(sum == kDormantIters);
  std::printf("BENCH mode=compile_out iters=%llu ns_per_op=%.3f\n",
              static_cast<unsigned long long>(kDormantIters), ns_per_op);
  return 0;
#else
  constexpr std::uint64_t kActiveIters = 100000ULL;
  DEMO_CHECK(ctx.set_active(false) == RF_OK);
  // Warm up
  (void)legacy_demo::BenchDormantCppProbe(ctx, rec, 10000ULL);
  auto t0 = std::chrono::steady_clock::now();
  volatile std::uint64_t dormant_sum = legacy_demo::BenchDormantCppProbe(ctx, rec, kDormantIters);
  auto t1 = std::chrono::steady_clock::now();
  const double dormant_ns =
      static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count()) /
      static_cast<double>(kDormantIters);
  DEMO_CHECK(dormant_sum == kDormantIters);
  std::printf("BENCH mode=runtime_disabled iters=%llu ns_per_op=%.3f\n",
              static_cast<unsigned long long>(kDormantIters), dormant_ns);

  rf_recorder_config_t cfg;
  RF_INIT_STRUCT(&cfg, rf_recorder_config_t);
  cfg.force_overwrite = 1u;
  cfg.backpressure_policy = RF_BACKPRESSURE_BLOCK;
  cfg.ring_capacity = 8192u;
  cfg.trace_id = 9001u;
  DEMO_CHECK(rec.open_file(ctx, bench_trace.c_str(), &cfg) == RF_OK);
  DEMO_CHECK(ctx.set_active(true) == RF_OK);

  auto t2 = std::chrono::steady_clock::now();
  volatile std::uint64_t active_sum = legacy_demo::BenchDormantCppProbe(ctx, rec, kActiveIters);
  auto t3 = std::chrono::steady_clock::now();
  DEMO_CHECK(active_sum == kActiveIters);
  DEMO_CHECK(rec.flush(false) == RF_OK);
  rf_recorder_stats_t rstats;
  DEMO_CHECK(rec.stats(rstats) == RF_OK);
  DEMO_CHECK(rec.close() == RF_OK);
  const double active_ns =
      static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(t3 - t2).count()) /
      static_cast<double>(kActiveIters);
  std::printf("BENCH mode=active_recording iters=%llu ns_per_op=%.3f delivered=%llu dropped=%llu\n",
              static_cast<unsigned long long>(kActiveIters), active_ns,
              static_cast<unsigned long long>(rstats.delivered_events),
              static_cast<unsigned long long>(rstats.dropped_events));
  std::error_code ec;
  std::filesystem::remove(bench_trace, ec);
  return 0;
#endif
}

int RunWorkflow(const std::filesystem::path& spec_path, const std::filesystem::path& tmp_dir,
                int inject_bug, const char* tag, rf_monitor_report_t* out_rep,
                rf_bundle_summary_t* out_bsum) {
  replayfold_sdk::Context ctx;
  rf_context_options_t copts;
  RF_INIT_STRUCT(&copts, rf_context_options_t);
  copts.start_active = 0u;
  DEMO_CHECK(ctx.init(&copts) == RF_OK);

  rf_seams_t seams;
  RF_INIT_STRUCT(&seams, rf_seams_t);
  seams.io_hook = CountIoHook;
  DEMO_CHECK(ctx.set_seams(seams) == RF_OK);

  const std::string trace_s = (tmp_dir / (std::string(tag) + ".rftb")).string();
  const std::string bundle_s = (tmp_dir / (std::string(tag) + ".rfbundle")).string();
  const std::string spec_s = spec_path.string();

  rf_recorder_config_t rcfg;
  RF_INIT_STRUCT(&rcfg, rf_recorder_config_t);
  rcfg.force_overwrite = 1u;
  rcfg.backpressure_policy = RF_BACKPRESSURE_BLOCK;
  rcfg.trace_id = inject_bug != 0 ? 2002ULL : 1001ULL;

  replayfold_sdk::Recorder rec;
  DEMO_CHECK(rec.open_file(ctx, trace_s.c_str(), &rcfg) == RF_OK);
  legacy_store_init(ctx.raw(), rec.raw());
  legacy_store_reset(500, 500);

  // Dormant hot-toggle: transfer succeeds, errno stays intact, I/O seam not invoked.
  g_io_hook_events.store(0U, std::memory_order_relaxed);
  errno = EACCES;
#ifdef _WIN32
  SetLastError(0x55AAu);
#endif
  DEMO_CHECK(legacy_store_transfer(10, 0) == 0);
  DEMO_CHECK(errno == EACCES);
#ifdef _WIN32
  DEMO_CHECK(GetLastError() == static_cast<DWORD>(0x55AAu));
#endif
  DEMO_CHECK(g_io_hook_events.load(std::memory_order_relaxed) == 0U);

#if defined(REPLAYFOLD_DISABLE)
  // In compile-out build, host transfers still execute normally without losing side-effects.
  DEMO_CHECK(legacy_demo::RunRawOsWorkers(2, 4, 10, inject_bug) == 0);
  int32_t a = 0;
  int32_t b = 0;
  int32_t tx = 0;
  legacy_store_snapshot(&a, &b, &tx);
  DEMO_CHECK(tx == 9);
  DEMO_CHECK((a + b) == (inject_bug != 0 ? 990 : 1000));
  legacy_store_shutdown();
  (void)rec.close();
  (void)out_rep;
  (void)out_bsum;
  (void)spec_s;
  (void)bundle_s;
  return 0;
#else
  // Turn instrumentation ON live at runtime.
  DEMO_CHECK(ctx.set_active(true) == RF_OK);
  DEMO_CHECK(legacy_demo::RunRawOsWorkers(2, 4, 10, inject_bug) == 0);

  // Mix in a std::thread alongside raw OS threads.
  std::thread extra([]() { (void)legacy_store_transfer(5, 0); });
  extra.join();

  int32_t a = 0;
  int32_t b = 0;
  int32_t tx = 0;
  legacy_store_snapshot(&a, &b, &tx);
  DEMO_CHECK(tx == 10);
  DEMO_CHECK((a + b) == (inject_bug != 0 ? 990 : 1000));
  DEMO_CHECK(g_io_hook_events.load(std::memory_order_relaxed) >= 9U);

  legacy_store_shutdown();
  DEMO_CHECK(rec.flush(false) == RF_OK);
  rf_recorder_stats_t rstats;
  DEMO_CHECK(rec.stats(rstats) == RF_OK);
  DEMO_CHECK(rstats.dropped_events == 0u);
  DEMO_CHECK(rec.close() == RF_OK);

  rf_monitor_options_t mopts;
  RF_INIT_STRUCT(&mopts, rf_monitor_options_t);
  mopts.enforce_causal_order = 1u;
  RF_INIT_STRUCT(out_rep, rf_monitor_report_t);
  const rf_status_t mst =
      rf_monitor_check_trace_file(ctx.raw(), trace_s.c_str(), spec_s.c_str(), &mopts, out_rep);
  if (inject_bug != 0) {
    DEMO_CHECK(mst == RF_ERR_VIOLATION);
    DEMO_CHECK(out_rep->status == RF_MONITOR_VIOLATED);
  } else {
    DEMO_CHECK(mst == RF_OK);
    DEMO_CHECK(out_rep->status == RF_MONITOR_SATISFIED);
  }

  // Deterministic replay verification.
  replayfold_sdk::Replay rep;
  DEMO_CHECK(rep.open_file(ctx, trace_s.c_str()) == RF_OK);
  std::uint64_t count = 0u;
  DEMO_CHECK(rep.event_count(count) == RF_OK);
  DEMO_CHECK(count == rstats.delivered_events);
  std::uint64_t cp_seen = 0u;
  for (std::uint64_t i = 0u; i < count; ++i) {
    rf_decoded_event_t ev;
    char op_buf[64];
    std::uint8_t state_buf[128];
    DEMO_CHECK(rep.next_event(ev, op_buf, sizeof(op_buf), state_buf, sizeof(state_buf)) == RF_OK);
    if (ev.kind == RF_EVENT_CHECKPOINT) {
      ++cp_seen;
    }
  }
  DEMO_CHECK(cp_seen >= 9u);
  rep.reset();

  // Package into tamper-evident .rfbundle and verify.
  rf_bundle_create_options_t bcopts;
  RF_INIT_STRUCT(&bcopts, rf_bundle_create_options_t);
  bcopts.trace_path = trace_s.c_str();
  bcopts.spec_path = spec_s.c_str();
  bcopts.out_bundle_path = bundle_s.c_str();
  bcopts.include_tla = 1u;
  bcopts.include_smt = 1u;
  bcopts.enforce_causal_order = 1u;
  bcopts.force_overwrite = 1u;
  RF_INIT_STRUCT(out_bsum, rf_bundle_summary_t);
  DEMO_CHECK(rf_bundle_create_file(ctx.raw(), &bcopts, out_bsum) == RF_OK);

  rf_bundle_verify_options_t bvopts;
  RF_INIT_STRUCT(&bvopts, rf_bundle_verify_options_t);
  bvopts.bundle_path = bundle_s.c_str();
  bvopts.recheck_monitor = 1u;
  bvopts.require_causal_order_checked = 1u;
  rf_bundle_summary_t vsum;
  RF_INIT_STRUCT(&vsum, rf_bundle_summary_t);
  DEMO_CHECK(rf_bundle_verify_file(ctx.raw(), &bvopts, &vsum) == RF_OK);
  DEMO_CHECK(vsum.verdict == out_rep->status);
  return 0;
#endif
}

}  // namespace

int main(int argc, char** argv) {
  const std::filesystem::path tmp_dir = std::filesystem::temp_directory_path() /
#if defined(REPLAYFOLD_DISABLE)
                                        "replayfold_legacy_demo_disabled";
#else
                                        "replayfold_legacy_demo_enabled";
#endif
  std::error_code ec;
  std::filesystem::remove_all(tmp_dir, ec);
  std::filesystem::create_directories(tmp_dir, ec);

  if (argc > 1 && std::strcmp(argv[1], "--bench") == 0) {
    const int brc = RunBenchmark(tmp_dir);
    std::filesystem::remove_all(tmp_dir, ec);
    return brc;
  }

  const std::filesystem::path spec_path = std::filesystem::path(REPLAYFOLD_LEGACY_SPEC_PATH);
  rf_monitor_report_t pass_rep{};
  rf_bundle_summary_t pass_sum{};
  if (RunWorkflow(spec_path, tmp_dir, 0, "passing", &pass_rep, &pass_sum) != 0) {
    return 1;
  }

  rf_monitor_report_t bug_rep{};
  rf_bundle_summary_t bug_sum{};
  if (RunWorkflow(spec_path, tmp_dir, 1, "buggy", &bug_rep, &bug_sum) != 0) {
    return 1;
  }

#if defined(REPLAYFOLD_DISABLE)
  std::printf("legacy_integration_disabled PASSED\n");
#else
  std::printf("legacy_integration_demo PASSED (pass_verdict=%u bug_verdict=%u rule=%s)\n",
              pass_rep.status, bug_rep.status, bug_rep.first_violating_rule_id);
#endif
  std::filesystem::remove_all(tmp_dir, ec);
  return 0;
}
