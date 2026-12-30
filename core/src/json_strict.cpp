#include "json_strict.hpp"

#include <array>
#include <charconv>
#include <limits>
#include <unordered_set>

namespace replayfold {
namespace {

bool IsJsonWhitespace(unsigned char ch) noexcept {
  return ch == 0x20U || ch == 0x09U || ch == 0x0AU || ch == 0x0DU;
}

bool IsAsciiDigit(char ch) noexcept {
  return ch >= '0' && ch <= '9';
}

std::optional<std::uint32_t> HexDigitValue(char ch) noexcept {
  if (ch >= '0' && ch <= '9') {
    return static_cast<std::uint32_t>(ch - '0');
  }
  if (ch >= 'a' && ch <= 'f') {
    return static_cast<std::uint32_t>(ch - 'a' + 10);
  }
  if (ch >= 'A' && ch <= 'F') {
    return static_cast<std::uint32_t>(ch - 'A' + 10);
  }
  return std::nullopt;
}

void AppendCodepointUtf8(std::uint32_t cp, std::string& out) {
  if (cp <= 0x7FU) {
    out.push_back(static_cast<char>(cp));
  } else if (cp <= 0x7FFU) {
    out.push_back(static_cast<char>(0xC0U | (cp >> 6U)));
    out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
  } else if (cp <= 0xFFFFU) {
    out.push_back(static_cast<char>(0xE0U | (cp >> 12U)));
    out.push_back(static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU)));
    out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
  } else {
    out.push_back(static_cast<char>(0xF0U | (cp >> 18U)));
    out.push_back(static_cast<char>(0x80U | ((cp >> 12U) & 0x3FU)));
    out.push_back(static_cast<char>(0x80U | ((cp >> 6U) & 0x3FU)));
    out.push_back(static_cast<char>(0x80U | (cp & 0x3FU)));
  }
}

class StrictJsonParser {
public:
  StrictJsonParser(std::string_view input, const Limits& limits, std::size_t base_line)
      : input_(input), limits_(limits), line_(base_line) {}

  JsonParseResult Parse() {
    if (input_.size() >= 3U && static_cast<unsigned char>(input_[0]) == 0xEFU &&
        static_cast<unsigned char>(input_[1]) == 0xBBU &&
        static_cast<unsigned char>(input_[2]) == 0xBFU) {
      return Fail(Verdict::kMalformedInput, "utf8_bom", "UTF-8 BOM is forbidden", line_, 1U);
    }

    std::size_t bad_line = 0;
    std::size_t bad_col = 0;
    std::string bad_msg;
    if (!ValidateUtf8(input_, line_, bad_line, bad_col, bad_msg)) {
      return Fail(Verdict::kMalformedInput, "invalid_utf8", bad_msg, bad_line, bad_col);
    }

    SkipWhitespace();
    if (pos_ >= input_.size()) {
      return Fail(Verdict::kMalformedInput, "empty_json", "expected JSON value", line_, col_);
    }

    JsonValue root;
    if (!ParseValue(root)) {
      return std::move(error_result_);
    }

    SkipWhitespace();
    if (pos_ < input_.size()) {
      return Fail(Verdict::kMalformedInput, "trailing_garbage",
                  "unexpected trailing characters after JSON value", line_, col_);
    }

    JsonParseResult ok;
    ok.verdict = Verdict::kClean;
    ok.value = std::move(root);
    return ok;
  }

private:
  std::string_view input_;
  const Limits& limits_;
  std::size_t pos_ = 0;
  std::size_t line_ = 1;
  std::size_t col_ = 1;
  std::size_t depth_ = 0;
  JsonParseResult error_result_;

  JsonParseResult Fail(Verdict verdict, std::string code, std::string message, std::size_t line,
                       std::size_t col) {
    JsonParseResult res;
    res.verdict = verdict;
    res.error = Diagnostic{std::move(code), std::move(message), line, col, 0};
    return res;
  }

  bool SetError(Verdict verdict, std::string code, std::string message, std::size_t line,
                std::size_t col) {
    error_result_ = Fail(verdict, std::move(code), std::move(message), line, col);
    return false;
  }

  char Peek() const noexcept {
    return pos_ < input_.size() ? input_[pos_] : '\0';
  }

