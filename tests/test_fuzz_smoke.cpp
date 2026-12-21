#include "test_harness.hpp"

#include "replayfold/engine.hpp"
#include "replayfold/trace.hpp"
#include "replayfold/types.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace {

using replayfold::CanonicalizeOrder;
using replayfold::CompareTrace;
using replayfold::ComparisonResult;
using replayfold::GenerateGoldenTrace;
using replayfold::Limits;
using replayfold::Model;
using replayfold::ParseResult;
using replayfold::ParseTraceJsonl;
using replayfold::Policy;
using replayfold::ReplayOptions;
using replayfold::ReplayResult;
using replayfold::ReplayTrace;
using replayfold::SerializeTraceJsonl;
using replayfold::ToString;
using replayfold::Trace;
using replayfold::Verdict;

constexpr std::uint64_t kMutationSeed = 0x5245504C41594631ULL;
constexpr std::uint64_t kRandomSeed = 0x5245504C41594632ULL;
constexpr std::size_t kMutationIterations = 25000U;
constexpr std::size_t kRandomIterations = 5000U;
constexpr std::size_t kMaxMutatedBytes = 4096U;
constexpr std::size_t kMaxRandomBytes = 512U;
constexpr std::size_t kMaxLoggedFailures = 5U;

struct SplitMix64 {
  std::uint64_t state;

  explicit SplitMix64(std::uint64_t seed) noexcept : state(seed) {}

  std::uint64_t Next() noexcept {
    std::uint64_t z = (state += 0x9E3779B97F4A7C15ULL);
    z = (z ^ (z >> 30U)) * 0xBF58476D1CE4E5B9ULL;
    z = (z ^ (z >> 27U)) * 0x94D049BB133111EBULL;
    return z ^ (z >> 31U);
  }

  std::size_t NextIndex(std::size_t bound) noexcept {
    if (bound == 0U) {
      return 0U;
    }
    return static_cast<std::size_t>(Next() % static_cast<std::uint64_t>(bound));
  }
};

Limits TightParseLimits() noexcept {
  Limits limits;
  limits.max_file_bytes = 64U * 1024U;
  limits.max_line_bytes = 16U * 1024U;
  limits.max_nesting_depth = 16U;
  limits.max_object_keys = 32U;
  limits.max_string_bytes = 256U;
  limits.max_events = 256U;
  limits.max_actors = 64U;
  limits.max_bays = 64U;
  limits.default_queue_limit = 4096U;
  limits.max_queue_limit = 4096U;
  return limits;
}

bool IsDocumentedVerdict(Verdict v) noexcept {
  switch (v) {
    case Verdict::kClean:
    case Verdict::kTargetReproduced:
    case Verdict::kDifferentFailure:
    case Verdict::kInvalidHistory:
    case Verdict::kMalformedInput:
    case Verdict::kResourceExhaustion:
    case Verdict::kInternalError:
    case Verdict::kBudgetExhausted:
    case Verdict::kCancelled:
      return true;
  }
  return false;
}

bool IsValidParseVerdict(Verdict v) noexcept {
  return v == Verdict::kClean || v == Verdict::kMalformedInput || v == Verdict::kResourceExhaustion;
}

bool IsValidReplayVerdict(Verdict v) noexcept {
  return v == Verdict::kClean || v == Verdict::kTargetReproduced || v == Verdict::kInvalidHistory ||
         v == Verdict::kResourceExhaustion;
}

std::string HexSnippet(std::string_view input, std::size_t max_bytes = 96U) {
  std::ostringstream os;
  const std::size_t n = std::min(input.size(), max_bytes);
  for (std::size_t i = 0U; i < n; ++i) {
    const unsigned char c = static_cast<unsigned char>(input[i]);
    if (c >= 0x20U && c <= 0x7EU && c != '\\') {
      os << static_cast<char>(c);
    } else if (c == '\\') {
      os << "\\\\";
    } else if (c == '\n') {
      os << "\\n";
    } else if (c == '\r') {
      os << "\\r";
    } else {
      os << "\\x" << std::hex << std::uppercase << std::setw(2) << std::setfill('0')
         << static_cast<unsigned>(c) << std::dec;
    }
  }
  if (input.size() > max_bytes) {
    os << "...(len=" << input.size() << ")";
  }
  return os.str();
}

std::vector<std::string> SplitLinesKeepEnds(std::string_view text) {
  std::vector<std::string> lines;
  std::size_t start = 0U;
  while (start < text.size()) {
    const std::size_t pos = text.find('\n', start);
    if (pos == std::string_view::npos) {
      lines.emplace_back(text.substr(start));
      break;
    }
    lines.emplace_back(text.substr(start, pos - start + 1U));
    start = pos + 1U;
  }
  return lines;
}

