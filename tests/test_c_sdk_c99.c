/*
 * Strict ISO C99 consumer verification for replayfold_c.h and legacy_shims.h.
 * Compiled with -std=c99 -pedantic-errors -Wall -Wextra -Werror (Clang/GCC)
 * and /TC /W4 /WX (MSVC).
 */

#include "replayfold/legacy_shims.h"
#include "replayfold/replayfold_c.h"

#if defined(_WIN32)
#include "win_hook_table.h"
#endif

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct seam_state_s {
  uint64_t ticks;
  uint64_t rng;
  uint32_t yields;
  uint32_t io_calls;
} seam_state_t;

static uint64_t RF_CALL fake_clock(void* ud) {
  seam_state_t* s = (seam_state_t*)ud;
  s->ticks += 100u;
  return s->ticks;
}

static uint64_t RF_CALL fake_rng(void* ud) {
  seam_state_t* s = (seam_state_t*)ud;
  s->rng += 7u;
  return s->rng;
}

static void RF_CALL fake_yield(void* ud, uint32_t site_id) {
  seam_state_t* s = (seam_state_t*)ud;
  (void)site_id;
  s->yields += 1u;
}

static void RF_CALL fake_io(void* ud, const char* op_name, uint64_t handle_id, const uint8_t* data,
                            size_t len, int32_t result_code) {
  seam_state_t* s = (seam_state_t*)ud;
  (void)op_name;
  (void)handle_id;
  (void)data;
  (void)len;
  (void)result_code;
  s->io_calls += 1u;
}

static int32_t RF_CALL fake_env(void* ud, const char* key, char* out_buf, size_t buf_cap,
                                size_t* out_len) {
  const char* val = "c99_ok";
  size_t need = strlen(val) + 1u;
  (void)ud;
  if (key == NULL || strcmp(key, "RF_TEST_KEY") != 0) {
    return RF_ERR_NOT_FOUND;
  }
  if (out_len != NULL) {
    *out_len = need;
  }
  if (out_buf == NULL || buf_cap < need) {
    return RF_ERR_BUFFER_TOO_SMALL;
  }
  memcpy(out_buf, val, need);
  return RF_OK;
}

#if defined(_WIN32)
static uint64_t RF_CALL orig_tick_stub(void) {
  return 42u;
}

static int32_t RF_CALL orig_write_stub(uint64_t handle, const uint8_t* data, size_t len) {
  (void)handle;
  (void)data;
  return (int32_t)len;
}
#endif

static int fail_at(int line, const char* expr) {
  fprintf(stderr, "test_c_sdk_c99 FAILED at line %d: %s\n", line, expr);
  return 1;
}

