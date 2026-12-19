#include "replayfold/types.hpp"

#include <algorithm>
#include <array>
#include <charconv>

namespace replayfold {
namespace {

std::string FormatUint64(std::uint64_t value) {
  std::array<char, 24> buf{};
  const auto res = std::to_chars(buf.data(), buf.data() + buf.size(), value);
  return std::string(buf.data(), res.ptr);
}

std::string FormatInt64(std::int64_t value) {
  std::array<char, 24> buf{};
  const auto res = std::to_chars(buf.data(), buf.data() + buf.size(), value);
  return std::string(buf.data(), res.ptr);
}

}  // namespace

std::string_view ToString(Model model) noexcept {
  switch (model) {
    case Model::kRetry:
      return "retry";
    case Model::kDispatch:
      return "dispatch";
  }
  return "retry";
}

std::optional<Model> ParseModel(std::string_view text) noexcept {
  if (text == "retry") {
    return Model::kRetry;
  }
  if (text == "dispatch") {
    return Model::kDispatch;
  }
  return std::nullopt;
}

std::string_view ToString(Policy policy) noexcept {
  switch (policy) {
    case Policy::kFaulty:
      return "faulty";
    case Policy::kFixed:
      return "fixed";
  }
  return "faulty";
}

std::optional<Policy> ParsePolicy(std::string_view text) noexcept {
  if (text == "faulty") {
    return Policy::kFaulty;
  }
  if (text == "fixed") {
    return Policy::kFixed;
  }
  return std::nullopt;
}

std::string_view ToString(Verdict verdict) noexcept {
  switch (verdict) {
    case Verdict::kClean:
      return "clean";
    case Verdict::kTargetReproduced:
      return "target_reproduced";
    case Verdict::kDifferentFailure:
      return "different_failure";
    case Verdict::kInvalidHistory:
      return "invalid_history";
    case Verdict::kMalformedInput:
      return "malformed_input";
    case Verdict::kResourceExhaustion:
      return "resource_exhaustion";
    case Verdict::kInternalError:
      return "internal_error";
    case Verdict::kBudgetExhausted:
      return "budget_exhausted";
    case Verdict::kCancelled:
      return "cancelled";
  }
  return "internal_error";
}

std::optional<Verdict> ParseVerdict(std::string_view text) noexcept {
  if (text == "clean") {
    return Verdict::kClean;
  }
  if (text == "target_reproduced") {
    return Verdict::kTargetReproduced;
  }
  if (text == "different_failure") {
    return Verdict::kDifferentFailure;
  }
  if (text == "invalid_history") {
    return Verdict::kInvalidHistory;
  }
  if (text == "malformed_input") {
    return Verdict::kMalformedInput;
  }
  if (text == "resource_exhaustion") {
    return Verdict::kResourceExhaustion;
  }
  if (text == "internal_error") {
    return Verdict::kInternalError;
  }
  if (text == "budget_exhausted") {
    return Verdict::kBudgetExhausted;
  }
  if (text == "cancelled") {
    return Verdict::kCancelled;
  }
  return std::nullopt;
}

int ReplayExitCode(Verdict verdict) noexcept {
  switch (verdict) {
    case Verdict::kClean:
      return 0;
    case Verdict::kTargetReproduced:
      return 10;
    case Verdict::kDifferentFailure:
      return 11;
    case Verdict::kInvalidHistory:
      return 3;
    case Verdict::kMalformedInput:
      return 2;
    case Verdict::kResourceExhaustion:
      return 4;
    case Verdict::kBudgetExhausted:
      return 12;
    case Verdict::kCancelled:
      return 13;
    case Verdict::kInternalError:
      return 1;
  }
  return 1;
}

int ReduceExitCode(Verdict verdict) noexcept {
  switch (verdict) {
    case Verdict::kClean:
    case Verdict::kTargetReproduced:
      return 0;
    case Verdict::kDifferentFailure:
      return 11;
    case Verdict::kInvalidHistory:
      return 3;
    case Verdict::kMalformedInput:
      return 2;
    case Verdict::kResourceExhaustion:
      return 4;
    case Verdict::kBudgetExhausted:
      return 12;
    case Verdict::kCancelled:
      return 13;
    case Verdict::kInternalError:
      return 1;
  }
  return 1;
}

std::string JsonEscapeString(std::string_view text) {
  static constexpr std::string_view kHexDigits = "0123456789abcdef";
  std::string out;
  out.reserve(text.size());
  for (const char ch : text) {
    const auto byte = static_cast<unsigned char>(ch);
    switch (byte) {
      case '"':
        out += "\\\"";
        break;
      case '\\':
        out += "\\\\";
        break;
      case '\b':
        out += "\\b";
        break;
      case '\f':
        out += "\\f";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\r':
        out += "\\r";
        break;
      case '\t':
        out += "\\t";
        break;
      default:
        if (byte < 0x20U) {
          out += "\\u00";
          out.push_back(kHexDigits[(byte >> 4U) & 0x0FU]);
          out.push_back(kHexDigits[byte & 0x0FU]);
        } else {
          out.push_back(ch);
        }
        break;
    }
  }
  return out;
}

std::string FailureKeyToJson(const FailureKey& key) {
  std::string out;
  out.reserve(160U);
  out += "{\"model\":\"";
  out += JsonEscapeString(ToString(key.model));
  out += "\",\"invariant\":\"";
  out += JsonEscapeString(key.invariant);
  out += "\",\"trigger_event_id\":\"";
  out += FormatUint64(key.trigger_event_id);
  out += "\"";
  if (key.model == Model::kRetry) {
    out += ",\"actor\":\"";
    out += JsonEscapeString(key.actor);
    out += "\",\"command_id\":\"";
    out += FormatInt64(key.command_id);
    out += "\"";
  } else {
    out += ",\"bay\":\"";
    out += JsonEscapeString(key.bay);
    out += "\",\"claims\":[";
    std::vector<ClaimPair> sorted = key.claims;
    std::sort(sorted.begin(), sorted.end());
    for (std::size_t i = 0; i < sorted.size(); ++i) {
      if (i > 0U) {
        out.push_back(',');
      }
      out += "{\"actor\":\"";
      out += JsonEscapeString(sorted[i].actor);
      out += "\",\"reservation_id\":\"";
      out += FormatInt64(sorted[i].reservation_id);
      out += "\"}";
    }
    out.push_back(']');
  }
  out.push_back('}');
  return out;
}

}  // namespace replayfold