void InsertToken(std::string& buf, SplitMix64& rng, std::string_view token) {
  const std::size_t pos = rng.NextIndex(buf.size() + 1U);
  buf.insert(pos, token.data(), token.size());
}

void ApplyMutation(std::string& buf, const std::vector<std::string>& corpus, SplitMix64& rng) {
  static constexpr std::array<std::string_view, 9> kInvalidUtf8 = {
      std::string_view("\x80", 1),
      std::string_view("\xC0\xAF", 2),
      std::string_view("\xC1\x80", 2),
      std::string_view("\xFE", 1),
      std::string_view("\xFF", 1),
      std::string_view("\xED\xA0\x80", 3),
      std::string_view("\xF4\x90\x80\x80", 4),
      std::string_view("\xEF\xBB\xBF", 3),
      std::string_view("\xE0\x80\xAF", 3),
  };
  static constexpr std::array<std::string_view, 5> kSurrogatesAndNul = {
      std::string_view("\\u0000"), std::string_view("\0", 1),          std::string_view("\\uD800"),
      std::string_view("\\uDC00"), std::string_view("\\uDC00\\uD800"),
  };
  static constexpr std::array<std::string_view, 4> kDupKeys = {
      std::string_view(R"("actor":"A","actor":"B",)"),
      std::string_view(R"("\u0061ctor":"A","actor":"B",)"),
      std::string_view(R"("event_id":"1","event_id":"2",)"),
      std::string_view(R"("command_id":"1","command_id":"2",)"),
  };
  static constexpr std::array<std::string_view, 5> kHugeAndNegZero = {
      std::string_view("\"999999999999999999999999999999\""),
      std::string_view("\"18446744073709551616\""),
      std::string_view("\"9223372036854775808\""),
      std::string_view("\"-0\""),
      std::string_view("-0"),
  };
  static constexpr std::array<std::string_view, 5> kLineEndingTokens = {
      std::string_view("\r"), std::string_view("\r\n"), std::string_view("\n\n"),
      std::string_view(" "),  std::string_view("{}"),
  };

  const std::size_t op = rng.NextIndex(14U);
  switch (op) {
    case 0U: {  // Byte flip / overwrite.
      if (!buf.empty()) {
        const std::size_t flips = 1U + rng.NextIndex(4U);
        for (std::size_t i = 0U; i < flips; ++i) {
          const std::size_t pos = rng.NextIndex(buf.size());
          buf[pos] = static_cast<char>(rng.Next() & 0xFFU);
        }
      }
      break;
    }
    case 1U: {  // Truncation.
      if (!buf.empty()) {
        buf.resize(rng.NextIndex(buf.size()));
      }
      break;
    }
    case 2U: {  // Line drop.
      auto lines = SplitLinesKeepEnds(buf);
      if (!lines.empty()) {
        lines.erase(lines.begin() + static_cast<std::ptrdiff_t>(rng.NextIndex(lines.size())));
        buf.clear();
        for (const auto& line : lines) {
          buf += line;
        }
      }
      break;
    }
    case 3U: {  // Line duplicate or swap.
      auto lines = SplitLinesKeepEnds(buf);
      if (!lines.empty()) {
        if ((rng.Next() & 1U) == 0U || lines.size() == 1U) {
          const std::size_t idx = rng.NextIndex(lines.size());
          lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(idx), lines[idx]);
        } else {
          const std::size_t a = rng.NextIndex(lines.size());
          const std::size_t b = rng.NextIndex(lines.size());
          std::swap(lines[a], lines[b]);
        }
        buf.clear();
        for (const auto& line : lines) {
          buf += line;
        }
      }
      break;
    }
    case 4U: {  // Invalid UTF-8 bytes.
      InsertToken(buf, rng, kInvalidUtf8[rng.NextIndex(kInvalidUtf8.size())]);
      break;
    }
    case 5U: {  // \u0000, raw NUL, lone/reversed surrogates.
      InsertToken(buf, rng, kSurrogatesAndNul[rng.NextIndex(kSurrogatesAndNul.size())]);
      break;
    }
    case 6U: {  // Duplicate keys (literal and escaped).
      InsertToken(buf, rng, kDupKeys[rng.NextIndex(kDupKeys.size())]);
      break;
    }
    case 7U: {  // Deep nesting.
      const std::size_t depth = 16U + rng.NextIndex(33U);
      const char open_ch = (rng.Next() & 1U) == 0U ? '[' : '{';
      const char close_ch = open_ch == '[' ? ']' : '}';
      std::string nested(depth, open_ch);
      nested.append(depth, close_ch);
      InsertToken(buf, rng, nested);
      break;
    }
    case 8U: {  // Huge decimal strings and negative zero.
      InsertToken(buf, rng, kHugeAndNegZero[rng.NextIndex(kHugeAndNegZero.size())]);
      break;
    }
    case 9U: {  // Bare CR, CRLF, or trailing/line-ending corruption.
      const std::size_t mode = rng.NextIndex(3U);
      if (mode == 0U) {
        std::string out;
        out.reserve(buf.size() + 8U);
        for (char c : buf) {
          if (c == '\n') {
            out += "\r\n";
          } else {
            out.push_back(c);
          }
        }
        buf = std::move(out);
      } else if (mode == 1U && !buf.empty() && buf.back() == '\n') {
        buf.pop_back();
      } else {
        InsertToken(buf, rng, kLineEndingTokens[rng.NextIndex(kLineEndingTokens.size())]);
      }
      break;
    }
    case 10U: {  // Delete random slice.
      if (!buf.empty()) {
        const std::size_t pos = rng.NextIndex(buf.size());
        const std::size_t len = 1U + rng.NextIndex(std::min<std::size_t>(32U, buf.size() - pos));
        buf.erase(pos, len);
      }
      break;
    }
    case 11U: {  // Random ASCII/UTF-8 chunk insertion.
      const std::size_t chunk_len = 1U + rng.NextIndex(24U);
      std::string chunk;
      chunk.reserve(chunk_len);
      for (std::size_t i = 0U; i < chunk_len; ++i) {
        chunk.push_back(static_cast<char>(rng.Next() & 0xFFU));
      }
      InsertToken(buf, rng, chunk);
      break;
    }
    case 12U: {  // Splice with another seed.
      const std::string& other = corpus[rng.NextIndex(corpus.size())];
      if (!other.empty()) {
        const std::size_t cut_a = rng.NextIndex(buf.size() + 1U);
        const std::size_t cut_b = rng.NextIndex(other.size());
        buf.resize(cut_a);
        buf.append(other, cut_b, std::min<std::size_t>(other.size() - cut_b, 256U));
      }
      break;
    }
    case 13U: {  // Replace valid quotes/digits/braces with structural edge chars.
      if (!buf.empty()) {
        static constexpr std::string_view kEdgeChars = "\"{}[],:\\\r\n09-";
        const std::size_t count = 1U + rng.NextIndex(3U);
        for (std::size_t i = 0U; i < count; ++i) {
          buf[rng.NextIndex(buf.size())] = kEdgeChars[rng.NextIndex(kEdgeChars.size())];
        }
      }
      break;
    }
    default:
      break;
  }

  if (buf.size() > kMaxMutatedBytes) {
    buf.resize(kMaxMutatedBytes);
  }
}

