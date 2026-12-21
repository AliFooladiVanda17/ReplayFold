#include "test_harness.hpp"

#include "replayfold/trace.hpp"
#include "replayfold/types.hpp"

#include <cstdint>
#include <fstream>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

namespace {

using replayfold::Action;
using replayfold::Diagnostic;
using replayfold::Event;
using replayfold::FaultKind;
using replayfold::Limits;
using replayfold::Model;
using replayfold::ParseResult;
using replayfold::ParseTraceFile;
using replayfold::ParseTraceJsonl;
using replayfold::SerializeTraceJsonl;
using replayfold::Trace;
using replayfold::Verdict;
using replayfold::WriteFileAtomic;

std::string RetryHeader(std::uint64_t count, std::string_view extra = {}) {
  std::string line =
      R"({"record_type":"header","format":"replayfold.trace","schema_version":1,"model":"retry","seed":"17","event_count":)";
  line += std::to_string(count);
  line += extra;
  line += "}\n";
  return line;
}

std::string DispatchHeader(std::uint64_t count, std::string_view extra = {}) {
  std::string line =
      R"({"record_type":"header","format":"replayfold.trace","schema_version":1,"model":"dispatch","seed":"7","event_count":)";
  line += std::to_string(count);
  line += extra;
  line += "}\n";
  return line;
}

std::string StepLine(std::string_view id, std::string_view tick, std::string_view actor,
                     std::string_view cmd_id, std::string_view extra = {}) {
  std::string line = R"({"record_type":"event","event_id":")";
  line += id;
  line += R"(","tick":")";
  line += tick;
  line += R"(","actor":")";
  line += actor;
  line += R"(","action":"STEP","payload":{"command_id":")";
  line += cmd_id;
  line += R"("})";
  line += extra;
  line += "}\n";
  return line;
}

std::string ReadBinaryFile(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    return {};
  }
  return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

void CheckMalformed(std::string_view content, std::string_view label, bool expect_pos = true) {
  const ParseResult res = ParseTraceJsonl(content);
  CHECK_EQ(res.verdict, Verdict::kMalformedInput);
  CHECK_FALSE(res.trace.has_value());
  CHECK_FALSE(res.error.message.empty());
  if (expect_pos) {
    CHECK_TRUE(res.error.line >= 1U);
    CHECK_TRUE(res.error.col >= 1U);
  }
  if (res.verdict != Verdict::kMalformedInput) {
    std::cerr << "    case=" << label << " got=" << replayfold::ToString(res.verdict)
              << " msg=" << res.error.message << "\n";
  }
}

void CheckResourceExhausted(std::string_view content, const Limits& limits,
                            std::string_view label) {
  const ParseResult res = ParseTraceJsonl(content, limits);
  CHECK_EQ(res.verdict, Verdict::kResourceExhaustion);
  CHECK_FALSE(res.trace.has_value());
  CHECK_FALSE(res.error.message.empty());
  if (res.verdict != Verdict::kResourceExhaustion) {
    std::cerr << "    case=" << label << " got=" << replayfold::ToString(res.verdict)
              << " msg=" << res.error.message << "\n";
  }
}

void TestValidGoldenAndDispatchTraces() {
  const std::string golden_a =
      RetryHeader(4, R"(,"generator":"golden-retry-v1")") +
      R"({"record_type":"event","event_id":"37","tick":"37","actor":"0","action":"STEP","payload":{"command_id":"42"}})"
      "\n"
      R"({"record_type":"event","event_id":"168","tick":"168","actor":"0","action":"SAVE","payload":{}})"
      "\n"
      R"({"record_type":"event","event_id":"341","tick":"341","actor":"0","action":"RESTART","payload":{}})"
      "\n"
      R"({"record_type":"event","event_id":"496","tick":"496","actor":"0","action":"STEP","payload":{"command_id":"42"}})"
      "\n";

  const ParseResult pa = ParseTraceJsonl(golden_a);
  CHECK_EQ(pa.verdict, Verdict::kClean);
  CHECK_TRUE(pa.trace.has_value());
  if (pa.trace.has_value()) {
    CHECK_EQ(pa.trace->header.schema_version, 1U);
    CHECK_EQ(pa.trace->header.model, Model::kRetry);
    CHECK_EQ(pa.trace->header.seed, 17ULL);
    CHECK_EQ(pa.trace->header.event_count, 4ULL);
    CHECK_EQ(pa.trace->header.generator, std::string("golden-retry-v1"));
    CHECK_EQ(pa.trace->header.queue_limit, 4096U);
    CHECK_TRUE(pa.trace->header.ordered);
    CHECK_EQ(pa.trace->events.size(), 4U);
    CHECK_EQ(pa.trace->events[0].event_id, 37ULL);
    CHECK_EQ(pa.trace->events[0].command_id, 42LL);
    CHECK_EQ(pa.trace->events[1].action, Action::kSave);
    CHECK_EQ(pa.trace->events[2].action, Action::kRestart);
    CHECK_EQ(pa.trace->events[3].event_id, 496ULL);
    CHECK_EQ(pa.trace->events[3].command_id, 42LL);
  }

  const std::string golden_b =
      DispatchHeader(5, R"(,"queue_limit":128,"ordered":false)") +
      R"({"record_type":"event","event_id":"1","tick":"10","actor":"A","action":"REQUEST","payload":{"bay":"X","reservation_id":"11"}})"
      "\n"
      R"({"record_type":"event","event_id":"2","tick":"20","actor":"A","action":"RELEASE","payload":{"bay":"X","reservation_id":"11"}})"
      "\n"
      R"({"record_type":"event","event_id":"3","tick":"30","actor":"A","action":"REQUEST","payload":{"bay":"X","reservation_id":"12"}})"
      "\n"
      R"({"record_type":"event","event_id":"4","tick":"40","emit_tick":"20","actor":"A","action":"REDELIVER","payload":{},"causal_ref":"2"})"
      "\n"
      R"({"record_type":"event","event_id":"5","tick":"50","actor":"B","action":"REQUEST","payload":{"bay":"X","reservation_id":"21"}})"
      "\n";

  const ParseResult pb = ParseTraceJsonl(golden_b);
  CHECK_EQ(pb.verdict, Verdict::kClean);
  CHECK_TRUE(pb.trace.has_value());
  if (pb.trace.has_value()) {
    CHECK_EQ(pb.trace->header.model, Model::kDispatch);
    CHECK_EQ(pb.trace->header.queue_limit, 128U);
    CHECK_FALSE(pb.trace->header.ordered);
    CHECK_EQ(pb.trace->events.size(), 5U);
    CHECK_TRUE(pb.trace->events[3].emit_tick.has_value());
    CHECK_EQ(*pb.trace->events[3].emit_tick, 20ULL);
    CHECK_TRUE(pb.trace->events[3].causal_ref.has_value());
    CHECK_EQ(*pb.trace->events[3].causal_ref, 2ULL);
  }
}

