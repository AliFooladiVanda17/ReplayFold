#include "replayfold/rfspec.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdint>
#include <limits>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace replayfold {
namespace {

enum class TokKind : std::uint8_t {
  kEof = 0U,
  kIdent,
  kInt,
  kString,
  kColon,
  kSemicolon,
  kComma,
  kDot,
  kLParen,
  kRParen,
  kPlus,
  kMinus,
  kEqEq,
  kNeq,
  kLt,
  kLe,
  kGt,
  kGe,
  kAndAnd,
  kOrOr,
  kBang,
  kArrow,     // ->
  kFatArrow,  // =>
  kNewline,
};

struct Token {
  TokKind kind = TokKind::kEof;
  std::string text;
  std::int64_t int_val = 0;
  std::uint32_t line = 1U;
  std::uint32_t col = 1U;
};

Verdict FailAt(Diagnostic& err, std::uint32_t line, std::uint32_t col, std::string code,
               std::string msg, Verdict v = Verdict::kMalformedInput) {
  err.code = std::move(code);
  err.message = std::move(msg);
  err.line = line;
  err.col = col;
  err.event_id = 0ULL;
  return v;
}

bool IsIdentStart(unsigned char ch) noexcept {
  return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || ch == '_';
}

bool IsIdentChar(unsigned char ch) noexcept {
  return IsIdentStart(ch) || (ch >= '0' && ch <= '9');
}

bool IsValidUtf8(std::string_view s) noexcept {
  std::size_t i = 0U;
  while (i < s.size()) {
    const unsigned char c0 = static_cast<unsigned char>(s[i]);
    if (c0 < 0x80U) {
      ++i;
      continue;
    }
    if ((c0 & 0xE0U) == 0xC0U) {
      if (i + 1U >= s.size() || c0 < 0xC2U) {
        return false;
      }
      const unsigned char c1 = static_cast<unsigned char>(s[i + 1U]);
      if ((c1 & 0xC0U) != 0x80U) {
        return false;
      }
      i += 2U;
      continue;
    }
    if ((c0 & 0xF0U) == 0xE0U) {
      if (i + 2U >= s.size()) {
        return false;
      }
      const unsigned char c1 = static_cast<unsigned char>(s[i + 1U]);
      const unsigned char c2 = static_cast<unsigned char>(s[i + 2U]);
      if ((c1 & 0xC0U) != 0x80U || (c2 & 0xC0U) != 0x80U) {
        return false;
      }
      if (c0 == 0xE0U && c1 < 0xA0U) {
        return false;
      }
      if (c0 == 0xEDU && c1 >= 0xA0U) {
        return false;  // UTF-16 surrogates forbidden
      }
      i += 3U;
      continue;
    }
    if ((c0 & 0xF8U) == 0xF0U) {
      if (i + 3U >= s.size() || c0 > 0xF4U) {
        return false;
      }
      const unsigned char c1 = static_cast<unsigned char>(s[i + 1U]);
      const unsigned char c2 = static_cast<unsigned char>(s[i + 2U]);
      const unsigned char c3 = static_cast<unsigned char>(s[i + 3U]);
      if ((c1 & 0xC0U) != 0x80U || (c2 & 0xC0U) != 0x80U || (c3 & 0xC0U) != 0x80U) {
        return false;
      }
      if (c0 == 0xF0U && c1 < 0x90U) {
        return false;
      }
      if (c0 == 0xF4U && c1 >= 0x90U) {
        return false;
      }
      i += 4U;
      continue;
    }
    return false;
  }
  return true;
}

Verdict LexRfSpec(std::string_view input, const MonitorLimits& limits, std::vector<Token>& out,
                  std::size_t& out_lines, Diagnostic& err) {
  out.clear();
  if (input.size() > limits.max_spec_bytes) {
    return FailAt(err, 1U, 1U, "rfspec_too_large", "spec exceeds max_spec_bytes",
                  Verdict::kResourceExhaustion);
  }
  if (!IsValidUtf8(input)) {
    return FailAt(err, 1U, 1U, "invalid_utf8", "spec must be valid UTF-8");
  }

  std::uint32_t line = 1U;
  std::uint32_t col = 1U;
  std::size_t i = 0U;

  auto Emit = [&](TokKind k, std::string txt, std::uint32_t tl, std::uint32_t tc,
                  std::int64_t iv = 0) -> Verdict {
    if (out.size() >= kMaxRfSpecTokens) {
      return FailAt(err, tl, tc, "too_many_tokens", "spec exceeds token limit",
                    Verdict::kResourceExhaustion);
    }
    out.push_back(Token{k, std::move(txt), iv, tl, tc});
    return Verdict::kClean;
  };

  while (i < input.size()) {
    const unsigned char ch = static_cast<unsigned char>(input[i]);
    if (ch == ' ' || ch == '\t') {
      ++i;
      ++col;
      continue;
    }
    if (ch == '\r') {
      ++i;
      if (i < input.size() && input[i] == '\n') {
        ++i;
      }
      if (out.empty() || out.back().kind != TokKind::kNewline) {
        if (const Verdict v = Emit(TokKind::kNewline, "\n", line, col); v != Verdict::kClean) {
          return v;
        }
      }
      ++line;
      col = 1U;
      continue;
    }
    if (ch == '\n') {
      ++i;
      if (out.empty() || out.back().kind != TokKind::kNewline) {
        if (const Verdict v = Emit(TokKind::kNewline, "\n", line, col); v != Verdict::kClean) {
          return v;
        }
      }
      ++line;
      col = 1U;
      continue;
    }
    if (ch < 0x20U) {
      return FailAt(err, line, col, "control_char", "unexpected control character in .rfspec");
    }
    // Comments: '#' or '//'
    if (ch == '#' || (ch == '/' && i + 1U < input.size() && input[i + 1U] == '/')) {
      while (i < input.size() && input[i] != '\n' && input[i] != '\r') {
        ++i;
        ++col;
      }
      continue;
    }

    const std::uint32_t tl = line;
    const std::uint32_t tc = col;

    // Two-character operators
    if (i + 1U < input.size()) {
      const char n = input[i + 1U];
      if (ch == '=' && n == '=') {
        i += 2U;
        col += 2U;
        if (const Verdict v = Emit(TokKind::kEqEq, "==", tl, tc); v != Verdict::kClean) {
          return v;
        }
        continue;
      }
      if (ch == '=' && n == '>') {
        i += 2U;
        col += 2U;
        if (const Verdict v = Emit(TokKind::kFatArrow, "=>", tl, tc); v != Verdict::kClean) {
          return v;
        }
        continue;
      }
      if (ch == '!' && n == '=') {
        i += 2U;
        col += 2U;
        if (const Verdict v = Emit(TokKind::kNeq, "!=", tl, tc); v != Verdict::kClean) {
          return v;
        }
        continue;
      }
      if (ch == '<' && n == '=') {
        i += 2U;
        col += 2U;
        if (const Verdict v = Emit(TokKind::kLe, "<=", tl, tc); v != Verdict::kClean) {
          return v;
        }
        continue;
      }
      if (ch == '>' && n == '=') {
        i += 2U;
        col += 2U;
        if (const Verdict v = Emit(TokKind::kGe, ">=", tl, tc); v != Verdict::kClean) {
          return v;
        }
        continue;
      }
      if (ch == '-' && n == '>') {
        i += 2U;
        col += 2U;
        if (const Verdict v = Emit(TokKind::kArrow, "->", tl, tc); v != Verdict::kClean) {
          return v;
        }
        continue;
      }
      if (ch == '&' && n == '&') {
        i += 2U;
        col += 2U;
        if (const Verdict v = Emit(TokKind::kAndAnd, "&&", tl, tc); v != Verdict::kClean) {
          return v;
        }
        continue;
      }
      if (ch == '|' && n == '|') {
        i += 2U;
        col += 2U;
        if (const Verdict v = Emit(TokKind::kOrOr, "||", tl, tc); v != Verdict::kClean) {
          return v;
        }
        continue;
      }
    }

    // Single-character punctuation/operators
    switch (ch) {
      case ':':
        ++i;
        ++col;
        if (const Verdict v = Emit(TokKind::kColon, ":", tl, tc); v != Verdict::kClean) {
          return v;
        }
        continue;
      case ';':
        ++i;
        ++col;
        if (const Verdict v = Emit(TokKind::kSemicolon, ";", tl, tc); v != Verdict::kClean) {
          return v;
        }
        continue;
      case ',':
        ++i;
        ++col;
        if (const Verdict v = Emit(TokKind::kComma, ",", tl, tc); v != Verdict::kClean) {
          return v;
        }
        continue;
      case '.':
        ++i;
        ++col;
        if (const Verdict v = Emit(TokKind::kDot, ".", tl, tc); v != Verdict::kClean) {
          return v;
        }
        continue;
      case '(':
        ++i;
        ++col;
        if (const Verdict v = Emit(TokKind::kLParen, "(", tl, tc); v != Verdict::kClean) {
          return v;
        }
        continue;
      case ')':
        ++i;
        ++col;
        if (const Verdict v = Emit(TokKind::kRParen, ")", tl, tc); v != Verdict::kClean) {
          return v;
        }
        continue;
      case '+':
        ++i;
        ++col;
        if (const Verdict v = Emit(TokKind::kPlus, "+", tl, tc); v != Verdict::kClean) {
          return v;
        }
        continue;
      case '-':
        ++i;
        ++col;
        if (const Verdict v = Emit(TokKind::kMinus, "-", tl, tc); v != Verdict::kClean) {
          return v;
        }
        continue;
      case '<':
        ++i;
        ++col;
        if (const Verdict v = Emit(TokKind::kLt, "<", tl, tc); v != Verdict::kClean) {
          return v;
        }
        continue;
      case '>':
        ++i;
        ++col;
        if (const Verdict v = Emit(TokKind::kGt, ">", tl, tc); v != Verdict::kClean) {
          return v;
        }
        continue;
      case '!':
        ++i;
        ++col;
        if (const Verdict v = Emit(TokKind::kBang, "!", tl, tc); v != Verdict::kClean) {
          return v;
        }
        continue;
      default:
        break;
    }

    // String literal
    if (ch == '"') {
      ++i;
      ++col;
      std::string s;
      bool closed = false;
      while (i < input.size()) {
        const unsigned char sc = static_cast<unsigned char>(input[i]);
        if (sc == '"') {
          ++i;
          ++col;
          closed = true;
          break;
        }
        if (sc == '\n' || sc == '\r' || sc < 0x20U) {
          return FailAt(err, tl, tc, "unterminated_string", "invalid or unterminated string");
        }
        if (sc == '\\') {
          ++i;
          ++col;
          if (i >= input.size()) {
            return FailAt(err, tl, tc, "unterminated_escape", "unterminated escape in string");
          }
          const char esc = input[i++];
          ++col;
          switch (esc) {
            case '"':
              s.push_back('"');
              break;
            case '\\':
              s.push_back('\\');
              break;
            case 'n':
              s.push_back('\n');
              break;
            case 't':
              s.push_back('\t');
              break;
            default:
              return FailAt(err, line, col, "invalid_escape", "unsupported string escape");
          }
          continue;
        }
        if (s.size() >= 4096U) {
          return FailAt(err, tl, tc, "string_too_long", "string literal exceeds 4096 bytes",
                        Verdict::kResourceExhaustion);
        }
        s.push_back(static_cast<char>(sc));
        ++i;
        ++col;
      }
      if (!closed) {
        return FailAt(err, tl, tc, "unterminated_string", "unterminated string literal");
      }
      if (const Verdict v = Emit(TokKind::kString, std::move(s), tl, tc); v != Verdict::kClean) {
        return v;
      }
      continue;
    }

    // Unsigned decimal integer literal (negation handled in unary parser).
    if (ch >= '0' && ch <= '9') {
      const std::size_t start = i;
      while (i < input.size() && input[i] >= '0' && input[i] <= '9') {
        ++i;
        ++col;
      }
      if (i < input.size() && IsIdentStart(static_cast<unsigned char>(input[i]))) {
        return FailAt(err, tl, tc, "invalid_number", "unexpected identifier suffix after number");
      }
      const std::string_view num_sv = input.substr(start, i - start);
      std::uint64_t uv = 0ULL;
      const auto [ptr, ec] = std::from_chars(num_sv.data(), num_sv.data() + num_sv.size(), uv);
      if (ec != std::errc{} || ptr != num_sv.data() + num_sv.size() ||
          uv > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
        return FailAt(err, tl, tc, "integer_overflow",
                      "integer literal overflows signed 64-bit range");
      }
      if (const Verdict v =
              Emit(TokKind::kInt, std::string(num_sv), tl, tc, static_cast<std::int64_t>(uv));
          v != Verdict::kClean) {
        return v;
      }
      continue;
    }

    // Identifier / keyword
    if (IsIdentStart(ch)) {
      const std::size_t start = i;
      while (i < input.size() && IsIdentChar(static_cast<unsigned char>(input[i]))) {
        ++i;
        ++col;
      }
      if (i - start > 128U) {
        return FailAt(err, tl, tc, "ident_too_long", "identifier exceeds 128 characters",
                      Verdict::kResourceExhaustion);
      }
      if (const Verdict v =
              Emit(TokKind::kIdent, std::string(input.substr(start, i - start)), tl, tc);
          v != Verdict::kClean) {
        return v;
      }
      continue;
    }

    return FailAt(err, tl, tc, "unexpected_char",
                  std::string("unexpected character: '") + static_cast<char>(ch) + "'");
  }

  out_lines = line;
  if (const Verdict v = Emit(TokKind::kEof, "", line, col); v != Verdict::kClean) {
    return v;
  }
  return Verdict::kClean;
}

class Parser {
public:
  Parser(const std::vector<Token>& tokens, const MonitorLimits& limits, Diagnostic& err)
      : tokens_(tokens), limits_(limits), err_(err) {}

