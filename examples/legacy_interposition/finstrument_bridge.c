/*
 * Optional GCC/Clang -finstrument-functions bridge.
 * Strictly isolated from replayfold_core and replayfold_c.
 *
 * NOT async-signal-safe: invokes rf_recorder_record_op(), which is forbidden
 * inside async signal handlers. Quiesce all instrumented threads before any
 * re-attach, rf_finstrument_attach(NULL, NULL), rf_recorder_close(), or
 * rf_context_destroy() (ctx and rec are stored via separate atomics).
 *
 * Compile legacy TUs with: -finstrument-functions
 * Compile this bridge WITHOUT -finstrument-functions!
 */

#include "replayfold/replayfold_c.h"

#if defined(__GNUC__) || defined(__clang__)

#if defined(_MSC_VER)
#define RF_TLS __declspec(thread)
#else
#define RF_TLS __extension__ __thread
#endif

static rf_context_t* g_inst_ctx = NULL;
static rf_recorder_t* g_inst_rec = NULL;
static RF_TLS int g_in_hook = 0;

__attribute__((no_instrument_function)) void rf_finstrument_attach(rf_context_t* ctx,
                                                                   rf_recorder_t* rec) {
  __atomic_store_n(&g_inst_ctx, ctx, __ATOMIC_RELEASE);
  __atomic_store_n(&g_inst_rec, rec, __ATOMIC_RELEASE);
}

__attribute__((no_instrument_function)) void __cyg_profile_func_enter(void* this_fn,
                                                                      void* call_site) {
  rf_context_t* ctx = __atomic_load_n(&g_inst_ctx, __ATOMIC_ACQUIRE);
  rf_recorder_t* rec = __atomic_load_n(&g_inst_rec, __ATOMIC_ACQUIRE);
  (void)this_fn;
  (void)call_site;
  if (g_in_hook || rec == NULL || ctx == NULL || !rf_context_is_active(ctx)) {
    return;
  }
  g_in_hook = 1;
  (void)rf_recorder_record_op(rec, "fn_enter", NULL, 0u, NULL, 0u, NULL);
  g_in_hook = 0;
}

__attribute__((no_instrument_function)) void __cyg_profile_func_exit(void* this_fn,
                                                                     void* call_site) {
  rf_context_t* ctx = __atomic_load_n(&g_inst_ctx, __ATOMIC_ACQUIRE);
  rf_recorder_t* rec = __atomic_load_n(&g_inst_rec, __ATOMIC_ACQUIRE);
  (void)this_fn;
  (void)call_site;
  if (g_in_hook || rec == NULL || ctx == NULL || !rf_context_is_active(ctx)) {
    return;
  }
  g_in_hook = 1;
  (void)rf_recorder_record_op(rec, "fn_exit", NULL, 0u, NULL, 0u, NULL);
  g_in_hook = 0;
}

#endif
