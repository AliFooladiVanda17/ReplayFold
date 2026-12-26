#include "test_harness.hpp"

#include "replayfold/replayfold_c.h"

#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <new>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace {

// Static initialization & destruction order (SIOF/SDOF) probe guard.
// Must never crash, deadlock, or dereference destroyed globals during startup,
// atexit, or static teardown.
struct StaticInitTeardownProbe {
  StaticInitTeardownProbe() noexcept {
    volatile uint32_t ver = rf_abi_version();
    (void)ver;
    volatile const char* vstr = rf_version_string();
    (void)vstr;
    rf_global_set_active(0);
    volatile int32_t act = rf_global_is_active();
    (void)act;
    (void)std::atexit([]() noexcept {
      volatile int32_t a = rf_global_is_active();
      (void)a;
      rf_global_set_active(0);
    });
  }

  ~StaticInitTeardownProbe() noexcept {
    rf_global_set_active(0);
    volatile int32_t act = rf_global_is_active();
    (void)act;
  }
};

StaticInitTeardownProbe g_siof_sdof_probe;

struct AllocTracker {
  std::atomic<std::size_t> allocs{0U};
  std::atomic<std::size_t> frees{0U};
  std::atomic<std::size_t> live_bytes{0U};
  std::atomic<std::size_t> fail_on_alloc{0U};  // 0 = never fail
};

void* RF_CALL TrackedAlloc(void* ud, size_t size, size_t alignment) {
  auto* t = static_cast<AllocTracker*>(ud);
  const std::size_t n = t->allocs.fetch_add(1U, std::memory_order_relaxed) + 1U;
  const std::size_t fail_at = t->fail_on_alloc.load(std::memory_order_relaxed);
  if (fail_at != 0U && n == fail_at) {
    t->allocs.fetch_sub(1U, std::memory_order_relaxed);
    return nullptr;
  }
  void* ptr = nullptr;
  if (alignment > alignof(std::max_align_t)) {
    ptr = ::operator new(size, std::align_val_t{alignment}, std::nothrow);
  } else {
    ptr = ::operator new(size, std::nothrow);
  }
  if (ptr != nullptr) {
    t->live_bytes.fetch_add(size, std::memory_order_relaxed);
  } else {
    t->allocs.fetch_sub(1U, std::memory_order_relaxed);
  }
  return ptr;
}

void RF_CALL TrackedFree(void* ud, void* ptr, size_t size, size_t alignment) {
  if (ptr == nullptr) {
    return;
  }
  auto* t = static_cast<AllocTracker*>(ud);
  t->frees.fetch_add(1U, std::memory_order_relaxed);
  t->live_bytes.fetch_sub(size, std::memory_order_relaxed);
  if (alignment > alignof(std::max_align_t)) {
    ::operator delete(ptr, std::align_val_t{alignment});
  } else {
    ::operator delete(ptr);
  }
}

rf_allocator_t MakeTrackedAllocator(AllocTracker& tracker) {
  rf_allocator_t a;
  RF_INIT_STRUCT(&a, rf_allocator_t);
  a.user_data = &tracker;
  a.alloc_fn = TrackedAlloc;
  a.free_fn = TrackedFree;
  return a;
}

std::filesystem::path MakeTempDir(std::string_view tag) {
  const auto p = std::filesystem::temp_directory_path() /
                 (std::string("replayfold_csdk_abi_") + std::string(tag));
  std::error_code ec;
  std::filesystem::remove_all(p, ec);
  std::filesystem::create_directories(p, ec);
  return p;
}

void WriteTextFile(const std::filesystem::path& p, std::string_view text) {
  std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
  ofs.write(text.data(), static_cast<std::streamsize>(text.size()));
  CHECK_TRUE(ofs.good());
}