  char Advance() noexcept {
    const char ch = input_[pos_++];
    if (ch == '\n') {
      ++line_;
      col_ = 1U;
    } else {
      ++col_;
    }
    return ch;
  }

  void SkipWhitespace() noexcept {
    while (pos_ < input_.size() && IsJsonWhitespace(static_cast<unsigned char>(input_[pos_]))) {
      Advance();
    }
  }

  bool ParseValue(JsonValue& out) {
    if (pos_ >= input_.size()) {
      return SetError(Verdict::kMalformedInput, "unexpected_eof", "expected JSON value", line_,
                      col_);
    }
    const char ch = Peek();
    switch (ch) {
      case '{':
        return ParseObject(out);
      case '[':
        return ParseArray(out);
      case '"': {
        std::string str;
        if (!ParseString(str)) {
          return false;
        }
        out.data = std::move(str);
        return true;
      }
      case 't':
        return ParseLiteral("true", true, out);
      case 'f':
        return ParseLiteral("false", false, out);
      case 'n':
        return ParseNull(out);
      default:
        if (ch == '-' || IsAsciiDigit(ch)) {
          return ParseNumber(out);
        }
        return SetError(Verdict::kMalformedInput, "unexpected_token",
                        "unexpected character while parsing JSON value", line_, col_);
    }
  }

  bool ParseLiteral(std::string_view literal, bool value, JsonValue& out) {
    const std::size_t start_line = line_;
    const std::size_t start_col = col_;
    if (input_.substr(pos_, literal.size()) != literal) {
      return SetError(Verdict::kMalformedInput, "invalid_literal", "invalid JSON literal",
                      start_line, start_col);
    }
    for (std::size_t i = 0; i < literal.size(); ++i) {
      Advance();
    }
    out.data = value;
    return true;
  }

  bool ParseNull(JsonValue& out) {
    const std::size_t start_line = line_;
    const std::size_t start_col = col_;
    constexpr std::string_view kNull = "null";
    if (input_.substr(pos_, kNull.size()) != kNull) {
      return SetError(Verdict::kMalformedInput, "invalid_literal", "invalid JSON literal",
                      start_line, start_col);
    }
    for (std::size_t i = 0; i < kNull.size(); ++i) {
      Advance();
    }
    out.data = std::monostate{};
    return true;
  }

  bool ParseHex4(std::uint32_t& out_cp, std::size_t err_line, std::size_t err_col) {
    if (pos_ + 4U > input_.size()) {
      return SetError(Verdict::kMalformedInput, "invalid_unicode_escape",
                      "incomplete \\uXXXX escape sequence", err_line, err_col);
    }
    std::uint32_t val = 0;
    for (std::size_t i = 0; i < 4U; ++i) {
      const auto d = HexDigitValue(input_[pos_]);
      if (!d.has_value()) {
        return SetError(Verdict::kMalformedInput, "invalid_unicode_escape",
                        "non-hex digit in \\uXXXX escape sequence", line_, col_);
      }
      val = (val << 4U) | *d;
      Advance();
    }
    out_cp = val;
    return true;
  }

