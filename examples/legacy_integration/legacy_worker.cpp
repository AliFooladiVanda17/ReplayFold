#include "legacy_worker.hpp"

#include "legacy_store.h"

#include <cstddef>
#include <cstdint>
#include <cstdlib>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <process.h>
#include <windows.h>
#else
#include <pthread.h>
#endif

namespace {

/* Static constructor/destructor probe executed outside main(). */
struct LegacyStaticProbe {
  LegacyStaticProbe() noexcept {
    volatile std::uint32_t ver = rf_abi_version();
    (void)ver;
    volatile std::int32_t act = rf_global_is_active();
    (void)act;
  }
  ~LegacyStaticProbe() noexcept {
    rf_global_set_active(0);
  }
};

LegacyStaticProbe g_legacy_static_probe;

struct WorkerArg {
  std::int32_t transfers;
  std::int32_t amount;
  std::int32_t inject_bug;
  std::int32_t errors;
};

#if defined(_WIN32)
unsigned __stdcall WorkerProc(void* raw) {
  WorkerArg* arg = static_cast<WorkerArg*>(raw);
  for (std::int32_t i = 0; i < arg->transfers; ++i) {
    if (legacy_store_transfer(arg->amount, arg->inject_bug) != 0) {
      arg->errors += 1;
    }
  }
  return 0u;
}
#else
void* WorkerProc(void* raw) {
  WorkerArg* arg = static_cast<WorkerArg*>(raw);
  for (std::int32_t i = 0; i < arg->transfers; ++i) {
    if (legacy_store_transfer(arg->amount, arg->inject_bug) != 0) {
      arg->errors += 1;
    }
  }
  return NULL;
}
#endif

} /* namespace */

namespace legacy_demo {

std::int32_t RunRawOsWorkers(std::int32_t num_threads, std::int32_t transfers_per_thread,
                             std::int32_t amount, std::int32_t inject_bug) {
  static const std::int32_t kMaxThreads = 8;
  if (num_threads <= 0 || num_threads > kMaxThreads) {
    return -1;
  }
  WorkerArg args[kMaxThreads];
#if defined(_WIN32)
  HANDLE handles[kMaxThreads];
  for (std::int32_t i = 0; i < num_threads; ++i) {
    args[i].transfers = transfers_per_thread;
    args[i].amount = amount;
    args[i].inject_bug = inject_bug;
    args[i].errors = 0;
    uintptr_t h = _beginthreadex(NULL, 0u, WorkerProc, &args[i], 0u, NULL);
    if (h == 0u) {
      for (std::int32_t j = 0; j < i; ++j) {
        (void)WaitForSingleObject(handles[j], INFINITE);
        (void)CloseHandle(handles[j]);
      }
      return -2;
    }
    handles[i] = reinterpret_cast<HANDLE>(h);
  }
  for (std::int32_t i = 0; i < num_threads; ++i) {
    (void)WaitForSingleObject(handles[i], INFINITE);
    (void)CloseHandle(handles[i]);
  }
#else
  pthread_t tids[kMaxThreads];
  for (std::int32_t i = 0; i < num_threads; ++i) {
    args[i].transfers = transfers_per_thread;
    args[i].amount = amount;
    args[i].inject_bug = inject_bug;
    args[i].errors = 0;
    if (pthread_create(&tids[i], NULL, WorkerProc, &args[i]) != 0) {
      for (std::int32_t j = 0; j < i; ++j) {
        (void)pthread_join(tids[j], NULL);
      }
      return -2;
    }
  }
  for (std::int32_t i = 0; i < num_threads; ++i) {
    (void)pthread_join(tids[i], NULL);
  }
#endif
  std::int32_t total_errors = 0;
  for (std::int32_t i = 0; i < num_threads; ++i) {
    total_errors += args[i].errors;
  }
  return total_errors;
}

std::uint64_t BenchDormantCppProbe(replayfold_sdk::Context& ctx, replayfold_sdk::Recorder& rec,
                                   std::uint64_t iterations) {
  (void)ctx;
  (void)rec;
  volatile std::uint64_t sink = 0u;
  for (std::uint64_t i = 0u; i < iterations; ++i) {
    RF_CPP_PROBE_OP(ctx, rec, "bench_op");
    sink = sink + RF_CPP_PRESERVE(1u);
  }
  return sink;
}

} /* namespace legacy_demo */