void TestEnumParityAndAbiValidation() {
  CHECK_EQ(static_cast<uint32_t>(RF_EVENT_OP), 1u);
  CHECK_EQ(static_cast<uint32_t>(RF_EVENT_SPAWN), 2u);
  CHECK_EQ(static_cast<uint32_t>(RF_EVENT_JOIN), 3u);
  CHECK_EQ(static_cast<uint32_t>(RF_EVENT_SYNC_SEND), 4u);
  CHECK_EQ(static_cast<uint32_t>(RF_EVENT_SYNC_RECV), 5u);
  CHECK_EQ(static_cast<uint32_t>(RF_EVENT_CHECKPOINT), 6u);
  CHECK_EQ(static_cast<uint32_t>(RF_EVENT_DISCONTINUITY_GAP), 7u);
  CHECK_EQ(static_cast<uint32_t>(RF_EVENT_THREAD_EXIT), 8u);
  CHECK_EQ(static_cast<uint32_t>(RF_EVENT_METADATA), 9u);

  // Null required out pointer.
  CHECK_EQ(rf_context_create(nullptr, nullptr), RF_ERR_INVALID_ARG);

  // Wrong major version.
  rf_context_t* ctx = nullptr;
  rf_context_options_t bad_major;
  RF_INIT_STRUCT(&bad_major, rf_context_options_t);
  bad_major.abi_version = (2u << 16u) | 0u;
  CHECK_EQ(rf_context_create(&bad_major, &ctx), RF_ERR_ABI_MISMATCH);
  CHECK_TRUE(ctx == nullptr);

  // Truncated struct_size.
  rf_context_options_t small_sz;
  RF_INIT_STRUCT(&small_sz, rf_context_options_t);
  small_sz.struct_size -= 4u;
  CHECK_EQ(rf_context_create(&small_sz, &ctx), RF_ERR_ABI_MISMATCH);

  // Exact minor==0 with larger struct_size must fail.
  rf_context_options_t wrong_sz;
  RF_INIT_STRUCT(&wrong_sz, rf_context_options_t);
  wrong_sz.struct_size += 8u;
  CHECK_EQ(rf_context_create(&wrong_sz, &ctx), RF_ERR_ABI_MISMATCH);

  // Backward-compatible v1.0 caller (minor==0 with exact sizeof) must succeed.
  rf_context_options_t v10_opts;
  RF_INIT_STRUCT(&v10_opts, rf_context_options_t);
  v10_opts.abi_version = (RF_ABI_VERSION_MAJOR << 16u) | 0u;
  CHECK_EQ(rf_context_create(&v10_opts, &ctx), RF_OK);
  CHECK_TRUE(ctx != nullptr);
  rf_context_destroy(ctx);
  ctx = nullptr;

  // Forward-compatible minor==2 with larger struct_size must succeed.
  rf_context_options_t fwd_opts;
  RF_INIT_STRUCT(&fwd_opts, rf_context_options_t);
  fwd_opts.abi_version = (RF_ABI_VERSION_MAJOR << 16u) | (RF_ABI_VERSION_MINOR + 1u);
  fwd_opts.struct_size = static_cast<uint32_t>(sizeof(rf_context_options_t) + 16u);
  CHECK_EQ(rf_context_create(&fwd_opts, &ctx), RF_OK);
  CHECK_TRUE(ctx != nullptr);
  rf_context_destroy(ctx);

  // Non-zero reserved0 rejected.
  rf_context_options_t bad_res;
  RF_INIT_STRUCT(&bad_res, rf_context_options_t);
  bad_res.reserved0 = 1u;
  CHECK_EQ(rf_context_create(&bad_res, &ctx), RF_ERR_INVALID_ARG);

  // Half-configured allocator rejected.
  AllocTracker tr;
  rf_context_options_t half_alloc;
  RF_INIT_STRUCT(&half_alloc, rf_context_options_t);
  half_alloc.allocator = MakeTrackedAllocator(tr);
  half_alloc.allocator.free_fn = nullptr;
  CHECK_EQ(rf_context_create(&half_alloc, &ctx), RF_ERR_INVALID_ARG);

  // Simulated OOM on context create returns RF_ERR_OOM cleanly.
  tr.fail_on_alloc.store(1U);
  rf_context_options_t oom_opts;
  RF_INIT_STRUCT(&oom_opts, rf_context_options_t);
  oom_opts.allocator = MakeTrackedAllocator(tr);
  CHECK_EQ(rf_context_create(&oom_opts, &ctx), RF_ERR_OOM);
  CHECK_EQ(tr.allocs.load(), 0U);
  CHECK_EQ(tr.frees.load(), 0U);
}