  bool ParseString(std::string& out) {
    const std::size_t start_line = line_;
    const std::size_t start_col = col_;
    if (Peek() != '"') {
      return SetError(Verdict::kMalformedInput, "expected_quote", "expected '\"'", line_, col_);
    }
    Advance();  // consume opening '"'

    std::string decoded;
    while (pos_ < input_.size()) {
      const std::size_t ch_line = line_;
      const std::size_t ch_col = col_;
      const char ch = Peek();
      const auto byte = static_cast<unsigned char>(ch);
      if (ch == '"') {
        Advance();
        out = std::move(decoded);
        return true;
      }
      if (byte < 0x20U) {
        return SetError(Verdict::kMalformedInput, "unescaped_control",
                        "unescaped control character inside JSON string", ch_line, ch_col);
      }
      if (ch == '\\') {
        Advance();
        if (pos_ >= input_.size()) {
          return SetError(Verdict::kMalformedInput, "unterminated_escape",
                          "unterminated escape sequence in JSON string", ch_line, ch_col);
        }
        const char esc = Advance();
        switch (esc) {
          case '"':
            decoded.push_back('"');
            break;
          case '\\':
            decoded.push_back('\\');
            break;
          case '/':
            decoded.push_back('/');
            break;
          case 'b':
            decoded.push_back('\b');
            break;
          case 'f':
            decoded.push_back('\f');
            break;
          case 'n':
            decoded.push_back('\n');
            break;
          case 'r':
            decoded.push_back('\r');
            break;
          case 't':
            decoded.push_back('\t');
            break;
          case 'u': {
            std::uint32_t cp = 0;
            if (!ParseHex4(cp, ch_line, ch_col)) {
              return false;
            }
            if (cp == 0U) {
              return SetError(Verdict::kMalformedInput, "nul_character",
                              "NUL (\\u0000) is forbidden in JSON strings", ch_line, ch_col);
            }
            if (cp >= 0xDC00U && cp <= 0xDFFFU) {
              return SetError(Verdict::kMalformedInput, "lone_surrogate",
                              "unexpected low surrogate without preceding high surrogate", ch_line,
                              ch_col);
            }
            if (cp >= 0xD800U && cp <= 0xDBFFU) {
              if (pos_ + 2U > input_.size() || input_[pos_] != '\\' || input_[pos_ + 1U] != 'u') {
                return SetError(Verdict::kMalformedInput, "lone_surrogate",
                                "high surrogate must be followed by low surrogate \\uXXXX", ch_line,
                                ch_col);
              }
              const std::size_t lo_line = line_;
              const std::size_t lo_col = col_;
              Advance();  // '\'
              Advance();  // 'u'
              std::uint32_t lo = 0;
              if (!ParseHex4(lo, lo_line, lo_col)) {
                return false;
              }
              if (lo < 0xDC00U || lo > 0xDFFFU) {
                return SetError(Verdict::kMalformedInput, "invalid_surrogate_pair",
                                "expected low surrogate in range U+DC00..U+DFFF", lo_line, lo_col);
              }
              cp = 0x10000U + (((cp - 0xD800U) << 10U) | (lo - 0xDC00U));
            }
            AppendCodepointUtf8(cp, decoded);
            break;
          }
          default:
            return SetError(Verdict::kMalformedInput, "invalid_escape",
                            "invalid escape sequence in JSON string", ch_line, ch_col);
        }
      } else {
        decoded.push_back(Advance());
      }

      if (decoded.size() > limits_.max_string_bytes) {
        return SetError(Verdict::kResourceExhaustion, "max_string_bytes_exceeded",
                        "JSON string exceeds configured max_string_bytes limit", start_line,
                        start_col);
      }
    }

    return SetError(Verdict::kMalformedInput, "unterminated_string", "unterminated JSON string",
                    start_line, start_col);
  }

