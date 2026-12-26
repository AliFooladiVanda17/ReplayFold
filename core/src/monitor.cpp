#include "replayfold/monitor.hpp"

#include "json_strict.hpp"
#include "replayfold/cpg_format.hpp"
#include "replayfold/fold.hpp"
#include "replayfold/merkle.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <initializer_list>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

namespace replayfold {
namespace {

Verdict SetErr(Verdict v, Diagnostic& error, std::string code, std::string msg,
               EventId event_id = 0ULL) {
  error.code = std::move(code);
  error.message = std::move(msg);
  error.line = 0U;
  error.col = 0U;
  error.event_id = event_id;
  return v;
}

bool CheckedAddI64(std::int64_t a, std::int64_t b, std::int64_t& out) noexcept {
  if (b > 0 && a > std::numeric_limits<std::int64_t>::max() - b) {
    return false;
  }
  if (b < 0 && a < std::numeric_limits<std::int64_t>::min() - b) {
    return false;
  }
  out = a + b;
  return true;
}

bool CheckedSubI64(std::int64_t a, std::int64_t b, std::int64_t& out) noexcept {
  if (b < 0 && a > std::numeric_limits<std::int64_t>::max() + b) {
    return false;
  }
  if (b > 0 && a < std::numeric_limits<std::int64_t>::min() + b) {
    return false;
  }
  out = a - b;
  return true;
}

using ScalarVal = std::variant<std::int64_t, bool, std::string>;
using FieldMap = std::map<std::string, ScalarVal>;

std::optional<MonitorScope> ParseScope(std::string_view s) noexcept {
  if (s == "state") {
    return MonitorScope::kState;
  }
  if (s == "input") {
    return MonitorScope::kInput;
  }
  if (s == "output") {
    return MonitorScope::kOutput;
  }
  if (s == "meta") {
    return MonitorScope::kMeta;
  }
  return std::nullopt;
}

std::optional<MonitorRuleKind> ParseRuleKind(std::string_view s) noexcept {
  if (s == "state_invariant") {
    return MonitorRuleKind::kStateInvariant;
  }
  if (s == "action_contract") {
    return MonitorRuleKind::kActionContract;
  }
  if (s == "always") {
    return MonitorRuleKind::kAlways;
  }
  if (s == "eventually_within") {
    return MonitorRuleKind::kEventuallyWithin;
  }
  if (s == "since") {
    return MonitorRuleKind::kSince;
  }
  if (s == "precedes") {
    return MonitorRuleKind::kPrecedes;
  }
  if (s == "monotonic") {
    return MonitorRuleKind::kMonotonic;
  }
  if (s == "conservation") {
    return MonitorRuleKind::kConservation;
  }
  if (s == "fifo") {
    return MonitorRuleKind::kFifo;
  }
  if (s == "linearizable") {
    return MonitorRuleKind::kLinearizable;
  }
  return std::nullopt;
}

std::optional<MonitorExprOp> ParseExprOp(std::string_view s) noexcept {
  if (s == "field") {
    return MonitorExprOp::kFieldRef;
  }
  if (s == "int") {
    return MonitorExprOp::kIntConst;
  }
  if (s == "bool") {
    return MonitorExprOp::kBoolConst;
  }
  if (s == "string") {
    return MonitorExprOp::kStringConst;
  }
  if (s == "has_key") {
    return MonitorExprOp::kHasKey;
  }
  if (s == "not") {
    return MonitorExprOp::kNot;
  }
  if (s == "and") {
    return MonitorExprOp::kAnd;
  }
  if (s == "or") {
    return MonitorExprOp::kOr;
  }
  if (s == "eq") {
    return MonitorExprOp::kEq;
  }
  if (s == "ne") {
    return MonitorExprOp::kNe;
  }
  if (s == "lt") {
    return MonitorExprOp::kLt;
  }
  if (s == "le") {
    return MonitorExprOp::kLe;
  }
  if (s == "gt") {
    return MonitorExprOp::kGt;
  }
  if (s == "ge") {
    return MonitorExprOp::kGe;
  }
  if (s == "add") {
    return MonitorExprOp::kAdd;
  }
  if (s == "sub") {
    return MonitorExprOp::kSub;
  }
  return std::nullopt;
}

std::string_view ExprOpToString(MonitorExprOp op) noexcept {
  switch (op) {
    case MonitorExprOp::kFieldRef:
      return "field";
    case MonitorExprOp::kIntConst:
      return "int";
    case MonitorExprOp::kBoolConst:
      return "bool";
    case MonitorExprOp::kStringConst:
      return "string";
    case MonitorExprOp::kHasKey:
      return "has_key";
    case MonitorExprOp::kNot:
      return "not";
    case MonitorExprOp::kAnd:
      return "and";
    case MonitorExprOp::kOr:
      return "or";
    case MonitorExprOp::kEq:
      return "eq";
    case MonitorExprOp::kNe:
      return "ne";
    case MonitorExprOp::kLt:
      return "lt";
    case MonitorExprOp::kLe:
      return "le";
    case MonitorExprOp::kGt:
      return "gt";
    case MonitorExprOp::kGe:
      return "ge";
    case MonitorExprOp::kAdd:
      return "add";
    case MonitorExprOp::kSub:
      return "sub";
  }
  return "unknown";
}

bool RejectUnknownKeys(const JsonValue& obj, std::initializer_list<std::string_view> allowed,
                       std::string_view ctx, Diagnostic& error) {
  for (const auto& [k, v] : obj.AsObject()) {
    (void)v;
    bool ok = false;
    for (const std::string_view a : allowed) {
      if (k == a) {
        ok = true;
        break;
      }
    }
    if (!ok) {
      SetErr(Verdict::kMalformedInput, error, "unknown_spec_key",
             "unknown key '" + k + "' in " + std::string(ctx));
      return false;
    }
  }
  return true;
}

bool ValidateAndParseExprJson(const JsonValue& jv, MonitorExpr& out, const MonitorLimits& limits,
                              std::size_t depth, std::size_t& node_count, Diagnostic& error) {
  if (depth > limits.max_expr_depth) {
    SetErr(Verdict::kMalformedInput, error, "expr_depth_exceeded",
           "monitor expression exceeds max_expr_depth");
    return false;
  }
  if (++node_count > limits.max_expr_nodes) {
    SetErr(Verdict::kMalformedInput, error, "expr_nodes_exceeded",
           "monitor expression exceeds max_expr_nodes");
    return false;
  }
  if (!jv.IsObject()) {
    SetErr(Verdict::kMalformedInput, error, "invalid_expr", "monitor expression must be an object");
    return false;
  }
  const JsonValue* op_v = jv.Find("op");
  if (op_v == nullptr || !op_v->IsString()) {
    SetErr(Verdict::kMalformedInput, error, "invalid_expr",
           "monitor expression requires string op");
    return false;
  }
  const auto op_opt = ParseExprOp(op_v->AsString());
  if (!op_opt.has_value()) {
    SetErr(Verdict::kMalformedInput, error, "invalid_expr_op",
           "unknown monitor expression op: " + op_v->AsString());
    return false;
  }
  out = MonitorExpr{};
  out.op = *op_opt;

  switch (out.op) {
    case MonitorExprOp::kFieldRef:
    case MonitorExprOp::kHasKey: {
      if (!RejectUnknownKeys(jv, {"op", "key", "scope"}, "monitor expression", error)) {
        return false;
      }
      const JsonValue* key_v = jv.Find("key");
      if (key_v == nullptr || !key_v->IsString() || key_v->AsString().empty()) {
        SetErr(Verdict::kMalformedInput, error, "invalid_expr",
               "field/has_key requires non-empty string key");
        return false;
      }
      out.key = key_v->AsString();
      if (const JsonValue* sc_v = jv.Find("scope"); sc_v != nullptr) {
        if (!sc_v->IsString()) {
          SetErr(Verdict::kMalformedInput, error, "invalid_expr", "scope must be string");
          return false;
        }
        const auto sc = ParseScope(sc_v->AsString());
        if (!sc.has_value()) {
          SetErr(Verdict::kMalformedInput, error, "invalid_scope",
                 "unknown monitor scope: " + sc_v->AsString());
          return false;
        }
        out.scope = *sc;
      }
      return true;
    }
    case MonitorExprOp::kIntConst: {
      if (!RejectUnknownKeys(jv, {"op", "value"}, "int expression", error)) {
        return false;
      }
      const JsonValue* v = jv.Find("value");
      if (v == nullptr || !v->IsNumber() || !v->AsNumber().is_integer ||
          !v->AsNumber().int_val.has_value()) {
        SetErr(Verdict::kMalformedInput, error, "invalid_expr",
               "int const requires signed 64-bit integer value");
        return false;
      }
      out.int_val = *v->AsNumber().int_val;
      return true;
    }
    case MonitorExprOp::kBoolConst: {
      if (!RejectUnknownKeys(jv, {"op", "value"}, "bool expression", error)) {
        return false;
      }
      const JsonValue* v = jv.Find("value");
      if (v == nullptr || !v->IsBool()) {
        SetErr(Verdict::kMalformedInput, error, "invalid_expr", "bool const requires bool value");
        return false;
      }
      out.bool_val = v->AsBool();
      return true;
    }
    case MonitorExprOp::kStringConst: {
      if (!RejectUnknownKeys(jv, {"op", "value"}, "string expression", error)) {
        return false;
      }
      const JsonValue* v = jv.Find("value");
      if (v == nullptr || !v->IsString()) {
        SetErr(Verdict::kMalformedInput, error, "invalid_expr",
               "string const requires string value");
        return false;
      }
      out.str_val = v->AsString();
      return true;
    }
    case MonitorExprOp::kNot: {
      if (!RejectUnknownKeys(jv, {"op", "args"}, "not expression", error)) {
        return false;
      }
      const JsonValue* args_v = jv.Find("args");
      if (args_v == nullptr || !args_v->IsArray() || args_v->AsArray().size() != 1U) {
        SetErr(Verdict::kMalformedInput, error, "invalid_expr",
               "not requires args array of length 1");
        return false;
      }
      out.children.resize(1U);
      return ValidateAndParseExprJson(args_v->AsArray()[0], out.children[0], limits, depth + 1U,
                                      node_count, error);
    }
    case MonitorExprOp::kAnd:
    case MonitorExprOp::kOr: {
      if (!RejectUnknownKeys(jv, {"op", "args"}, "logical expression", error)) {
        return false;
      }
      const JsonValue* args_v = jv.Find("args");
      if (args_v == nullptr || !args_v->IsArray() || args_v->AsArray().empty()) {
        SetErr(Verdict::kMalformedInput, error, "invalid_expr",
               "and/or requires non-empty args array");
        return false;
      }
      out.children.resize(args_v->AsArray().size());
      for (std::size_t i = 0U; i < args_v->AsArray().size(); ++i) {
        if (!ValidateAndParseExprJson(args_v->AsArray()[i], out.children[i], limits, depth + 1U,
                                      node_count, error)) {
          return false;
        }
      }
      return true;
    }
    case MonitorExprOp::kEq:
    case MonitorExprOp::kNe:
    case MonitorExprOp::kLt:
    case MonitorExprOp::kLe:
    case MonitorExprOp::kGt:
    case MonitorExprOp::kGe:
    case MonitorExprOp::kAdd:
    case MonitorExprOp::kSub: {
      if (!RejectUnknownKeys(jv, {"op", "args"}, "binary expression", error)) {
        return false;
      }
      const JsonValue* args_v = jv.Find("args");
      if (args_v == nullptr || !args_v->IsArray() || args_v->AsArray().size() != 2U) {
        SetErr(Verdict::kMalformedInput, error, "invalid_expr",
               "binary op requires args array of length 2");
        return false;
      }
      out.children.resize(2U);
      return ValidateAndParseExprJson(args_v->AsArray()[0], out.children[0], limits, depth + 1U,
                                      node_count, error) &&
             ValidateAndParseExprJson(args_v->AsArray()[1], out.children[1], limits, depth + 1U,
                                      node_count, error);
    }
  }
  return false;
}

bool ValidateExprTree(const MonitorExpr& expr, const MonitorLimits& limits, std::size_t depth,
                      std::size_t& node_count, Diagnostic& error) {
  if (depth > limits.max_expr_depth) {
    SetErr(Verdict::kMalformedInput, error, "expr_depth_exceeded",
           "monitor expression exceeds max_expr_depth");
    return false;
  }
  if (++node_count > limits.max_expr_nodes) {
    SetErr(Verdict::kMalformedInput, error, "expr_nodes_exceeded",
           "monitor expression exceeds max_expr_nodes");
    return false;
  }
  switch (expr.op) {
    case MonitorExprOp::kFieldRef:
    case MonitorExprOp::kHasKey:
      if (expr.key.empty()) {
        SetErr(Verdict::kMalformedInput, error, "invalid_expr", "field/has_key requires key");
        return false;
      }
      return expr.children.empty();
    case MonitorExprOp::kIntConst:
    case MonitorExprOp::kBoolConst:
    case MonitorExprOp::kStringConst:
      return expr.children.empty();
    case MonitorExprOp::kNot:
      return expr.children.size() == 1U &&
             ValidateExprTree(expr.children[0], limits, depth + 1U, node_count, error);
    case MonitorExprOp::kAnd:
    case MonitorExprOp::kOr:
      if (expr.children.empty()) {
        SetErr(Verdict::kMalformedInput, error, "invalid_expr", "and/or requires >= 1 child");
        return false;
      }
      for (const MonitorExpr& c : expr.children) {
        if (!ValidateExprTree(c, limits, depth + 1U, node_count, error)) {
          return false;
        }
      }
      return true;
    case MonitorExprOp::kEq:
    case MonitorExprOp::kNe:
    case MonitorExprOp::kLt:
    case MonitorExprOp::kLe:
    case MonitorExprOp::kGt:
    case MonitorExprOp::kGe:
    case MonitorExprOp::kAdd:
    case MonitorExprOp::kSub:
      return expr.children.size() == 2U &&
             ValidateExprTree(expr.children[0], limits, depth + 1U, node_count, error) &&
             ValidateExprTree(expr.children[1], limits, depth + 1U, node_count, error);
  }
  return false;
}

bool ValidateMonitorSpec(const MonitorSpec& spec, const MonitorLimits& limits, Diagnostic& error) {
  if (spec.spec_version != kMonitorSpecVersion) {
    SetErr(Verdict::kMalformedInput, error, "unsupported_spec_version",
           "monitor spec_version must be 1");
    return false;
  }
  if (spec.spec_id.empty()) {
    SetErr(Verdict::kMalformedInput, error, "invalid_spec", "spec_id must be non-empty");
    return false;
  }
  if (spec.rules.size() > limits.max_rules) {
    SetErr(Verdict::kResourceExhaustion, error, "max_rules_exceeded",
           "monitor spec exceeds limits.max_rules");
    return false;
  }
  std::unordered_set<std::string> seen_ids;
  for (const MonitorRule& r : spec.rules) {
    if (static_cast<std::uint8_t>(r.kind) > 9U || static_cast<std::uint8_t>(r.scope) > 3U) {
      SetErr(Verdict::kMalformedInput, error, "invalid_rule",
             "rule kind or scope enum value is out of range");
      return false;
    }
    if (r.id.empty() || r.id == "__causal_order__" || !seen_ids.insert(r.id).second) {
      SetErr(Verdict::kMalformedInput, error, "invalid_rule_id",
             "rule id must be non-empty, unique, and not '__causal_order__'");
      return false;
    }
    auto check_opt_expr = [&](const std::optional<MonitorExpr>& oe, bool required,
                              std::string_view name) -> bool {
      if (!oe.has_value()) {
        if (required) {
          SetErr(Verdict::kMalformedInput, error, "missing_rule_expr",
                 "rule '" + r.id + "' requires " + std::string(name));
          return false;
        }
        return true;
      }
      std::size_t nodes = 0U;
      return ValidateExprTree(*oe, limits, 0U, nodes, error);
    };
    switch (r.kind) {
      case MonitorRuleKind::kStateInvariant:
      case MonitorRuleKind::kAlways:
        if (!check_opt_expr(r.expr, true, "expr")) {
          return false;
        }
        break;
      case MonitorRuleKind::kActionContract:
        if (r.op.empty()) {
          SetErr(Verdict::kMalformedInput, error, "invalid_rule",
                 "action_contract requires non-empty op");
          return false;
        }
        if (!r.pre.has_value() && !r.post.has_value()) {
          SetErr(Verdict::kMalformedInput, error, "invalid_rule",
                 "action_contract requires pre and/or post");
          return false;
        }
        if (!check_opt_expr(r.pre, false, "pre") || !check_opt_expr(r.post, false, "post")) {
          return false;
        }
        break;
      case MonitorRuleKind::kEventuallyWithin:
        if (!check_opt_expr(r.trigger, true, "trigger") ||
            !check_opt_expr(r.target, true, "target")) {
          return false;
        }
        break;
      case MonitorRuleKind::kSince:
        if (!check_opt_expr(r.p_expr, true, "p_expr") ||
            !check_opt_expr(r.q_expr, true, "q_expr") ||
            !check_opt_expr(r.assert_when, false, "assert_when")) {
          return false;
        }
        break;
      case MonitorRuleKind::kPrecedes:
        if (!check_opt_expr(r.trigger, true, "trigger") ||
            !check_opt_expr(r.target, true, "target")) {
          return false;
        }
        break;
      case MonitorRuleKind::kMonotonic:
        if (r.key.empty()) {
          SetErr(Verdict::kMalformedInput, error, "invalid_rule",
                 "monotonic rule requires non-empty key");
          return false;
        }
        break;
      case MonitorRuleKind::kConservation:
        if (r.lhs_keys.empty() && r.rhs_keys.empty()) {
          SetErr(Verdict::kMalformedInput, error, "invalid_rule",
                 "conservation rule requires lhs_keys or rhs_keys");
          return false;
        }
        if (r.lhs_keys.size() + r.rhs_keys.size() > limits.max_expr_nodes) {
          SetErr(Verdict::kMalformedInput, error, "invalid_rule",
                 "conservation rule exceeds max_expr_nodes key count");
          return false;
        }
        break;
      case MonitorRuleKind::kFifo:
        if (r.per_actor) {
          SetErr(Verdict::kMalformedInput, error, "invalid_rule",
                 "fifo rule does not support per_actor=true");
          return false;
        }
        if (r.enqueue_op.empty() || r.dequeue_op.empty() || r.value_key.empty() ||
            r.enqueue_op == r.dequeue_op) {
          SetErr(Verdict::kMalformedInput, error, "invalid_rule",
                 "fifo rule requires distinct enqueue_op/dequeue_op and value_key");
          return false;
        }
        break;
      case MonitorRuleKind::kLinearizable:
        if (r.per_actor) {
          SetErr(Verdict::kMalformedInput, error, "invalid_rule",
                 "linearizable rule does not support per_actor=true");
          return false;
        }
        if (r.scope != MonitorScope::kInput && r.scope != MonitorScope::kState) {
          SetErr(Verdict::kMalformedInput, error, "invalid_scope",
                 "linearizable rule scope must be 'input' (I/O mode) or 'state'");
          return false;
        }
        if (r.write_op.empty() || r.read_op.empty() || r.key.empty() || r.version_key.empty() ||
            r.write_op == r.read_op) {
          SetErr(Verdict::kMalformedInput, error, "invalid_rule",
                 "linearizable rule requires distinct write_op/read_op, key, and version_key");
          return false;
        }
        break;
    }
  }
  return true;
}

void SerializeExprJson(const MonitorExpr& expr, std::string& out) {
  out += "{\"op\":\"";
  out += ExprOpToString(expr.op);
  out += '"';
  switch (expr.op) {
    case MonitorExprOp::kFieldRef:
    case MonitorExprOp::kHasKey:
      out += ",\"scope\":\"";
      out += ToString(expr.scope);
      out += "\",\"key\":\"";
      out += JsonEscapeString(expr.key);
      out += '"';
      break;
    case MonitorExprOp::kIntConst:
      out += ",\"value\":";
      out += Int64ToDecimal(expr.int_val);
      break;
    case MonitorExprOp::kBoolConst:
      out += ",\"value\":";
      out += (expr.bool_val ? "true" : "false");
      break;
    case MonitorExprOp::kStringConst:
      out += ",\"value\":\"";
      out += JsonEscapeString(expr.str_val);
      out += '"';
      break;
    default:
      out += ",\"args\":[";
      for (std::size_t i = 0U; i < expr.children.size(); ++i) {
        if (i > 0U) {
          out += ',';
        }
        SerializeExprJson(expr.children[i], out);
      }
      out += ']';
      break;
  }
  out += '}';
}

void SerializeStringArray(const std::vector<std::string>& items, std::string& out) {
  out += '[';
  for (std::size_t i = 0U; i < items.size(); ++i) {
    if (i > 0U) {
      out += ',';
    }
    out += '"';
    out += JsonEscapeString(items[i]);
    out += '"';
  }
  out += ']';
}

enum class TriKind : std::uint8_t {
  kUnknown = 0U,
  kBool = 1U,
  kInt = 2U,
  kString = 3U,
};

struct EvalValue {
  TriKind kind = TriKind::kUnknown;
  bool b = false;
  std::int64_t i = 0;
  std::string s;
};

struct DecodedEventScopes {
  bool is_gap = false;
  bool has_state = false;
  bool has_input = false;
  bool has_output = false;
  bool state_tainted = false;
  bool input_tainted = false;
  bool output_tainted = false;
  FieldMap state;
  FieldMap input;
  FieldMap output;
  FieldMap meta;
};

Verdict DecodePayloadObject(std::span<const std::uint8_t> bytes, const MonitorLimits& limits,
                            bool& out_present, FieldMap& out_map, Diagnostic& error) {
  out_present = false;
  out_map.clear();
  if (bytes.empty()) {
    return Verdict::kClean;
  }
  if (bytes.size() > limits.max_json_payload_bytes) {
    return SetErr(Verdict::kResourceExhaustion, error, "payload_too_large",
                  "event JSON payload exceeds max_json_payload_bytes");
  }
  const std::string_view sv(reinterpret_cast<const char*>(bytes.data()), bytes.size());
  Limits jlim;
  jlim.max_file_bytes = limits.max_json_payload_bytes;
  jlim.max_line_bytes = limits.max_json_payload_bytes;
  jlim.max_nesting_depth = 8U;
  jlim.max_object_keys = 128U;
  jlim.max_string_bytes = 4096U;
  const JsonParseResult pr = ParseStrictJson(sv, jlim);
  if (pr.verdict == Verdict::kResourceExhaustion) {
    return SetErr(
        Verdict::kResourceExhaustion, error, "payload_limit_exceeded",
        pr.error.message.empty() ? "event JSON payload exceeds parser limits" : pr.error.message);
  }
  if (pr.verdict != Verdict::kClean || !pr.value.has_value() || !pr.value->IsObject()) {
    return SetErr(
        Verdict::kMalformedInput, error, "invalid_event_json",
        pr.error.message.empty() ? "event payload must be a strict JSON object" : pr.error.message);
  }
  out_present = true;
  for (const auto& [k, v] : pr.value->AsObject()) {
    if (v.IsBool()) {
      out_map.emplace(k, v.AsBool());
    } else if (v.IsString()) {
      out_map.emplace(k, v.AsString());
    } else if (v.IsNumber() && v.AsNumber().is_integer && v.AsNumber().int_val.has_value()) {
      out_map.emplace(k, *v.AsNumber().int_val);
    } else {
      return SetErr(Verdict::kMalformedInput, error, "unsupported_event_json_value",
                    "monitor payload field '" + k + "' must be int64, bool, or string");
    }
  }
  return Verdict::kClean;
}

Verdict DecodeEventScopes(const CpgEvent& ev, const MonitorLimits& limits, DecodedEventScopes& out,
                          Diagnostic& error) {
  out = DecodedEventScopes{};
  out.is_gap = (ev.kind == CpgEventKind::kDiscontinuityGap || ev.gap.has_value());
  out.state_tainted = (ev.event_flags & kCpgFlagSnapshotTruncated) != 0U;
  out.input_tainted = (ev.event_flags & kCpgFlagInputTruncated) != 0U;
  out.output_tainted = (ev.event_flags & kCpgFlagOutputTruncated) != 0U;

  if (!out.state_tainted && !ev.state_snapshot_bytes.empty()) {
    const Verdict v =
        DecodePayloadObject(ev.state_snapshot_bytes, limits, out.has_state, out.state, error);
    if (v != Verdict::kClean) {
      return v;
    }
  }
  if (!out.input_tainted && !ev.input_bytes.empty()) {
    const Verdict v = DecodePayloadObject(ev.input_bytes, limits, out.has_input, out.input, error);
    if (v != Verdict::kClean) {
      return v;
    }
  }
  if (!out.output_tainted && !ev.output_bytes.empty()) {
    const Verdict v =
        DecodePayloadObject(ev.output_bytes, limits, out.has_output, out.output, error);
    if (v != Verdict::kClean) {
      return v;
    }
  }

  out.meta.emplace("op", ev.op_descriptor);
  out.meta.emplace("kind", std::string(ToString(ev.kind)));
  out.meta.emplace("has_gap", out.is_gap);
  if (ev.event_id <= static_cast<EventId>(std::numeric_limits<std::int64_t>::max())) {
    out.meta.emplace("event_id", static_cast<std::int64_t>(ev.event_id));
  }
  if (ev.actor_id <= static_cast<ActorId>(std::numeric_limits<std::int64_t>::max())) {
    out.meta.emplace("actor_id", static_cast<std::int64_t>(ev.actor_id));
  }
  if (ev.seq_in_actor <= static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
    out.meta.emplace("seq_in_actor", static_cast<std::int64_t>(ev.seq_in_actor));
  }
  return Verdict::kClean;
}

const FieldMap* SelectScope(const DecodedEventScopes& scopes, const FieldMap* prev_state,
                            MonitorScope sc, bool use_prev_for_state, bool& out_tainted) noexcept {
  out_tainted = false;
  switch (sc) {
    case MonitorScope::kState:
      if (use_prev_for_state) {
        return prev_state;
      }
      out_tainted = scopes.state_tainted;
      return scopes.has_state ? &scopes.state : nullptr;
    case MonitorScope::kInput:
      out_tainted = scopes.input_tainted;
      return scopes.has_input ? &scopes.input : nullptr;
    case MonitorScope::kOutput:
      out_tainted = scopes.output_tainted;
      return scopes.has_output ? &scopes.output : nullptr;
    case MonitorScope::kMeta:
      return &scopes.meta;
  }
  return nullptr;
}

EvalValue ScalarToEval(const ScalarVal& sv) {
  EvalValue ev;
  if (std::holds_alternative<bool>(sv)) {
    ev.kind = TriKind::kBool;
    ev.b = std::get<bool>(sv);
  } else if (std::holds_alternative<std::int64_t>(sv)) {
    ev.kind = TriKind::kInt;
    ev.i = std::get<std::int64_t>(sv);
  } else {
    ev.kind = TriKind::kString;
    ev.s = std::get<std::string>(sv);
  }
  return ev;
}

// Strict bounded Kleene 3-valued expression evaluator (checked int64 arithmetic).
bool EvalExprNode(const MonitorExpr& expr, const DecodedEventScopes& scopes,
                  const FieldMap* prev_state, bool use_prev_for_state, EvalValue& out,
                  Diagnostic& error) {
  out = EvalValue{};
  switch (expr.op) {
    case MonitorExprOp::kIntConst:
      out.kind = TriKind::kInt;
      out.i = expr.int_val;
      return true;
    case MonitorExprOp::kBoolConst:
      out.kind = TriKind::kBool;
      out.b = expr.bool_val;
      return true;
    case MonitorExprOp::kStringConst:
      out.kind = TriKind::kString;
      out.s = expr.str_val;
      return true;
    case MonitorExprOp::kFieldRef: {
      bool tainted = false;
      const FieldMap* map =
          SelectScope(scopes, prev_state, expr.scope, use_prev_for_state, tainted);
      if (tainted || map == nullptr) {
        return true;  // kUnknown
      }
      const auto it = map->find(expr.key);
      if (it == map->end()) {
        return true;  // kUnknown
      }
      out = ScalarToEval(it->second);
      return true;
    }
    case MonitorExprOp::kHasKey: {
      bool tainted = false;
      const FieldMap* map =
          SelectScope(scopes, prev_state, expr.scope, use_prev_for_state, tainted);
      if (tainted || map == nullptr) {
        return true;  // kUnknown
      }
      out.kind = TriKind::kBool;
      out.b = (map->find(expr.key) != map->end());
      return true;
    }
    case MonitorExprOp::kNot: {
      EvalValue c;
      if (!EvalExprNode(expr.children[0], scopes, prev_state, use_prev_for_state, c, error)) {
        return false;
      }
      if (c.kind == TriKind::kBool) {
        out.kind = TriKind::kBool;
        out.b = !c.b;
      }
      return true;
    }
    case MonitorExprOp::kAnd: {
      bool any_unknown = false;
      for (const MonitorExpr& ch : expr.children) {
        EvalValue c;
        if (!EvalExprNode(ch, scopes, prev_state, use_prev_for_state, c, error)) {
          return false;
        }
        if (c.kind == TriKind::kBool && !c.b) {
          out.kind = TriKind::kBool;
          out.b = false;
          return true;
        }
        if (c.kind != TriKind::kBool) {
          any_unknown = true;
        }
      }
      if (!any_unknown) {
        out.kind = TriKind::kBool;
        out.b = true;
      }
      return true;
    }
    case MonitorExprOp::kOr: {
      bool any_unknown = false;
      for (const MonitorExpr& ch : expr.children) {
        EvalValue c;
        if (!EvalExprNode(ch, scopes, prev_state, use_prev_for_state, c, error)) {
          return false;
        }
        if (c.kind == TriKind::kBool && c.b) {
          out.kind = TriKind::kBool;
          out.b = true;
          return true;
        }
        if (c.kind != TriKind::kBool) {
          any_unknown = true;
        }
      }
      if (!any_unknown) {
        out.kind = TriKind::kBool;
        out.b = false;
      }
      return true;
    }
    case MonitorExprOp::kEq:
    case MonitorExprOp::kNe: {
      EvalValue a;
      EvalValue b;
      if (!EvalExprNode(expr.children[0], scopes, prev_state, use_prev_for_state, a, error) ||
          !EvalExprNode(expr.children[1], scopes, prev_state, use_prev_for_state, b, error)) {
        return false;
      }
      if (a.kind == TriKind::kUnknown || b.kind == TriKind::kUnknown) {
        return true;
      }
      bool eq = false;
      if (a.kind == b.kind) {
        if (a.kind == TriKind::kInt) {
          eq = (a.i == b.i);
        } else if (a.kind == TriKind::kBool) {
          eq = (a.b == b.b);
        } else if (a.kind == TriKind::kString) {
          eq = (a.s == b.s);
        }
      }
      out.kind = TriKind::kBool;
      out.b = (expr.op == MonitorExprOp::kEq) ? eq : !eq;
      return true;
    }
    case MonitorExprOp::kLt:
    case MonitorExprOp::kLe:
    case MonitorExprOp::kGt:
    case MonitorExprOp::kGe: {
      EvalValue a;
      EvalValue b;
      if (!EvalExprNode(expr.children[0], scopes, prev_state, use_prev_for_state, a, error) ||
          !EvalExprNode(expr.children[1], scopes, prev_state, use_prev_for_state, b, error)) {
        return false;
      }
      if (a.kind != TriKind::kInt || b.kind != TriKind::kInt) {
        return true;
      }
      out.kind = TriKind::kBool;
      if (expr.op == MonitorExprOp::kLt) {
        out.b = (a.i < b.i);
      } else if (expr.op == MonitorExprOp::kLe) {
        out.b = (a.i <= b.i);
      } else if (expr.op == MonitorExprOp::kGt) {
        out.b = (a.i > b.i);
      } else {
        out.b = (a.i >= b.i);
      }
      return true;
    }
    case MonitorExprOp::kAdd:
    case MonitorExprOp::kSub: {
      EvalValue a;
      EvalValue b;
      if (!EvalExprNode(expr.children[0], scopes, prev_state, use_prev_for_state, a, error) ||
          !EvalExprNode(expr.children[1], scopes, prev_state, use_prev_for_state, b, error)) {
        return false;
      }
      if (a.kind != TriKind::kInt || b.kind != TriKind::kInt) {
        return true;
      }
      std::int64_t res = 0;
      const bool ok = (expr.op == MonitorExprOp::kAdd) ? CheckedAddI64(a.i, b.i, res)
                                                       : CheckedSubI64(a.i, b.i, res);
      if (!ok) {
        SetErr(Verdict::kMalformedInput, error, "expr_int64_overflow",
               "signed 64-bit integer overflow in monitor expression");
        return false;
      }
      out.kind = TriKind::kInt;
      out.i = res;
      return true;
    }
  }
  return true;
}

bool ExprReferencesScope(const MonitorExpr& expr, MonitorScope sc) noexcept {
  if ((expr.op == MonitorExprOp::kFieldRef || expr.op == MonitorExprOp::kHasKey) &&
      expr.scope == sc) {
    return true;
  }
  for (const MonitorExpr& ch : expr.children) {
    if (ExprReferencesScope(ch, sc)) {
      return true;
    }
  }
  return false;
}

bool IsExprTainted(const MonitorExpr& expr, const DecodedEventScopes& scopes) noexcept {
  if (scopes.state_tainted && ExprReferencesScope(expr, MonitorScope::kState)) {
    return true;
  }
  if (scopes.input_tainted && ExprReferencesScope(expr, MonitorScope::kInput)) {
    return true;
  }
  if (scopes.output_tainted && ExprReferencesScope(expr, MonitorScope::kOutput)) {
    return true;
  }
  return false;
}

std::string ScalarToKeyString(const ScalarVal& sv) {
  if (std::holds_alternative<std::int64_t>(sv)) {
    return "i:" + Int64ToDecimal(std::get<std::int64_t>(sv));
  }
  if (std::holds_alternative<bool>(sv)) {
    return std::get<bool>(sv) ? "b:1" : "b:0";
  }
  return "s:" + std::get<std::string>(sv);
}

struct PendingObligation {
  std::uint64_t trigger_step = 0ULL;
  EventId trigger_event_id = 0ULL;
  std::uint64_t deadline_step = 0ULL;  // global or per-actor step count
  bool saw_gap = false;
};

struct TemporalTrack {
  bool seen_q_or_trigger = false;
  bool p_held_since_q = false;
  bool gap_obscured = false;
};

struct LinearState {
  std::int64_t max_version = 0;
  std::optional<std::string> latest_value;
  bool initialized = false;
};

struct RuleRuntime {
  MonitorRuleReport report;
  bool tainted = false;
  bool have_prev_state = false;
  FieldMap prev_state;
  std::unordered_map<ActorId, FieldMap> prev_state_by_actor;

