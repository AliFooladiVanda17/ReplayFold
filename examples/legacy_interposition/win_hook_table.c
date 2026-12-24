#include "win_hook_table.h"

#include "replayfold/legacy_shims.h"

void RF_CALL rf_win_hook_install(rf_win_hook_table_t* table, rf_context_t* ctx,
                                 rf_win_tick_fn orig_tick, rf_win_write_fn orig_write) {
  if (table == NULL) {
    return;
  }
  table->ctx = ctx;
  table->orig_tick = orig_tick;
  table->orig_write = orig_write;
}

uint64_t RF_CALL rf_win_hooked_tick(const rf_win_hook_table_t* table) {
  if (table != NULL && table->ctx != NULL && rf_context_is_active(table->ctx)) {
    uint64_t t = rf_seam_now_ns(table->ctx);
    if (t != 0u) {
      return t;
    }
  }
  if (table != NULL && table->orig_tick != NULL) {
    return table->orig_tick();
  }
  return rf_shim_time_ns(table != NULL ? table->ctx : NULL);
}

int32_t RF_CALL rf_win_hooked_write(const rf_win_hook_table_t* table, uint64_t handle,
                                    const uint8_t* data, size_t len) {
  int32_t rc = -1;
  if (table != NULL && table->orig_write != NULL) {
    rc = table->orig_write(handle, data, len);
  }
  if (table != NULL && table->ctx != NULL && rf_context_is_active(table->ctx)) {
    rf_seam_io(table->ctx, "win_write", handle, data, len, rc);
  }
  return rc;
}