void TestEmptyTraceAndOptionalFaults() {
  const std::string empty = RetryHeader(0);
  const ParseResult res = ParseTraceJsonl(empty);
  CHECK_EQ(res.verdict, Verdict::kClean);
  CHECK_TRUE(res.trace.has_value());
  if (res.trace.has_value()) {
    CHECK_EQ(res.trace->header.event_count, 0ULL);
    CHECK_TRUE(res.trace->events.empty());
  }

  const std::string faults =
      RetryHeader(4) + StepLine("1", "10", "0", "1", R"(,"emit_tick":"10","fault":"drop")") +
      R"({"record_type":"event","event_id":"2","tick":"20","emit_tick":"5","actor":"0","action":"SAVE","payload":{},"fault":"interrupted_write"})"
      "\n"
      R"({"record_type":"event","event_id":"3","tick":"30","actor":"0","action":"SAVE","payload":{},"fault":"drop"})"
      "\n"
      R"({"record_type":"event","event_id":"4","tick":"40","actor":"0","action":"RESTART","payload":{},"fault":"drop"})"
      "\n";
  const ParseResult pf = ParseTraceJsonl(faults);
  CHECK_EQ(pf.verdict, Verdict::kClean);
  CHECK_TRUE(pf.trace.has_value());
  if (pf.trace.has_value()) {
    CHECK_EQ(pf.trace->events[0].fault, FaultKind::kDrop);
    CHECK_EQ(pf.trace->events[1].fault, FaultKind::kInterruptedWrite);
    CHECK_EQ(pf.trace->events[2].fault, FaultKind::kDrop);
    CHECK_EQ(pf.trace->events[3].fault, FaultKind::kDrop);
  }
}