std::vector<std::string> BuildSeedCorpus() {
  std::vector<std::string> corpus;
  corpus.push_back(SerializeTraceJsonl(GenerateGoldenTrace(Model::kRetry)));
  corpus.push_back(SerializeTraceJsonl(GenerateGoldenTrace(Model::kDispatch)));
  corpus.emplace_back(
      R"({"record_type":"header","format":"replayfold.trace","schema_version":1,"model":"retry","seed":"0","event_count":0})"
      "\n");
  corpus.emplace_back(
      R"({"record_type":"header","format":"replayfold.trace","schema_version":1,"model":"dispatch","seed":"0","event_count":0})"
      "\n");
  corpus.emplace_back(
      R"({"record_type":"header","format":"replayfold.trace","schema_version":1,"model":"retry","seed":"18446744073709551615","event_count":2,"generator":"edge-\uD83D\uDE80-caf\u00E9"})"
      "\n"
      R"({"record_type":"event","event_id":"9007199254740993","tick":"1","emit_tick":"1","actor":"r-)"
      "\xC3\xA9"
      R"(","action":"STEP","payload":{"command_id":"9223372036854775807"},"fault":"drop"})"
      "\n"
      R"({"record_type":"event","event_id":"18446744073709551615","tick":"2","emit_tick":"1","actor":"r-)"
      "\xC3\xA9"
      R"(","action":"SAVE","payload":{},"fault":"interrupted_write"})"
      "\n");
  corpus.emplace_back(
      R"({"record_type":"header","format":"replayfold.trace","schema_version":1,"model":"dispatch","seed":"7","event_count":2,"queue_limit":16,"ordered":false})"
      "\n"
      R"({"record_type":"event","event_id":"10","tick":"20","actor":"a\"b\\c","action":"REQUEST","payload":{"bay":"bay-X","reservation_id":"9223372036854775807"}})"
      "\n"
      R"({"record_type":"event","event_id":"2","tick":"10","emit_tick":"5","actor":"a\"b\\c","action":"REDELIVER","payload":{},"causal_ref":"10","fault":"drop"})"
      "\n");
  corpus.emplace_back(
      R"({"record_type":"header","format":"replayfold.trace","schema_version":1,"model":"retry","seed":"0","event_count":1})"
      "\r\n"
      R"({"record_type":"event","event_id":"1","tick":"1","actor":"0","action":"STEP","payload":{"command_id":"-0"}})"
      "\r\n");
  corpus.emplace_back(
      R"({"record_type":"header","format":"replayfold.trace","schema_version":1,"model":"retry","seed":"0","event_count":1,"extra":[[[[[[[[[[[[[[[[[[]]]]]]]]]]]]]]]]]]})"
      "\n");
  return corpus;
}