void TestCustomAllocatorBalanceAndErrorBuffer() {
  AllocTracker tr;
  rf_context_options_t opts;
  RF_INIT_STRUCT(&opts, rf_context_options_t);
  opts.allocator = MakeTrackedAllocator(tr);
  opts.start_active = 1u;

  rf_context_t* ctx = nullptr;
  CHECK_EQ(rf_context_create(&opts, &ctx), RF_OK);
  CHECK_TRUE(ctx != nullptr);

  // Trigger an error via invalid spec JSON and verify caller buffer sizing.
  rf_monitor_t* mon = nullptr;
  CHECK_EQ(rf_monitor_create_from_json(ctx, "{bad", 4u, nullptr, &mon), RF_ERR_MALFORMED);
  char tiny[2];
  size_t need = 0u;
  CHECK_EQ(rf_last_error_message(ctx, tiny, sizeof(tiny), &need), RF_ERR_BUFFER_TOO_SMALL);
  CHECK_TRUE(need > sizeof(tiny));
  std::vector<char> msg(need, '\0');
  CHECK_EQ(rf_last_error_message(ctx, msg.data(), msg.size(), &need), RF_OK);
  CHECK_TRUE(std::strlen(msg.data()) > 0U);

  // Create/destroy valid monitor, recorder, and replay handles to confirm balanced frees.
  const std::filesystem::path dir = MakeTempDir("alloc");
  const auto trace_p = (dir / "t.rftb").string();
  rf_recorder_config_t rcfg;
  RF_INIT_STRUCT(&rcfg, rf_recorder_config_t);
  rcfg.force_overwrite = 1u;
  rf_recorder_t* rec = nullptr;
  CHECK_EQ(rf_recorder_open_file(ctx, trace_p.c_str(), &rcfg, &rec), RF_OK);
  CHECK_EQ(rf_recorder_record_op(rec, "ping", nullptr, 0u, nullptr, 0u, nullptr), RF_OK);
  CHECK_EQ(rf_recorder_close(rec), RF_OK);

  rf_replay_t* rep = nullptr;
  CHECK_EQ(rf_replay_open_file(ctx, trace_p.c_str(), &rep), RF_OK);
  rf_replay_close(rep);

  const std::string_view spec_json = R"({"spec_version":1,"spec_id":"alloc_spec","rules":[]})";
  CHECK_EQ(rf_monitor_create_from_json(ctx, spec_json.data(), spec_json.size(), nullptr, &mon),
           RF_OK);
  rf_monitor_destroy(mon);

  rf_context_destroy(ctx);
  CHECK_TRUE(tr.allocs.load() >= 4U);
  CHECK_EQ(tr.allocs.load(), tr.frees.load());
  CHECK_EQ(tr.live_bytes.load(), 0U);

  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

void TestErrnoAndLastErrorPreservation() {
  rf_context_t* ctx = nullptr;
  CHECK_EQ(rf_context_create(nullptr, &ctx), RF_OK);

  auto set_sentinels = []() {
    errno = EACCES;
#ifdef _WIN32
    SetLastError(0x1337u);
#endif
  };
  auto check_sentinels = []() {
    CHECK_EQ(errno, EACCES);
#ifdef _WIN32
    CHECK_EQ(GetLastError(), static_cast<DWORD>(0x1337u));
#endif
  };

  set_sentinels();
  CHECK_EQ(rf_context_set_active(ctx, 1), RF_OK);
  check_sentinels();

  set_sentinels();
  CHECK_EQ(rf_context_is_active(ctx), 1);
  check_sentinels();

  set_sentinels();
  rf_global_set_active(1);
  CHECK_EQ(rf_global_is_active(), 1);
  rf_global_set_active(0);
  check_sentinels();

  set_sentinels();
  CHECK_EQ(rf_seam_now_ns(ctx), 0ULL);
  check_sentinels();

  // Failing API call must also preserve errno / GetLastError().
  char small[1];
  size_t need = 0u;
  set_sentinels();
  CHECK_EQ(rf_last_error_message(ctx, small, 0u, &need), RF_ERR_BUFFER_TOO_SMALL);
  check_sentinels();

  const std::filesystem::path dir = MakeTempDir("errno");
  const auto trace_p = (dir / "e.rftb").string();
  rf_recorder_config_t rcfg;
  RF_INIT_STRUCT(&rcfg, rf_recorder_config_t);
  rcfg.force_overwrite = 1u;
  rf_recorder_t* rec = nullptr;
  set_sentinels();
  CHECK_EQ(rf_recorder_open_file(ctx, trace_p.c_str(), &rcfg, &rec), RF_OK);
  check_sentinels();

  set_sentinels();
  CHECK_EQ(rf_recorder_record_op(rec, "op1", nullptr, 0u, nullptr, 0u, nullptr), RF_OK);
  check_sentinels();

  set_sentinels();
  CHECK_EQ(rf_recorder_flush(rec, 0), RF_OK);
  check_sentinels();

  set_sentinels();
  CHECK_EQ(rf_recorder_close(rec), RF_OK);
  check_sentinels();

  rf_context_destroy(ctx);
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

void TestOnlineMonitorGapAndMultiThreadRecordReplayBundle() {
  rf_context_t* ctx = nullptr;
  CHECK_EQ(rf_context_create(nullptr, &ctx), RF_OK);
  CHECK_EQ(rf_context_set_active(ctx, 1), RF_OK);

  const std::string_view spec_json = R"({
    "spec_version": 1,
    "spec_id": "abi_conservation",
    "rules": [
      {
        "id": "sum_100",
        "kind": "conservation",
        "scope": "state",
        "lhs_keys": ["a", "b"],
        "rhs_keys": [],
        "constant": 100
      }
    ]
  })";

  // 1) Satisfied online monitor.
  {
    rf_monitor_t* mon = nullptr;
    CHECK_EQ(rf_monitor_create_from_json(ctx, spec_json.data(), spec_json.size(), nullptr, &mon),
             RF_OK);
    const std::string_view s_ok = R"({"a":40,"b":60})";
    rf_event_desc_t ev;
    RF_INIT_STRUCT(&ev, rf_event_desc_t);
    ev.kind = RF_EVENT_CHECKPOINT;
    ev.op_descriptor = "cp";
    ev.op_descriptor_len = 2u;
    ev.has_state_snapshot = 1u;
    ev.state_snapshot_bytes = reinterpret_cast<const uint8_t*>(s_ok.data());
    ev.state_snapshot_len = s_ok.size();
    CHECK_EQ(rf_monitor_feed_event(mon, 1u, 1u, 1u, &ev), RF_OK);
    rf_monitor_report_t rep;
    RF_INIT_STRUCT(&rep, rf_monitor_report_t);
    CHECK_EQ(rf_monitor_finalize(mon, &rep), RF_OK);
    CHECK_EQ(rep.status, static_cast<uint32_t>(RF_MONITOR_SATISFIED));
    rf_monitor_destroy(mon);
  }

  // 2) Gap marker produces RF_ERR_INCONCLUSIVE_GAP honestly.
  {
    rf_monitor_t* mon = nullptr;
    CHECK_EQ(rf_monitor_create_from_json(ctx, spec_json.data(), spec_json.size(), nullptr, &mon),
             RF_OK);
    rf_event_desc_t gap;
    RF_INIT_STRUCT(&gap, rf_event_desc_t);
    gap.kind = RF_EVENT_DISCONTINUITY_GAP;
    gap.op_descriptor = "gap";
    gap.op_descriptor_len = 3u;
    CHECK_EQ(rf_monitor_feed_event(mon, 1u, 1u, 1u, &gap), RF_OK);
    rf_monitor_report_t rep;
    RF_INIT_STRUCT(&rep, rf_monitor_report_t);
    CHECK_EQ(rf_monitor_finalize(mon, &rep), RF_ERR_INCONCLUSIVE_GAP);
    CHECK_EQ(rep.status, static_cast<uint32_t>(RF_MONITOR_INCONCLUSIVE_GAP));
    CHECK_EQ(rep.saw_gap, 1u);
    rf_monitor_destroy(mon);
  }

  // 2b) Violation path on online monitor returns RF_ERR_VIOLATION.
  {
    rf_monitor_t* mon = nullptr;
    CHECK_EQ(rf_monitor_create_from_json(ctx, spec_json.data(), spec_json.size(), nullptr, &mon),
             RF_OK);
    const std::string_view s_bad = R"({"a":99,"b":99})";
    rf_event_desc_t ev;
    RF_INIT_STRUCT(&ev, rf_event_desc_t);
    ev.kind = RF_EVENT_CHECKPOINT;
    ev.op_descriptor = "cp_bad";
    ev.op_descriptor_len = 6u;
    ev.has_state_snapshot = 1u;
    ev.state_snapshot_bytes = reinterpret_cast<const uint8_t*>(s_bad.data());
    ev.state_snapshot_len = s_bad.size();
    CHECK_EQ(rf_monitor_feed_event(mon, 1u, 1u, 1u, &ev), RF_OK);
    rf_monitor_report_t rep;
    RF_INIT_STRUCT(&rep, rf_monitor_report_t);
    CHECK_EQ(rf_monitor_finalize(mon, &rep), RF_ERR_VIOLATION);
    CHECK_EQ(rep.status, static_cast<uint32_t>(RF_MONITOR_VIOLATED));
    rf_monitor_destroy(mon);
  }

  // 3) Multi-threaded recording -> offline monitor -> replay -> bundle verify & tamper reject.
  const std::filesystem::path dir = MakeTempDir("e2e");
  const auto trace_p = dir / "mt.rftb";
  const auto spec_p = dir / "spec.json";
  const auto bundle_p = dir / "proof.rfbundle";
  WriteTextFile(spec_p, spec_json);

  rf_recorder_config_t rcfg;
  RF_INIT_STRUCT(&rcfg, rf_recorder_config_t);
  rcfg.force_overwrite = 1u;
  rcfg.backpressure_policy = RF_BACKPRESSURE_BLOCK;
  rcfg.trace_id = 4242u;
  rf_recorder_t* rec = nullptr;
  CHECK_EQ(rf_recorder_open_file(ctx, trace_p.string().c_str(), &rcfg, &rec), RF_OK);

  constexpr int kThreads = 4;
  constexpr int kPerThread = 25;
  std::atomic<int> worker_failures{0};
  std::vector<std::thread> threads;
  threads.reserve(kThreads);
  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back([rec, t, &worker_failures]() {
      const std::string s_ok =
          R"({"a":)" + std::to_string(40 + t) + R"(,"b":)" + std::to_string(60 - t) + "}";
      for (int i = 0; i < kPerThread; ++i) {
        uint64_t id = 0u;
        if (rf_recorder_record_checkpoint(rec, "mt_cp",
                                          reinterpret_cast<const uint8_t*>(s_ok.data()),
                                          s_ok.size(), nullptr, 0u, &id) != RF_OK ||
            id == 0u) {
          worker_failures.fetch_add(1, std::memory_order_relaxed);
        }
      }
    });
  }
  for (auto& th : threads) {
    th.join();
  }
  CHECK_EQ(worker_failures.load(), 0);
  rf_recorder_stats_t rstats;
  RF_INIT_STRUCT(&rstats, rf_recorder_stats_t);
  CHECK_EQ(rf_recorder_flush(rec, 0), RF_OK);
  CHECK_EQ(rf_recorder_get_stats(rec, &rstats), RF_OK);
  CHECK_EQ(rstats.delivered_events, static_cast<uint64_t>(kThreads * kPerThread));
  CHECK_EQ(rstats.dropped_events, 0u);
  CHECK_EQ(rf_recorder_close(rec), RF_OK);

  // Offline monitor check.
  rf_monitor_options_t mopts;
  RF_INIT_STRUCT(&mopts, rf_monitor_options_t);
  mopts.enforce_causal_order = 1u;
  rf_monitor_report_t mrep;
  RF_INIT_STRUCT(&mrep, rf_monitor_report_t);
  CHECK_EQ(rf_monitor_check_trace_file(ctx, trace_p.string().c_str(), spec_p.string().c_str(),
                                       &mopts, &mrep),
           RF_OK);
  CHECK_EQ(mrep.status, static_cast<uint32_t>(RF_MONITOR_SATISFIED));

  // Replay cursor & RF_ERR_BUFFER_TOO_SMALL check (must not advance cursor).
  rf_replay_t* rep = nullptr;
  CHECK_EQ(rf_replay_open_file(ctx, trace_p.string().c_str(), &rep), RF_OK);
  uint64_t count = 0u;
  CHECK_EQ(rf_replay_event_count(rep, &count), RF_OK);
  CHECK_EQ(count, static_cast<uint64_t>(kThreads * kPerThread));
  rf_decoded_event_t dec;
  RF_INIT_STRUCT(&dec, rf_decoded_event_t);
  char tiny_op[2];
  CHECK_EQ(rf_replay_next_event(rep, &dec, tiny_op, sizeof(tiny_op), nullptr, 0u),
           RF_ERR_BUFFER_TOO_SMALL);
  char op_buf[32];
  std::memset(op_buf, 'Z', sizeof(op_buf));
  uint8_t tiny_state[2];
  CHECK_EQ(rf_replay_next_event(rep, &dec, op_buf, sizeof(op_buf), tiny_state, sizeof(tiny_state)),
           RF_ERR_BUFFER_TOO_SMALL);
  // Failed state buffer check must not mutate op_buf or advance cursor.
  CHECK_EQ(op_buf[0], 'Z');
  uint8_t state_buf[64];
  CHECK_EQ(rf_replay_next_event(rep, &dec, op_buf, sizeof(op_buf), state_buf, sizeof(state_buf)),
           RF_OK);
  CHECK_EQ(dec.kind, static_cast<uint32_t>(RF_EVENT_CHECKPOINT));
  CHECK_EQ(std::string(op_buf), std::string("mt_cp"));
  CHECK_EQ(rf_replay_seek(rep, count), RF_OK);
  CHECK_EQ(rf_replay_next_event(rep, &dec, op_buf, sizeof(op_buf), nullptr, 0u), RF_ERR_STOPPED);
  CHECK_EQ(rf_replay_reset(rep), RF_OK);
  CHECK_EQ(rf_replay_next_event(rep, &dec, op_buf, sizeof(op_buf), nullptr, 0u), RF_OK);
  rf_replay_close(rep);

  // Bundle create & verify.
  const std::string trace_s = trace_p.string();
  const std::string spec_s = spec_p.string();
  const std::string bundle_s = bundle_p.string();
  rf_bundle_create_options_t bcopts;
  RF_INIT_STRUCT(&bcopts, rf_bundle_create_options_t);
  bcopts.trace_path = trace_s.c_str();
  bcopts.spec_path = spec_s.c_str();
  bcopts.out_bundle_path = bundle_s.c_str();
  bcopts.include_tla = 1u;
  bcopts.include_smt = 1u;
  bcopts.enforce_causal_order = 1u;
  bcopts.force_overwrite = 1u;
  rf_bundle_summary_t bsum;
  RF_INIT_STRUCT(&bsum, rf_bundle_summary_t);
  CHECK_EQ(rf_bundle_create_file(ctx, &bcopts, &bsum), RF_OK);
  CHECK_EQ(bsum.verdict, static_cast<uint32_t>(RF_MONITOR_SATISFIED));
  CHECK_EQ(bsum.has_tla, 1u);
  CHECK_EQ(bsum.has_smt, 1u);

  rf_bundle_verify_options_t bvopts;
  RF_INIT_STRUCT(&bvopts, rf_bundle_verify_options_t);
  bvopts.bundle_path = bundle_s.c_str();
  bvopts.recheck_monitor = 1u;
  bvopts.require_causal_order_checked = 1u;
  rf_bundle_summary_t vsum;
  RF_INIT_STRUCT(&vsum, rf_bundle_summary_t);
  CHECK_EQ(rf_bundle_verify_file(ctx, &bvopts, &vsum), RF_OK);
  CHECK_EQ(vsum.causal_order_checked, 1u);
  CHECK_EQ(vsum.monitor_rechecked, 1u);
  CHECK_EQ(vsum.reserved0, 0u);

  // Flip 1 byte in bundle and verify rejection.
  {
    std::fstream fs(bundle_p, std::ios::in | std::ios::out | std::ios::binary);
    CHECK_TRUE(fs.good());
    fs.seekg(80, std::ios::beg);
    char b = 0;
    fs.read(&b, 1);
    b = static_cast<char>(static_cast<unsigned char>(b) ^ 0x5AU);
    fs.seekp(80, std::ios::beg);
    fs.write(&b, 1);
  }
  CHECK_EQ(rf_bundle_verify_file(ctx, &bvopts, &vsum), RF_ERR_MALFORMED);

  rf_context_destroy(ctx);
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