void TestUtf8BomOverlongAndSurrogates() {
  // Valid multibyte UTF-8: 2-byte é, 3-byte 中, 4-byte rocket.
  const std::string valid_utf8 = RetryHeader(1, R"(,"generator":"café-中文-🚀")") +
                                 StepLine("1", "1", "r\xC3\xA9-\xE4\xB8\xAD-\xF0\x9F\x9A\x80", "1");
  const ParseResult ok = ParseTraceJsonl(valid_utf8);
  CHECK_EQ(ok.verdict, Verdict::kClean);
  CHECK_TRUE(ok.trace.has_value());

  // Valid surrogate pair \uD83D\uDE80 decodes to U+1F680 (UTF-8 F0 9F 9A 80).
  const std::string valid_pair = RetryHeader(1, R"(,"generator":"rocket-\uD83D\uDE80")") +
                                 StepLine("1", "1", R"(\uD83D\uDE80)", "1");
  const ParseResult ok_pair = ParseTraceJsonl(valid_pair);
  CHECK_EQ(ok_pair.verdict, Verdict::kClean);
  CHECK_TRUE(ok_pair.trace.has_value());
  if (ok_pair.trace.has_value()) {
    CHECK_EQ(ok_pair.trace->events[0].actor, std::string("\xF0\x9F\x9A\x80"));
    CHECK_EQ(ok_pair.trace->header.generator, std::string("rocket-\xF0\x9F\x9A\x80"));
  }

  // BOM rejection.
  CheckMalformed(std::string("\xEF\xBB\xBF") + RetryHeader(0), "utf8_bom");

  // Overlong UTF-8 sequences.
  CheckMalformed(RetryHeader(1) + StepLine("1", "1", std::string("\xC0\xAF", 2), "1"),
                 "overlong_2byte_slash");
  CheckMalformed(RetryHeader(1) + StepLine("1", "1", std::string("\xC1\x80", 2), "1"),
                 "overlong_2byte_80");
  CheckMalformed(RetryHeader(1) + StepLine("1", "1", std::string("\xE0\x80\xAF", 3), "1"),
                 "overlong_3byte");
  CheckMalformed(RetryHeader(1) + StepLine("1", "1", std::string("\xF0\x80\x80\xAF", 4), "1"),
                 "overlong_4byte");

  // Truncated, invalid continuation, > U+10FFFF, raw encoded surrogate.
  CheckMalformed(RetryHeader(1) + StepLine("1", "1", std::string("\xC3", 1), "1"),
                 "truncated_2byte");
  CheckMalformed(RetryHeader(1) + StepLine("1", "1", std::string("\xE4\xB8", 2), "1"),
                 "truncated_3byte");
  CheckMalformed(RetryHeader(1) + StepLine("1", "1", std::string("\xC3\x28", 2), "1"),
                 "bad_continuation");
  CheckMalformed(RetryHeader(1) + StepLine("1", "1", std::string("\xF4\x90\x80\x80", 4), "1"),
                 "above_u10ffff");
  CheckMalformed(RetryHeader(1) + StepLine("1", "1", std::string("\xED\xA0\x80", 3), "1"),
                 "raw_utf8_surrogate");

  // Lone and invalid surrogate escapes.
  CheckMalformed(RetryHeader(1) + StepLine("1", "1", R"(\uD800)", "1"), "lone_high_surrogate");
  CheckMalformed(RetryHeader(1) + StepLine("1", "1", R"(\uDC00)", "1"), "lone_low_surrogate");
  CheckMalformed(RetryHeader(1) + StepLine("1", "1", R"(\uDFFF)", "1"), "lone_low_dfff");
  CheckMalformed(RetryHeader(1) + StepLine("1", "1", R"(\uD83Dx)", "1"), "high_then_ascii");
  CheckMalformed(RetryHeader(1) + StepLine("1", "1", R"(\uD83D\u0041)", "1"), "high_then_bmp");
  CheckMalformed(RetryHeader(1) + StepLine("1", "1", R"(\uD83D\uD83D)", "1"),
                 "two_high_surrogates");
  CheckMalformed(RetryHeader(1) + StepLine("1", "1", R"(\uDE80\uD83D)", "1"), "reversed_pair");

  // NUL (\u0000 and raw byte 0x00) and control characters / DEL.
  CheckMalformed(RetryHeader(1) + StepLine("1", "1", R"(\u0000)", "1"), "escaped_nul_actor");
  CheckMalformed(RetryHeader(1, R"(,"generator":"a\u0000b")") + StepLine("1", "1", "0", "1"),
                 "escaped_nul_generator");
  std::string raw_nul = RetryHeader(1) + StepLine("1", "1", "a", "1");
  raw_nul[raw_nul.find("\"a\"") + 1U] = '\0';
  CheckMalformed(raw_nul, "raw_nul_byte");
  CheckMalformed(RetryHeader(1) + StepLine("1", "1", "a\tb", "1"), "unescaped_tab");
  CheckMalformed(RetryHeader(1) + StepLine("1", "1", R"(a\u0001b)", "1"), "ctrl_in_actor");
  CheckMalformed(RetryHeader(1) + StepLine("1", "1",
                                           std::string("a\x7F"
                                                       "b",
                                                       3),
                                           "1"),
                 "del_in_actor");
}

