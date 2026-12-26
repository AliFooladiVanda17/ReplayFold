#include "replayfold/replayfold_c.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int hex_val(char ch) {
  if (ch >= '0' && ch <= '9')
    return ch - '0';
  if (ch >= 'a' && ch <= 'f')
    return 10 + (ch - 'a');
  if (ch >= 'A' && ch <= 'F')
    return 10 + (ch - 'A');
  return -1;
}

static int parse_hex32(const char* hex, uint8_t out[32]) {
  size_t i;
  if (strlen(hex) != 64u)
    return 0;
  for (i = 0; i < 32u; ++i) {
    int hi = hex_val(hex[i * 2u]);
    int lo = hex_val(hex[i * 2u + 1u]);
    if (hi < 0 || lo < 0)
      return 0;
    out[i] = (uint8_t)((hi << 4) | lo);
  }
  return 1;
}

static void print_hex32(const uint8_t in[32]) {
  static const char kHex[] = "0123456789abcdef";
  size_t i;
  for (i = 0; i < 32u; ++i) {
    putchar(kHex[(in[i] >> 4) & 0xFu]);
    putchar(kHex[in[i] & 0xFu]);
  }
}

/* Usage: polyglot_hop_c99 <out.rftb> <in_wire32_hex> */
int main(int argc, char** argv) {
  uint8_t in_wire[RF_WIRE_HEADER_BYTES];
  uint8_t out_wire[RF_WIRE_HEADER_BYTES];
  rf_trace_ctx_t rx_ctx;
  rf_trace_ctx_t tx_ctx;
  rf_context_options_t copts;
  rf_recorder_config_t rcfg;
  rf_context_t* ctx = NULL;
  rf_recorder_t* rec = NULL;
  const uint8_t payload[] = "{\"hop\":\"c99\",\"pos\":2}";
  uint64_t recv_id = 0u;
  uint64_t ck_id = 0u;
  uint64_t send_id = 0u;
  char tp[64];
  char ts[64];
  size_t tp_len = 0u;
  size_t ts_len = 0u;

  if (argc != 3) {
    fprintf(stderr, "usage: polyglot_hop_c99 <out.rftb> <in_wire32_hex>\n");
    return 2;
  }
  if (!parse_hex32(argv[2], in_wire)) {
    fprintf(stderr, "invalid hex wire32\n");
    return 2;
  }
  if (rf_trace_ctx_decode_wire32(in_wire, &rx_ctx) != RF_OK) {
    fprintf(stderr, "decode_wire32 failed\n");
    return 3;
  }

  RF_INIT_STRUCT(&copts, rf_context_options_t);
  copts.start_active = 1u;
  if (rf_context_create(&copts, &ctx) != RF_OK)
    return 4;

  RF_INIT_STRUCT(&rcfg, rf_recorder_config_t);
  rcfg.trace_id = 2u;
  rcfg.force_overwrite = 1u;
  if (rf_recorder_open_file(ctx, argv[1], &rcfg, &rec) != RF_OK) {
    rf_context_destroy(ctx);
    return 5;
  }

  if (rf_recorder_record_recv(rec, "c99.recv", &rx_ctx, payload, sizeof(payload) - 1u, &recv_id) !=
      RF_OK) {
    (void)rf_recorder_close(rec);
    rf_context_destroy(ctx);
    return 6;
  }
  if (rf_recorder_record_checkpoint(rec, "c99.state", payload, sizeof(payload) - 1u, &recv_id, 1u,
                                    &ck_id) != RF_OK) {
    (void)rf_recorder_close(rec);
    rf_context_destroy(ctx);
    return 7;
  }
  if (rf_recorder_record_send(rec, "c99.send", 2u, &rx_ctx, payload, sizeof(payload) - 1u, &tx_ctx,
                              &send_id) != RF_OK) {
    (void)rf_recorder_close(rec);
    rf_context_destroy(ctx);
    return 8;
  }
  if (rf_recorder_close(rec) != RF_OK) {
    rf_context_destroy(ctx);
    return 9;
  }
  rf_context_destroy(ctx);

  if (rf_trace_ctx_encode_wire32(&tx_ctx, out_wire) != RF_OK)
    return 10;
  if (rf_trace_ctx_format_w3c(&tx_ctx, tp, sizeof(tp), &tp_len, ts, sizeof(ts), &ts_len) != RF_OK) {
    return 11;
  }
  printf("{\"node_id\":2,\"wire32_hex\":\"");
  print_hex32(out_wire);
  printf("\",\"traceparent\":\"%.*s\",\"tracestate\":\"%.*s\"}\n", (int)tp_len, tp, (int)ts_len,
         ts);
  return 0;
}