  Verdict ParseSpec(MonitorSpec& out, RfSpecParseMetadata* meta) {
    out = MonitorSpec{};
    out.spec_version = kMonitorSpecVersion;
    SkipNewlines();
    if (Peek().kind == TokKind::kIdent && Peek().text == "spec") {
      Next();
      const Token& id = Peek();
      if (id.kind != TokKind::kIdent && id.kind != TokKind::kString) {
        return FailAt(err_, id.line, id.col, "expected_spec_id",
                      "expected spec identifier after 'spec'");
      }
      if (id.text.empty()) {
        return FailAt(err_, id.line, id.col, "empty_spec_id", "spec identifier must not be empty");
      }
      out.spec_id = id.text;
      Next();
      if (Peek().kind == TokKind::kString) {
        out.description = Next().text;
      }
      if (!ExpectStatementEnd()) {
        return Verdict::kMalformedInput;
      }
    } else {
      out.spec_id = "rfspec_default";
    }

    std::unordered_set<std::string> rule_ids;
    while (true) {
      SkipNewlines();
      if (Peek().kind == TokKind::kEof) {
        break;
      }
      if (out.rules.size() >= limits_.max_rules) {
        return FailAt(err_, Peek().line, Peek().col, "too_many_rules",
                      "rule count exceeds limits.max_rules", Verdict::kResourceExhaustion);
      }
      MonitorRule rule;
      RfSpecRuleLocation loc;
      const Verdict rv = ParseRule(rule, loc);
      if (rv != Verdict::kClean) {
        return rv;
      }
      if (!rule_ids.insert(rule.id).second) {
        return FailAt(err_, loc.line, loc.col, "duplicate_rule_id",
                      "duplicate rule id: " + rule.id);
      }
      out.rules.push_back(std::move(rule));
      if (meta != nullptr) {
        meta->rule_locations.push_back(std::move(loc));
      }
      if (!ExpectStatementEnd()) {
        return Verdict::kMalformedInput;
      }
    }
    if (out.rules.empty()) {
      return FailAt(err_, 1U, 1U, "empty_spec", ".rfspec must declare at least one rule");
    }
    return Verdict::kClean;
  }

private:
  const Token& Peek(std::size_t off = 0U) const noexcept {
    const std::size_t idx = std::min(pos_ + off, tokens_.size() - 1U);
    return tokens_[idx];
  }