  // EventuallyWithin
  std::deque<PendingObligation> pending_global;
  std::unordered_map<ActorId, std::deque<PendingObligation>> pending_by_actor;
  std::unordered_map<ActorId, std::uint64_t> actor_step;
  std::size_t total_pending_obligations = 0U;

  // Since / Precedes
  TemporalTrack temp_global;
  std::unordered_map<ActorId, TemporalTrack> temp_by_actor;
  bool temp_default_gap_obscured = false;

  TemporalTrack& GetOrCreateTemporalTrack(ActorId actor_id, bool per_actor) {
    if (!per_actor) {
      return temp_global;
    }
    auto it = temp_by_actor.find(actor_id);
    if (it != temp_by_actor.end()) {
      return it->second;
    }
    return temp_by_actor.emplace(actor_id, TemporalTrack{false, false, temp_default_gap_obscured})
        .first->second;
  }

  // Monotonic
  std::optional<std::int64_t> last_mono_global;
  std::unordered_map<ActorId, std::int64_t> last_mono_by_actor;

  // FIFO
  std::deque<std::string> fifo_queue;
  bool fifo_desynced = false;

  // Linearizable
  std::unordered_map<std::string, LinearState> linear_keys;

  void MarkViolation(EventId eid, std::uint64_t step, std::string reason) {
    if (report.status != MonitorStatus::kViolated) {
      report.status = MonitorStatus::kViolated;
      report.violating_event_id = eid;
      report.violating_step = step;
      report.reason = std::move(reason);
    }
  }
};

}  // namespace

std::string_view ToString(MonitorStatus status) noexcept {
  switch (status) {
    case MonitorStatus::kSatisfied:
      return "satisfied";
    case MonitorStatus::kViolated:
      return "violated";
    case MonitorStatus::kInconclusiveDueToGap:
      return "inconclusive_due_to_gap";
  }
  return "unknown";
}

std::string_view ToString(MonitorScope scope) noexcept {
  switch (scope) {
    case MonitorScope::kState:
      return "state";
    case MonitorScope::kInput:
      return "input";
    case MonitorScope::kOutput:
      return "output";
    case MonitorScope::kMeta:
      return "meta";
  }
  return "unknown";
}

std::string_view ToString(MonitorRuleKind kind) noexcept {
  switch (kind) {
    case MonitorRuleKind::kStateInvariant:
      return "state_invariant";
    case MonitorRuleKind::kActionContract:
      return "action_contract";
    case MonitorRuleKind::kAlways:
      return "always";
    case MonitorRuleKind::kEventuallyWithin:
      return "eventually_within";
    case MonitorRuleKind::kSince:
      return "since";
    case MonitorRuleKind::kPrecedes:
      return "precedes";
    case MonitorRuleKind::kMonotonic:
      return "monotonic";
    case MonitorRuleKind::kConservation:
      return "conservation";
    case MonitorRuleKind::kFifo:
      return "fifo";
    case MonitorRuleKind::kLinearizable:
      return "linearizable";
  }
  return "unknown";
}

int MonitorExitCode(MonitorStatus status) noexcept {
  switch (status) {
    case MonitorStatus::kSatisfied:
      return 0;
    case MonitorStatus::kViolated:
      return 1;
    case MonitorStatus::kInconclusiveDueToGap:
      return 3;
  }
  return 5;
}

Verdict ParseMonitorSpecJson(std::string_view json, MonitorSpec& out, Diagnostic& error,
                             const MonitorLimits& limits) {
  if (json.size() > limits.max_spec_bytes) {
    return SetErr(Verdict::kResourceExhaustion, error, "spec_too_large",
                  "monitor spec JSON exceeds max_spec_bytes");
  }
  Limits jlim;
  jlim.max_file_bytes = limits.max_spec_bytes;
  jlim.max_line_bytes = limits.max_spec_bytes;
  jlim.max_nesting_depth = 64U;
  jlim.max_object_keys = 128U;
  jlim.max_string_bytes = 4096U;
  const JsonParseResult pr = ParseStrictJson(json, jlim);
  if (pr.verdict != Verdict::kClean || !pr.value.has_value() || !pr.value->IsObject()) {
    return SetErr(
        Verdict::kMalformedInput, error, "invalid_spec_json",
        pr.error.message.empty() ? "monitor spec must be a strict JSON object" : pr.error.message);
  }
  const JsonValue& root = *pr.value;
  if (!RejectUnknownKeys(root, {"spec_version", "spec_id", "description", "rules"},
                         "monitor spec root", error)) {
    return Verdict::kMalformedInput;
  }
  MonitorSpec spec;
  const JsonValue* ver_v = root.Find("spec_version");
  if (ver_v == nullptr || !ver_v->IsNumber() || !ver_v->AsNumber().is_integer ||
      !ver_v->AsNumber().uint_val.has_value() ||
      *ver_v->AsNumber().uint_val != kMonitorSpecVersion) {
    return SetErr(Verdict::kMalformedInput, error, "unsupported_spec_version",
                  "monitor spec_version must be integer 1");
  }
  spec.spec_version = static_cast<std::uint32_t>(*ver_v->AsNumber().uint_val);
  const JsonValue* id_v = root.Find("spec_id");
  if (id_v == nullptr || !id_v->IsString() || id_v->AsString().empty()) {
    return SetErr(Verdict::kMalformedInput, error, "invalid_spec",
                  "monitor spec requires non-empty string spec_id");
  }
  spec.spec_id = id_v->AsString();
  if (const JsonValue* desc_v = root.Find("description"); desc_v != nullptr) {
    if (!desc_v->IsString()) {
      return SetErr(Verdict::kMalformedInput, error, "invalid_spec",
                    "description must be a string");
    }
    spec.description = desc_v->AsString();
  }
  const JsonValue* rules_v = root.Find("rules");
  if (rules_v == nullptr || !rules_v->IsArray()) {
    return SetErr(Verdict::kMalformedInput, error, "invalid_spec",
                  "monitor spec requires rules array");
  }
  if (rules_v->AsArray().size() > limits.max_rules) {
    return SetErr(Verdict::kResourceExhaustion, error, "max_rules_exceeded",
                  "monitor spec exceeds max_rules");
  }

  spec.rules.reserve(rules_v->AsArray().size());
  for (const JsonValue& rv : rules_v->AsArray()) {
    if (!rv.IsObject()) {
      return SetErr(Verdict::kMalformedInput, error, "invalid_rule", "rule must be a JSON object");
    }
    if (!RejectUnknownKeys(rv,
                           {"id",
                            "kind",
                            "description",
                            "op",
                            "per_actor",
                            "strict",
                            "allow_same_step",
                            "window_steps",
                            "scope",
                            "key",
                            "version_key",
                            "value_key",
                            "enqueue_op",
                            "dequeue_op",
                            "write_op",
                            "read_op",
                            "lhs_keys",
                            "rhs_keys",
                            "constant",
                            "require_all_keys",
                            "expr",
                            "pre",
                            "post",
                            "trigger",
                            "target",
                            "p_expr",
                            "q_expr",
                            "assert_when"},
                           "monitor rule", error)) {
      return Verdict::kMalformedInput;
    }
    MonitorRule r;
    const JsonValue* rid = rv.Find("id");
    const JsonValue* rkind = rv.Find("kind");
    if (rid == nullptr || !rid->IsString() || rid->AsString().empty() || rkind == nullptr ||
        !rkind->IsString()) {
      return SetErr(Verdict::kMalformedInput, error, "invalid_rule",
                    "rule requires non-empty string id and kind");
    }
    r.id = rid->AsString();
    const auto parsed_kind = ParseRuleKind(rkind->AsString());
    if (!parsed_kind.has_value()) {
      return SetErr(Verdict::kMalformedInput, error, "invalid_rule_kind",
                    "unknown rule kind: " + rkind->AsString());
    }
    r.kind = *parsed_kind;

    auto read_opt_str = [&](std::string_view k, std::string& dst) -> bool {
      if (const JsonValue* v = rv.Find(k); v != nullptr) {
        if (!v->IsString()) {
          SetErr(Verdict::kMalformedInput, error, "invalid_rule",
                 "rule field '" + std::string(k) + "' must be string");
          return false;
        }
        dst = v->AsString();
      }
      return true;
    };
    auto read_opt_bool = [&](std::string_view k, bool& dst) -> bool {
      if (const JsonValue* v = rv.Find(k); v != nullptr) {
        if (!v->IsBool()) {
          SetErr(Verdict::kMalformedInput, error, "invalid_rule",
                 "rule field '" + std::string(k) + "' must be bool");
          return false;
        }
        dst = v->AsBool();
      }
      return true;
    };
    auto read_opt_str_vec = [&](std::string_view k, std::vector<std::string>& dst) -> bool {
      if (const JsonValue* v = rv.Find(k); v != nullptr) {
        if (!v->IsArray()) {
          SetErr(Verdict::kMalformedInput, error, "invalid_rule",
                 "rule field '" + std::string(k) + "' must be array");
          return false;
        }
        dst.reserve(v->AsArray().size());
        for (const JsonValue& elem : v->AsArray()) {
          if (!elem.IsString() || elem.AsString().empty()) {
            SetErr(Verdict::kMalformedInput, error, "invalid_rule",
                   "key array elements must be non-empty strings");
            return false;
          }
          dst.push_back(elem.AsString());
        }
      }
      return true;
    };
    auto read_opt_expr = [&](std::string_view k, std::optional<MonitorExpr>& dst) -> bool {
      if (const JsonValue* v = rv.Find(k); v != nullptr) {
        MonitorExpr e;
        std::size_t nodes = 0U;
        if (!ValidateAndParseExprJson(*v, e, limits, 0U, nodes, error)) {
          return false;
        }
        dst = std::move(e);
      }
      return true;
    };

    if (!read_opt_str("description", r.description) || !read_opt_str("op", r.op) ||
        !read_opt_bool("per_actor", r.per_actor) || !read_opt_bool("strict", r.strict) ||
        !read_opt_bool("allow_same_step", r.allow_same_step) ||
        !read_opt_bool("require_all_keys", r.require_all_keys) || !read_opt_str("key", r.key) ||
        !read_opt_str("version_key", r.version_key) || !read_opt_str("value_key", r.value_key) ||
        !read_opt_str("enqueue_op", r.enqueue_op) || !read_opt_str("dequeue_op", r.dequeue_op) ||
        !read_opt_str("write_op", r.write_op) || !read_opt_str("read_op", r.read_op) ||
        !read_opt_str_vec("lhs_keys", r.lhs_keys) || !read_opt_str_vec("rhs_keys", r.rhs_keys) ||
        !read_opt_expr("expr", r.expr) || !read_opt_expr("pre", r.pre) ||
        !read_opt_expr("post", r.post) || !read_opt_expr("trigger", r.trigger) ||
        !read_opt_expr("target", r.target) || !read_opt_expr("p_expr", r.p_expr) ||
        !read_opt_expr("q_expr", r.q_expr) || !read_opt_expr("assert_when", r.assert_when)) {
      return Verdict::kMalformedInput;
    }
    if (const JsonValue* sc_v = rv.Find("scope"); sc_v != nullptr) {
      if (!sc_v->IsString()) {
        return SetErr(Verdict::kMalformedInput, error, "invalid_rule", "scope must be string");
      }
      const auto sc = ParseScope(sc_v->AsString());
      if (!sc.has_value()) {
        return SetErr(Verdict::kMalformedInput, error, "invalid_scope",
                      "unknown monitor scope: " + sc_v->AsString());
      }
      r.scope = *sc;
    } else if (r.kind == MonitorRuleKind::kLinearizable) {
      // Writes carry input payloads and reads carry output payloads by default.
      r.scope = MonitorScope::kInput;
    }
    if (const JsonValue* w_v = rv.Find("window_steps"); w_v != nullptr) {
      if (!w_v->IsNumber() || !w_v->AsNumber().is_integer ||
          !w_v->AsNumber().uint_val.has_value()) {
        return SetErr(Verdict::kMalformedInput, error, "invalid_rule",
                      "window_steps must be an unsigned 64-bit integer");
      }
      r.window_steps = *w_v->AsNumber().uint_val;
    }
    if (const JsonValue* c_v = rv.Find("constant"); c_v != nullptr) {
      if (!c_v->IsNumber() || !c_v->AsNumber().is_integer || !c_v->AsNumber().int_val.has_value()) {
        return SetErr(Verdict::kMalformedInput, error, "invalid_rule",
                      "constant must be a signed 64-bit integer");
      }
      r.constant = *c_v->AsNumber().int_val;
    }
    spec.rules.push_back(std::move(r));
  }

  if (!ValidateMonitorSpec(spec, limits, error)) {
    return error.code == "max_rules_exceeded" ? Verdict::kResourceExhaustion
                                              : Verdict::kMalformedInput;
  }
  out = std::move(spec);
  return Verdict::kClean;
}

std::string SerializeMonitorSpecCanonicalJson(const MonitorSpec& spec) {
  std::string out;
  out.reserve(512U);
  out += "{\"spec_version\":";
  out += Uint64ToDecimal(spec.spec_version);
  out += ",\"spec_id\":\"";
  out += JsonEscapeString(spec.spec_id);
  out += "\",\"description\":\"";
  out += JsonEscapeString(spec.description);
  out += "\",\"rules\":[";
  for (std::size_t i = 0U; i < spec.rules.size(); ++i) {
    if (i > 0U) {
      out += ',';
    }
    const MonitorRule& r = spec.rules[i];
    out += "{\"id\":\"";
    out += JsonEscapeString(r.id);
    out += "\",\"kind\":\"";
    out += ToString(r.kind);
    out += "\",\"description\":\"";
    out += JsonEscapeString(r.description);
    out += "\",\"op\":\"";
    out += JsonEscapeString(r.op);
    out += "\",\"per_actor\":";
    out += (r.per_actor ? "true" : "false");
    out += ",\"strict\":";
    out += (r.strict ? "true" : "false");
    out += ",\"allow_same_step\":";
    out += (r.allow_same_step ? "true" : "false");
    out += ",\"window_steps\":";
    out += Uint64ToDecimal(r.window_steps);
    out += ",\"scope\":\"";
    out += ToString(r.scope);
    out += "\",\"key\":\"";
    out += JsonEscapeString(r.key);
    out += "\",\"version_key\":\"";
    out += JsonEscapeString(r.version_key);
    out += "\",\"value_key\":\"";
    out += JsonEscapeString(r.value_key);
    out += "\",\"enqueue_op\":\"";
    out += JsonEscapeString(r.enqueue_op);
    out += "\",\"dequeue_op\":\"";
    out += JsonEscapeString(r.dequeue_op);
    out += "\",\"write_op\":\"";
    out += JsonEscapeString(r.write_op);
    out += "\",\"read_op\":\"";
    out += JsonEscapeString(r.read_op);
    out += "\",\"lhs_keys\":";
    SerializeStringArray(r.lhs_keys, out);
    out += ",\"rhs_keys\":";
    SerializeStringArray(r.rhs_keys, out);
    out += ",\"constant\":";
    out += Int64ToDecimal(r.constant);
    out += ",\"require_all_keys\":";
    out += (r.require_all_keys ? "true" : "false");
    auto emit_opt = [&](std::string_view name, const std::optional<MonitorExpr>& oe) {
      if (oe.has_value()) {
        out += ",\"";
        out += name;
        out += "\":";
        SerializeExprJson(*oe, out);
      }
    };
    emit_opt("expr", r.expr);
    emit_opt("pre", r.pre);
    emit_opt("post", r.post);
    emit_opt("trigger", r.trigger);
    emit_opt("target", r.target);
    emit_opt("p_expr", r.p_expr);
    emit_opt("q_expr", r.q_expr);
    emit_opt("assert_when", r.assert_when);
    out += '}';
  }
  out += "]}";
  return out;
}

Digest256 ComputeMonitorSpecHash(const MonitorSpec& spec) {
  const std::string canonical = SerializeMonitorSpecCanonicalJson(spec);
  Sha256Hasher h;
  h.UpdateByte(kDomainMonitorSpec);
  h.Update(std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(canonical.data()),
                                         canonical.size()));
  return h.Finalize();
}