void TestSeamsRoundTrip() {
  rf_context_t* ctx = nullptr;
  CHECK_EQ(rf_context_create(nullptr, &ctx), RF_OK);
  rf_seams_t in;
  RF_INIT_STRUCT(&in, rf_seams_t);
  in.user_data = reinterpret_cast<void*>(0x1234u);
  in.clock_now_ns = [](void*) -> uint64_t { return 999ULL; };
  in.entropy_next_u64 = [](void*) -> uint64_t { return 777ULL; };
  CHECK_EQ(rf_context_set_seams(ctx, &in), RF_OK);
  rf_seams_t out;
  RF_INIT_STRUCT(&out, rf_seams_t);
  CHECK_EQ(rf_context_get_seams(ctx, &out), RF_OK);
  CHECK_TRUE(out.user_data == in.user_data);
  CHECK_EQ(rf_seam_now_ns(ctx), 999ULL);
  CHECK_EQ(rf_seam_next_u64(ctx), 777ULL);

  // Forward-compatible v1.1 header set must NOT clobber v1.0 get header (and vice versa).
  struct ExtendedSeamsV11 {
    rf_seams_t base;
    uint64_t reserved_ext1;
    uint64_t reserved_ext2;
  };
  ExtendedSeamsV11 ext_in{};
  RF_INIT_STRUCT(&ext_in.base, rf_seams_t);
  ext_in.base.struct_size = static_cast<uint32_t>(sizeof(ExtendedSeamsV11));
  ext_in.base.abi_version = (RF_ABI_VERSION_MAJOR << 16u) | (RF_ABI_VERSION_MINOR + 1u);
  ext_in.base.clock_now_ns = [](void*) -> uint64_t { return 1234ULL; };
  CHECK_EQ(rf_context_set_seams(ctx, &ext_in.base), RF_OK);

  rf_seams_t v10_out;
  RF_INIT_STRUCT(&v10_out, rf_seams_t);
  CHECK_EQ(rf_context_get_seams(ctx, &v10_out), RF_OK);
  CHECK_EQ(v10_out.struct_size, static_cast<uint32_t>(sizeof(rf_seams_t)));
  CHECK_EQ(v10_out.abi_version, RF_ABI_VERSION);
  CHECK_EQ(rf_seam_now_ns(ctx), 1234ULL);

  // Conversely, forward-compatible minor+1 get preserves caller's struct_size / abi_version.
  ExtendedSeamsV11 ext_out{};
  RF_INIT_STRUCT(&ext_out.base, rf_seams_t);
  ext_out.base.struct_size = static_cast<uint32_t>(sizeof(ExtendedSeamsV11));
  ext_out.base.abi_version = (RF_ABI_VERSION_MAJOR << 16u) | (RF_ABI_VERSION_MINOR + 1u);
  CHECK_EQ(rf_context_get_seams(ctx, &ext_out.base), RF_OK);
  CHECK_EQ(ext_out.base.struct_size, static_cast<uint32_t>(sizeof(ExtendedSeamsV11)));
  CHECK_EQ(ext_out.base.abi_version, (RF_ABI_VERSION_MAJOR << 16u) | (RF_ABI_VERSION_MINOR + 1u));
  CHECK_TRUE(ext_out.base.clock_now_ns == ext_in.base.clock_now_ns);

  rf_context_destroy(ctx);
}