  const Token& Next() noexcept {
    const Token& tok = Peek();
    if (pos_ + 1U < tokens_.size()) {
      ++pos_;
    }
    return tok;
  }

  void SkipNewlines() noexcept {
    while (Peek().kind == TokKind::kNewline) {
      Next();
    }
  }

  bool MatchKw(std::string_view kw) noexcept {
    if (Peek().kind == TokKind::kIdent && Peek().text == kw) {
      Next();
      return true;
    }
    return false;
  }

  bool MatchKind(TokKind k) noexcept {
    if (Peek().kind == k) {
      Next();
      return true;
    }
    return false;
  }

  bool ExpectStatementEnd() {
    if (Peek().kind == TokKind::kNewline || Peek().kind == TokKind::kSemicolon ||
        Peek().kind == TokKind::kEof) {
      while (Peek().kind == TokKind::kNewline || Peek().kind == TokKind::kSemicolon) {
        Next();
      }
      return true;
    }
    FailAt(err_, Peek().line, Peek().col, "expected_newline",
           "expected end of line or ';' after rule, got '" + Peek().text + "'");
    return false;
  }

  bool ParseScopeIdent(MonitorScope& out) {
    const Token& t = Peek();
    if (t.kind != TokKind::kIdent) {
      FailAt(err_, t.line, t.col, "expected_scope", "expected scope (state|input|output|meta)");
      return false;
    }
    if (t.text == "state") {
      out = MonitorScope::kState;
    } else if (t.text == "input") {
      out = MonitorScope::kInput;
    } else if (t.text == "output") {
      out = MonitorScope::kOutput;
    } else if (t.text == "meta") {
      out = MonitorScope::kMeta;
    } else {
      FailAt(err_, t.line, t.col, "invalid_scope",
             "unknown scope '" + t.text + "' (expected state|input|output|meta)");
      return false;
    }
    Next();
    return true;
  }