std::string SerializeMonitorReportCanonicalJson(const MonitorReport& report) {
  std::string out;
  out.reserve(512U);
  out += "{\"spec_id\":\"";
  out += JsonEscapeString(report.spec_id);
  out += "\",\"spec_hash\":\"";
  out += DigestToHex(report.spec_hash);
  out += "\",\"status\":\"";
  out += ToString(report.status);
  out += "\",\"total_events\":\"";
  out += Uint64ToDecimal(report.total_events);
  out += "\",\"gap_events\":\"";
  out += Uint64ToDecimal(report.gap_events);
  out += "\",\"dropped_events\":\"";
  out += Uint64ToDecimal(report.dropped_events);
  out += "\",\"truncated_events\":\"";
  out += Uint64ToDecimal(report.truncated_events);
  out += "\",\"saw_gap\":";
  out += (report.saw_gap ? "true" : "false");
  out += ",\"saw_truncation\":";
  out += (report.saw_truncation ? "true" : "false");
  out += ",\"causal_order_checked\":";
  out += (report.causal_order_checked ? "true" : "false");
  out += ",\"causal_order_valid\":";
  out += (report.causal_order_valid ? "true" : "false");
  out += ",\"first_violating_rule_id\":\"";
  out += JsonEscapeString(report.first_violating_rule_id);
  out += "\",\"first_violating_event_id\":\"";
  out += Uint64ToDecimal(report.first_violating_event_id);
  out += "\",\"first_violating_step\":\"";
  out += Uint64ToDecimal(report.first_violating_step);
  out += "\",\"first_violation_reason\":\"";
  out += JsonEscapeString(report.first_violation_reason);
  out += "\",\"rule_reports\":[";
  for (std::size_t i = 0U; i < report.rule_reports.size(); ++i) {
    if (i > 0U) {
      out += ',';
    }
    const MonitorRuleReport& rr = report.rule_reports[i];
    out += "{\"rule_id\":\"";
    out += JsonEscapeString(rr.rule_id);
    out += "\",\"kind\":\"";
    out += ToString(rr.kind);
    out += "\",\"status\":\"";
    out += ToString(rr.status);
    out += "\",\"evaluated_events\":\"";
    out += Uint64ToDecimal(rr.evaluated_events);
    out += "\",\"violating_event_id\":\"";
    out += Uint64ToDecimal(rr.violating_event_id);
    out += "\",\"violating_step\":\"";
    out += Uint64ToDecimal(rr.violating_step);
    out += "\",\"reason\":\"";
    out += JsonEscapeString(rr.reason);
    out += "\"}";
  }
  out += "]}";
  return out;
}