void TestDuplicateKeysAndStrictRfc8259() {
  // Escaped duplicate key: "actor" and "\u0061ctor".
  CheckMalformed(
      RetryHeader(1) +
          R"({"record_type":"event","event_id":"1","tick":"1","actor":"0","\u0061ctor":"1","action":"STEP","payload":{"command_id":"1"}})"
          "\n",
      "escaped_dup_actor");

  // Escaped duplicate key in header.
  CheckMalformed(
      R"({"record_type":"header","format":"replayfold.trace","schema_version":1,"model":"retry","\u006dodel":"retry","seed":"1","event_count":0})"
      "\n",
      "escaped_dup_header_model");

  // Escaped duplicate key inside nested payload.
  CheckMalformed(
      RetryHeader(1) +
          R"({"record_type":"event","event_id":"1","tick":"1","actor":"0","action":"STEP","payload":{"command_id":"1","\u0063ommand_id":"2"}})"
          "\n",
      "escaped_dup_payload_cmd_id");

  // Literal duplicate key.
  CheckMalformed(
      RetryHeader(1) +
          R"({"record_type":"event","event_id":"1","tick":"1","actor":"0","actor":"0","action":"STEP","payload":{"command_id":"1"}})"
          "\n",
      "literal_dup_actor");

  // Trailing commas, comments, NaN, Infinity, garbage.
  CheckMalformed(
      R"({"record_type":"header","format":"replayfold.trace","schema_version":1,"model":"retry","seed":"1","event_count":0,})"
      "\n",
      "trailing_comma_header");
  CheckMalformed(
      RetryHeader(1) +
          R"({"record_type":"event","event_id":"1","tick":"1","actor":"0","action":"SAVE","payload":{,}})"
          "\n",
      "trailing_comma_payload");
  CheckMalformed("// comment\n" + RetryHeader(0), "line_comment");
  CheckMalformed("/* comment */" + RetryHeader(0), "block_comment");
  CheckMalformed(
      R"({"record_type":"header","format":"replayfold.trace","schema_version":1,"model":"retry","seed":"1","event_count":NaN})"
      "\n",
      "json_nan");
  CheckMalformed(
      R"({"record_type":"header","format":"replayfold.trace","schema_version":1,"model":"retry","seed":"1","event_count":Infinity})"
      "\n",
      "json_infinity");
  CheckMalformed(
      R"({"record_type":"header","format":"replayfold.trace","schema_version":1,"model":"retry","seed":"1","event_count":-Infinity})"
      "\n",
      "json_neg_infinity");
  CheckMalformed(
      R"({"record_type":"header","format":"replayfold.trace","schema_version":1,"model":"retry","seed":"1","event_count":0} trailing)"
      "\n",
      "trailing_garbage");
  CheckMalformed(
      R"({"record_type":"header","format":"replayfold.trace","schema_version":1,"model":"retry","seed":"1","event_count":0}{})"
      "\n",
      "two_objects_one_line");
  CheckMalformed(
      R"({"record_type":"header","format":"replayfold.trace","schema_version":1,"model":"retry","seed":"1","event_count":01})"
      "\n",
      "json_number_leading_zero");
  CheckMalformed(
      R"({"record_type":"header","format":"replayfold.trace","schema_version":1,"model":"retry","seed":"1","event_count":+0})"
      "\n",
      "json_number_plus");
  CheckMalformed(
      R"({"record_type":"header","format":"replayfold.trace","schema_version":1,"model":"retry","seed":"1","event_count":-1})"
      "\n",
      "negative_event_count");
  CheckMalformed(
      R"({"record_type":"header","format":"replayfold.trace","schema_version":1,"model":"retry","seed":"1","event_count":0.0})"
      "\n",
      "float_event_count");
  CheckMalformed(
      R"({"record_type":"header","format":"replayfold.trace","schema_version":2,"model":"retry","seed":"1","event_count":0})"
      "\n",
      "wrong_schema_version");
  CheckMalformed(
      R"({"record_type":"header","format":"replayfold.trace","schema_version":1,"model":"retry","seed":"1","event_count":0,"queue_limit":0})"
      "\n",
      "zero_queue_limit");
  CheckMalformed(
      R"({"record_type":"header","format":"other.trace","schema_version":1,"model":"retry","seed":"1","event_count":0})"
      "\n",
      "wrong_format");
  CheckMalformed(
      R"({"record_type":"header","format":"replayfold.trace","schema_version":1,"model":"retry","seed":"1","event_count":0})"
      "\n"
      R"({"record_type":"header","format":"replayfold.trace","schema_version":1,"model":"retry","seed":"1","event_count":0})"
      "\n",
      "duplicate_header");
  CheckMalformed(StepLine("1", "1", "0", "1"), "missing_header");
  CheckMalformed(
      R"({"record_type":"header","format":"replayfold.trace","schema_version":1,"model":"retry","seed":"1","event_count":99999999999999999999999999})"
      "\n",
      "json_int_overflow");
}

