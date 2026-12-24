/*
 * Verification of the thin header-only C++11–C++23 wrapper under
 * -fno-exceptions -fno-rtti (Clang/GCC) and /EHs-c- /GR- (MSVC).
 */

#include "replayfold/replayfold.hpp"

#include <cstdio>
#include <cstring>

static int fail_at(int line, const char* expr) {
  std::fprintf(stderr, "test_c_sdk_cpp11_noexc FAILED at line %d: %s\n", line, expr);
  return 1;
}

#define CHECK(expr)                    \
  do {                                 \
    if (!(expr)) {                     \
      return fail_at(__LINE__, #expr); \
    }                                  \
  } while (0)

static int bump_value(int* v) {
  *v += 7;
  return *v;
}

int main() {
  replayfold_sdk::Context ctx;
  CHECK(!ctx.valid());
  CHECK(!ctx.is_active());
  CHECK(ctx.init() == RF_OK);
  CHECK(ctx.valid());
  CHECK(!ctx.is_active());

  /* Move construction preserves handle & active bit cleanly. */
  CHECK(ctx.set_active(true) == RF_OK);
  CHECK(ctx.is_active());
  replayfold_sdk::Context moved_ctx(static_cast<replayfold_sdk::Context&&>(ctx));
  CHECK(!ctx.valid());
  CHECK(moved_ctx.valid());
  CHECK(moved_ctx.is_active());

  const char* trace_path = "test_c_sdk_cpp11_tmp.rftb";
  rf_recorder_config_t cfg;
  RF_INIT_STRUCT(&cfg, rf_recorder_config_t);
  cfg.force_overwrite = 1u;
  cfg.trace_id = 11u;

  replayfold_sdk::Recorder rec;
  CHECK(rec.open_file(moved_ctx, trace_path, &cfg) == RF_OK);
  CHECK(rec.actor_id() != 0u);

  const char* cp = "{\"v\":42}";
  std::uint64_t cp_id = 0u;
  RF_CPP_PROBE_OP(moved_ctx, rec, "cpp11_op");
  RF_CPP_PROBE_CHECKPOINT(moved_ctx, rec, "cpp11_cp", cp, std::strlen(cp), &cp_id);
  CHECK(cp_id != 0u);

  int x = 1;
  CHECK(RF_CPP_PRESERVE(bump_value(&x)) == 8);
  CHECK(x == 8);

  CHECK(rec.flush(false) == RF_OK);
  rf_recorder_stats_t st;
  CHECK(rec.stats(st) == RF_OK);
  CHECK(st.delivered_events >= 2u);
  CHECK(rec.close() == RF_OK);

  /* Online monitor check. */
  const char* spec_json =
      "{\"spec_version\":1,\"spec_id\":\"cpp11_spec\",\"rules\":["
      "{\"id\":\"nonneg\",\"kind\":\"state_invariant\",\"expr\":{"
      "\"op\":\"ge\",\"args\":[{\"op\":\"field\",\"scope\":\"state\",\"key\":\"v\"},"
      "{\"op\":\"int\",\"value\":0}]}}]}";
  replayfold_sdk::Monitor mon;
  CHECK(mon.create_from_json(moved_ctx, spec_json, std::strlen(spec_json)) == RF_OK);
  rf_event_desc_t ev;
  RF_INIT_STRUCT(&ev, rf_event_desc_t);
  ev.kind = RF_EVENT_CHECKPOINT;
  ev.op_descriptor = "cpp11_cp";
  ev.op_descriptor_len = std::strlen(ev.op_descriptor);
  ev.has_state_snapshot = 1u;
  ev.state_snapshot_bytes = reinterpret_cast<const std::uint8_t*>(cp);
  ev.state_snapshot_len = std::strlen(cp);
  CHECK(mon.feed(1u, 1u, 1u, ev) == RF_OK);
  rf_monitor_report_t mrep;
  CHECK(mon.finalize(mrep) == RF_OK);
  CHECK(mrep.status == RF_MONITOR_SATISFIED);

  /* Replay wrapper check. */
  replayfold_sdk::Replay rep;
  CHECK(rep.open_file(moved_ctx, trace_path) == RF_OK);
  std::uint64_t count = 0u;
  CHECK(rep.event_count(count) == RF_OK);
  CHECK(count >= 2u);
  rf_decoded_event_t dec;
  char op_buf[64];
  std::uint8_t state_buf[64];
  CHECK(rep.seek(1u) == RF_OK);
  CHECK(rep.next_event(dec, op_buf, sizeof(op_buf), state_buf, sizeof(state_buf)) == RF_OK);
  CHECK(dec.kind == RF_EVENT_CHECKPOINT);
  CHECK(std::strcmp(op_buf, "cpp11_cp") == 0);

  rep.reset();
  mon.reset();
  moved_ctx.reset();
  (void)std::remove(trace_path);

  std::printf("test_c_sdk_cpp11_noexc PASSED\n");
  return 0;
}