struct MonitorEngine::Impl {
  MonitorSpec spec;
  MonitorOptions options;
  Digest256 spec_hash{};
  bool initialized = false;
  std::uint64_t step = 0ULL;
  std::uint64_t gap_events = 0ULL;
  std::uint64_t dropped_events = 0ULL;
  std::uint64_t truncated_events = 0ULL;
  bool saw_gap = false;
  bool saw_truncation = false;
  bool causal_order_valid = true;
  bool causal_gap_obscured = false;
  EventId causal_violation_event_id = 0ULL;
  std::uint64_t causal_violation_step = 0ULL;
  std::string causal_violation_reason;
  std::unordered_set<EventId> seen_ids;
  std::unordered_map<ActorId, std::uint64_t> last_seq_by_actor;
  std::vector<RuleRuntime> runtimes;

  void HandleGapForRule(RuleRuntime& rt) {
    // A CPG discontinuity marker carries a single actor_id, yet global/shared
    // buffer loss can drop cross-actor events. Conservatively reset all actors
    // and global state so a gap never causes a false pass OR a false violation.
    rt.tainted = true;
    rt.have_prev_state = false;
    rt.prev_state.clear();
    rt.prev_state_by_actor.clear();
    rt.last_mono_global.reset();
    rt.last_mono_by_actor.clear();
    rt.temp_global.seen_q_or_trigger = false;
    rt.temp_global.p_held_since_q = false;
    rt.temp_global.gap_obscured = true;
    rt.temp_default_gap_obscured = true;
    for (auto& [aid, temp] : rt.temp_by_actor) {
      (void)aid;
      temp.seen_q_or_trigger = false;
      temp.p_held_since_q = false;
      temp.gap_obscured = true;
    }
    for (PendingObligation& ob : rt.pending_global) {
      ob.saw_gap = true;
    }
    for (auto& [aid, pq] : rt.pending_by_actor) {
      (void)aid;
      for (PendingObligation& ob : pq) {
        ob.saw_gap = true;
      }
    }
    rt.fifo_queue.clear();
    rt.fifo_desynced = true;
    rt.linear_keys.clear();
  }
};