  bool ParseNumber(JsonValue& out) {
    const std::size_t start_pos = pos_;
    const std::size_t start_line = line_;
    const std::size_t start_col = col_;
    bool is_negative = false;
    bool has_frac = false;
    bool has_exp = false;

    if (Peek() == '-') {
      is_negative = true;
      Advance();
      if (pos_ >= input_.size()) {
        return SetError(Verdict::kMalformedInput, "invalid_number", "expected digit after '-'",
                        start_line, start_col);
      }
    }

    if (Peek() == '0') {
      Advance();
      if (pos_ < input_.size() && IsAsciiDigit(Peek())) {
        return SetError(Verdict::kMalformedInput, "leading_zero",
                        "leading zeros are forbidden in JSON numbers", start_line, start_col);
      }
    } else if (Peek() >= '1' && Peek() <= '9') {
      Advance();
      while (pos_ < input_.size() && IsAsciiDigit(Peek())) {
        Advance();
      }
    } else {
      return SetError(Verdict::kMalformedInput, "invalid_number", "invalid JSON number", start_line,
                      start_col);
    }

    if (pos_ < input_.size() && Peek() == '.') {
      has_frac = true;
      Advance();
      if (pos_ >= input_.size() || !IsAsciiDigit(Peek())) {
        return SetError(Verdict::kMalformedInput, "invalid_number",
                        "expected digit after decimal point", line_, col_);
      }
      while (pos_ < input_.size() && IsAsciiDigit(Peek())) {
        Advance();
      }
    }

    if (pos_ < input_.size() && (Peek() == 'e' || Peek() == 'E')) {
      has_exp = true;
      Advance();
      if (pos_ < input_.size() && (Peek() == '+' || Peek() == '-')) {
        Advance();
      }
      if (pos_ >= input_.size() || !IsAsciiDigit(Peek())) {
        return SetError(Verdict::kMalformedInput, "invalid_number", "expected digit in exponent",
                        line_, col_);
      }
      while (pos_ < input_.size() && IsAsciiDigit(Peek())) {
        Advance();
      }
    }

    JsonNumber num;
    num.raw = std::string(input_.substr(start_pos, pos_ - start_pos));
    num.is_negative = is_negative;
    num.is_integer = !has_frac && !has_exp;

    if (num.is_integer) {
      if (!is_negative) {
        std::uint64_t uv = 0;
        const auto res = std::from_chars(num.raw.data(), num.raw.data() + num.raw.size(), uv);
        if (res.ec == std::errc{} && res.ptr == num.raw.data() + num.raw.size()) {
          num.uint_val = uv;
          if (uv <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
            num.int_val = static_cast<std::int64_t>(uv);
          }
        }
      } else if (num.raw != "-0") {
        std::int64_t iv = 0;
        const auto res = std::from_chars(num.raw.data(), num.raw.data() + num.raw.size(), iv);
        if (res.ec == std::errc{} && res.ptr == num.raw.data() + num.raw.size()) {
          num.int_val = iv;
        }
      } else {
        num.int_val = 0;
      }
    }

    out.data = std::move(num);
    return true;
  }

  bool ParseArray(JsonValue& out) {
    const std::size_t start_line = line_;
    const std::size_t start_col = col_;
    ++depth_;
    if (depth_ > limits_.max_nesting_depth) {
      return SetError(Verdict::kResourceExhaustion, "max_nesting_depth_exceeded",
                      "JSON nesting depth exceeds configured limit", start_line, start_col);
    }

    Advance();  // consume '['
    SkipWhitespace();

    JsonValue::Array arr;
    if (pos_ < input_.size() && Peek() == ']') {
      Advance();
      --depth_;
      out.data = std::move(arr);
      return true;
    }

    for (;;) {
      SkipWhitespace();
      if (pos_ >= input_.size()) {
        return SetError(Verdict::kMalformedInput, "unterminated_array", "unterminated JSON array",
                        start_line, start_col);
      }
      if (Peek() == ']') {
        return SetError(Verdict::kMalformedInput, "trailing_comma", "trailing comma in JSON array",
                        line_, col_);
      }
      JsonValue elem;
      if (!ParseValue(elem)) {
        return false;
      }
      arr.push_back(std::move(elem));
      SkipWhitespace();
      if (pos_ >= input_.size()) {
        return SetError(Verdict::kMalformedInput, "unterminated_array", "unterminated JSON array",
                        start_line, start_col);
      }
      if (Peek() == ',') {
        Advance();
        continue;
      }
      if (Peek() == ']') {
        Advance();
        --depth_;
        out.data = std::move(arr);
        return true;
      }
      return SetError(Verdict::kMalformedInput, "expected_comma_or_bracket",
                      "expected ',' or ']' in JSON array", line_, col_);
    }
  }

