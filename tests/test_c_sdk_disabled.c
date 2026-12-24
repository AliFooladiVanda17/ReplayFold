/*
 * Compile-out verification under -DREPLAYFOLD_DISABLE=1.
 * Proves every probe compiles out cleanly and RF_EVAL_WITH_PROBE preserves
 * required host side-effects exactly once without evaluating the probe.
 */

#ifndef REPLAYFOLD_DISABLE
#define REPLAYFOLD_DISABLE 1
#endif

#include "replayfold/legacy_shims.h"
#include "replayfold/replayfold_c.h"

#include <errno.h>
#include <stdio.h>

static int fail_at(int line, const char* expr) {
  fprintf(stderr, "test_c_sdk_disabled FAILED at line %d: %s\n", line, expr);
  return 1;
}

#define C_CHECK(expr)                  \
  do {                                 \
    if (!(expr)) {                     \
      return fail_at(__LINE__, #expr); \
    }                                  \
  } while (0)

static int bump_host_state(int* x, int delta) {
  *x += delta;
  return *x;
}

int rf_test_forbidden_probe(int* calls);
int rf_test_forbidden_probe(int* calls) {
  *calls += 1;
  return 99;
}

int main(void) {
  int host_val = 10;
  int probe_calls = 0;
  int got = 0;
  uint64_t out_id = 123u;
  uint64_t rng = 7u;

  /* Disabled probes must be zero-instruction no-ops even with NULL handles. */
  RF_PROBE_ENTER(NULL, NULL, "enter");
  RF_PROBE_EXIT(NULL, NULL, "exit", 0u);
  RF_PROBE_EDGE(NULL, NULL, "edge", 0u, &out_id);
  RF_PROBE_CHECKPOINT(NULL, NULL, "cp", "{}", 2u, &out_id);
  C_CHECK(out_id == 123u);

  /* Required host side-effect must execute exactly once; probe must not run. */
  got = RF_EVAL_WITH_PROBE(bump_host_state(&host_val, 3), rf_test_forbidden_probe(&probe_calls));
  C_CHECK(got == 13);
  C_CHECK(host_val == 13);
  C_CHECK(probe_calls == 0);

  /* Disabled shims preserve errno/GetLastError and avoid touching ctx. */
  errno = EBADF;
#if defined(_WIN32)
  SetLastError(0x4242u);
#endif
  (void)rf_shim_time_ns(NULL);
  C_CHECK(errno == EBADF);
#if defined(_WIN32)
  C_CHECK(GetLastError() == 0x4242u);
#endif
  C_CHECK(rf_shim_rand_u64(NULL, &rng) != 0u);
  rf_shim_yield(NULL, 1u);
  rf_shim_io_event(NULL, "write", 1u, NULL, 0u, 0);

  printf("test_c_sdk_disabled PASSED\n");
  return 0;
}