  bool ParseRuleId(std::string& out_id) {
    const Token& t = Peek();
    if (t.kind != TokKind::kIdent && t.kind != TokKind::kString) {
      FailAt(err_, t.line, t.col, "expected_rule_id", "expected rule identifier");
      return false;
    }
    if (t.text.empty() || t.text == "__causal_order__") {
      FailAt(err_, t.line, t.col, "invalid_rule_id",
             "rule id must be non-empty and not '__causal_order__'");
      return false;
    }
    out_id = t.text;
    Next();
    return true;
  }

  bool ParseScopedKey(MonitorScope& scope, std::string& key) {
    if (!ParseScopeIdent(scope)) {
      return false;
    }
    if (!MatchKind(TokKind::kDot)) {
      FailAt(err_, Peek().line, Peek().col, "expected_dot",
             "expected '.' between scope and field key");
      return false;
    }
    const Token& kt = Peek();
    if (kt.kind != TokKind::kIdent && kt.kind != TokKind::kString) {
      FailAt(err_, kt.line, kt.col, "expected_key", "expected field key name after '.'");
      return false;
    }
    if (kt.text.empty()) {
      FailAt(err_, kt.line, kt.col, "empty_key", "field key must not be empty");
      return false;
    }
    key = kt.text;
    Next();
    return true;
  }

  void CountExprNode() noexcept {
    ++cur_expr_nodes_;
  }

  Verdict CheckExprBudget(std::uint32_t depth, const Token& tok) {
    if (depth > limits_.max_expr_depth) {
      return FailAt(err_, tok.line, tok.col, "expr_depth_exceeded",
                    "expression nesting exceeds limits.max_expr_depth",
                    Verdict::kResourceExhaustion);
    }
    if (cur_expr_nodes_ >= limits_.max_expr_nodes) {
      return FailAt(err_, tok.line, tok.col, "expr_nodes_exceeded",
                    "expression node count exceeds limits.max_expr_nodes",
                    Verdict::kResourceExhaustion);
    }
    return Verdict::kClean;
  }

  Verdict ParseExprRoot(MonitorExpr& out) {
    cur_expr_nodes_ = 0U;
    return ParseOr(out, 1U);
  }

  Verdict ParseOr(MonitorExpr& out, std::uint32_t depth) {
    if (const Verdict bv = CheckExprBudget(depth, Peek()); bv != Verdict::kClean) {
      return bv;
    }
    Verdict v = ParseAnd(out, depth);
    if (v != Verdict::kClean) {
      return v;
    }
    while (MatchKw("or") || MatchKind(TokKind::kOrOr)) {
      MonitorExpr rhs;
      v = ParseAnd(rhs, depth + 1U);
      if (v != Verdict::kClean) {
        return v;
      }
      if (const Verdict bv = CheckExprBudget(depth, Peek()); bv != Verdict::kClean) {
        return bv;
      }
      MonitorExpr parent;
      parent.op = MonitorExprOp::kOr;
      parent.children.push_back(std::move(out));
      parent.children.push_back(std::move(rhs));
      CountExprNode();
      out = std::move(parent);
    }
    return Verdict::kClean;
  }

  Verdict ParseAnd(MonitorExpr& out, std::uint32_t depth) {
    Verdict v = ParseNot(out, depth);
    if (v != Verdict::kClean) {
      return v;
    }
    while (MatchKw("and") || MatchKind(TokKind::kAndAnd)) {
      MonitorExpr rhs;
      v = ParseNot(rhs, depth + 1U);
      if (v != Verdict::kClean) {
        return v;
      }
      if (const Verdict bv = CheckExprBudget(depth, Peek()); bv != Verdict::kClean) {
        return bv;
      }
      MonitorExpr parent;
      parent.op = MonitorExprOp::kAnd;
      parent.children.push_back(std::move(out));
      parent.children.push_back(std::move(rhs));
      CountExprNode();
      out = std::move(parent);
    }
    return Verdict::kClean;
  }

  Verdict ParseNot(MonitorExpr& out, std::uint32_t depth) {
    if (MatchKw("not") || MatchKind(TokKind::kBang)) {
      if (const Verdict bv = CheckExprBudget(depth + 1U, Peek()); bv != Verdict::kClean) {
        return bv;
      }
      MonitorExpr child;
      const Verdict v = ParseNot(child, depth + 1U);
      if (v != Verdict::kClean) {
        return v;
      }
      out = MonitorExpr{};
      out.op = MonitorExprOp::kNot;
      out.children.push_back(std::move(child));
      CountExprNode();
      return Verdict::kClean;
    }
    return ParseCmp(out, depth);
  }

  Verdict ParseCmp(MonitorExpr& out, std::uint32_t depth) {
    Verdict v = ParseAddSub(out, depth);
    if (v != Verdict::kClean) {
      return v;
    }
    std::optional<MonitorExprOp> cop;
    if (MatchKind(TokKind::kEqEq)) {
      cop = MonitorExprOp::kEq;
    } else if (MatchKind(TokKind::kNeq)) {
      cop = MonitorExprOp::kNe;
    } else if (MatchKind(TokKind::kLt)) {
      cop = MonitorExprOp::kLt;
    } else if (MatchKind(TokKind::kLe)) {
      cop = MonitorExprOp::kLe;
    } else if (MatchKind(TokKind::kGt)) {
      cop = MonitorExprOp::kGt;
    } else if (MatchKind(TokKind::kGe)) {
      cop = MonitorExprOp::kGe;
    }
    if (cop.has_value()) {
      MonitorExpr rhs;
      v = ParseAddSub(rhs, depth + 1U);
      if (v != Verdict::kClean) {
        return v;
      }
      if (const Verdict bv = CheckExprBudget(depth, Peek()); bv != Verdict::kClean) {
        return bv;
      }
      MonitorExpr parent;
      parent.op = *cop;
      parent.children.push_back(std::move(out));
      parent.children.push_back(std::move(rhs));
      CountExprNode();
      out = std::move(parent);
    }
    return Verdict::kClean;
  }

