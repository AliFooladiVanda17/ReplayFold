#include "replayfold/distributed.hpp"
#include "replayfold/plugin.hpp"
#include "test_harness.hpp"

#define RF_PLUGIN_EXPORTS 1
#include "../plugins/sdk/rf_plugin_v1.h"

#include <array>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

// Exercise protocol_decoder.c directly under ASan/UBSan by compiling it into this test target.

int main() {
  using namespace replayfold;
  int failures = 0;
  auto check = [&](bool cond, const char* msg) {
    if (!cond) {
      std::fprintf(stderr, "FAIL: %s\n", msg);
      ++failures;
    }
  };

  // 1. ABI mismatch and missing-capability permission denial on rf_plugin_init_v1.
  {
    rf_plugin_host_v1_t host{};
    rf_plugin_descriptor_v1_t desc{};
    check(rf_plugin_init_v1(nullptr, &desc) == RF_PLUGIN_ERR_INVALID_ARG, "null host");
    RF_PLUGIN_INIT_STRUCT(&host, rf_plugin_host_v1_t);
    host.abi_version = (2u << 16u);
    host.granted_capabilities = RF_PLUGIN_CAP_DECODE_PAYLOAD;
    check(rf_plugin_init_v1(&host, &desc) == RF_PLUGIN_ERR_ABI_MISMATCH, "bad major abi");
    RF_PLUGIN_INIT_STRUCT(&host, rf_plugin_host_v1_t);
    host.granted_capabilities = 0u;
    check(rf_plugin_init_v1(&host, &desc) == RF_PLUGIN_ERR_PERMISSION_DENIED, "no decode cap");
  }

  // 2. Initialize cleanly and decode valid Wire32, Exchange 72B, FIX (SOH & pipe), JSON.
  rf_plugin_host_v1_t host{};
  RF_PLUGIN_INIT_STRUCT(&host, rf_plugin_host_v1_t);
  host.granted_capabilities = RF_PLUGIN_CAP_DECODE_PAYLOAD | RF_PLUGIN_CAP_UI_CONTRIBUTE;
  rf_plugin_descriptor_v1_t desc{};
  check(rf_plugin_init_v1(&host, &desc) == RF_PLUGIN_OK, "init ok");
  check(desc.struct_size >= sizeof(rf_plugin_descriptor_v1_t), "desc struct_size");
  check(desc.decode_payload != nullptr && desc.run_command != nullptr && desc.shutdown != nullptr,
        "vtables populated");

  std::array<std::uint8_t, 72> pkt{};
  TraceContext ctx{};
  ctx.trace_id_hi = 0ULL;
  ctx.trace_id_lo = 0x12345678ULL;
  ctx.origin_node_id = 1001ULL;
  ctx.origin_event_id = 42ULL;
  ctx.hlc_ns = 1234000ULL;
  ctx.hlc_logical = 3U;
  ctx.flags = kTraceCtxFlagSampled;
  Diagnostic err;
  check(
      EncodeWireHeader32(ctx, std::span<std::uint8_t, 32>(pkt.data(), 32U), err) == Verdict::kClean,
      "encode wire32");
  pkt[32] = 1U;  // order_new
  pkt[33] = 0U;  // buy
  pkt[34] = 0U;
  pkt[35] = 0U;
  pkt[36] = 7U;   // symbol_id = 7
  pkt[40] = 99U;  // order_id = 99
  pkt[56] = 10U;  // qty = 10
  pkt[64] = 50U;  // price = 50

  char out[4096]{};
  std::size_t out_len = 0U;
  check(desc.decode_payload(pkt.data(), 32U, "application/x-replayfold-wire32", out, sizeof(out),
                            &out_len) == RF_PLUGIN_OK,
        "decode wire32 ok");
  check(std::string(out).find("\"wire32_v1\"") != std::string::npos, "wire32 format tag");

  check(desc.decode_payload(pkt.data(), pkt.size(), "application/x-replayfold-exchange", out,
                            sizeof(out), &out_len) == RF_PLUGIN_OK,
        "decode exchange ok");
  check(std::string(out).find("\"order_new\"") != std::string::npos, "exchange msg_name");

  // Buffer-too-small contract check.
  char tiny[8]{};
  std::size_t need = 0U;
  check(desc.decode_payload(pkt.data(), pkt.size(), "application/x-replayfold-exchange", tiny,
                            sizeof(tiny), &need) == RF_PLUGIN_ERR_BUFFER_TOO_SMALL &&
            need > sizeof(tiny),
        "buffer too small");

  // Valid FIX message with SOH delimiter and exact checksum.
  std::string fix_body =
      "8=FIX.4.2\x01"
      "9=20\x01"
      "35=D\x01"
      "55=SYN\x01"
      "38=10\x01";
  std::uint32_t csum = 0U;
  for (char c : fix_body) {
    csum += static_cast<unsigned char>(c);
  }
  char csum_buf[16]{};
  std::snprintf(csum_buf, sizeof(csum_buf), "10=%03u\x01", csum & 0xFFU);
  std::string fix_msg = fix_body + csum_buf;
  check(desc.decode_payload(reinterpret_cast<const std::uint8_t*>(fix_msg.data()), fix_msg.size(),
                            "application/fix", out, sizeof(out), &out_len) == RF_PLUGIN_OK,
        "decode fix ok");
  check(std::string(out).find("\"valid_checksum\":true") != std::string::npos,
        "fix checksum valid");

  // Corrupt FIX checksum detected honestly.
  fix_msg[fix_msg.size() - 2U] = (fix_msg[fix_msg.size() - 2U] == '0') ? '1' : '0';
  check(desc.decode_payload(reinterpret_cast<const std::uint8_t*>(fix_msg.data()), fix_msg.size(),
                            "application/fix", out, sizeof(out), &out_len) == RF_PLUGIN_OK,
        "decode bad fix csum returns ok with valid_checksum=false");
  check(std::string(out).find("\"valid_checksum\":false") != std::string::npos,
        "fix checksum invalid flag");

  // Compact JSON order message.
  const std::string jmsg = "{\"order_id\":12,\"qty\":5}";
  check(desc.decode_payload(reinterpret_cast<const std::uint8_t*>(jmsg.data()), jmsg.size(),
                            "application/json", out, sizeof(out), &out_len) == RF_PLUGIN_OK,
        "decode json ok");

  // Non-ASCII \u escape rejected cleanly without truncation.
  const std::string bad_u = "{\"content_type\":\"application/fix\",\"text\":\"\\u0100\"}";
  check(desc.run_command("decode", bad_u.data(), bad_u.size(), out, sizeof(out), &out_len) ==
            RF_PLUGIN_ERR_INVALID_ARG,
        "reject non-ascii unicode escape");

  // Strict RFC 8259 JSON rejection (trailing junk, mismatched brackets, nested keys, bad ctype).
  const char* bad_json_msgs[] = {"{}junk", "{}{}", "{[}]", "{invalid}"};
  for (const char* bj : bad_json_msgs) {
    check(desc.decode_payload(reinterpret_cast<const std::uint8_t*>(bj), std::strlen(bj),
                              "application/json", out, sizeof(out),
                              &out_len) == RF_PLUGIN_ERR_MALFORMED,
          "strict json rejects malformed payload");
  }
  const std::string dup_colon = "{\"content_type\"::\"application/json\",\"text\":\"{}\"}";
  check(desc.run_command("decode", dup_colon.data(), dup_colon.size(), out, sizeof(out),
                         &out_len) == RF_PLUGIN_ERR_INVALID_ARG,
        "reject duplicate colon in args");
  const std::string nested_key = "{\"x\":{\"hex\":\"52\"}}";
  check(desc.run_command("decode", nested_key.data(), nested_key.size(), out, sizeof(out),
                         &out_len) == RF_PLUGIN_ERR_INVALID_ARG,
        "reject nested key hijack");
  const std::string big_ctype =
      "{\"content_type\":\"" + std::string(140U, 'a') + "\",\"text\":\"{}\"}";
  check(desc.run_command("decode", big_ctype.data(), big_ctype.size(), out, sizeof(out),
                         &out_len) == RF_PLUGIN_ERR_INVALID_ARG,
        "reject oversized content_type");
  // Strict wire32 content_type rejects 72B exchange packet.
  check(desc.decode_payload(pkt.data(), pkt.size(), "application/x-replayfold-wire32", out,
                            sizeof(out), &out_len) == RF_PLUGIN_ERR_MALFORMED,
        "wire32 content_type rejects 72B packet");
  // JSON nesting depth >= 16 and lone surrogate rejected cleanly.
  std::string deep_json(18U, '[');
  deep_json += "1";
  deep_json += std::string(18U, ']');
  const std::string deep_obj = "{\"a\":" + deep_json + "}";
  check(desc.decode_payload(reinterpret_cast<const std::uint8_t*>(deep_obj.data()), deep_obj.size(),
                            "application/json", out, sizeof(out),
                            &out_len) == RF_PLUGIN_ERR_MALFORMED,
        "reject deep json nesting");
  const std::string lone_surr = "{\"a\":\"\\uD800\"}";
  check(desc.decode_payload(reinterpret_cast<const std::uint8_t*>(lone_surr.data()),
                            lone_surr.size(), "application/json", out, sizeof(out),
                            &out_len) == RF_PLUGIN_ERR_MALFORMED,
        "reject lone surrogate");

  // UTF-8 bytes inside JSON order preserved raw (not escaped as \u00XX mojibake).
  const std::string utf8_json = "{\"note\":\"caf\xC3\xA9\"}";
  check(
      desc.decode_payload(reinterpret_cast<const std::uint8_t*>(utf8_json.data()), utf8_json.size(),
                          "application/json", out, sizeof(out), &out_len) == RF_PLUGIN_OK,
      "decode valid utf8 json ok");
  check(std::string(out).find("caf\xC3\xA9") != std::string::npos, "utf8 preserved raw");

  // Non-trailing FIX checksum (tag 10 before final field) rejected cleanly.
  const std::string bad_fix_order =
      "8=FIX.4.2\x01"
      "10=000\x01"
      "35=D\x01";
  check(desc.decode_payload(reinterpret_cast<const std::uint8_t*>(bad_fix_order.data()),
                            bad_fix_order.size(), "application/fix", out, sizeof(out),
                            &out_len) == RF_PLUGIN_ERR_MALFORMED,
        "reject non-trailing FIX tag 10");

  // Null out_json size-query contract and null out_len guard.
  std::size_t qlen = 0U;
  check(desc.run_command("describe", "{}", 2U, nullptr, 0U, &qlen) ==
                RF_PLUGIN_ERR_BUFFER_TOO_SMALL &&
            qlen > 10U,
        "null out_json returns required length");
  check(desc.run_command("describe", "{}", 2U, out, sizeof(out), nullptr) ==
            RF_PLUGIN_ERR_INVALID_ARG,
        "null out_len rejected");

  // Deterministic mutation fuzzing of binary/FIX/JSON inputs under ASan/UBSan.
  std::uint64_t rng = 0xCAFEBABE12345678ULL;
  auto next_u8 = [&]() -> std::uint8_t {
    rng = rng * 6364136223846793005ULL + 1442695040888963407ULL;
    return static_cast<std::uint8_t>((rng >> 33U) & 0xFFU);
  };
  const char* ctypes[] = {"application/x-replayfold-exchange", "application/x-replayfold-wire32",
                          "application/fix", "application/json", "application/octet-stream"};
  std::vector<std::uint8_t> fuzz_buf(160U);
  for (int iter = 0; iter < 5000; ++iter) {
    const std::size_t n = static_cast<std::size_t>(next_u8() % 140U);
    for (std::size_t i = 0U; i < n; ++i) {
      fuzz_buf[i] = next_u8();
    }
    if (n > 0U && (iter & 3) == 0) {
      std::memcpy(fuzz_buf.data(), "8=FIX.", std::min<std::size_t>(n, 6U));
    } else if (n > 0U && (iter & 3) == 1) {
      fuzz_buf[0] = 0x52U;
    } else if (n > 0U && (iter & 3) == 2) {
      fuzz_buf[0] = '{';
    }
    (void)desc.decode_payload(fuzz_buf.data(), n, ctypes[iter % 5], out, 128U, &out_len);
  }

  // Corrupt CRC32C wire32 must fail cleanly.
  pkt[3] ^= 0x01U;
  check(desc.decode_payload(pkt.data(), 32U, "application/x-replayfold-wire32", out, sizeof(out),
                            &out_len) == RF_PLUGIN_ERR_MALFORMED,
        "corrupt wire32 rejected");

  // Truncated inputs must fail cleanly.
  for (std::size_t sz : {1U, 10U, 31U, 33U, 71U}) {
    check(desc.decode_payload(pkt.data(), sz, "application/x-replayfold-exchange", out, sizeof(out),
                              &out_len) == RF_PLUGIN_ERR_MALFORMED,
          "truncated exchange rejected");
  }

  desc.shutdown();
  // After shutdown, granted_caps is cleared -> both decode and describe denied.
  check(desc.decode_payload(pkt.data(), 32U, "application/x-replayfold-wire32", out, sizeof(out),
                            &out_len) == RF_PLUGIN_ERR_PERMISSION_DENIED,
        "post-shutdown decode denied");
  check(desc.run_command("describe", "{}", 2U, out, sizeof(out), &out_len) ==
            RF_PLUGIN_ERR_PERMISSION_DENIED,
        "post-shutdown describe denied");

  return failures == 0 ? 0 : 1;
}