void TestCanonical64BitDecimalStrings() {
  // Invalid decimal string encodings.
  CheckMalformed(RetryHeader(1) + StepLine("01", "1", "0", "1"), "event_id_leading_zero");
  CheckMalformed(RetryHeader(1) + StepLine("0", "1", "0", "1"), "event_id_zero");
  CheckMalformed(RetryHeader(1) + StepLine("1", "01", "0", "1"), "tick_leading_zero");
  CheckMalformed(RetryHeader(1) + StepLine("1", "+1", "0", "1"), "tick_plus");
  CheckMalformed(RetryHeader(1) + StepLine("1", "1", "0", "01"), "cmd_leading_zero");
  CheckMalformed(RetryHeader(1) + StepLine("1", "1", "0", "-01"), "cmd_neg_leading_zero");
  CheckMalformed(RetryHeader(1) + StepLine("1", "1", "0", "+1"), "cmd_plus");
  CheckMalformed(RetryHeader(1) + StepLine("1", "1", "0", "-0"), "cmd_minus_zero");
  CheckMalformed(RetryHeader(1) + StepLine("1", "1", "0", " 42"), "cmd_leading_space");
  CheckMalformed(RetryHeader(1) + StepLine("1", "1", "0", "42 "), "cmd_trailing_space");
  CheckMalformed(RetryHeader(1) + StepLine("1", "1", "0", "0x10"), "cmd_hex");
  CheckMalformed(RetryHeader(1) + StepLine("1", "1", "0", "1.0"), "cmd_decimal");
  CheckMalformed(RetryHeader(1) + StepLine("1", "1", "0", "1e2"), "cmd_exponent");
  CheckMalformed(RetryHeader(1) + StepLine("1", "1", "0", ""), "cmd_empty");
  CheckMalformed(
      R"({"record_type":"header","format":"replayfold.trace","schema_version":1,"model":"retry","seed":"01","event_count":0})"
      "\n",
      "seed_leading_zero");
  CheckMalformed(
      DispatchHeader(1) +
          R"({"record_type":"event","event_id":"1","tick":"1","actor":"A","action":"REDELIVER","payload":{},"causal_ref":"0"})"
          "\n",
      "causal_ref_zero");

  // Overflows.
  CheckMalformed(RetryHeader(1) + StepLine("18446744073709551616", "1", "0", "1"),
                 "event_id_u64_overflow");
  CheckMalformed(RetryHeader(1) + StepLine("1", "18446744073709551616", "0", "1"),
                 "tick_u64_overflow");
  CheckMalformed(RetryHeader(1) + StepLine("1", "1", "0", "9223372036854775808"),
                 "cmd_i64_max_plus_1");
  CheckMalformed(RetryHeader(1) + StepLine("1", "1", "0", "-9223372036854775809"),
                 "cmd_i64_min_minus_1");

  // Exact round-trip >2^53, UINT64_MAX, INT64_MIN, INT64_MAX.
  constexpr std::uint64_t kAbove53 = 9007199254740993ULL;
  constexpr std::uint64_t kU64Max = std::numeric_limits<std::uint64_t>::max();
  constexpr std::int64_t kI64Min = std::numeric_limits<std::int64_t>::min();
  constexpr std::int64_t kI64Max = std::numeric_limits<std::int64_t>::max();

  const std::string extreme =
      R"({"record_type":"header","format":"replayfold.trace","schema_version":1,"model":"retry","seed":"18446744073709551615","event_count":3,"ordered":false})"
      "\n" +
      StepLine("9007199254740993", "9007199254740993", "0", "9007199254740993") +
      StepLine("18446744073709551615", "18446744073709551615", "0", "-9223372036854775808",
               R"(,"emit_tick":"9007199254740993")") +
      StepLine("2", "10", "0", "9223372036854775807");

  const ParseResult parsed = ParseTraceJsonl(extreme);
  CHECK_EQ(parsed.verdict, Verdict::kClean);
  CHECK_TRUE(parsed.trace.has_value());
  if (parsed.trace.has_value()) {
    CHECK_EQ(parsed.trace->header.seed, kU64Max);
    CHECK_EQ(parsed.trace->events[0].event_id, kAbove53);
    CHECK_EQ(parsed.trace->events[0].tick, kAbove53);
    CHECK_EQ(parsed.trace->events[0].command_id, static_cast<std::int64_t>(kAbove53));
    CHECK_EQ(parsed.trace->events[1].event_id, kU64Max);
    CHECK_EQ(parsed.trace->events[1].tick, kU64Max);
    CHECK_EQ(*parsed.trace->events[1].emit_tick, kAbove53);
    CHECK_EQ(parsed.trace->events[1].command_id, kI64Min);
    CHECK_EQ(parsed.trace->events[2].command_id, kI64Max);

    const std::string reserialized = SerializeTraceJsonl(*parsed.trace);
    CHECK_FALSE(replayfold::test::HasBareCr(reserialized));
    CHECK_TRUE(reserialized.find("\"9007199254740993\"") != std::string::npos);
    CHECK_TRUE(reserialized.find("\"18446744073709551615\"") != std::string::npos);
    CHECK_TRUE(reserialized.find("\"-9223372036854775808\"") != std::string::npos);
    CHECK_TRUE(reserialized.find("\"9223372036854775807\"") != std::string::npos);

    const ParseResult roundtrip = ParseTraceJsonl(reserialized);
    CHECK_EQ(roundtrip.verdict, Verdict::kClean);
    CHECK_TRUE(roundtrip.trace.has_value());
    if (roundtrip.trace.has_value()) {
      CHECK_EQ(roundtrip.trace->header.seed, kU64Max);
      CHECK_EQ(roundtrip.trace->events.size(), parsed.trace->events.size());
      for (std::size_t i = 0; i < parsed.trace->events.size(); ++i) {
        CHECK_TRUE(roundtrip.trace->events[i] == parsed.trace->events[i]);
      }
    }
  }
}

void TestLineEndingsDuplicatesCountAndEmitTick() {
  // Duplicate event_id.
  CheckMalformed(RetryHeader(2) + StepLine("7", "1", "0", "1") + StepLine("7", "2", "0", "2"),
                 "duplicate_event_id");

  // emit_tick > tick.
  CheckMalformed(RetryHeader(1) + StepLine("1", "10", "0", "1", R"(,"emit_tick":"11")"),
                 "emit_tick_gt_tick");

  // Mismatched event_count (too high and too low).
  CheckMalformed(RetryHeader(2) + StepLine("1", "1", "0", "1"), "event_count_too_high");
  CheckMalformed(RetryHeader(0) + StepLine("1", "1", "0", "1"), "event_count_too_low");

  // Blank lines.
  CheckMalformed(RetryHeader(1) + "\n" + StepLine("1", "1", "0", "1"), "blank_middle_line");
  CheckMalformed(RetryHeader(0) + "\n", "trailing_blank_line");
  CheckMalformed("\n" + RetryHeader(0), "leading_blank_line");

  // Bare CR.
  std::string cr_eol = RetryHeader(0);
  cr_eol.back() = '\r';
  CheckMalformed(cr_eol, "bare_cr_eol");
  CheckMalformed(RetryHeader(1) + StepLine("1", "1", "a\rb", "1"), "bare_cr_in_line");

  // CRLF accepted.
  const std::string crlf =
      R"({"record_type":"header","format":"replayfold.trace","schema_version":1,"model":"retry","seed":"17","event_count":1})"
      "\r\n"
      R"({"record_type":"event","event_id":"1","tick":"1","actor":"0","action":"STEP","payload":{"command_id":"1"}})"
      "\r\n";
  const ParseResult crlf_res = ParseTraceJsonl(crlf);
  CHECK_EQ(crlf_res.verdict, Verdict::kClean);
  CHECK_TRUE(crlf_res.trace.has_value());

  // Missing trailing LF.
  std::string no_lf = RetryHeader(0);
  no_lf.pop_back();
  CheckMalformed(no_lf, "missing_trailing_lf");

  // Completely empty input.
  CheckMalformed("", "empty_file_bytes");
}