  Verdict ParseAddSub(MonitorExpr& out, std::uint32_t depth) {
    Verdict v = ParseAtom(out, depth);
    if (v != Verdict::kClean) {
      return v;
    }
    for (;;) {
      std::optional<MonitorExprOp> aop;
      if (MatchKind(TokKind::kPlus)) {
        aop = MonitorExprOp::kAdd;
      } else if (MatchKind(TokKind::kMinus)) {
        aop = MonitorExprOp::kSub;
      } else {
        break;
      }
      MonitorExpr rhs;
      v = ParseAtom(rhs, depth + 1U);
      if (v != Verdict::kClean) {
        return v;
      }
      if (const Verdict bv = CheckExprBudget(depth, Peek()); bv != Verdict::kClean) {
        return bv;
      }
      MonitorExpr parent;
      parent.op = *aop;
      parent.children.push_back(std::move(out));
      parent.children.push_back(std::move(rhs));
      CountExprNode();
      out = std::move(parent);
    }
    return Verdict::kClean;
  }

  Verdict ParseAtom(MonitorExpr& out, std::uint32_t depth) {
    const Token& t = Peek();
    if (const Verdict bv = CheckExprBudget(depth, t); bv != Verdict::kClean) {
      return bv;
    }
    if (MatchKind(TokKind::kLParen)) {
      const Verdict v = ParseOr(out, depth + 1U);
      if (v != Verdict::kClean) {
        return v;
      }
      if (!MatchKind(TokKind::kRParen)) {
        return FailAt(err_, Peek().line, Peek().col, "expected_rparen",
                      "expected ')' to close expression");
      }
      return Verdict::kClean;
    }
    if (MatchKind(TokKind::kMinus)) {
      const Token& nt = Peek();
      if (nt.kind != TokKind::kInt) {
        return FailAt(err_, nt.line, nt.col, "expected_int", "expected integer after unary '-'");
      }
      Next();
      out = MonitorExpr{};
      out.op = MonitorExprOp::kIntConst;
      out.int_val = -nt.int_val;
      CountExprNode();
      return Verdict::kClean;
    }
    if (t.kind == TokKind::kInt) {
      Next();
      out = MonitorExpr{};
      out.op = MonitorExprOp::kIntConst;
      out.int_val = t.int_val;
      CountExprNode();
      return Verdict::kClean;
    }
    if (t.kind == TokKind::kString) {
      Next();
      out = MonitorExpr{};
      out.op = MonitorExprOp::kStringConst;
      out.str_val = t.text;
      CountExprNode();
      return Verdict::kClean;
    }
    if (t.kind == TokKind::kIdent) {
      if (t.text == "true" || t.text == "false") {
        Next();
        out = MonitorExpr{};
        out.op = MonitorExprOp::kBoolConst;
        out.bool_val = (t.text == "true");
        CountExprNode();
        return Verdict::kClean;
      }
      if (t.text == "has") {
        Next();
        if (!MatchKind(TokKind::kLParen)) {
          return FailAt(err_, Peek().line, Peek().col, "expected_lparen",
                        "expected '(' after 'has'");
        }
        MonitorScope sc = MonitorScope::kState;
        std::string key;
        if (!ParseScopedKey(sc, key)) {
          return Verdict::kMalformedInput;
        }
        if (!MatchKind(TokKind::kRParen)) {
          return FailAt(err_, Peek().line, Peek().col, "expected_rparen",
                        "expected ')' after has(scope.key)");
        }
        out = MonitorExpr{};
        out.op = MonitorExprOp::kHasKey;
        out.scope = sc;
        out.key = std::move(key);
        CountExprNode();
        return Verdict::kClean;
      }
      MonitorScope sc = MonitorScope::kState;
      std::string key;
      if (!ParseScopedKey(sc, key)) {
        return Verdict::kMalformedInput;
      }
      out = MonitorExpr{};
      out.op = MonitorExprOp::kFieldRef;
      out.scope = sc;
      out.key = std::move(key);
      CountExprNode();
      return Verdict::kClean;
    }
    return FailAt(err_, t.line, t.col, "expected_expr",
                  "unexpected token '" + t.text + "' in expression");
  }

