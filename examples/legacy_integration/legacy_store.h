#ifndef LEGACY_STORE_H
#define LEGACY_STORE_H

/*
 * Simulated legacy pure-C99 ledger module with global mutable state.
 */

#include "replayfold/replayfold_c.h"

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void legacy_store_init(rf_context_t* ctx, rf_recorder_t* rec);
void legacy_store_shutdown(void);
void legacy_store_reset(int32_t acct_a, int32_t acct_b);
int32_t legacy_store_transfer(int32_t amount, int32_t inject_bug);
void legacy_store_snapshot(int32_t* out_a, int32_t* out_b, int32_t* out_tx);

#ifdef __cplusplus
}
#endif

#endif /* LEGACY_STORE_H */
