/*
 * Optional Linux/POSIX linker --wrap interposition reference bridge.
 * Strictly isolated from replayfold_core and replayfold_c.
 *
 * NOT async-signal-safe: __wrap_write calls rf_seam_io(), which locks ctx->mu.
 * Only link this bridge into single-threaded or signal-safe-excluded targets,
 * and quiesce all threads before calling rf_posix_wrap_attach(NULL) or
 * rf_context_destroy(ctx).
 *
 * Note: uses link-time --wrap / __real_* symbols (NOT LD_PRELOAD).
 * Build on Linux (NOT built/verified on Windows hosts):
 *   cc -std=c99 -D_POSIX_C_SOURCE=200809L -Wall -Wextra -Werror -c posix_wrap_bridge.c \
 *      -I../../include
 *   cc app.o posix_wrap_bridge.o -Wl,--wrap=open -Wl,--wrap=write \
 *      -L../../build/linux-gcc-release -lreplayfold_c -o app
 */

#include "replayfold/replayfold_c.h"

#if defined(__linux__) || defined(__unix__)
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/types.h>

extern int __real_open(const char* path, int flags, ...);
extern ssize_t __real_write(int fd, const void* buf, size_t count);

static rf_context_t* g_wrap_ctx = NULL;

void rf_posix_wrap_attach(rf_context_t* ctx) {
  __atomic_store_n(&g_wrap_ctx, ctx, __ATOMIC_RELEASE);
}

static rf_context_t* rf_posix_wrap_ctx_(void) {
  return __atomic_load_n(&g_wrap_ctx, __ATOMIC_ACQUIRE);
}

int __wrap_open(const char* path, int flags, ...) {
  int need_mode = ((flags & O_CREAT) != 0);
  int fd = -1;
  int se = 0;
  rf_context_t* ctx = NULL;
#ifdef O_TMPFILE
  if ((flags & O_TMPFILE) == O_TMPFILE) {
    need_mode = 1;
  }
#endif
  if (need_mode) {
    va_list ap;
    mode_t mode;
    va_start(ap, flags);
    mode = (mode_t)va_arg(ap, int);
    va_end(ap);
    fd = __real_open(path, flags, mode);
  } else {
    fd = __real_open(path, flags);
  }
  se = errno;
  ctx = rf_posix_wrap_ctx_();
  if (ctx != NULL && rf_context_is_active(ctx)) {
    rf_seam_io(ctx, "posix_open", (uint64_t)(fd >= 0 ? fd : 0), (const uint8_t*)path,
               path != NULL ? strlen(path) : 0u, (int32_t)fd);
  }
  errno = se;
  return fd;
}

ssize_t __wrap_write(int fd, const void* buf, size_t count) {
  ssize_t rc = __real_write(fd, buf, count);
  int se = errno;
  rf_context_t* ctx = rf_posix_wrap_ctx_();
  if (ctx != NULL && rf_context_is_active(ctx)) {
    rf_seam_io(ctx, "posix_write", (uint64_t)(fd >= 0 ? fd : 0), (const uint8_t*)buf, count,
               (int32_t)(rc >= 0 ? 0 : -1));
  }
  errno = se;
  return rc;
}
#endif
