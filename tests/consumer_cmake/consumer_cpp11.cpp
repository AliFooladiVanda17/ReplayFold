#include "replayfold/replayfold.hpp"

#include <cstdio>

/* Verify public C++ wrapper never leaks Windows min/max/ERROR/near/far macros. */
#if defined(min) || defined(max) || defined(ERROR) || defined(near) || defined(far)
#error "Windows macro leaked through replayfold.hpp"
#endif

int main() {
  replayfold_sdk::Context ctx;
  if (ctx.init() != RF_OK || !ctx.valid()) {
    return 1;
  }
  if (ctx.set_active(true) != RF_OK || !ctx.is_active()) {
    return 2;
  }
  int v = 41;
  int out = RF_CPP_PRESERVE(++v);
  if (out != 42) {
    return 3;
  }
  ctx.reset();
  std::printf("consumer_cpp11 PASSED\n");
  return 0;
}