#define C_CHECK(expr)                  \
  do {                                 \
    if (!(expr)) {                     \
      return fail_at(__LINE__, #expr); \
    }                                  \
  } while (0)

static int side_effect_bump(int* counter, int delta) {
  *counter += delta;
  return *counter;
}

int main(void) {
  rf_context_options_t ctx_opts;
  rf_context_t* ctx = NULL;
  rf_seams_t seams;
  seam_state_t seam_state;
  rf_recorder_config_t rec_cfg;
  rf_recorder_t* rec = NULL;
  rf_recorder_stats_t stats;
  uint64_t ev_id = 0u;
  uint64_t edge_id = 0u;
  uint64_t ck_id = 0u;
  const char* trace_path = "test_c_sdk_c99_tmp.rftb";
  const char* state_json = "{\"ok\":true,\"count\":1}";
  char env_buf[32];
  size_t env_len = 0u;
  uint64_t rng_fallback = 1u;
  int side_counter = 0;
  int eval_res = 0;
  int rc = 0;

  C_CHECK(rf_abi_version() == RF_ABI_VERSION);
  C_CHECK(rf_version_string() != NULL);
  C_CHECK(strcmp(rf_status_string(RF_OK), "ok") == 0);
  C_CHECK(rf_global_is_active() == 0);
  rf_global_set_active(1);
  C_CHECK(rf_global_is_active() == 1);
  rf_global_set_active(0);
  C_CHECK(rf_global_is_active() == 0);

  RF_INIT_STRUCT(&ctx_opts, rf_context_options_t);
  ctx_opts.start_active = 0u;
  C_CHECK(rf_context_create(&ctx_opts, &ctx) == RF_OK);
  C_CHECK(ctx != NULL);
  C_CHECK(rf_context_is_active(ctx) == 0);

  memset(&seam_state, 0, sizeof(seam_state));
  RF_INIT_STRUCT(&seams, rf_seams_t);
  seams.user_data = &seam_state;
  seams.clock_now_ns = fake_clock;
  seams.entropy_next_u64 = fake_rng;
  seams.schedule_yield = fake_yield;
  seams.io_hook = fake_io;
  seams.env_get = fake_env;
  C_CHECK(rf_context_set_seams(ctx, &seams) == RF_OK);

  /* Dormant mode bypasses seam hooks and uses OS/fallback cleanly. */
  errno = EACCES;
  (void)rf_shim_time_ns(ctx);
  C_CHECK(errno == EACCES);
  C_CHECK(seam_state.ticks == 0u);
  C_CHECK(rf_shim_rand_u64(ctx, &rng_fallback) != 0u);
  C_CHECK(seam_state.rng == 0u);

  /* Active mode routes shims through seams. */
  C_CHECK(rf_context_set_active(ctx, 1) == RF_OK);
  C_CHECK(rf_shim_time_ns(ctx) == 100u);
  C_CHECK(rf_shim_rand_u64(ctx, &rng_fallback) == 7u);
  rf_shim_yield(ctx, 12u);
  rf_shim_io_event(ctx, "write", 3u, (const uint8_t*)"hi", 2u, 2);
  C_CHECK(seam_state.yields == 1u);
  C_CHECK(seam_state.io_calls == 1u);
  C_CHECK(rf_seam_get_env(ctx, "RF_TEST_KEY", env_buf, sizeof(env_buf), &env_len) == RF_OK);
  C_CHECK(strcmp(env_buf, "c99_ok") == 0);
  C_CHECK(env_len == 7u);

#if defined(_WIN32)
  {
    rf_win_hook_table_t table;
    uint8_t msg[3] = {'a', 'b', 'c'};
    rf_win_hook_install(&table, ctx, orig_tick_stub, orig_write_stub);
    C_CHECK(rf_win_hooked_tick(&table) == 200u);
    C_CHECK(rf_win_hooked_write(&table, 9u, msg, 3u) == 3);
    C_CHECK(seam_state.io_calls == 2u);
    C_CHECK(rf_context_set_active(ctx, 0) == RF_OK);
    C_CHECK(rf_win_hooked_tick(&table) == 42u);
    C_CHECK(rf_context_set_active(ctx, 1) == RF_OK);
  }
#endif

  RF_INIT_STRUCT(&rec_cfg, rf_recorder_config_t);
  rec_cfg.force_overwrite = 1u;
  rec_cfg.backpressure_policy = RF_BACKPRESSURE_BLOCK;
  rec_cfg.trace_id = 77u;
  C_CHECK(rf_recorder_open_file(ctx, trace_path, &rec_cfg, &rec) == RF_OK);
  C_CHECK(rf_recorder_actor_id(rec) != 0u);

  RF_PROBE_ENTER(ctx, rec, "c99_enter");
  C_CHECK(rf_recorder_record_op(rec, "c99_op", (const uint8_t*)"in", 2u, (const uint8_t*)"out", 3u,
                                &ev_id) == RF_OK);
  C_CHECK(ev_id != 0u);
  RF_PROBE_EDGE(ctx, rec, "c99_send", ev_id, &edge_id);
  C_CHECK(edge_id != 0u);
  RF_PROBE_EXIT(ctx, rec, "c99_exit", edge_id);
  RF_PROBE_CHECKPOINT(ctx, rec, "c99_cp", state_json, strlen(state_json), &ck_id);
  C_CHECK(ck_id != 0u);

  eval_res = RF_EVAL_WITH_PROBE(side_effect_bump(&side_counter, 5),
                                rf_recorder_record_op(rec, "c99_eval", NULL, 0u, NULL, 0u, NULL));
  C_CHECK(eval_res == 5);
  C_CHECK(side_counter == 5);

  C_CHECK(rf_recorder_flush(rec, 0) == RF_OK);
  RF_INIT_STRUCT(&stats, rf_recorder_stats_t);
  C_CHECK(rf_recorder_get_stats(rec, &stats) == RF_OK);
  C_CHECK(stats.delivered_events >= 6u);
  C_CHECK(stats.dropped_events == 0u);

  C_CHECK(rf_recorder_close(rec) == RF_OK);
  rf_context_destroy(ctx);
  (void)remove(trace_path);

  printf("test_c_sdk_c99 PASSED\n");
  return rc;
}