  Verdict ParseRule(MonitorRule& rule, RfSpecRuleLocation& loc) {
    const Token& kw = Peek();
    if (kw.kind != TokKind::kIdent) {
      return FailAt(err_, kw.line, kw.col, "expected_rule_keyword",
                    "expected rule keyword, got '" + kw.text + "'");
    }
    loc.line = kw.line;
    loc.col = kw.col;
    const std::string kind_kw = kw.text;
    Next();

    if (!ParseRuleId(rule.id)) {
      return Verdict::kMalformedInput;
    }
    loc.rule_id = rule.id;

    if (kind_kw == "invariant" || kind_kw == "always") {
      rule.kind =
          (kind_kw == "invariant") ? MonitorRuleKind::kStateInvariant : MonitorRuleKind::kAlways;
      loc.kind = std::string(ToString(rule.kind));
      if (MatchKw("per_actor")) {
        rule.per_actor = true;
      }
      if (!MatchKind(TokKind::kColon)) {
        return FailAt(err_, Peek().line, Peek().col, "expected_colon",
                      "expected ':' before rule expression");
      }
      MonitorExpr ex;
      if (const Verdict v = ParseExprRoot(ex); v != Verdict::kClean) {
        return v;
      }
      rule.expr = std::move(ex);
      return Verdict::kClean;
    }

    if (kind_kw == "contract") {
      rule.kind = MonitorRuleKind::kActionContract;
      loc.kind = "action_contract";
      if (!MatchKw("on")) {
        return FailAt(err_, Peek().line, Peek().col, "expected_on",
                      "expected 'on \"<op>\"' in contract rule");
      }
      const Token& op_tok = Peek();
      if (op_tok.kind != TokKind::kString && op_tok.kind != TokKind::kIdent) {
        return FailAt(err_, op_tok.line, op_tok.col, "expected_op",
                      "expected action name in contract rule");
      }
      if (op_tok.text.empty()) {
        return FailAt(err_, op_tok.line, op_tok.col, "empty_op",
                      "contract action name must not be empty");
      }
      rule.op = op_tok.text;
      Next();
      if (MatchKw("per_actor")) {
        rule.per_actor = true;
      }
      if (!MatchKind(TokKind::kColon)) {
        return FailAt(err_, Peek().line, Peek().col, "expected_colon",
                      "expected ':' before pre/post clauses");
      }
      while (MatchKw("pre") || MatchKw("post")) {
        const bool is_pre = tokens_[pos_ - 1U].text == "pre";
        if (is_pre && rule.pre.has_value()) {
          return FailAt(err_, tokens_[pos_ - 1U].line, tokens_[pos_ - 1U].col,
                        "duplicate_pre_clause", "contract rule allows at most one 'pre' clause");
        }
        if (!is_pre && rule.post.has_value()) {
          return FailAt(err_, tokens_[pos_ - 1U].line, tokens_[pos_ - 1U].col,
                        "duplicate_post_clause", "contract rule allows at most one 'post' clause");
        }
        MonitorExpr ex;
        if (const Verdict v = ParseExprRoot(ex); v != Verdict::kClean) {
          return v;
        }
        if (is_pre) {
          rule.pre = std::move(ex);
        } else {
          rule.post = std::move(ex);
        }
        if (Peek().kind == TokKind::kSemicolon || Peek().kind == TokKind::kComma) {
          const std::size_t save = pos_;
          Next();
          if (Peek().kind == TokKind::kIdent && (Peek().text == "pre" || Peek().text == "post")) {
            continue;
          }
          pos_ = save;
          break;
        }
      }
      if (!rule.pre.has_value() && !rule.post.has_value()) {
        return FailAt(err_, loc.line, loc.col, "empty_contract",
                      "contract rule must specify pre and/or post");
      }
      return Verdict::kClean;
    }

    if (kind_kw == "eventually_within") {
      rule.kind = MonitorRuleKind::kEventuallyWithin;
      loc.kind = "eventually_within";
      const Token& win_tok = Peek();
      if (win_tok.kind != TokKind::kInt || win_tok.int_val <= 0) {
        return FailAt(err_, win_tok.line, win_tok.col, "expected_window_steps",
                      "eventually_within requires a positive integer window");
      }
      rule.window_steps = static_cast<std::uint64_t>(win_tok.int_val);
      Next();
      if (MatchKw("per_actor")) {
        rule.per_actor = true;
      }
      if (!MatchKind(TokKind::kColon)) {
        return FailAt(err_, Peek().line, Peek().col, "expected_colon",
                      "expected ':' before trigger => target");
      }
      MonitorExpr trig, targ;
      if (const Verdict v = ParseExprRoot(trig); v != Verdict::kClean) {
        return v;
      }
      if (!MatchKind(TokKind::kFatArrow) && !MatchKind(TokKind::kArrow)) {
        return FailAt(err_, Peek().line, Peek().col, "expected_arrow",
                      "expected '=>' between trigger and target");
      }
      if (const Verdict v = ParseExprRoot(targ); v != Verdict::kClean) {
        return v;
      }
      rule.trigger = std::move(trig);
      rule.target = std::move(targ);
      return Verdict::kClean;
    }

    if (kind_kw == "precedes") {
      rule.kind = MonitorRuleKind::kPrecedes;
      loc.kind = "precedes";
      for (int k = 0; k < 2; ++k) {
        if (MatchKw("same_step")) {
          rule.allow_same_step = true;
        } else if (MatchKw("per_actor")) {
          rule.per_actor = true;
        }
      }
      if (!MatchKind(TokKind::kColon)) {
        return FailAt(err_, Peek().line, Peek().col, "expected_colon",
                      "expected ':' before trigger -> target");
      }
      MonitorExpr trig, targ;
      if (const Verdict v = ParseExprRoot(trig); v != Verdict::kClean) {
        return v;
      }
      if (!MatchKind(TokKind::kArrow) && !MatchKind(TokKind::kFatArrow)) {
        return FailAt(err_, Peek().line, Peek().col, "expected_arrow",
                      "expected '->' between trigger and target");
      }
      if (const Verdict v = ParseExprRoot(targ); v != Verdict::kClean) {
        return v;
      }
      rule.trigger = std::move(trig);
      rule.target = std::move(targ);
      return Verdict::kClean;
    }

    if (kind_kw == "since") {
      rule.kind = MonitorRuleKind::kSince;
      loc.kind = "since";
      if (MatchKw("per_actor")) {
        rule.per_actor = true;
      }
      if (!MatchKind(TokKind::kColon)) {
        return FailAt(err_, Peek().line, Peek().col, "expected_colon",
                      "expected ':' before p since q");
      }
      MonitorExpr pe, qe;
      if (const Verdict v = ParseExprRoot(pe); v != Verdict::kClean) {
        return v;
      }
      if (!MatchKw("since")) {
        return FailAt(err_, Peek().line, Peek().col, "expected_since",
                      "expected 'since' keyword between expressions");
      }
      if (const Verdict v = ParseExprRoot(qe); v != Verdict::kClean) {
        return v;
      }
      rule.p_expr = std::move(pe);
      rule.q_expr = std::move(qe);
      if (MatchKw("when")) {
        MonitorExpr g;
        if (const Verdict v = ParseExprRoot(g); v != Verdict::kClean) {
          return v;
        }
        rule.assert_when = std::move(g);
      }
      return Verdict::kClean;
    }

    if (kind_kw == "monotonic") {
      rule.kind = MonitorRuleKind::kMonotonic;
      loc.kind = "monotonic";
      for (int k = 0; k < 2; ++k) {
        if (MatchKw("strict")) {
          rule.strict = true;
        } else if (MatchKw("per_actor")) {
          rule.per_actor = true;
        }
      }
      if (!MatchKind(TokKind::kColon)) {
        return FailAt(err_, Peek().line, Peek().col, "expected_colon",
                      "expected ':' before scope.key");
      }
      if (!ParseScopedKey(rule.scope, rule.key)) {
        return Verdict::kMalformedInput;
      }
      return Verdict::kClean;
    }

    if (kind_kw == "conservation") {
      rule.kind = MonitorRuleKind::kConservation;
      loc.kind = "conservation";
      if (!MatchKind(TokKind::kColon)) {
        return FailAt(err_, Peek().line, Peek().col, "expected_colon",
                      "expected ':' before conservation equation");
      }
      MonitorScope first_sc = MonitorScope::kState;
      bool have_scope = false;
      auto ParseSumSide = [&](std::vector<std::string>& keys) -> Verdict {
        do {
          MonitorScope sc = MonitorScope::kState;
          std::string key;
          if (!ParseScopedKey(sc, key)) {
            return Verdict::kMalformedInput;
          }
          if (!have_scope) {
            first_sc = sc;
            have_scope = true;
          } else if (sc != first_sc) {
            return FailAt(err_, Peek().line, Peek().col, "mixed_conservation_scope",
                          "conservation terms must share a single scope");
          }
          keys.push_back(std::move(key));
        } while (MatchKind(TokKind::kPlus));
        return Verdict::kClean;
      };
      if (const Verdict v = ParseSumSide(rule.lhs_keys); v != Verdict::kClean) {
        return v;
      }
      if (!MatchKind(TokKind::kEqEq)) {
        return FailAt(err_, Peek().line, Peek().col, "expected_eqeq",
                      "expected '==' in conservation rule");
      }
      if (const Verdict v = ParseSumSide(rule.rhs_keys); v != Verdict::kClean) {
        return v;
      }
      rule.scope = first_sc;
      if (MatchKind(TokKind::kPlus)) {
        const Token& ct = Peek();
        if (ct.kind != TokKind::kInt) {
          return FailAt(err_, ct.line, ct.col, "expected_int", "expected conservation constant");
        }
        rule.constant = ct.int_val;
        Next();
      } else if (MatchKind(TokKind::kMinus)) {
        const Token& ct = Peek();
        if (ct.kind != TokKind::kInt) {
          return FailAt(err_, ct.line, ct.col, "expected_int", "expected conservation constant");
        }
        rule.constant = -ct.int_val;
        Next();
      }
      if (rule.lhs_keys.size() + rule.rhs_keys.size() > limits_.max_expr_nodes) {
        return FailAt(err_, loc.line, loc.col, "expr_nodes_exceeded",
                      "conservation rule exceeds max_expr_nodes key count",
                      Verdict::kResourceExhaustion);
      }
      if (MatchKw("require_all")) {
        rule.require_all_keys = true;
      }
      return Verdict::kClean;
    }

    if (kind_kw == "fifo") {
      rule.kind = MonitorRuleKind::kFifo;
      loc.kind = "fifo";
      if (!MatchKind(TokKind::kColon)) {
        return FailAt(err_, Peek().line, Peek().col, "expected_colon",
                      "expected ':' before fifo clauses");
      }
      if (!MatchKw("enqueue") || Peek().kind != TokKind::kString) {
        return FailAt(err_, Peek().line, Peek().col, "expected_enqueue",
                      "fifo expects: enqueue \"<op>\" dequeue \"<op>\" key \"<val_key>\"");
      }
      rule.enqueue_op = Next().text;
      if (!MatchKw("dequeue") || Peek().kind != TokKind::kString) {
        return FailAt(err_, Peek().line, Peek().col, "expected_dequeue",
                      "fifo expects dequeue \"<op>\"");
      }
      rule.dequeue_op = Next().text;
      if (!MatchKw("key") || Peek().kind != TokKind::kString) {
        return FailAt(err_, Peek().line, Peek().col, "expected_key", "fifo expects key \"<key>\"");
      }
      rule.value_key = Next().text;
      if (rule.enqueue_op.empty() || rule.dequeue_op.empty() || rule.value_key.empty() ||
          rule.enqueue_op == rule.dequeue_op) {
        return FailAt(err_, loc.line, loc.col, "invalid_rule",
                      "fifo requires distinct non-empty enqueue/dequeue ops and key");
      }
      return Verdict::kClean;
    }

    if (kind_kw == "linearizable") {
      rule.kind = MonitorRuleKind::kLinearizable;
      loc.kind = "linearizable";
      rule.scope = MonitorScope::kInput;
      if (MatchKw("scope")) {
        if (!ParseScopeIdent(rule.scope)) {
          return Verdict::kMalformedInput;
        }
      }
      if (rule.scope != MonitorScope::kInput && rule.scope != MonitorScope::kState) {
        return FailAt(err_, loc.line, loc.col, "invalid_scope",
                      "linearizable scope must be 'input' or 'state'");
      }
      if (!MatchKind(TokKind::kColon)) {
        return FailAt(err_, Peek().line, Peek().col, "expected_colon",
                      "expected ':' before linearizable clauses");
      }
      if (!MatchKw("write") || Peek().kind != TokKind::kString) {
        return FailAt(err_, Peek().line, Peek().col, "expected_write",
                      "linearizable expects write \"<op>\"");
      }
      rule.write_op = Next().text;
      if (!MatchKw("read") || Peek().kind != TokKind::kString) {
        return FailAt(err_, Peek().line, Peek().col, "expected_read",
                      "linearizable expects read \"<op>\"");
      }
      rule.read_op = Next().text;
      if (!MatchKw("key") || Peek().kind != TokKind::kString) {
        return FailAt(err_, Peek().line, Peek().col, "expected_key",
                      "linearizable expects key \"<key>\"");
      }
      rule.key = Next().text;
      if (!MatchKw("value") || Peek().kind != TokKind::kString) {
        return FailAt(err_, Peek().line, Peek().col, "expected_value",
                      "linearizable expects value \"<key>\"");
      }
      rule.value_key = Next().text;
      if (!MatchKw("version") || Peek().kind != TokKind::kString) {
        return FailAt(err_, Peek().line, Peek().col, "expected_version",
                      "linearizable requires version \"<version_key>\"");
      }
      rule.version_key = Next().text;
      if (rule.write_op.empty() || rule.read_op.empty() || rule.key.empty() ||
          rule.version_key.empty() || rule.write_op == rule.read_op) {
        return FailAt(err_, loc.line, loc.col, "invalid_rule",
                      "linearizable requires distinct non-empty write/read ops, key, and version");
      }
      return Verdict::kClean;
    }

    return FailAt(err_, loc.line, loc.col, "unknown_rule_kind",
                  "unknown .rfspec rule keyword '" + kind_kw + "'");
  }

