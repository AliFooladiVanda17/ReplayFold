#ifndef REPLAYFOLD_WIN_HOOK_TABLE_H
#define REPLAYFOLD_WIN_HOOK_TABLE_H

/*
 * Optional Windows hook-table redirection bridge (isolated from core SDK).
 * Provides zero-dependency indirection for legacy call sites without binary
 * patching or third-party detour libraries.
 *
 * Lifecycle: call rf_win_hook_install() during single-threaded initialization
 * (or externally synchronized setup) before concurrent hooked calls begin.
 */

#include "replayfold/replayfold_c.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef uint64_t(RF_CALL* rf_win_tick_fn)(void);
typedef int32_t(RF_CALL* rf_win_write_fn)(uint64_t handle, const uint8_t* data, size_t len);

typedef struct rf_win_hook_table_s {
  rf_context_t* ctx;
  rf_win_tick_fn orig_tick;
  rf_win_write_fn orig_write;
} rf_win_hook_table_t;

void RF_CALL rf_win_hook_install(rf_win_hook_table_t* table, rf_context_t* ctx,
                                 rf_win_tick_fn orig_tick, rf_win_write_fn orig_write);
uint64_t RF_CALL rf_win_hooked_tick(const rf_win_hook_table_t* table);
int32_t RF_CALL rf_win_hooked_write(const rf_win_hook_table_t* table, uint64_t handle,
                                    const uint8_t* data, size_t len);

#ifdef __cplusplus
}
#endif

#endif /* REPLAYFOLD_WIN_HOOK_TABLE_H */
