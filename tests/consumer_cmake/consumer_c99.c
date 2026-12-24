#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "replayfold/legacy_shims.h"
#include "replayfold/replayfold_c.h"

#include <stdio.h>
#include <string.h>

int main(void) {
  rf_context_options_t opts;
  rf_context_t* ctx = NULL;
  rf_monitor_t* mon = NULL;
  rf_event_desc_t ev;
  rf_monitor_report_t rep;
  const char* spec_json =
      "{\"spec_version\":1,\"spec_id\":\"ext_c99\",\"rules\":["
      "{\"id\":\"r\",\"kind\":\"state_invariant\",\"expr\":{"
      "\"op\":\"ge\",\"args\":[{\"op\":\"field\",\"scope\":\"state\",\"key\":\"x\"},"
      "{\"op\":\"int\",\"value\":0}]}}]}";
  const char* snap = "{\"x\":5}";
  uint64_t rng = 1u;

  if (rf_abi_version() != RF_ABI_VERSION) {
    return 1;
  }
  RF_INIT_STRUCT(&opts, rf_context_options_t);
  opts.start_active = 1u;
  if (rf_context_create(&opts, &ctx) != RF_OK || ctx == NULL) {
    return 2;
  }
  (void)rf_shim_time_ns(ctx);
  if (rf_shim_rand_u64(ctx, &rng) == 0u) {
    rf_context_destroy(ctx);
    return 3;
  }
  if (rf_monitor_create_from_json(ctx, spec_json, strlen(spec_json), NULL, &mon) != RF_OK) {
    rf_context_destroy(ctx);
    return 4;
  }
  RF_INIT_STRUCT(&ev, rf_event_desc_t);
  ev.kind = RF_EVENT_CHECKPOINT;
  ev.op_descriptor = "cp";
  ev.op_descriptor_len = 2u;
  ev.has_state_snapshot = 1u;
  ev.state_snapshot_bytes = (const uint8_t*)snap;
  ev.state_snapshot_len = strlen(snap);
  if (rf_monitor_feed_event(mon, 1u, 1u, 1u, &ev) != RF_OK) {
    rf_monitor_destroy(mon);
    rf_context_destroy(ctx);
    return 5;
  }
  RF_INIT_STRUCT(&rep, rf_monitor_report_t);
  if (rf_monitor_finalize(mon, &rep) != RF_OK || rep.status != RF_MONITOR_SATISFIED) {
    rf_monitor_destroy(mon);
    rf_context_destroy(ctx);
    return 6;
  }
  rf_monitor_destroy(mon);
  rf_context_destroy(ctx);
  printf("consumer_c99 PASSED\n");
  return 0;
}