MonitorEngine::MonitorEngine() : impl_(std::make_unique<Impl>()) {}
MonitorEngine::~MonitorEngine() = default;
MonitorEngine::MonitorEngine(MonitorEngine&&) noexcept = default;
MonitorEngine& MonitorEngine::operator=(MonitorEngine&&) noexcept = default;

const Digest256& MonitorEngine::SpecHash() const noexcept {
  return impl_->spec_hash;
}

Verdict MonitorEngine::Init(const MonitorSpec& spec, const MonitorOptions& options,
                            Diagnostic& error) {
  if (!ValidateMonitorSpec(spec, options.limits, error)) {
    return error.code == "max_rules_exceeded" ? Verdict::kResourceExhaustion
                                              : Verdict::kMalformedInput;
  }
  impl_ = std::make_unique<Impl>();
  impl_->spec = spec;
  impl_->options = options;
  impl_->spec_hash = ComputeMonitorSpecHash(spec);
  impl_->runtimes.resize(spec.rules.size());
  for (std::size_t i = 0U; i < spec.rules.size(); ++i) {
    impl_->runtimes[i].report.rule_id = spec.rules[i].id;
    impl_->runtimes[i].report.kind = spec.rules[i].kind;
    impl_->runtimes[i].report.status = MonitorStatus::kSatisfied;
  }
  impl_->initialized = true;
  return Verdict::kClean;
}