void TestUnknownFieldsCausalRefFaultAndModelChecks() {
  // Unknown header/event/payload fields.
  CheckMalformed(RetryHeader(0, R"(,"extra":true)"), "unknown_header_field");
  CheckMalformed(RetryHeader(1) + StepLine("1", "1", "0", "1", R"(,"extra":1)"),
                 "unknown_event_field");
  CheckMalformed(
      RetryHeader(1) +
          R"({"record_type":"event","event_id":"1","tick":"1","actor":"0","action":"STEP","payload":{"command_id":"1","x":2}})"
          "\n",
      "unknown_step_payload_field");
  CheckMalformed(
      RetryHeader(1) +
          R"({"record_type":"event","event_id":"1","tick":"1","actor":"0","action":"SAVE","payload":{"x":1}})"
          "\n",
      "unknown_save_payload_field");

  // causal_ref forbidden on STEP, SAVE, RESTART, REQUEST, RELEASE; required on REDELIVER.
  CheckMalformed(RetryHeader(1) + StepLine("1", "1", "0", "1", R"(,"causal_ref":"1")"),
                 "causal_ref_on_step");
  CheckMalformed(
      RetryHeader(1) +
          R"({"record_type":"event","event_id":"1","tick":"1","actor":"0","action":"SAVE","payload":{},"causal_ref":"1"})"
          "\n",
      "causal_ref_on_save");
  CheckMalformed(
      DispatchHeader(1) +
          R"({"record_type":"event","event_id":"1","tick":"1","actor":"A","action":"REQUEST","payload":{"bay":"X","reservation_id":"1"},"causal_ref":"1"})"
          "\n",
      "causal_ref_on_request");
  CheckMalformed(
      DispatchHeader(1) +
          R"({"record_type":"event","event_id":"1","tick":"1","actor":"A","action":"REDELIVER","payload":{}})"
          "\n",
      "missing_causal_ref_on_redeliver");

  // fault forbidden on REQUEST, REDELIVER; interrupted_write forbidden on STEP/RESTART/RELEASE.
  CheckMalformed(
      DispatchHeader(1) +
          R"({"record_type":"event","event_id":"1","tick":"1","actor":"A","action":"REQUEST","payload":{"bay":"X","reservation_id":"1"},"fault":"drop"})"
          "\n",
      "fault_on_request");
  CheckMalformed(
      DispatchHeader(2) +
          R"({"record_type":"event","event_id":"1","tick":"1","actor":"A","action":"RELEASE","payload":{"bay":"X","reservation_id":"1"}})"
          "\n"
          R"({"record_type":"event","event_id":"2","tick":"2","actor":"A","action":"REDELIVER","payload":{},"causal_ref":"1","fault":"drop"})"
          "\n",
      "fault_on_redeliver");
  CheckMalformed(RetryHeader(1) + StepLine("1", "1", "0", "1", R"(,"fault":"interrupted_write")"),
                 "interrupted_write_on_step");
  CheckMalformed(RetryHeader(1) + StepLine("1", "1", "0", "1", R"(,"fault":"bogus")"),
                 "unknown_fault");

  // Cross-model action mismatch.
  CheckMalformed(
      RetryHeader(1) +
          R"({"record_type":"event","event_id":"1","tick":"1","actor":"A","action":"REQUEST","payload":{"bay":"X","reservation_id":"1"}})"
          "\n",
      "request_in_retry");
  CheckMalformed(DispatchHeader(1) + StepLine("1", "1", "A", "1"), "step_in_dispatch");

  // Identifier bounds.
  CheckMalformed(RetryHeader(1) + StepLine("1", "1", "", "1"), "empty_actor");
  CheckMalformed(RetryHeader(1) + StepLine("1", "1", std::string(65U, 'a'), "1"), "actor_65_bytes");
  CheckMalformed(RetryHeader(0, std::string(R"(,"generator":")") + std::string(129U, 'g') + "\""),
                 "generator_129_bytes");
}

