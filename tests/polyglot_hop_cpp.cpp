#include "replayfold/replayfold.hpp"

#include <cstdio>
#include <cstring>

// Usage: polyglot_hop_cpp <out.rftb> <traceparent> <tracestate>
int main(int argc, char** argv) {
  if (argc != 4) {
    std::fprintf(stderr, "usage: polyglot_hop_cpp <out.rftb> <traceparent> <tracestate>\n");
    return 2;
  }
  rf_trace_ctx_t rx_ctx;
  if (rf_trace_ctx_parse_w3c(argv[2], std::strlen(argv[2]), argv[3], std::strlen(argv[3]),
                             &rx_ctx) != RF_OK) {
    std::fprintf(stderr, "parse_w3c failed\n");
    return 3;
  }

  rf_context_options_t copts;
  RF_INIT_STRUCT(&copts, rf_context_options_t);
  copts.start_active = 1u;
  replayfold_sdk::Context ctx;
  if (ctx.init(&copts) != RF_OK || !ctx.valid()) {
    return 4;
  }
  rf_recorder_config_t rcfg;
  RF_INIT_STRUCT(&rcfg, rf_recorder_config_t);
  rcfg.trace_id = 3u;
  rcfg.force_overwrite = 1u;
  replayfold_sdk::Recorder rec;
  if (rec.open_file(ctx, argv[1], &rcfg) != RF_OK) {
    return 5;
  }

  const char payload[] = "{\"hop\":\"cpp\",\"pos\":3}";
  uint64_t recv_id = 0u;
  uint64_t ck_id = 0u;
  uint64_t send_id = 0u;
  rf_trace_ctx_t tx_ctx;
  if (rf_recorder_record_recv(rec.raw(), "cpp.recv", &rx_ctx,
                              reinterpret_cast<const uint8_t*>(payload), sizeof(payload) - 1u,
                              &recv_id) != RF_OK) {
    return 6;
  }
  if (rf_recorder_record_checkpoint(rec.raw(), "cpp.state",
                                    reinterpret_cast<const uint8_t*>(payload), sizeof(payload) - 1u,
                                    &recv_id, 1u, &ck_id) != RF_OK) {
    return 7;
  }
  if (rf_recorder_record_send(rec.raw(), "cpp.send", 3u, &rx_ctx,
                              reinterpret_cast<const uint8_t*>(payload), sizeof(payload) - 1u,
                              &tx_ctx, &send_id) != RF_OK) {
    return 8;
  }
  if (rec.close() != RF_OK) {
    return 9;
  }

  char tp[64];
  char ts[64];
  size_t tp_len = 0u;
  size_t ts_len = 0u;
  if (rf_trace_ctx_format_w3c(&tx_ctx, tp, sizeof(tp), &tp_len, ts, sizeof(ts), &ts_len) != RF_OK) {
    return 10;
  }
  std::printf("{\"node_id\":3,\"traceparent\":\"%.*s\",\"tracestate\":\"%.*s\"}\n",
              static_cast<int>(tp_len), tp, static_cast<int>(ts_len), ts);
  return 0;
}