Verdict MonitorEngine::FeedEvent(const CpgEvent& event, Diagnostic& error) {
  if (!impl_->initialized) {
    return SetErr(Verdict::kInternalError, error, "monitor_not_initialized",
                  "MonitorEngine::Init must be called before FeedEvent");
  }
  const std::uint64_t cur_step = impl_->step;
  ++impl_->step;

  if (impl_->options.enforce_causal_order) {
    if (impl_->seen_ids.find(event.event_id) != impl_->seen_ids.end() &&
        impl_->causal_order_valid) {
      impl_->causal_order_valid = false;
      impl_->causal_violation_event_id = event.event_id;
      impl_->causal_violation_step = cur_step;
      impl_->causal_violation_reason = "duplicate event_id in causal stream";
    }
    if (impl_->causal_order_valid) {
      for (const EventId dep : event.causal_deps) {
        if (dep == event.event_id) {
          impl_->causal_order_valid = false;
          impl_->causal_violation_event_id = event.event_id;
          impl_->causal_violation_step = cur_step;
          impl_->causal_violation_reason = "self-referential causal dependency";
          break;
        }
        if (impl_->seen_ids.find(dep) == impl_->seen_ids.end()) {
          if (impl_->saw_gap) {
            impl_->causal_gap_obscured = true;
          } else {
            impl_->causal_order_valid = false;
            impl_->causal_violation_event_id = event.event_id;
            impl_->causal_violation_step = cur_step;
            impl_->causal_violation_reason =
                "causal dependency " + Uint64ToDecimal(dep) + " not observed prior to event";
            break;
          }
        }
      }
    }
    if (impl_->seen_ids.find(event.event_id) == impl_->seen_ids.end()) {
      if (impl_->seen_ids.size() >= impl_->options.limits.max_seen_event_ids) {
        return SetErr(Verdict::kResourceExhaustion, error, "max_seen_event_ids_exceeded",
                      "monitor enforce_causal_order exceeded max_seen_event_ids", event.event_id);
      }
      impl_->seen_ids.insert(event.event_id);
    }
    const auto sit = impl_->last_seq_by_actor.find(event.actor_id);
    if (impl_->causal_order_valid && sit != impl_->last_seq_by_actor.end() &&
        event.seq_in_actor <= sit->second) {
      impl_->causal_order_valid = false;
      impl_->causal_violation_event_id = event.event_id;
      impl_->causal_violation_step = cur_step;
      impl_->causal_violation_reason = (event.seq_in_actor < sit->second)
                                           ? "intra-actor seq_in_actor decreased"
                                           : "duplicate intra-actor seq_in_actor";
    }
    if (sit == impl_->last_seq_by_actor.end()) {
      if (impl_->last_seq_by_actor.size() >= impl_->options.limits.max_tracked_actors) {
        return SetErr(Verdict::kResourceExhaustion, error, "max_tracked_actors_exceeded",
                      "monitor enforce_causal_order exceeded max_tracked_actors", event.event_id);
      }
      impl_->last_seq_by_actor[event.actor_id] = event.seq_in_actor;
    } else if (event.seq_in_actor > sit->second) {
      sit->second = event.seq_in_actor;
    }
  }

  DecodedEventScopes scopes;
  const Verdict dv = DecodeEventScopes(event, impl_->options.limits, scopes, error);
  if (dv != Verdict::kClean) {
    return dv;
  }

  if (scopes.state_tainted || scopes.input_tainted || scopes.output_tainted) {
    impl_->saw_truncation = true;
    ++impl_->truncated_events;
  }

  if (scopes.is_gap) {
    impl_->saw_gap = true;
    ++impl_->gap_events;
    if (event.gap.has_value()) {
      const std::uint64_t dc = event.gap->dropped_count;
      impl_->dropped_events =
          (impl_->dropped_events > std::numeric_limits<std::uint64_t>::max() - dc)
              ? std::numeric_limits<std::uint64_t>::max()
              : (impl_->dropped_events + dc);
    }
    for (std::size_t i = 0U; i < impl_->spec.rules.size(); ++i) {
      impl_->HandleGapForRule(impl_->runtimes[i]);
    }
    return Verdict::kClean;
  }

  for (std::size_t i = 0U; i < impl_->spec.rules.size(); ++i) {
    const MonitorRule& rule = impl_->spec.rules[i];
    RuleRuntime& rt = impl_->runtimes[i];
    ++rt.report.evaluated_events;

    const FieldMap* prev_state_ptr = nullptr;
    if (rule.per_actor) {
      const auto pit = rt.prev_state_by_actor.find(event.actor_id);
      if (pit != rt.prev_state_by_actor.end()) {
        prev_state_ptr = &pit->second;
      }
    } else if (rt.have_prev_state) {
      prev_state_ptr = &rt.prev_state;
    }

    switch (rule.kind) {
      case MonitorRuleKind::kStateInvariant: {
        if (IsExprTainted(*rule.expr, scopes)) {
          rt.tainted = true;
          break;
        }
        if (!scopes.has_state && ExprReferencesScope(*rule.expr, MonitorScope::kState)) {
          break;  // No snapshot on this event.
        }
        EvalValue ev;
        if (!EvalExprNode(*rule.expr, scopes, prev_state_ptr, false, ev, error)) {
          return Verdict::kMalformedInput;
        }
        if (ev.kind == TriKind::kBool && !ev.b) {
          rt.MarkViolation(event.event_id, cur_step, "state_invariant evaluated to false");
        }
        break;
      }
      case MonitorRuleKind::kAlways: {
        if (IsExprTainted(*rule.expr, scopes)) {
          rt.tainted = true;
          break;
        }
        EvalValue ev;
        if (!EvalExprNode(*rule.expr, scopes, prev_state_ptr, false, ev, error)) {
          return Verdict::kMalformedInput;
        }
        if (ev.kind == TriKind::kBool && !ev.b) {
          rt.MarkViolation(event.event_id, cur_step, "always safety predicate evaluated to false");
        }
        break;
      }
      case MonitorRuleKind::kActionContract: {
        if (rule.op == "*" || event.op_descriptor == rule.op) {
          if (rule.pre.has_value()) {
            if (IsExprTainted(*rule.pre, scopes)) {
              rt.tainted = true;
            } else if (prev_state_ptr != nullptr ||
                       !ExprReferencesScope(*rule.pre, MonitorScope::kState)) {
              EvalValue pre_v;
              if (!EvalExprNode(*rule.pre, scopes, prev_state_ptr, true, pre_v, error)) {
                return Verdict::kMalformedInput;
              }
              if (pre_v.kind == TriKind::kBool && !pre_v.b) {
                rt.MarkViolation(
                    event.event_id, cur_step,
                    "action_contract precondition failed for op '" + event.op_descriptor + "'");
              }
            }
          }
          if (rule.post.has_value()) {
            if (IsExprTainted(*rule.post, scopes)) {
              rt.tainted = true;
            } else {
              EvalValue post_v;
              if (!EvalExprNode(*rule.post, scopes, prev_state_ptr, false, post_v, error)) {
                return Verdict::kMalformedInput;
              }
              if (post_v.kind == TriKind::kBool && !post_v.b) {
                rt.MarkViolation(
                    event.event_id, cur_step,
                    "action_contract postcondition failed for op '" + event.op_descriptor + "'");
              }
            }
          }
        }
        break;
      }
      case MonitorRuleKind::kEventuallyWithin: {
        std::uint64_t logical_step = cur_step;
        std::deque<PendingObligation>* pq = &rt.pending_global;
        if (rule.per_actor) {
          if (rt.actor_step.size() >= impl_->options.limits.max_tracked_actors &&
              rt.actor_step.find(event.actor_id) == rt.actor_step.end()) {
            return SetErr(Verdict::kResourceExhaustion, error, "max_tracked_actors_exceeded",
                          "monitor eventually_within exceeded max_tracked_actors");
          }
          logical_step = rt.actor_step[event.actor_id]++;
          pq = &rt.pending_by_actor[event.actor_id];
        }
        const bool trig_taint = IsExprTainted(*rule.trigger, scopes);
        const bool targ_taint = IsExprTainted(*rule.target, scopes);
        if (trig_taint || targ_taint) {
          rt.tainted = true;
        }
        EvalValue trig_v;
        EvalValue targ_v;
        if (!trig_taint &&
            !EvalExprNode(*rule.trigger, scopes, prev_state_ptr, false, trig_v, error)) {
          return Verdict::kMalformedInput;
        }
        if (!targ_taint &&
            !EvalExprNode(*rule.target, scopes, prev_state_ptr, false, targ_v, error)) {
          return Verdict::kMalformedInput;
        }
        const bool target_hit = (targ_v.kind == TriKind::kBool && targ_v.b);
        // Expire overdue obligations BEFORE clearing active obligations on target_hit.
        while (!pq->empty() && logical_step > pq->front().deadline_step) {
          const PendingObligation expired = pq->front();
          pq->pop_front();
          if (rt.total_pending_obligations > 0U) {
            --rt.total_pending_obligations;
          }
          if (!expired.saw_gap && !rt.tainted) {
            rt.MarkViolation(expired.trigger_event_id, expired.trigger_step,
                             "eventually_within deadline expired without target");
          } else {
            rt.tainted = true;
          }
        }
        if (target_hit) {
          if (pq->size() <= rt.total_pending_obligations) {
            rt.total_pending_obligations -= pq->size();
          } else {
            rt.total_pending_obligations = 0U;
          }
          pq->clear();
        } else if (trig_v.kind == TriKind::kBool && trig_v.b) {
          if (rule.window_steps == 0ULL) {
            if (!targ_taint && !rt.tainted) {
              rt.MarkViolation(event.event_id, cur_step,
                               "eventually_within window 0 target not satisfied at trigger");
            } else {
              rt.tainted = true;
            }
          } else {
            if (rt.total_pending_obligations >= impl_->options.limits.max_pending_obligations) {
              return SetErr(Verdict::kResourceExhaustion, error, "max_pending_obligations_exceeded",
                            "monitor eventually_within exceeded max_pending_obligations");
            }
            const std::uint64_t dl =
                (logical_step > std::numeric_limits<std::uint64_t>::max() - rule.window_steps)
                    ? std::numeric_limits<std::uint64_t>::max()
                    : (logical_step + rule.window_steps);
            pq->push_back(PendingObligation{cur_step, event.event_id, dl, targ_taint});
            ++rt.total_pending_obligations;
          }
        }
        break;
      }
      case MonitorRuleKind::kSince: {
        if (rule.per_actor && rt.temp_by_actor.size() >= impl_->options.limits.max_tracked_actors &&
            rt.temp_by_actor.find(event.actor_id) == rt.temp_by_actor.end()) {
          return SetErr(Verdict::kResourceExhaustion, error, "max_tracked_actors_exceeded",
                        "monitor since exceeded max_tracked_actors");
        }
        TemporalTrack& tr = rt.GetOrCreateTemporalTrack(event.actor_id, rule.per_actor);
        const bool p_taint = IsExprTainted(*rule.p_expr, scopes);
        const bool q_taint = IsExprTainted(*rule.q_expr, scopes);
        if (p_taint || q_taint) {
          rt.tainted = true;
          tr.gap_obscured = true;
          break;
        }
        EvalValue p_v;
        EvalValue q_v;
        if (!EvalExprNode(*rule.p_expr, scopes, prev_state_ptr, false, p_v, error) ||
            !EvalExprNode(*rule.q_expr, scopes, prev_state_ptr, false, q_v, error)) {
          return Verdict::kMalformedInput;
        }
        if (q_v.kind == TriKind::kBool && q_v.b) {
          tr.seen_q_or_trigger = true;
          tr.p_held_since_q = true;
          tr.gap_obscured = false;
        } else if (tr.seen_q_or_trigger && p_v.kind == TriKind::kBool && !p_v.b) {
          tr.p_held_since_q = false;
        }
        bool should_assert = true;
        if (rule.assert_when.has_value()) {
          if (IsExprTainted(*rule.assert_when, scopes)) {
            rt.tainted = true;
            should_assert = false;
          } else {
            EvalValue aw;
            if (!EvalExprNode(*rule.assert_when, scopes, prev_state_ptr, false, aw, error)) {
              return Verdict::kMalformedInput;
            }
            should_assert = (aw.kind == TriKind::kBool && aw.b);
          }
        }
        if (should_assert) {
          if (tr.gap_obscured) {
            rt.tainted = true;
          } else if (!tr.seen_q_or_trigger || !tr.p_held_since_q) {
            rt.MarkViolation(event.event_id, cur_step, "since temporal property (p S q) violated");
          }
        }
        break;
      }
      case MonitorRuleKind::kPrecedes: {
        if (rule.per_actor && rt.temp_by_actor.size() >= impl_->options.limits.max_tracked_actors &&
            rt.temp_by_actor.find(event.actor_id) == rt.temp_by_actor.end()) {
          return SetErr(Verdict::kResourceExhaustion, error, "max_tracked_actors_exceeded",
                        "monitor precedes exceeded max_tracked_actors");
        }
        TemporalTrack& tr = rt.GetOrCreateTemporalTrack(event.actor_id, rule.per_actor);
        const bool trig_taint = IsExprTainted(*rule.trigger, scopes);
        const bool targ_taint = IsExprTainted(*rule.target, scopes);
        if (trig_taint || targ_taint) {
          rt.tainted = true;
          if (trig_taint) {
            tr.gap_obscured = true;
          }
          break;
        }
        EvalValue trig_v;
        EvalValue targ_v;
        if (!EvalExprNode(*rule.trigger, scopes, prev_state_ptr, false, trig_v, error) ||
            !EvalExprNode(*rule.target, scopes, prev_state_ptr, false, targ_v, error)) {
          return Verdict::kMalformedInput;
        }
        const bool trig_hit = (trig_v.kind == TriKind::kBool && trig_v.b);
        const bool targ_hit = (targ_v.kind == TriKind::kBool && targ_v.b);
        if (rule.allow_same_step && trig_hit) {
          tr.seen_q_or_trigger = true;
          tr.gap_obscured = false;
        }
        if (targ_hit) {
          if (tr.gap_obscured) {
            rt.tainted = true;
          } else if (!tr.seen_q_or_trigger) {
            rt.MarkViolation(event.event_id, cur_step,
                             "precedes violated: target observed before trigger");
          }
        }
        if (!rule.allow_same_step && trig_hit) {
          tr.seen_q_or_trigger = true;
          tr.gap_obscured = false;
        }
        break;
      }
      case MonitorRuleKind::kMonotonic: {
        bool tainted = false;
        const FieldMap* map = SelectScope(scopes, prev_state_ptr, rule.scope, false, tainted);
        if (tainted) {
          rt.tainted = true;
          if (rule.per_actor) {
            rt.last_mono_by_actor.erase(event.actor_id);
          } else {
            rt.last_mono_global.reset();
          }
          break;
        }
        if (map == nullptr) {
          break;
        }
        const auto it = map->find(rule.key);
        if (it == map->end() || !std::holds_alternative<std::int64_t>(it->second)) {
          break;
        }
        const std::int64_t cur = std::get<std::int64_t>(it->second);
        std::optional<std::int64_t> prev;
        if (rule.per_actor) {
          const auto mit = rt.last_mono_by_actor.find(event.actor_id);
          if (mit != rt.last_mono_by_actor.end()) {
            prev = mit->second;
          }
        } else {
          prev = rt.last_mono_global;
        }
        if (prev.has_value()) {
          const bool ok = rule.strict ? (cur > *prev) : (cur >= *prev);
          if (!ok) {
            rt.MarkViolation(event.event_id, cur_step,
                             "monotonicity violated on key '" + rule.key +
                                 "': " + Int64ToDecimal(*prev) + " -> " + Int64ToDecimal(cur));
          }
        }
        if (rule.per_actor) {
          if (rt.last_mono_by_actor.size() >= impl_->options.limits.max_tracked_actors &&
              rt.last_mono_by_actor.find(event.actor_id) == rt.last_mono_by_actor.end()) {
            return SetErr(Verdict::kResourceExhaustion, error, "max_tracked_actors_exceeded",
                          "monitor monotonic exceeded max_tracked_actors");
          }
          rt.last_mono_by_actor[event.actor_id] = cur;
        } else {
          rt.last_mono_global = cur;
        }
        break;
      }
      case MonitorRuleKind::kConservation: {
        bool tainted = false;
        const FieldMap* map = SelectScope(scopes, prev_state_ptr, rule.scope, false, tainted);
        if (tainted) {
          rt.tainted = true;
          break;
        }
        if (map == nullptr) {
          break;
        }
        bool all_present = true;
        std::int64_t total = 0;
        for (const std::string& k : rule.lhs_keys) {
          const auto it = map->find(k);
          if (it == map->end() || !std::holds_alternative<std::int64_t>(it->second)) {
            all_present = false;
            break;
          }
          if (!CheckedAddI64(total, std::get<std::int64_t>(it->second), total)) {
            return SetErr(Verdict::kMalformedInput, error, "conservation_overflow",
                          "signed 64-bit overflow in conservation lhs sum");
          }
        }
        if (all_present) {
          for (const std::string& k : rule.rhs_keys) {
            const auto it = map->find(k);
            if (it == map->end() || !std::holds_alternative<std::int64_t>(it->second)) {
              all_present = false;
              break;
            }
            if (!CheckedSubI64(total, std::get<std::int64_t>(it->second), total)) {
              return SetErr(Verdict::kMalformedInput, error, "conservation_overflow",
                            "signed 64-bit overflow in conservation rhs subtraction");
            }
          }
        }
        if (!all_present) {
          if (rule.require_all_keys) {
            rt.MarkViolation(event.event_id, cur_step,
                             "conservation rule missing required key in snapshot");
          }
          break;
        }
        if (total != rule.constant) {
          rt.MarkViolation(event.event_id, cur_step,
                           "conservation violated: got " + Int64ToDecimal(total) + ", expected " +
                               Int64ToDecimal(rule.constant));
        }
        break;
      }
      case MonitorRuleKind::kFifo: {
        if (event.op_descriptor == rule.enqueue_op) {
          if (scopes.input_tainted) {
            rt.tainted = true;
            rt.fifo_desynced = true;
            rt.fifo_queue.clear();
            break;
          }
          const auto it = scopes.input.find(rule.value_key);
          if (it == scopes.input.end()) {
            rt.tainted = true;
            rt.fifo_desynced = true;
            rt.fifo_queue.clear();
            break;
          }
          if (!rt.fifo_desynced) {
            if (rt.fifo_queue.size() >= impl_->options.limits.max_fifo_entries) {
              return SetErr(Verdict::kResourceExhaustion, error, "max_fifo_entries_exceeded",
                            "monitor fifo exceeded max_fifo_entries");
            }
            rt.fifo_queue.push_back(ScalarToKeyString(it->second));
          }
        } else if (event.op_descriptor == rule.dequeue_op) {
          if (scopes.output_tainted) {
            rt.tainted = true;
            rt.fifo_desynced = true;
            rt.fifo_queue.clear();
            break;
          }
          const auto it = scopes.output.find(rule.value_key);
          if (it == scopes.output.end()) {
            rt.tainted = true;
            rt.fifo_desynced = true;
            rt.fifo_queue.clear();
            break;
          }
          if (!rt.fifo_desynced) {
            const std::string got = ScalarToKeyString(it->second);
            if (rt.fifo_queue.empty()) {
              rt.MarkViolation(event.event_id, cur_step, "fifo dequeue from empty queue");
            } else if (rt.fifo_queue.front() != got) {
              rt.MarkViolation(
                  event.event_id, cur_step,
                  "fifo order mismatch: expected " + rt.fifo_queue.front() + ", got " + got);
            } else {
              rt.fifo_queue.pop_front();
            }
          }
        }
        break;
      }
      case MonitorRuleKind::kLinearizable: {
        const bool is_write = (event.op_descriptor == rule.write_op);
        const bool is_read = (event.op_descriptor == rule.read_op);
        if (!is_write && !is_read) {
          break;
        }
        const bool use_state = (rule.scope == MonitorScope::kState);
        const bool tainted = use_state ? scopes.state_tainted
                                       : (is_write ? scopes.input_tainted : scopes.output_tainted);
        if (tainted) {
          rt.tainted = true;
          rt.linear_keys.clear();
          break;
        }
        const FieldMap* primary = use_state
                                      ? (scopes.has_state ? &scopes.state : nullptr)
                                      : (is_write ? (scopes.has_input ? &scopes.input : nullptr)
                                                  : (scopes.has_output ? &scopes.output : nullptr));
        if (primary == nullptr) {
          rt.tainted = true;
          if (is_write) {
            rt.linear_keys.clear();
          }
          break;
        }
        const auto kit = primary->find(rule.key);
        const auto vit = primary->find(rule.version_key);
        if (kit == primary->end() || vit == primary->end() ||
            !std::holds_alternative<std::int64_t>(vit->second)) {
          rt.tainted = true;
          if (is_write) {
            rt.linear_keys.clear();
          }
          break;
        }
        const std::string kstr = ScalarToKeyString(kit->second);
        const std::int64_t ver = std::get<std::int64_t>(vit->second);
        std::optional<std::string> val_str;
        if (!rule.value_key.empty()) {
          const auto val_it = primary->find(rule.value_key);
          if (val_it != primary->end()) {
            val_str = ScalarToKeyString(val_it->second);
          }
        }
        if (rt.linear_keys.size() >= impl_->options.limits.max_tracked_keys &&
            rt.linear_keys.find(kstr) == rt.linear_keys.end()) {
          return SetErr(Verdict::kResourceExhaustion, error, "max_tracked_keys_exceeded",
                        "monitor linearizable exceeded max_tracked_keys");
        }
        LinearState& ls = rt.linear_keys[kstr];
        if (is_write) {
          if (ls.initialized) {
            if (ver < ls.max_version) {
              rt.MarkViolation(event.event_id, cur_step,
                               "linearizable write version regression (lost update)");
            } else if (ver == ls.max_version && val_str.has_value() &&
                       ls.latest_value.has_value() && *val_str != *ls.latest_value) {
              rt.MarkViolation(event.event_id, cur_step,
                               "linearizable conflicting write at same version (lost update)");
            }
          }
          if (!ls.initialized || ver > ls.max_version) {
            ls.initialized = true;
            ls.max_version = ver;
            ls.latest_value = val_str;
          } else if (ver == ls.max_version && val_str.has_value()) {
            ls.latest_value = val_str;
          }
        } else {
          if (ls.initialized) {
            if (ver < ls.max_version) {
              rt.MarkViolation(event.event_id, cur_step,
                               "linearizable stale read: saw version " + Int64ToDecimal(ver) +
                                   " < " + Int64ToDecimal(ls.max_version));
            } else if (ver == ls.max_version && val_str.has_value() &&
                       ls.latest_value.has_value() && *val_str != *ls.latest_value) {
              rt.MarkViolation(event.event_id, cur_step,
                               "linearizable value mismatch at latest version");
            }
          }
        }
        break;
      }
    }

    if (scopes.state_tainted) {
      // Clear previous state on ANY snapshot truncation so non-matching ops
      // (especially action_contract) never retain stale state across a taint.
      rt.have_prev_state = false;
      rt.prev_state.clear();
      rt.prev_state_by_actor.clear();
      if (rule.kind == MonitorRuleKind::kActionContract &&
          ((rule.pre.has_value() && ExprReferencesScope(*rule.pre, MonitorScope::kState)) ||
           (rule.post.has_value() && ExprReferencesScope(*rule.post, MonitorScope::kState)))) {
        rt.tainted = true;
      }
    } else if (scopes.has_state) {
      if (rule.per_actor) {
        if (rt.prev_state_by_actor.size() >= impl_->options.limits.max_tracked_actors &&
            rt.prev_state_by_actor.find(event.actor_id) == rt.prev_state_by_actor.end()) {
          return SetErr(Verdict::kResourceExhaustion, error, "max_tracked_actors_exceeded",
                        "monitor exceeded max_tracked_actors");
        }
        rt.prev_state_by_actor[event.actor_id] = scopes.state;
      } else {
        rt.prev_state = scopes.state;
        rt.have_prev_state = true;
      }
    }
  }
  return Verdict::kClean;
}