void TestResourceLimits() {
  // Default nesting depth limit = 16.
  std::string deep = RetryHeader(0, R"(,"extra":)");
  deep.pop_back();  // remove '\n'
  // Replace header properly to construct 17 nested arrays inside an unknown field or payload.
  std::string nested =
      R"({"record_type":"header","format":"replayfold.trace","schema_version":1,"model":"retry","seed":"1","event_count":0,"x":)";
  nested.append(18U, '[');
  nested.append(18U, ']');
  nested += "}\n";
  CheckResourceExhausted(nested, Limits{}, "nesting_depth_default_16");

  // Custom tight line length limit.
  Limits line_lim;
  line_lim.max_line_bytes = 64U;
  CheckResourceExhausted(RetryHeader(0), line_lim, "line_length_exceeded");

  // Custom tight string length limit.
  Limits str_lim;
  str_lim.max_string_bytes = 12U;
  CheckResourceExhausted(RetryHeader(0), str_lim, "string_length_exceeded");

  // Custom tight file size limit.
  Limits file_lim;
  file_lim.max_file_bytes = 50U;
  CheckResourceExhausted(RetryHeader(0), file_lim, "file_size_exceeded");

  // Custom tight object key limit.
  Limits key_lim;
  key_lim.max_object_keys = 4U;
  CheckResourceExhausted(RetryHeader(0), key_lim, "object_keys_exceeded");

  // Custom tight event count limit.
  Limits ev_lim;
  ev_lim.max_events = 1U;
  CheckResourceExhausted(
      RetryHeader(2) + StepLine("1", "1", "0", "1") + StepLine("2", "2", "0", "2"), ev_lim,
      "max_events_exceeded");
}

void TestOrderedEnforcementAndQueueLimitBounds() {
  // Default ordered (true): out-of-order tick rejected.
  CheckMalformed(RetryHeader(2) + StepLine("1", "20", "0", "1") + StepLine("2", "10", "0", "2"),
                 "unordered_tick_default_ordered");

  // Explicit ordered:true: equal tick with descending event_id rejected.
  CheckMalformed(RetryHeader(2, R"(,"ordered":true)") + StepLine("10", "5", "0", "1") +
                     StepLine("2", "5", "0", "2"),
                 "unordered_event_id_explicit_ordered");

  // Explicit ordered:false: parses cleanly, CanonicalizeOrder sorts by (tick, event_id).
  const std::string unordered_ok = RetryHeader(3, R"(,"ordered":false)") +
                                   StepLine("10", "20", "0", "3") + StepLine("5", "10", "0", "2") +
                                   StepLine("2", "10", "0", "1");
  const ParseResult parsed = ParseTraceJsonl(unordered_ok);
  CHECK_EQ(parsed.verdict, Verdict::kClean);
  CHECK_TRUE(parsed.trace.has_value());
  if (parsed.trace.has_value()) {
    CHECK_FALSE(parsed.trace->header.ordered);
    std::vector<Event> sorted = parsed.trace->events;
    replayfold::CanonicalizeOrder(sorted);
    CHECK_EQ(sorted.size(), 3U);
    CHECK_EQ(sorted[0].event_id, 2ULL);
    CHECK_EQ(sorted[1].event_id, 5ULL);
    CHECK_EQ(sorted[2].event_id, 10ULL);
  }

  // queue_limit boundary: 4096 allowed; 4097 and UINT64_MAX rejected as kResourceExhaustion.
  const ParseResult q_ok = ParseTraceJsonl(RetryHeader(0, R"(,"queue_limit":4096)"));
  CHECK_EQ(q_ok.verdict, Verdict::kClean);
  CHECK_TRUE(q_ok.trace.has_value());
  if (q_ok.trace.has_value()) {
    CHECK_EQ(q_ok.trace->header.queue_limit, 4096U);
  }
  CheckResourceExhausted(RetryHeader(0, R"(,"queue_limit":4097)"), Limits{}, "queue_limit_4097");
  CheckResourceExhausted(RetryHeader(0, R"(,"queue_limit":18446744073709551615)"), Limits{},
                         "queue_limit_u64_max");
}

void TestWriteFileAtomicAndParseTraceFile() {
  replayfold::test::ScopedTempDir tmp("replayfold json test");
  const std::filesystem::path file = tmp.path() / "sub dir" / "sample.jsonl";
  const std::string content = RetryHeader(1) + StepLine("1", "1", "0", "42");

  Diagnostic err;
  // Missing parent directory is cleanly rejected.
  CHECK_EQ(WriteFileAtomic(file, content, /*force=*/false, err), Verdict::kMalformedInput);
  CHECK_EQ(err.code, std::string("parent_dir_missing"));

  std::error_code ec;
  std::filesystem::create_directories(file.parent_path(), ec);
  CHECK_FALSE(static_cast<bool>(ec));

  CHECK_EQ(WriteFileAtomic(file, content, /*force=*/false, err), Verdict::kClean);
  const std::string on_disk = ReadBinaryFile(file);
  CHECK_EQ(on_disk, content);
  CHECK_FALSE(replayfold::test::HasBareCr(on_disk));

  // No-overwrite without --force.
  const std::string replacement = RetryHeader(0);
  const Verdict refuse = WriteFileAtomic(file, replacement, /*force=*/false, err);
  CHECK_EQ(refuse, Verdict::kMalformedInput);
  CHECK_EQ(ReadBinaryFile(file), content);

  // Overwrite allowed with force = true.
  CHECK_EQ(WriteFileAtomic(file, replacement, /*force=*/true, err), Verdict::kClean);
  CHECK_EQ(ReadBinaryFile(file), replacement);

  // ParseTraceFile round-trip on path with spaces.
  const ParseResult parsed = ParseTraceFile(file);
  CHECK_EQ(parsed.verdict, Verdict::kClean);
  CHECK_TRUE(parsed.trace.has_value());
  if (parsed.trace.has_value()) {
    CHECK_TRUE(parsed.trace->events.empty());
  }

  // Missing file.
  const ParseResult missing = ParseTraceFile(tmp.path() / "does-not-exist.jsonl");
  CHECK_EQ(missing.verdict, Verdict::kMalformedInput);
}

