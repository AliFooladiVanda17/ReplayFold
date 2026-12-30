#pragma once

#include "replayfold/types.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace replayfold {

struct JsonNumber {
  std::string raw;
  bool is_integer = false;
  bool is_negative = false;
  std::optional<std::uint64_t> uint_val;
  std::optional<std::int64_t> int_val;
};

struct JsonObjectMember;

struct JsonValue {
  using Object = std::vector<JsonObjectMember>;
  using Array = std::vector<JsonValue>;
  using Storage = std::variant<std::monostate, bool, JsonNumber, std::string, Array, Object>;

  Storage data;

  [[nodiscard]] bool IsNull() const noexcept {
    return std::holds_alternative<std::monostate>(data);
  }
  [[nodiscard]] bool IsBool() const noexcept {
    return std::holds_alternative<bool>(data);
  }
  [[nodiscard]] bool IsNumber() const noexcept {
    return std::holds_alternative<JsonNumber>(data);
  }
  [[nodiscard]] bool IsString() const noexcept {
    return std::holds_alternative<std::string>(data);
  }
  [[nodiscard]] bool IsArray() const noexcept {
    return std::holds_alternative<Array>(data);
  }
  [[nodiscard]] bool IsObject() const noexcept {
    return std::holds_alternative<Object>(data);
  }

  [[nodiscard]] bool AsBool() const {
    return std::get<bool>(data);
  }
  [[nodiscard]] const JsonNumber& AsNumber() const {
    return std::get<JsonNumber>(data);
  }
  [[nodiscard]] const std::string& AsString() const {
    return std::get<std::string>(data);
  }
  [[nodiscard]] const Array& AsArray() const {
    return std::get<Array>(data);
  }
  [[nodiscard]] const Object& AsObject() const {
    return std::get<Object>(data);
  }

  [[nodiscard]] const JsonValue* Find(std::string_view key) const noexcept;
};

// Plain aggregate (rather than std::pair) avoids recursive C++20 conditionally-explicit
// default-constructibility SFINAE cycles with std::variant under libstdc++-14 / Clang 18.
struct JsonObjectMember {
  std::string first;
  JsonValue second;
};

struct JsonParseResult {
  Verdict verdict = Verdict::kMalformedInput;
  std::optional<JsonValue> value;
  Diagnostic error;
};

// Strict RFC 8259 UTF-8 JSON parser with duplicate-key rejection after unescaping,
// NUL (\u0000) rejection, BOM rejection, and configured resource limits.
JsonParseResult ParseStrictJson(std::string_view input, const Limits& limits = {},
                                std::size_t base_line = 1U);

// Same as ParseStrictJson, additionally enforcing limits.max_line_bytes.
JsonParseResult ParseStrictJsonLine(std::string_view line, std::size_t line_number,
                                    const Limits& limits = {});

// Strictly parses canonical unsigned 64-bit decimal strings matching ^(0|[1-9][0-9]*)$.
std::optional<std::uint64_t> ParseUint64Canonical(std::string_view text) noexcept;

// Strictly parses canonical signed 64-bit decimal strings matching ^-?(0|[1-9][0-9]*)$
// (rejecting "-0").
std::optional<std::int64_t> ParseInt64Canonical(std::string_view text) noexcept;

// Validates strict RFC 3629 UTF-8. On failure returns false and fills (out_line, out_col,
// out_message).
bool ValidateUtf8(std::string_view text, std::size_t base_line, std::size_t& out_line,
                  std::size_t& out_col, std::string& out_message);

// Formats unsigned/signed 64-bit integers as canonical decimal strings (locale-independent).
std::string Uint64ToDecimal(std::uint64_t value);
std::string Int64ToDecimal(std::int64_t value);

}  // namespace replayfold