void VerifyAcceptedTrace(const Trace& trace, const Limits& limits, bool run_compare,
                         std::string_view label, std::size_t iter, std::uint64_t seed,
                         std::size_t& logged_failures) {
  auto log_failure = [&](std::string_view reason) {
    if (logged_failures < kMaxLoggedFailures) {
      ++logged_failures;
      std::cerr << "    fuzz failure [" << label << "] seed=" << seed << " iter=" << iter << ": "
                << reason << "\n";
    }
  };

  ReplayOptions opts;
  opts.validate_full_history = false;
  opts.record_frames = false;
  opts.queue_limit = std::min<std::size_t>(trace.header.queue_limit, 4096U);
  opts.max_actors = 64U;
  opts.max_bays = 64U;

  opts.policy = Policy::kFaulty;
  const ReplayResult faulty = ReplayTrace(trace, opts);
  const bool faulty_ok =
      IsDocumentedVerdict(faulty.verdict) && IsValidReplayVerdict(faulty.verdict);
  if (!faulty_ok) {
    log_failure(std::string("unexpected faulty verdict: ") + std::string(ToString(faulty.verdict)));
  }
  CHECK_TRUE(faulty_ok);

  opts.policy = Policy::kFixed;
  const ReplayResult fixed = ReplayTrace(trace, opts);
  const bool fixed_ok = IsDocumentedVerdict(fixed.verdict) && IsValidReplayVerdict(fixed.verdict);
  if (!fixed_ok) {
    log_failure(std::string("unexpected fixed verdict: ") + std::string(ToString(fixed.verdict)));
  }
  CHECK_TRUE(fixed_ok);

  if (run_compare) {
    const ComparisonResult cmp = CompareTrace(trace, /*record_frames=*/true,
                                              /*validate_full_history=*/false);
    const bool cmp_ok =
        IsDocumentedVerdict(cmp.faulty_verdict) && IsDocumentedVerdict(cmp.fixed_verdict) &&
        IsValidReplayVerdict(cmp.faulty_verdict) && IsValidReplayVerdict(cmp.fixed_verdict);
    if (!cmp_ok) {
      log_failure("CompareTrace returned unexpected verdict");
    }
    CHECK_TRUE(cmp_ok);
  }

  // Round-trip check: SerializeTraceJsonl -> ParseTraceJsonl must succeed.
  const std::string serialized = SerializeTraceJsonl(trace);
  const ParseResult roundtrip = ParseTraceJsonl(serialized, limits);
  if (roundtrip.verdict != Verdict::kClean || !roundtrip.trace.has_value()) {
    log_failure(std::string("round-trip failed: ") + std::string(ToString(roundtrip.verdict)) +
                " msg=" + roundtrip.error.message);
  }
  CHECK_EQ(roundtrip.verdict, Verdict::kClean);
  CHECK_TRUE(roundtrip.trace.has_value());

  if (!trace.header.ordered) {
    Trace canonical = trace;
    CanonicalizeOrder(canonical.events);
    canonical.header.ordered = true;
    const std::string can_ser = SerializeTraceJsonl(canonical);
    const ParseResult can_rt = ParseTraceJsonl(can_ser, limits);
    if (can_rt.verdict != Verdict::kClean || !can_rt.trace.has_value()) {
      log_failure(std::string("canonicalized round-trip failed: ") +
                  std::string(ToString(can_rt.verdict)) + " msg=" + can_rt.error.message);
    }
    CHECK_EQ(can_rt.verdict, Verdict::kClean);
    CHECK_TRUE(can_rt.trace.has_value());
  }
}

