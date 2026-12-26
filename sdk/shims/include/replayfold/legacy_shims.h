#ifndef REPLAYFOLD_LEGACY_SHIMS_H
#define REPLAYFOLD_LEGACY_SHIMS_H

/**
 * @file legacy_shims.h
 * @brief Drop-in C99 boundary shims for incremental legacy codebase integration.
 *
 * Delegates to `rf_seams_t` hooks when a context is active, otherwise falls back
 * transparently to host OS calls while preserving `errno` / `GetLastError()`.
 * Each inline helper is safe to call from multiple threads when the registered
 * seam callbacks are themselves thread-safe.
 *
 * POSIX note: define `_POSIX_C_SOURCE >= 199309L` (e.g. `200809L`) before the first
 * header include to enable the `clock_gettime(CLOCK_MONOTONIC)` fallback; under
 * strict `-std=c99` without POSIX feature macros, the host clock fallback returns
 * `0u` (or uses ISO C11 `timespec_get` when available).
 */

#include "replayfold/replayfold_c.h"

#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <time.h>
#endif

#if !defined(_WIN32) && ((defined(_POSIX_C_SOURCE) && _POSIX_C_SOURCE >= 199309L) || \
                         (defined(_XOPEN_SOURCE) && _XOPEN_SOURCE >= 600))
#define RF_SHIM_HAVE_CLOCK_GETTIME 1
#else
#define RF_SHIM_HAVE_CLOCK_GETTIME 0
#endif

static inline uint64_t rf_shim_host_time_ns_(void) {
#if defined(_WIN32)
  DWORD gle = GetLastError();
  LARGE_INTEGER freq;
  LARGE_INTEGER counter;
  uint64_t ns = 0u;
  if (QueryPerformanceFrequency(&freq) && QueryPerformanceCounter(&counter) && freq.QuadPart > 0 &&
      counter.QuadPart >= 0) {
    uint64_t q = (uint64_t)(counter.QuadPart / freq.QuadPart);
    uint64_t r = (uint64_t)(counter.QuadPart % freq.QuadPart);
    ns = q * 1000000000ULL + (r * 1000000000ULL) / (uint64_t)freq.QuadPart;
  }
  SetLastError(gle);
  return ns;
#elif RF_SHIM_HAVE_CLOCK_GETTIME
  int se = errno;
  struct timespec ts;
  uint64_t ns = 0u;
  if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0 && ts.tv_sec >= 0 && ts.tv_nsec >= 0) {
    ns = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
  }
  errno = se;
  return ns;
#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L && defined(TIME_UTC)
  int se = errno;
  struct timespec ts;
  uint64_t ns = 0u;
  if (timespec_get(&ts, TIME_UTC) == TIME_UTC && ts.tv_sec >= 0 && ts.tv_nsec >= 0) {
    ns = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
  }
  errno = se;
  return ns;
#else
  return 0u;
#endif
}

#ifdef __cplusplus
extern "C" {
#endif

#if defined(REPLAYFOLD_DISABLE)

static inline uint64_t rf_shim_time_ns(const rf_context_t* ctx) {
  (void)ctx;
  return rf_shim_host_time_ns_();
}

static inline uint64_t rf_shim_rand_u64(const rf_context_t* ctx, uint64_t* fallback_state) {
  (void)ctx;
  uint64_t x =
      (fallback_state != NULL && *fallback_state != 0u) ? *fallback_state : 0x9E3779B97F4A7C15ULL;
  x ^= x >> 12u;
  x ^= x << 25u;
  x ^= x >> 27u;
  if (fallback_state != NULL) {
    *fallback_state = x;
  }
  return x * 0x2545F4914F6CDD1DULL;
}

static inline void rf_shim_yield(const rf_context_t* ctx, uint32_t site_id) {
  (void)ctx;
  (void)site_id;
}

static inline void rf_shim_io_event(const rf_context_t* ctx, const char* op_name,
                                    uint64_t handle_id, const uint8_t* data, size_t len,
                                    int32_t result_code) {
  (void)ctx;
  (void)op_name;
  (void)handle_id;
  (void)data;
  (void)len;
  (void)result_code;
}

#else

static inline uint64_t rf_shim_time_ns(const rf_context_t* ctx) {
  if (ctx != NULL && rf_context_is_active(ctx)) {
    uint64_t hooked = rf_seam_now_ns(ctx);
    if (hooked != 0u) {
      return hooked;
    }
  }
  return rf_shim_host_time_ns_();
}

static inline uint64_t rf_shim_rand_u64(const rf_context_t* ctx, uint64_t* fallback_state) {
  if (ctx != NULL && rf_context_is_active(ctx)) {
    uint64_t hooked = rf_seam_next_u64(ctx);
    if (hooked != 0u) {
      return hooked;
    }
  }
  {
    uint64_t x =
        (fallback_state != NULL && *fallback_state != 0u) ? *fallback_state : 0x9E3779B97F4A7C15ULL;
    x ^= x >> 12u;
    x ^= x << 25u;
    x ^= x >> 27u;
    if (fallback_state != NULL) {
      *fallback_state = x;
    }
    return x * 0x2545F4914F6CDD1DULL;
  }
}

static inline void rf_shim_yield(const rf_context_t* ctx, uint32_t site_id) {
  if (ctx != NULL && rf_context_is_active(ctx)) {
    rf_seam_yield(ctx, site_id);
  }
}

static inline void rf_shim_io_event(const rf_context_t* ctx, const char* op_name,
                                    uint64_t handle_id, const uint8_t* data, size_t len,
                                    int32_t result_code) {
  if (ctx != NULL && rf_context_is_active(ctx)) {
    rf_seam_io(ctx, op_name, handle_id, data, len, result_code);
  }
}

#endif /* REPLAYFOLD_DISABLE */

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* REPLAYFOLD_LEGACY_SHIMS_H */
