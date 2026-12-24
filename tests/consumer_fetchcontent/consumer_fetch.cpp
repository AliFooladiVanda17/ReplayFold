#include "replayfold/replayfold.hpp"

#include <cstdio>

int main() {
  replayfold_sdk::Context ctx;
  if (ctx.init() != RF_OK || rf_abi_version() != RF_ABI_VERSION) {
    return 1;
  }
  ctx.reset();
  std::printf("fetch_smoke PASSED\n");
  return 0;
}