void TestRecorderOpenOomRollback() {
  AllocTracker tr;
  tr.fail_on_alloc.store(2U);  // Context succeeds (alloc #1); recorder handle fails (alloc #2).
  rf_context_options_t opts;
  RF_INIT_STRUCT(&opts, rf_context_options_t);
  opts.allocator = MakeTrackedAllocator(tr);
  rf_context_t* ctx = nullptr;
  CHECK_EQ(rf_context_create(&opts, &ctx), RF_OK);

  const std::filesystem::path dir = MakeTempDir("rec_oom");
  const auto trace_p = (dir / "oom.rftb").string();
  rf_recorder_config_t rcfg;
  RF_INIT_STRUCT(&rcfg, rf_recorder_config_t);
  rcfg.force_overwrite = 1u;
  rf_recorder_t* rec = nullptr;
  CHECK_EQ(rf_recorder_open_file(ctx, trace_p.c_str(), &rcfg, &rec), RF_ERR_OOM);
  CHECK_TRUE(rec == nullptr);

  rf_context_destroy(ctx);
  CHECK_EQ(tr.allocs.load(), 1U);
  CHECK_EQ(tr.frees.load(), 1U);
  CHECK_EQ(tr.live_bytes.load(), 0U);
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
}

}  // namespace

int main() {
  TestEnumParityAndAbiValidation();
  TestCustomAllocatorBalanceAndErrorBuffer();
  TestErrnoAndLastErrorPreservation();
  TestOnlineMonitorGapAndMultiThreadRecordReplayBundle();
  TestSeamsRoundTrip();
  TestRecorderOpenOomRollback();
  if (::replayfold::test::g_checks_failed != 0) {
    std::cerr << "test_c_sdk_abi: FAILED (" << ::replayfold::test::g_checks_passed << " passed, "
              << ::replayfold::test::g_checks_failed << " failed)\n";
    return 1;
  }
  std::cout << "test_c_sdk_abi: OK (" << ::replayfold::test::g_checks_passed << " checks passed)\n";
  return 0;
}
