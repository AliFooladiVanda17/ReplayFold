#include "legacy_store.h"

#include "replayfold/legacy_shims.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <pthread.h>
#endif

/* Realistic legacy global mutable state. */
static int32_t g_acct_a = 500;
static int32_t g_acct_b = 500;
static int32_t g_tx_count = 0;
static int g_lock_ready = 0;
static rf_context_t* g_rf_ctx = NULL;
static rf_recorder_t* g_rf_rec = NULL;

#if defined(_WIN32)
static CRITICAL_SECTION g_cs;
#else
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
#endif

static void legacy_lock(void) {
#if defined(_WIN32)
  EnterCriticalSection(&g_cs);
#else
  (void)pthread_mutex_lock(&g_mu);
#endif
}

static void legacy_unlock(void) {
#if defined(_WIN32)
  LeaveCriticalSection(&g_cs);
#else
  (void)pthread_mutex_unlock(&g_mu);
#endif
}

void legacy_store_init(rf_context_t* ctx, rf_recorder_t* rec) {
#if defined(_WIN32)
  if (!g_lock_ready) {
    InitializeCriticalSection(&g_cs);
    g_lock_ready = 1;
  }
#else
  g_lock_ready = 1;
#endif
  g_rf_ctx = ctx;
  g_rf_rec = rec;
}

void legacy_store_shutdown(void) {
  g_rf_rec = NULL;
  g_rf_ctx = NULL;
#if defined(_WIN32)
  if (g_lock_ready) {
    DeleteCriticalSection(&g_cs);
    g_lock_ready = 0;
  }
#else
  g_lock_ready = 0;
#endif
}

void legacy_store_reset(int32_t acct_a, int32_t acct_b) {
  legacy_lock();
  g_acct_a = acct_a;
  g_acct_b = acct_b;
  g_tx_count = 0;
  legacy_unlock();
}

static int32_t apply_transfer_step(int32_t amount, int32_t inject_bug, int32_t* out_a,
                                   int32_t* out_b, int32_t* out_tx) {
  int32_t tx_id = 0;
  if (amount <= 0) {
    return -1;
  }
  legacy_lock();
  if (g_acct_a < amount) {
    legacy_unlock();
    return -2;
  }
  g_tx_count += 1;
  tx_id = g_tx_count;
  g_acct_a -= amount;
  if (inject_bug != 0 && tx_id == 3) {
    /*
     * Simulated legacy lost-update / partial-commit fault: credits acct_b only
     * when not hitting the injected race/fault trigger, breaking conservation.
     */
    rf_shim_yield(g_rf_ctx, 301u);
  } else {
    g_acct_b += amount;
  }
  *out_a = g_acct_a;
  *out_b = g_acct_b;
  *out_tx = tx_id;
  legacy_unlock();
  return 0;
}

int32_t legacy_store_transfer(int32_t amount, int32_t inject_bug) {
  int saved_errno = errno;
#if defined(_WIN32)
  DWORD saved_gle = GetLastError();
#endif
  int32_t a = 0;
  int32_t b = 0;
  int32_t tx = 0;
  int32_t rc = 0;
  uint64_t ts = rf_shim_time_ns(g_rf_ctx);
  (void)ts;

  rc = RF_EVAL_WITH_PROBE(
      apply_transfer_step(amount, inject_bug, &a, &b, &tx),
      (g_rf_rec != NULL && rf_context_is_active(g_rf_ctx))
          ? (int)rf_recorder_record_op(g_rf_rec, "transfer_begin", NULL, 0u, NULL, 0u, NULL)
          : 0);

#if !defined(REPLAYFOLD_DISABLE)
  if (rc == 0) {
    char json_buf[96];
    uint64_t cp_id = 0u;
    int n = snprintf(json_buf, sizeof(json_buf), "{\"acct_a\":%d,\"acct_b\":%d,\"tx\":%d}", (int)a,
                     (int)b, (int)tx);
    if (n > 0 && (size_t)n < sizeof(json_buf)) {
      RF_PROBE_CHECKPOINT(g_rf_ctx, g_rf_rec, "ledger_cp", json_buf, (size_t)n, &cp_id);
      (void)cp_id;
      rf_shim_io_event(g_rf_ctx, "ledger_commit", (uint64_t)tx, (const uint8_t*)json_buf, (size_t)n,
                       0);
    }
  }
#endif
  errno = saved_errno;
#if defined(_WIN32)
  SetLastError(saved_gle);
#endif
  return rc;
}

void legacy_store_snapshot(int32_t* out_a, int32_t* out_b, int32_t* out_tx) {
  legacy_lock();
  if (out_a != NULL) {
    *out_a = g_acct_a;
  }
  if (out_b != NULL) {
    *out_b = g_acct_b;
  }
  if (out_tx != NULL) {
    *out_tx = g_tx_count;
  }
  legacy_unlock();
}