  const std::vector<Token>& tokens_;
  const MonitorLimits& limits_;
  Diagnostic& err_;
  std::size_t pos_ = 0U;
  std::size_t cur_expr_nodes_ = 0U;
};

std::string JsonEsc(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (const char ch_raw : s) {
    const unsigned char ch = static_cast<unsigned char>(ch_raw);
    switch (ch) {
      case '"':
        out += "\\\"";
        break;
      case '\\':
        out += "\\\\";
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
        if (ch < 0x20U) {
          static constexpr char kHex[] = "0123456789abcdef";
          out += "\\u00";
          out.push_back(kHex[(ch >> 4U) & 0x0FU]);
          out.push_back(kHex[ch & 0x0FU]);
        } else {
          out.push_back(static_cast<char>(ch));
        }
    }
  }
  return out;
}

}  // namespace

Verdict ParseRfSpec(std::string_view text, MonitorSpec& out_spec, Diagnostic& error,
                    const MonitorLimits& limits, RfSpecParseMetadata* out_meta) {
  std::vector<Token> tokens;
  std::size_t lines = 0U;
  Verdict v = LexRfSpec(text, limits, tokens, lines, error);
  if (v != Verdict::kClean) {
    return v;
  }
  if (out_meta != nullptr) {
    *out_meta = RfSpecParseMetadata{};
    out_meta->token_count = tokens.size();
    out_meta->line_count = lines;
  }
  MonitorSpec parsed;
  Parser parser(tokens, limits, error);
  v = parser.ParseSpec(parsed, out_meta);
  if (v != Verdict::kClean) {
    return v;
  }
  // Enforce exact MonitorEngine / ValidateMonitorSpec parity so accepted .rfspec always loads.
  MonitorEngine validator;
  MonitorOptions mopts;
  mopts.limits = limits;
  v = validator.Init(parsed, mopts, error);
  if (v != Verdict::kClean) {
    return v;
  }
  out_spec = std::move(parsed);
  return Verdict::kClean;
}