void TestCanonicalizeNumericOrder() {
  constexpr std::uint64_t kU64Max = std::numeric_limits<std::uint64_t>::max();
  std::vector<Event> events;
  events.push_back(Event{
      10ULL, 10ULL, std::nullopt, "0", Action::kStep, 1, {}, 0, std::nullopt, FaultKind::kNone});
  events.push_back(Event{kU64Max,
                         kU64Max,
                         std::nullopt,
                         "0",
                         Action::kStep,
                         2,
                         {},
                         0,
                         std::nullopt,
                         FaultKind::kNone});
  events.push_back(Event{
      10ULL, 9ULL, std::nullopt, "0", Action::kStep, 3, {}, 0, std::nullopt, FaultKind::kNone});
  events.push_back(Event{
      2ULL, 10ULL, std::nullopt, "0", Action::kStep, 4, {}, 0, std::nullopt, FaultKind::kNone});

  replayfold::CanonicalizeOrder(events);
  CHECK_EQ(events[0].event_id, 10ULL);
  CHECK_EQ(events[0].tick, 9ULL);
  CHECK_EQ(events[1].event_id, 2ULL);
  CHECK_EQ(events[1].tick, 10ULL);
  CHECK_EQ(events[2].event_id, 10ULL);
  CHECK_EQ(events[2].tick, 10ULL);
  CHECK_EQ(events[3].event_id, kU64Max);
  CHECK_EQ(events[3].tick, kU64Max);
}

void TestSerializeRoundTripWithEscaping() {
  Trace trace;
  trace.header.model = Model::kRetry;
  trace.header.seed = 9007199254740993ULL;
  trace.header.generator = "quote\"slash\\ctrl";
  trace.header.queue_limit = 64U;
  trace.header.ordered = false;
  trace.events.push_back(Event{37ULL,
                               37ULL,
                               12ULL,
                               "actor\"\\0",
                               Action::kStep,
                               42LL,
                               {},
                               0,
                               std::nullopt,
                               FaultKind::kDrop});
  trace.events.push_back(Event{168ULL,
                               168ULL,
                               std::nullopt,
                               "actor\"\\0",
                               Action::kSave,
                               0,
                               {},
                               0,
                               std::nullopt,
                               FaultKind::kInterruptedWrite});
  trace.header.event_count = trace.events.size();

  const std::string text = SerializeTraceJsonl(trace);
  CHECK_FALSE(replayfold::test::HasBareCr(text));
  CHECK_TRUE(!text.empty() && text.back() == '\n');

  const ParseResult parsed = ParseTraceJsonl(text);
  CHECK_EQ(parsed.verdict, Verdict::kClean);
  CHECK_TRUE(parsed.trace.has_value());
  if (parsed.trace.has_value()) {
    CHECK_EQ(parsed.trace->header.seed, trace.header.seed);
    CHECK_EQ(parsed.trace->header.generator, trace.header.generator);
    CHECK_EQ(parsed.trace->header.queue_limit, 64U);
    CHECK_FALSE(parsed.trace->header.ordered);
    CHECK_EQ(parsed.trace->events.size(), 2U);
    CHECK_TRUE(parsed.trace->events[0] == trace.events[0]);
    CHECK_TRUE(parsed.trace->events[1] == trace.events[1]);
  }
}

}  // namespace

int main() {
  using replayfold::test::RunTest;
  RunTest("valid_golden_and_dispatch_traces", TestValidGoldenAndDispatchTraces);
  RunTest("empty_trace_and_optional_faults", TestEmptyTraceAndOptionalFaults);
  RunTest("utf8_bom_overlong_and_surrogates", TestUtf8BomOverlongAndSurrogates);
  RunTest("duplicate_keys_and_strict_rfc8259", TestDuplicateKeysAndStrictRfc8259);
  RunTest("canonical_64bit_decimal_strings", TestCanonical64BitDecimalStrings);
  RunTest("line_endings_duplicates_count_and_emit_tick", TestLineEndingsDuplicatesCountAndEmitTick);
  RunTest("unknown_fields_causal_ref_fault_and_model_checks",
          TestUnknownFieldsCausalRefFaultAndModelChecks);
  RunTest("resource_limits", TestResourceLimits);
  RunTest("ordered_enforcement_and_queue_limit_bounds", TestOrderedEnforcementAndQueueLimitBounds);
  RunTest("write_file_atomic_and_parse_trace_file", TestWriteFileAtomicAndParseTraceFile);
  RunTest("canonicalize_numeric_order", TestCanonicalizeNumericOrder);
  RunTest("serialize_roundtrip_with_escaping", TestSerializeRoundTripWithEscaping);
  return replayfold::test::SummarizeAndExitCode("test_json_trace");
}