  bool ParseObject(JsonValue& out) {
    const std::size_t start_line = line_;
    const std::size_t start_col = col_;
    ++depth_;
    if (depth_ > limits_.max_nesting_depth) {
      return SetError(Verdict::kResourceExhaustion, "max_nesting_depth_exceeded",
                      "JSON nesting depth exceeds configured limit", start_line, start_col);
    }

    Advance();  // consume '{'
    SkipWhitespace();

    JsonValue::Object obj;
    std::unordered_set<std::string> seen_keys;
    if (pos_ < input_.size() && Peek() == '}') {
      Advance();
      --depth_;
      out.data = std::move(obj);
      return true;
    }

    for (;;) {
      SkipWhitespace();
      if (pos_ >= input_.size()) {
        return SetError(Verdict::kMalformedInput, "unterminated_object", "unterminated JSON object",
                        start_line, start_col);
      }
      if (Peek() == '}') {
        return SetError(Verdict::kMalformedInput, "trailing_comma", "trailing comma in JSON object",
                        line_, col_);
      }
      if (Peek() != '"') {
        return SetError(Verdict::kMalformedInput, "expected_key",
                        "expected string key in JSON object", line_, col_);
      }
      if (obj.size() >= limits_.max_object_keys) {
        return SetError(Verdict::kResourceExhaustion, "max_object_keys_exceeded",
                        "JSON object exceeds configured max_object_keys limit", line_, col_);
      }

      const std::size_t key_line = line_;
      const std::size_t key_col = col_;
      std::string key;
      if (!ParseString(key)) {
        return false;
      }
      if (!seen_keys.insert(key).second) {
        return SetError(Verdict::kMalformedInput, "duplicate_key",
                        "duplicate object key '" + key + "' after unescaping", key_line, key_col);
      }

      SkipWhitespace();
      if (pos_ >= input_.size() || Peek() != ':') {
        return SetError(Verdict::kMalformedInput, "expected_colon",
                        "expected ':' after JSON object key", line_, col_);
      }
      Advance();  // consume ':'
      SkipWhitespace();

      JsonValue val;
      if (!ParseValue(val)) {
        return false;
      }
      obj.push_back(JsonObjectMember{std::move(key), std::move(val)});

      SkipWhitespace();
      if (pos_ >= input_.size()) {
        return SetError(Verdict::kMalformedInput, "unterminated_object", "unterminated JSON object",
                        start_line, start_col);
      }
      if (Peek() == ',') {
        Advance();
        continue;
      }
      if (Peek() == '}') {
        Advance();
        --depth_;
        out.data = std::move(obj);
        return true;
      }
      return SetError(Verdict::kMalformedInput, "expected_comma_or_brace",
                      "expected ',' or '}' in JSON object", line_, col_);
    }
  }
};

}  // namespace

const JsonValue* JsonValue::Find(std::string_view key) const noexcept {
  const auto* obj = std::get_if<Object>(&data);
  if (obj == nullptr) {
    return nullptr;
  }
  for (const auto& [k, v] : *obj) {
    if (k == key) {
      return &v;
    }
  }
  return nullptr;
}

bool ValidateUtf8(std::string_view text, std::size_t base_line, std::size_t& out_line,
                  std::size_t& out_col, std::string& out_message) {
  std::size_t line = base_line;
  std::size_t col = 1U;
  std::size_t i = 0;
  const std::size_t n = text.size();

  auto is_cont = [](unsigned char b) noexcept { return (b & 0xC0U) == 0x80U; };

  while (i < n) {
    const auto b0 = static_cast<unsigned char>(text[i]);
    if (b0 < 0x80U) {
      if (b0 == '\n') {
        ++line;
        col = 1U;
      } else {
        ++col;
      }
      ++i;
      continue;
    }
    if (b0 >= 0xC2U && b0 <= 0xDFU) {
      if (i + 1U >= n || !is_cont(static_cast<unsigned char>(text[i + 1U]))) {
        out_line = line;
        out_col = col;
        out_message = "invalid 2-byte UTF-8 sequence";
        return false;
      }
      i += 2U;
      ++col;
      continue;
    }
    if (b0 >= 0xE0U && b0 <= 0xEFU) {
      if (i + 2U >= n) {
        out_line = line;
        out_col = col;
        out_message = "truncated 3-byte UTF-8 sequence";
        return false;
      }
      const auto b1 = static_cast<unsigned char>(text[i + 1U]);
      const auto b2 = static_cast<unsigned char>(text[i + 2U]);
      if (!is_cont(b1) || !is_cont(b2)) {
        out_line = line;
        out_col = col;
        out_message = "invalid continuation byte in 3-byte UTF-8 sequence";
        return false;
      }
      if (b0 == 0xE0U && b1 < 0xA0U) {
        out_line = line;
        out_col = col;
        out_message = "overlong 3-byte UTF-8 sequence";
        return false;
      }
      if (b0 == 0xEDU && b1 >= 0xA0U) {
        out_line = line;
        out_col = col;
        out_message = "UTF-16 surrogate codepoint is invalid in UTF-8";
        return false;
      }
      i += 3U;
      ++col;
      continue;
    }
    if (b0 >= 0xF0U && b0 <= 0xF4U) {
      if (i + 3U >= n) {
        out_line = line;
        out_col = col;
        out_message = "truncated 4-byte UTF-8 sequence";
        return false;
      }
      const auto b1 = static_cast<unsigned char>(text[i + 1U]);
      const auto b2 = static_cast<unsigned char>(text[i + 2U]);
      const auto b3 = static_cast<unsigned char>(text[i + 3U]);
      if (!is_cont(b1) || !is_cont(b2) || !is_cont(b3)) {
        out_line = line;
        out_col = col;
        out_message = "invalid continuation byte in 4-byte UTF-8 sequence";
        return false;
      }
      if (b0 == 0xF0U && b1 < 0x90U) {
        out_line = line;
        out_col = col;
        out_message = "overlong 4-byte UTF-8 sequence";
        return false;
      }
      if (b0 == 0xF4U && b1 >= 0x90U) {
        out_line = line;
        out_col = col;
        out_message = "UTF-8 codepoint exceeds U+10FFFF";
        return false;
      }
      i += 4U;
      ++col;
      continue;
    }

    out_line = line;
    out_col = col;
    out_message = "invalid UTF-8 lead byte";
    return false;
  }

  return true;
}