void TestMutatedCorpusFuzz() {
  const Limits limits = TightParseLimits();
  const std::vector<std::string> corpus = BuildSeedCorpus();
  SplitMix64 rng(kMutationSeed);

  std::size_t accepted = 0U;
  std::size_t logged_failures = 0U;

  // Verify clean seeds first (indices 0..5).
  for (std::size_t i = 0U; i < corpus.size(); ++i) {
    const ParseResult res = ParseTraceJsonl(corpus[i], limits);
    CHECK_TRUE(IsDocumentedVerdict(res.verdict));
    CHECK_TRUE(IsValidParseVerdict(res.verdict));
    if (i <= 4U) {
      CHECK_EQ(res.verdict, Verdict::kClean);
    }
    if (res.verdict == Verdict::kClean) {
      CHECK_TRUE(res.trace.has_value());
      if (res.trace.has_value()) {
        VerifyAcceptedTrace(*res.trace, limits, /*run_compare=*/true, "seed", i, kMutationSeed,
                            logged_failures);
      }
    } else {
      CHECK_FALSE(res.trace.has_value());
      CHECK_FALSE(res.error.message.empty());
    }
  }

  for (std::size_t iter = 0U; iter < kMutationIterations; ++iter) {
    std::string input = corpus[rng.NextIndex(corpus.size())];
    const std::size_t num_mutations = 1U + rng.NextIndex(3U);
    for (std::size_t m = 0U; m < num_mutations; ++m) {
      ApplyMutation(input, corpus, rng);
    }

    const ParseResult res = ParseTraceJsonl(input, limits);
    const bool verdict_ok = IsDocumentedVerdict(res.verdict) && IsValidParseVerdict(res.verdict);
    if (!verdict_ok && logged_failures < kMaxLoggedFailures) {
      ++logged_failures;
      std::cerr << "    fuzz failure [mutation] seed=" << kMutationSeed << " iter=" << iter
                << " verdict=" << ToString(res.verdict) << " input=" << HexSnippet(input) << "\n";
    }
    CHECK_TRUE(verdict_ok);

    if (res.verdict == Verdict::kClean) {
      CHECK_TRUE(res.trace.has_value());
      if (res.trace.has_value()) {
        const bool run_compare = (accepted < 16U) || ((accepted % 16U) == 0U);
        ++accepted;
        VerifyAcceptedTrace(*res.trace, limits, run_compare, "mutation", iter, kMutationSeed,
                            logged_failures);
      }
    } else {
      CHECK_FALSE(res.trace.has_value());
      CHECK_FALSE(res.error.message.empty());
    }
  }

  CHECK_TRUE(accepted > 0U);
}

void TestRandomBytesFuzz() {
  const Limits limits = TightParseLimits();
  SplitMix64 rng(kRandomSeed);
  std::size_t logged_failures = 0U;

  for (std::size_t iter = 0U; iter < kRandomIterations; ++iter) {
    const std::size_t len = (iter < 16U) ? iter : rng.NextIndex(kMaxRandomBytes + 1U);
    std::string input(len, '\0');
    const bool newline_biased = (iter % 8U) == 0U;
    for (std::size_t i = 0U; i < len; ++i) {
      const std::uint64_t r = rng.Next();
      if (newline_biased && (r & 0x0FU) == 0U) {
        input[i] = '\n';
      } else {
        input[i] = static_cast<char>(r & 0xFFU);
      }
    }

    const ParseResult res = ParseTraceJsonl(input, limits);
    const bool verdict_ok = IsDocumentedVerdict(res.verdict) && IsValidParseVerdict(res.verdict);
    if (!verdict_ok && logged_failures < kMaxLoggedFailures) {
      ++logged_failures;
      std::cerr << "    fuzz failure [random] seed=" << kRandomSeed << " iter=" << iter
                << " verdict=" << ToString(res.verdict) << " input=" << HexSnippet(input) << "\n";
    }
    CHECK_TRUE(verdict_ok);

    if (res.verdict == Verdict::kClean) {
      CHECK_TRUE(res.trace.has_value());
      if (res.trace.has_value()) {
        VerifyAcceptedTrace(*res.trace, limits, /*run_compare=*/true, "random", iter, kRandomSeed,
                            logged_failures);
      }
    } else {
      CHECK_FALSE(res.trace.has_value());
      CHECK_FALSE(res.error.message.empty());
    }
  }
}

}  // namespace

int main() {
  using replayfold::test::RunTest;
  RunTest("mutated_corpus_25000_iters", TestMutatedCorpusFuzz);
  RunTest("random_bytes_5000_iters", TestRandomBytesFuzz);
  return replayfold::test::SummarizeAndExitCode("test_fuzz_smoke");
}