Verdict MonitorEngine::Finalize(MonitorReport& out_report, Diagnostic& error) {
  if (!impl_->initialized) {
    return SetErr(Verdict::kInternalError, error, "monitor_not_initialized",
                  "MonitorEngine::Init must be called before Finalize");
  }
  out_report = MonitorReport{};
  out_report.spec_id = impl_->spec.spec_id;
  out_report.spec_hash = impl_->spec_hash;
  out_report.total_events = impl_->step;
  out_report.gap_events = impl_->gap_events;
  out_report.dropped_events = impl_->dropped_events;
  out_report.truncated_events = impl_->truncated_events;
  out_report.saw_gap = impl_->saw_gap;
  out_report.saw_truncation = impl_->saw_truncation;
  out_report.causal_order_checked = impl_->options.enforce_causal_order;
  out_report.causal_order_valid = impl_->causal_order_valid;

  MonitorStatus overall = MonitorStatus::kSatisfied;
  auto note_violation = [&](const std::string& rid, EventId eid, std::uint64_t st,
                            const std::string& reason) {
    overall = MonitorStatus::kViolated;
    if (out_report.first_violating_rule_id.empty()) {
      out_report.first_violating_rule_id = rid;
      out_report.first_violating_event_id = eid;
      out_report.first_violating_step = st;
      out_report.first_violation_reason = reason;
    }
  };

  if (impl_->options.enforce_causal_order && !impl_->causal_order_valid) {
    MonitorRuleReport cr;
    cr.rule_id = "__causal_order__";
    cr.kind = MonitorRuleKind::kAlways;
    cr.status = MonitorStatus::kViolated;
    cr.evaluated_events = impl_->step;
    cr.violating_event_id = impl_->causal_violation_event_id;
    cr.violating_step = impl_->causal_violation_step;
    cr.reason = impl_->causal_violation_reason;
    note_violation(cr.rule_id, cr.violating_event_id, cr.violating_step, cr.reason);
    out_report.rule_reports.push_back(std::move(cr));
  } else if (impl_->options.enforce_causal_order && impl_->causal_gap_obscured) {
    MonitorRuleReport cr;
    cr.rule_id = "__causal_order__";
    cr.kind = MonitorRuleKind::kAlways;
    cr.status = MonitorStatus::kInconclusiveDueToGap;
    cr.evaluated_events = impl_->step;
    cr.reason = "unobserved causal dependency occurred after a discontinuity gap";
    if (overall == MonitorStatus::kSatisfied) {
      overall = MonitorStatus::kInconclusiveDueToGap;
    }
    out_report.rule_reports.push_back(std::move(cr));
  }

  for (std::size_t i = 0U; i < impl_->spec.rules.size(); ++i) {
    const MonitorRule& rule = impl_->spec.rules[i];
    RuleRuntime& rt = impl_->runtimes[i];

    // Check unresolved eventually_within obligations deterministically at trace end.
    if (rule.kind == MonitorRuleKind::kEventuallyWithin) {
      std::optional<PendingObligation> earliest_viol;
      auto consider_queue = [&](const std::deque<PendingObligation>& q) {
        if (!q.empty()) {
          const PendingObligation& ob = q.front();
          if (!ob.saw_gap && !rt.tainted && !impl_->saw_gap) {
            if (!earliest_viol.has_value() || ob.trigger_step < earliest_viol->trigger_step ||
                (ob.trigger_step == earliest_viol->trigger_step &&
                 ob.trigger_event_id < earliest_viol->trigger_event_id)) {
              earliest_viol = ob;
            }
          } else {
            rt.tainted = true;
          }
        }
      };
      if (rule.per_actor) {
        for (const auto& [aid, q] : rt.pending_by_actor) {
          (void)aid;
          consider_queue(q);
        }
      } else {
        consider_queue(rt.pending_global);
      }
      if (earliest_viol.has_value()) {
        rt.MarkViolation(earliest_viol->trigger_event_id, earliest_viol->trigger_step,
                         "eventually_within obligation unresolved at end of trace");
      }
    }

    if (rt.report.status != MonitorStatus::kViolated && (rt.tainted || impl_->saw_gap)) {
      rt.report.status = MonitorStatus::kInconclusiveDueToGap;
      if (rt.report.reason.empty()) {
        rt.report.reason = impl_->saw_gap ? "discontinuity gap prevented complete verification"
                                          : "truncated payload prevented complete verification";
      }
    }
    if (rt.report.status == MonitorStatus::kViolated) {
      note_violation(rt.report.rule_id, rt.report.violating_event_id, rt.report.violating_step,
                     rt.report.reason);
    } else if (rt.report.status == MonitorStatus::kInconclusiveDueToGap &&
               overall == MonitorStatus::kSatisfied) {
      overall = MonitorStatus::kInconclusiveDueToGap;
    }
    out_report.rule_reports.push_back(rt.report);
  }

  if (overall == MonitorStatus::kSatisfied && impl_->saw_gap) {
    overall = MonitorStatus::kInconclusiveDueToGap;
  }
  out_report.status = overall;
  return Verdict::kClean;
}