bool HasRfSpecExtension(std::string_view path_utf8) noexcept {
  static constexpr std::string_view kExt = ".rfspec";
  if (path_utf8.size() < kExt.size()) {
    return false;
  }
  const std::string_view tail = path_utf8.substr(path_utf8.size() - kExt.size());
  for (std::size_t i = 0U; i < kExt.size(); ++i) {
    const unsigned char a = static_cast<unsigned char>(tail[i]);
    const unsigned char b = static_cast<unsigned char>(kExt[i]);
    if (std::tolower(a) != b) {
      return false;
    }
  }
  return true;
}

Verdict ParseMonitorSpecAuto(std::string_view text, std::string_view path_hint_utf8,
                             MonitorSpec& out_spec, Diagnostic& error, const MonitorLimits& limits,
                             RfSpecParseMetadata* out_meta) {
  if (HasRfSpecExtension(path_hint_utf8)) {
    return ParseRfSpec(text, out_spec, error, limits, out_meta);
  }
  std::size_t i = 0U;
  while (i < text.size() &&
         (text[i] == ' ' || text[i] == '\t' || text[i] == '\n' || text[i] == '\r')) {
    ++i;
  }
  if (i < text.size() && text[i] == '{') {
    if (out_meta != nullptr) {
      *out_meta = RfSpecParseMetadata{};
    }
    return ParseMonitorSpecJson(text, out_spec, error, limits);
  }
  return ParseRfSpec(text, out_spec, error, limits, out_meta);
}

std::string SerializeRfSpecSummaryJson(const MonitorSpec& spec, const Digest256& spec_hash,
                                       const RfSpecParseMetadata* meta) {
  std::ostringstream os;
  os << "{\"spec_id\":\"" << JsonEsc(spec.spec_id) << "\",\"spec_version\":" << spec.spec_version
     << ",\"spec_hash\":\"" << DigestToHex(spec_hash) << "\",\"description\":\""
     << JsonEsc(spec.description) << "\",\"rule_count\":" << spec.rules.size() << ",\"rules\":[";
  for (std::size_t i = 0U; i < spec.rules.size(); ++i) {
    if (i > 0U) {
      os << ',';
    }
    const auto& r = spec.rules[i];
    std::uint32_t ln = 0U;
    std::uint32_t col = 0U;
    if (meta != nullptr && i < meta->rule_locations.size()) {
      ln = meta->rule_locations[i].line;
      col = meta->rule_locations[i].col;
    }
    os << "{\"id\":\"" << JsonEsc(r.id) << "\",\"kind\":\"" << ToString(r.kind)
       << "\",\"per_actor\":" << (r.per_actor ? "true" : "false") << ",\"line\":" << ln
       << ",\"col\":" << col << '}';
  }
  os << "]}";
  return os.str();
}

}  // namespace replayfold