JsonParseResult ParseStrictJson(std::string_view input, const Limits& limits,
                                std::size_t base_line) {
  StrictJsonParser parser(input, limits, base_line);
  return parser.Parse();
}

JsonParseResult ParseStrictJsonLine(std::string_view line, std::size_t line_number,
                                    const Limits& limits) {
  if (line.size() > limits.max_line_bytes) {
    JsonParseResult res;
    res.verdict = Verdict::kResourceExhaustion;
    res.error = Diagnostic{"max_line_bytes_exceeded",
                           "line exceeds configured max_line_bytes limit", line_number, 1U, 0};
    return res;
  }
  return ParseStrictJson(line, limits, line_number);
}

std::optional<std::uint64_t> ParseUint64Canonical(std::string_view text) noexcept {
  if (text.empty()) {
    return std::nullopt;
  }
  if (text == "0") {
    return 0ULL;
  }
  if (text[0] < '1' || text[0] > '9') {
    return std::nullopt;
  }
  for (const char ch : text) {
    if (!IsAsciiDigit(ch)) {
      return std::nullopt;
    }
  }
  std::uint64_t value = 0;
  const auto res = std::from_chars(text.data(), text.data() + text.size(), value);
  if (res.ec != std::errc{} || res.ptr != text.data() + text.size()) {
    return std::nullopt;
  }
  return value;
}

std::optional<std::int64_t> ParseInt64Canonical(std::string_view text) noexcept {
  if (text.empty()) {
    return std::nullopt;
  }
  if (text == "0") {
    return std::int64_t{0};
  }
  if (text == "-0") {
    return std::nullopt;
  }
  std::size_t idx = 0;
  if (text[0] == '-') {
    idx = 1U;
    if (idx >= text.size()) {
      return std::nullopt;
    }
  }
  if (text[idx] < '1' || text[idx] > '9') {
    return std::nullopt;
  }
  for (std::size_t i = idx; i < text.size(); ++i) {
    if (!IsAsciiDigit(text[i])) {
      return std::nullopt;
    }
  }
  std::int64_t value = 0;
  const auto res = std::from_chars(text.data(), text.data() + text.size(), value);
  if (res.ec != std::errc{} || res.ptr != text.data() + text.size()) {
    return std::nullopt;
  }
  return value;
}

std::string Uint64ToDecimal(std::uint64_t value) {
  std::array<char, 24> buf{};
  const auto res = std::to_chars(buf.data(), buf.data() + buf.size(), value);
  return std::string(buf.data(), res.ptr);
}

std::string Int64ToDecimal(std::int64_t value) {
  std::array<char, 24> buf{};
  const auto res = std::to_chars(buf.data(), buf.data() + buf.size(), value);
  return std::string(buf.data(), res.ptr);
}

}  // namespace replayfold