Verdict CheckTraceWithMonitor(std::span<const CpgEvent> events, const MonitorSpec& spec,
                              const MonitorOptions& options, MonitorReport& out_report,
                              Diagnostic& error) {
  MonitorEngine engine;
  Verdict v = engine.Init(spec, options, error);
  if (v != Verdict::kClean) {
    return v;
  }
  for (const CpgEvent& ev : events) {
    v = engine.FeedEvent(ev, error);
    if (v != Verdict::kClean) {
      return v;
    }
  }
  return engine.Finalize(out_report, error);
}

Verdict CheckFoldedTraceWithMonitor(const FoldedTrace& folded, const MonitorSpec& spec,
                                    const MonitorOptions& options, MonitorReport& out_report,
                                    Diagnostic& error) {
  constexpr std::uint32_t kLossyFlags =
      kFoldFlagLossyCanonicalized | kFoldFlagDropMetadata | kFoldFlagDropSnapshots;
  if ((folded.FeatureFlags() & kLossyFlags) != 0U || folded.Mode() != FoldMode::kBitIdentical) {
    return SetErr(Verdict::kMalformedInput, error, "lossy_folded_trace",
                  "cannot certify monitor invariants over lossy RFTF trace; fold with "
                  "kBitIdentical");
  }
  MonitorEngine engine;
  Verdict v = engine.Init(spec, options, error);
  if (v != Verdict::kClean) {
    return v;
  }
  v = folded.UnfoldToCallback(
      [&](const CpgEvent& ev, Diagnostic& cb_err) { return engine.FeedEvent(ev, cb_err); }, error);
  if (v != Verdict::kClean) {
    return v;
  }
  return engine.Finalize(out_report, error);
}

Verdict CheckCpgReaderWithMonitor(CpgStreamReader& reader, const MonitorSpec& spec,
                                  const MonitorOptions& options, MonitorReport& out_report,
                                  Diagnostic& error) {
  MonitorEngine engine;
  Verdict v = engine.Init(spec, options, error);
  if (v != Verdict::kClean) {
    return v;
  }
  CpgEvent ev;
  for (;;) {
    CpgReadStatus st = CpgReadStatus::kEvent;
    const Verdict rv = reader.NextEvent(ev, st, error);
    if (rv != Verdict::kClean) {
      return rv;
    }
    if (st == CpgReadStatus::kEndOfFile) {
      break;
    }
    v = engine.FeedEvent(ev, error);
    if (v != Verdict::kClean) {
      return v;
    }
  }
  if (reader.EofStatus() != CpgEofStatus::kEofComplete) {
    return SetErr(Verdict::kMalformedInput, error, "incomplete_cpg_stream",
                  "RFTB stream is truncated or missing verified EOF trailer");
  }
  return engine.Finalize(out_report, error);
}

}  // namespace replayfold
