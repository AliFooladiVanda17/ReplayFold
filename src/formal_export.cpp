#include "replayfold/formal_export.hpp"

#include "json_strict.hpp"
#include "replayfold/merkle.hpp"
#include "replayfold/monitor.hpp"
#include "safe_io.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <map>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace replayfold {
namespace {

Verdict SetExportErr(Verdict v, Diagnostic& error, std::string code, std::string msg) {
  error.code = std::move(code);
  error.message = std::move(msg);
  error.line = 0U;
  error.col = 0U;
  error.event_id = 0ULL;
  return v;
}

std::string SanitizeComment(std::string_view raw) {
  std::string out;
  out.reserve(raw.size());
  for (const char ch : raw) {
    const unsigned char u = static_cast<unsigned char>(ch);
    if (u < 0x20U || u == 0x7FU) {
      out.push_back(' ');
    } else {
      out.push_back(ch);
    }
  }
  return out;
}

bool IsTlaReservedWord(std::string_view s) noexcept {
  static constexpr std::string_view kReserved[] = {
      "ASSUME",   "ASSUMPTION", "AXIOM",     "BOOLEAN",     "BY",       "CASE",      "CHOOSE",
      "CONSTANT", "CONSTANTS",  "COROLLARY", "DEF",         "DEFINE",   "DEFS",      "DOMAIN",
      "ELSE",     "ENABLED",    "EXCEPT",    "EXTENDS",     "FALSE",    "IF",        "IN",
      "INSTANCE", "LET",        "LOCAL",     "MODULE",      "NEW",      "OBVIOUS",   "OMITTED",
      "OTHER",    "PICK",       "PROOF",     "PROPOSITION", "PROVE",    "QED",       "RECURSIVE",
      "SF_",      "STATE",      "STRING",    "SUBSET",      "SUFFICES", "TAKE",      "THEN",
      "THEOREM",  "TRUE",       "UNCHANGED", "UNION",       "VARIABLE", "VARIABLES", "WF_",
      "WITH",     "WITNESS",
  };
  for (const std::string_view w : kReserved) {
    if (s == w) {
      return true;
    }
  }
  return false;
}

std::string SanitizeIdent(std::string_view raw, std::string_view fallback) {
  std::string out;
  out.reserve(raw.size() + 4U);
  for (const char ch : raw) {
    if (std::isalnum(static_cast<unsigned char>(ch)) != 0 || ch == '_') {
      out.push_back(ch);
    } else {
      out.push_back('_');
    }
  }
  if (out.empty()) {
    return std::string(fallback);
  }
  if (std::isdigit(static_cast<unsigned char>(out[0])) != 0 || out[0] == '_') {
    out.insert(out.begin(), 'v');
    out.insert(out.begin() + 1, '_');
  }
  if (IsTlaReservedWord(out)) {
    out = "m_" + out;
  }
  return out;
}

std::string FormatSmtInt(std::int64_t val) {
  if (val >= 0) {
    return Int64ToDecimal(val);
  }
  if (val == std::numeric_limits<std::int64_t>::min()) {
    return "(- 9223372036854775808)";
  }
  return "(- " + Int64ToDecimal(-val) + ")";
}

std::string EscapeTlaString(std::string_view s) {
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out;
  out.reserve(s.size());
  for (const char ch : s) {
    const unsigned char u = static_cast<unsigned char>(ch);
    if (ch == '\\') {
      out += "\\\\";
    } else if (ch == '"') {
      out += "\\\"";
    } else if (ch == '\n') {
      out += "\\n";
    } else if (ch == '\r') {
      out += "\\r";
    } else if (ch == '\t') {
      out += "\\t";
    } else if (u < 0x20U || u == 0x7FU) {
      out += "\\x";
      out.push_back(kHex[(u >> 4U) & 0x0FU]);
      out.push_back(kHex[u & 0x0FU]);
    } else {
      out.push_back(ch);
    }
  }
  return out;
}

// Compact single-line canonical JSON serializer so pretty-printed input payloads
// never emit embedded newlines into trace.ndjson.
void AppendCompactJson(const JsonValue& v, std::string& out) {
  if (v.IsNull()) {
    out += "null";
  } else if (v.IsBool()) {
    out += (v.AsBool() ? "true" : "false");
  } else if (v.IsNumber()) {
    out += v.AsNumber().raw;
  } else if (v.IsString()) {
    out.push_back('"');
    out += JsonEscapeString(v.AsString());
    out.push_back('"');
  } else if (v.IsArray()) {
    out.push_back('[');
    const auto& arr = v.AsArray();
    for (std::size_t i = 0U; i < arr.size(); ++i) {
      if (i > 0U) {
        out.push_back(',');
      }
      AppendCompactJson(arr[i], out);
    }
    out.push_back(']');
  } else if (v.IsObject()) {
    out.push_back('{');
    const auto& obj = v.AsObject();
    for (std::size_t i = 0U; i < obj.size(); ++i) {
      if (i > 0U) {
        out.push_back(',');
      }
      out.push_back('"');
      out += JsonEscapeString(obj[i].first);
      out += "\":";
      AppendCompactJson(obj[i].second, out);
    }
    out.push_back('}');
  }
}

struct ParsedFlatPayload {
  std::map<std::string, std::int64_t> ints;
  std::map<std::string, bool> bools;
  std::map<std::string, std::string> strings;
  std::string compact_json_or_empty;
};

Verdict ParseFlatJsonStrict(std::span<const std::uint8_t> bytes, ParsedFlatPayload& out,
                            Diagnostic& error) {
  out = ParsedFlatPayload{};
  if (bytes.empty()) {
    return Verdict::kClean;
  }
  constexpr std::size_t kMaxPayloadBytes = 256ULL * 1024ULL;
  if (bytes.size() > kMaxPayloadBytes) {
    return SetExportErr(Verdict::kResourceExhaustion, error, "payload_too_large",
                        "event JSON payload exceeds 256 KiB export limit");
  }
  const std::string_view sv(reinterpret_cast<const char*>(bytes.data()), bytes.size());
  Limits jlim;
  jlim.max_file_bytes = kMaxPayloadBytes;
  jlim.max_line_bytes = kMaxPayloadBytes;
  jlim.max_nesting_depth = 8U;
  jlim.max_object_keys = 128U;
  jlim.max_string_bytes = 4096U;
  const JsonParseResult pr = ParseStrictJson(sv, jlim);
  if (pr.verdict == Verdict::kResourceExhaustion) {
    return SetExportErr(
        Verdict::kResourceExhaustion, error, "payload_limit_exceeded",
        pr.error.message.empty() ? "event JSON payload exceeds parser limits" : pr.error.message);
  }
  if (pr.verdict != Verdict::kClean || !pr.value.has_value() || !pr.value->IsObject()) {
    return SetExportErr(
        Verdict::kMalformedInput, error, "invalid_event_json",
        pr.error.message.empty() ? "event payload must be a strict JSON object" : pr.error.message);
  }
  AppendCompactJson(*pr.value, out.compact_json_or_empty);
  for (const auto& [k, v] : pr.value->AsObject()) {
    if (v.IsBool()) {
      out.bools.emplace(k, v.AsBool());
    } else if (v.IsString()) {
      out.strings.emplace(k, v.AsString());
    } else if (v.IsNumber() && v.AsNumber().is_integer && v.AsNumber().int_val.has_value()) {
      out.ints.emplace(k, *v.AsNumber().int_val);
    }
  }
  return Verdict::kClean;
}

enum class SmtSort : std::uint8_t {
  kUnknown = 0U,
  kInt = 1U,
  kBool = 2U,
};

struct SmtExprResult {
  std::string text;
  SmtSort sort = SmtSort::kUnknown;
};

struct StepStateVars {
  std::map<std::string, std::string> int_var_name;
  std::map<std::string, std::string> bool_var_name;
};

SmtExprResult SmtExprForNode(const MonitorExpr& expr, const StepStateVars& state_vars,
                             const ParsedFlatPayload& state_p, const ParsedFlatPayload& input_p,
                             const ParsedFlatPayload& output_p, bool& ok_grounded,
                             std::string& skip_reason) {
  switch (expr.op) {
    case MonitorExprOp::kIntConst:
      return {FormatSmtInt(expr.int_val), SmtSort::kInt};
    case MonitorExprOp::kBoolConst:
      return {expr.bool_val ? "true" : "false", SmtSort::kBool};
    case MonitorExprOp::kStringConst:
      ok_grounded = false;
      skip_reason = "string_predicate_unmodeled";
      return {"true", SmtSort::kUnknown};
    case MonitorExprOp::kHasKey: {
      if (expr.scope == MonitorScope::kMeta) {
        ok_grounded = false;
        skip_reason = "meta_scope_unmodeled";
        return {"true", SmtSort::kUnknown};
      }
      const ParsedFlatPayload* p =
          (expr.scope == MonitorScope::kState)
              ? &state_p
              : ((expr.scope == MonitorScope::kInput) ? &input_p : &output_p);
      const bool present = (p->ints.count(expr.key) > 0U || p->bools.count(expr.key) > 0U ||
                            p->strings.count(expr.key) > 0U);
      return {present ? "true" : "false", SmtSort::kBool};
    }
    case MonitorExprOp::kFieldRef: {
      if (expr.scope == MonitorScope::kMeta) {
        ok_grounded = false;
        skip_reason = "meta_scope_unmodeled";
        return {"0", SmtSort::kUnknown};
      }
      if (expr.scope == MonitorScope::kState) {
        if (const auto iit = state_vars.int_var_name.find(expr.key);
            iit != state_vars.int_var_name.end()) {
          return {iit->second, SmtSort::kInt};
        }
        if (const auto bit = state_vars.bool_var_name.find(expr.key);
            bit != state_vars.bool_var_name.end()) {
          return {bit->second, SmtSort::kBool};
        }
        ok_grounded = false;
        skip_reason = "missing_or_string_state_field";
        return {"0", SmtSort::kUnknown};
      }
      const ParsedFlatPayload* p = (expr.scope == MonitorScope::kInput) ? &input_p : &output_p;
      if (const auto iit = p->ints.find(expr.key); iit != p->ints.end()) {
        return {FormatSmtInt(iit->second), SmtSort::kInt};
      }
      if (const auto bit = p->bools.find(expr.key); bit != p->bools.end()) {
        return {bit->second ? "true" : "false", SmtSort::kBool};
      }
      ok_grounded = false;
      skip_reason = "missing_or_string_io_field";
      return {"0", SmtSort::kUnknown};
    }
    case MonitorExprOp::kNot: {
      if (expr.children.size() != 1U) {
        ok_grounded = false;
        skip_reason = "malformed_expr_arity";
        return {"true", SmtSort::kUnknown};
      }
      const SmtExprResult c = SmtExprForNode(expr.children[0], state_vars, state_p, input_p,
                                             output_p, ok_grounded, skip_reason);
      if (c.sort != SmtSort::kBool) {
        ok_grounded = false;
        if (skip_reason.empty()) {
          skip_reason = "sort_mismatch";
        }
        return {"true", SmtSort::kUnknown};
      }
      return {"(not " + c.text + ")", SmtSort::kBool};
    }
    case MonitorExprOp::kAnd:
    case MonitorExprOp::kOr: {
      if (expr.children.empty()) {
        ok_grounded = false;
        skip_reason = "malformed_expr_arity";
        return {"true", SmtSort::kUnknown};
      }
      std::string s = (expr.op == MonitorExprOp::kAnd) ? "(and" : "(or";
      for (const MonitorExpr& ch : expr.children) {
        const SmtExprResult c =
            SmtExprForNode(ch, state_vars, state_p, input_p, output_p, ok_grounded, skip_reason);
        if (c.sort != SmtSort::kBool) {
          ok_grounded = false;
          if (skip_reason.empty()) {
            skip_reason = "sort_mismatch";
          }
          return {"true", SmtSort::kUnknown};
        }
        s += " ";
        s += c.text;
      }
      s += ")";
      return {s, SmtSort::kBool};
    }
    case MonitorExprOp::kEq:
    case MonitorExprOp::kNe: {
      if (expr.children.size() != 2U) {
        ok_grounded = false;
        skip_reason = "malformed_expr_arity";
        return {"true", SmtSort::kUnknown};
      }
      const SmtExprResult a = SmtExprForNode(expr.children[0], state_vars, state_p, input_p,
                                             output_p, ok_grounded, skip_reason);
      const SmtExprResult b = SmtExprForNode(expr.children[1], state_vars, state_p, input_p,
                                             output_p, ok_grounded, skip_reason);
      if (a.sort == SmtSort::kUnknown || a.sort != b.sort) {
        ok_grounded = false;
        if (skip_reason.empty()) {
          skip_reason = "sort_mismatch";
        }
        return {"true", SmtSort::kUnknown};
      }
      if (expr.op == MonitorExprOp::kNe) {
        return {"(not (= " + a.text + " " + b.text + "))", SmtSort::kBool};
      }
      return {"(= " + a.text + " " + b.text + ")", SmtSort::kBool};
    }
    case MonitorExprOp::kLt:
    case MonitorExprOp::kLe:
    case MonitorExprOp::kGt:
    case MonitorExprOp::kGe:
    case MonitorExprOp::kAdd:
    case MonitorExprOp::kSub: {
      if (expr.children.size() != 2U) {
        ok_grounded = false;
        skip_reason = "malformed_expr_arity";
        return {"true", SmtSort::kUnknown};
      }
      const SmtExprResult a = SmtExprForNode(expr.children[0], state_vars, state_p, input_p,
                                             output_p, ok_grounded, skip_reason);
      const SmtExprResult b = SmtExprForNode(expr.children[1], state_vars, state_p, input_p,
                                             output_p, ok_grounded, skip_reason);
      if (a.sort != SmtSort::kInt || b.sort != SmtSort::kInt) {
        ok_grounded = false;
        if (skip_reason.empty()) {
          skip_reason = "sort_mismatch";
        }
        return {"0", SmtSort::kUnknown};
      }
      if (expr.op == MonitorExprOp::kAdd) {
        return {"(+ " + a.text + " " + b.text + ")", SmtSort::kInt};
      }
      if (expr.op == MonitorExprOp::kSub) {
        return {"(- " + a.text + " " + b.text + ")", SmtSort::kInt};
      }
      const char* sym = "<";
      if (expr.op == MonitorExprOp::kLe) {
        sym = "<=";
      } else if (expr.op == MonitorExprOp::kGt) {
        sym = ">";
      } else if (expr.op == MonitorExprOp::kGe) {
        sym = ">=";
      }
      return {std::string("(") + sym + " " + a.text + " " + b.text + ")", SmtSort::kBool};
    }
  }
  ok_grounded = false;
  skip_reason = "unknown_expr_op";
  return {"true", SmtSort::kUnknown};
}

}  // namespace

Verdict ExportTlaTrace(std::span<const CpgEvent> events, const MonitorSpec* optional_spec,
                       std::string_view module_name, TlaExportArtifacts& out, Diagnostic& error) {
  out = TlaExportArtifacts{};
  const std::string clean_mod = SanitizeIdent(module_name, "ReplayFoldTrace");

  MerkleTree tree;
  const Verdict mv = MerkleTree::BuildFromEvents(events, tree, error);
  if (mv != Verdict::kClean) {
    return mv;
  }
  out.trace_merkle_root = tree.Root();
  if (optional_spec != nullptr) {
    out.spec_hash = ComputeMonitorSpecHash(*optional_spec);
  }

  std::set<std::string> state_keys;
  std::set<std::string> op_names;
  std::vector<ParsedFlatPayload> parsed_states(events.size());
  std::vector<ParsedFlatPayload> parsed_inputs(events.size());
  std::vector<ParsedFlatPayload> parsed_outputs(events.size());

  // 1. Emit deterministic single-line NDJSON action trace.
  std::string ndjson;
  std::vector<std::uint8_t> leaf_buf;
  for (std::size_t i = 0U; i < events.size(); ++i) {
    const CpgEvent& ev = events[i];
    const bool is_gap = (ev.kind == CpgEventKind::kDiscontinuityGap || ev.gap.has_value());
    if ((ev.event_flags & kCpgFlagSnapshotTruncated) == 0U) {
      const Verdict pv = ParseFlatJsonStrict(ev.state_snapshot_bytes, parsed_states[i], error);
      if (pv != Verdict::kClean) {
        error.event_id = ev.event_id;
        return pv;
      }
      for (const auto& [k, v] : parsed_states[i].ints) {
        (void)v;
        state_keys.insert(k);
      }
      for (const auto& [k, v] : parsed_states[i].bools) {
        (void)v;
        state_keys.insert(k);
      }
      for (const auto& [k, v] : parsed_states[i].strings) {
        (void)v;
        state_keys.insert(k);
      }
    }
    if ((ev.event_flags & kCpgFlagInputTruncated) == 0U) {
      const Verdict pv = ParseFlatJsonStrict(ev.input_bytes, parsed_inputs[i], error);
      if (pv != Verdict::kClean) {
        error.event_id = ev.event_id;
        return pv;
      }
    }
    if ((ev.event_flags & kCpgFlagOutputTruncated) == 0U) {
      const Verdict pv = ParseFlatJsonStrict(ev.output_bytes, parsed_outputs[i], error);
      if (pv != Verdict::kClean) {
        error.event_id = ev.event_id;
        return pv;
      }
    }
    op_names.insert(ev.op_descriptor);
    EncodeCanonicalEventLeaf(ev, leaf_buf);
    const Digest256 leaf_d = HashLeaf(leaf_buf);

    ndjson += "{\"step\":";
    ndjson += Uint64ToDecimal(static_cast<std::uint64_t>(i));
    ndjson += ",\"event_id\":\"";
    ndjson += Uint64ToDecimal(ev.event_id);
    ndjson += "\",\"actor_id\":\"";
    ndjson += Uint64ToDecimal(ev.actor_id);
    ndjson += "\",\"seq_in_actor\":\"";
    ndjson += Uint64ToDecimal(ev.seq_in_actor);
    ndjson += "\",\"kind\":\"";
    ndjson += ToString(ev.kind);
    ndjson += "\",\"op\":\"";
    ndjson += JsonEscapeString(ev.op_descriptor);
    ndjson += "\",\"causal_deps\":[";
    for (std::size_t d = 0U; d < ev.causal_deps.size(); ++d) {
      if (d > 0U) {
        ndjson += ',';
      }
      ndjson += '"';
      ndjson += Uint64ToDecimal(ev.causal_deps[d]);
      ndjson += '"';
    }
    ndjson += "],\"has_gap\":";
    ndjson += (is_gap ? "true" : "false");
    ndjson += ",\"truncated_flags\":";
    ndjson += Uint64ToDecimal(static_cast<std::uint64_t>(
        ev.event_flags &
        (kCpgFlagInputTruncated | kCpgFlagOutputTruncated | kCpgFlagSnapshotTruncated)));
    ndjson += ",\"state\":";
    ndjson += parsed_states[i].compact_json_or_empty.empty()
                  ? "null"
                  : parsed_states[i].compact_json_or_empty;
    ndjson += ",\"input\":";
    ndjson += parsed_inputs[i].compact_json_or_empty.empty()
                  ? "null"
                  : parsed_inputs[i].compact_json_or_empty;
    ndjson += ",\"output\":";
    ndjson += parsed_outputs[i].compact_json_or_empty.empty()
                  ? "null"
                  : parsed_outputs[i].compact_json_or_empty;
    ndjson += ",\"merkle_leaf_hex\":\"";
    ndjson += DigestToHex(leaf_d);
    ndjson += "\"}\n";
  }
  out.ndjson_trace = std::move(ndjson);

  // Build injective sanitized identifier map for state keys.
  std::map<std::string, std::string> state_sym;
  std::set<std::string> used_syms = {"step", "last_op", "saw_gap", "saw_trunc", "seen_ids"};
  for (const std::string& k : state_keys) {
    std::string cand = "sv_" + SanitizeIdent(k, "field");
    std::size_t suffix = 0U;
    while (used_syms.count(cand) > 0U) {
      ++suffix;
      cand = "sv_" + SanitizeIdent(k, "field") + "_" + std::to_string(suffix);
    }
    used_syms.insert(cand);
    state_sym.emplace(k, cand);
  }

  // 2. Emit self-contained TLA+ structural trace-validation module.
  std::string tla;
  tla += "---- MODULE " + clean_mod + " ----\n";
  tla += "EXTENDS Integers, Sequences, FiniteSets\n\n";
  tla += "\\* Generated deterministically by ReplayFold.\n";
  tla += "\\* Structural trace-validation harness: checks step progression, causal\n";
  tla += "\\* seen_ids prerequisites, and gap/truncation flags (full 10-rule\n";
  tla += "\\* MonitorSpec semantics are evaluated by ReplayFold's native MonitorEngine).\n";
  tla += "\\* trace_merkle_root: " + DigestToHex(out.trace_merkle_root) + "\n";
  if (out.spec_hash.has_value()) {
    tla += "\\* spec_id: " + SanitizeComment(optional_spec->spec_id) + "\n";
    tla += "\\* spec_hash: " + DigestToHex(*out.spec_hash) + "\n";
    for (const MonitorRule& r : optional_spec->rules) {
      tla +=
          "\\* spec_rule: " + SanitizeComment(r.id) + " (" + std::string(ToString(r.kind)) + ")\n";
    }
  }
  for (const auto& [raw, sym] : state_sym) {
    tla += "\\* field_map: " + sym + " <- \"" + EscapeTlaString(raw) + "\"\n";
  }
  tla += "\nVARIABLES step, last_op, saw_gap, saw_trunc, seen_ids";
  for (const auto& [raw, sym] : state_sym) {
    (void)raw;
    tla += ", " + sym;
  }
  tla += "\n\nvars == <<step, last_op, saw_gap, saw_trunc, seen_ids";
  for (const auto& [raw, sym] : state_sym) {
    (void)raw;
    tla += ", " + sym;
  }
  tla += ">>\n\n";

  tla += "Init ==\n";
  tla += "  /\\ step = 0\n";
  tla += "  /\\ last_op = \"__init__\"\n";
  tla += "  /\\ saw_gap = FALSE\n";
  tla += "  /\\ saw_trunc = FALSE\n";
  tla += "  /\\ seen_ids = {}\n";
  for (const auto& [raw, sym] : state_sym) {
    (void)raw;
    tla += "  /\\ " + sym + " = \"__unset__\"\n";
  }
  tla += "\n";

  tla += "TraceLen == " + Uint64ToDecimal(static_cast<std::uint64_t>(events.size())) + "\n\n";
  tla += "Next ==\n";
  if (events.empty()) {
    tla += "  UNCHANGED vars\n\n";
  } else {
    for (std::size_t i = 0U; i < events.size(); ++i) {
      const CpgEvent& ev = events[i];
      const bool is_gap = (ev.kind == CpgEventKind::kDiscontinuityGap || ev.gap.has_value());
      const bool snap_trunc = (ev.event_flags & kCpgFlagSnapshotTruncated) != 0U;
      const bool any_trunc = (ev.event_flags & (kCpgFlagInputTruncated | kCpgFlagOutputTruncated |
                                                kCpgFlagSnapshotTruncated)) != 0U;
      tla += "  \\/ ( /\\ step = " + std::to_string(i) + "\n";
      tla += "       /\\ step' = " + std::to_string(i + 1U) + "\n";
      tla += "       /\\ last_op' = \"" + EscapeTlaString(ev.op_descriptor) + "\"\n";
      tla +=
          std::string("       /\\ saw_gap' = (saw_gap \\/ ") + (is_gap ? "TRUE" : "FALSE") + ")\n";
      tla += std::string("       /\\ saw_trunc' = (saw_trunc \\/ ") +
             (any_trunc ? "TRUE" : "FALSE") + ")\n";
      tla += "       /\\ seen_ids' = seen_ids \\cup {" + Uint64ToDecimal(ev.event_id) + "}\n";
      if (!ev.causal_deps.empty()) {
        tla += "       /\\ {";
        for (std::size_t d = 0U; d < ev.causal_deps.size(); ++d) {
          if (d > 0U) {
            tla += ", ";
          }
          tla += Uint64ToDecimal(ev.causal_deps[d]);
        }
        tla += "} \\subseteq seen_ids\n";
      }
      for (const auto& [raw, sym] : state_sym) {
        if (snap_trunc) {
          // Never stutter stale state across a truncated snapshot.
          tla += "       /\\ " + sym + "' = \"__unset__\"\n";
        } else if (const auto iit = parsed_states[i].ints.find(raw);
                   iit != parsed_states[i].ints.end()) {
          tla += "       /\\ " + sym + "' = " + Int64ToDecimal(iit->second) + "\n";
        } else if (const auto bit = parsed_states[i].bools.find(raw);
                   bit != parsed_states[i].bools.end()) {
          tla += "       /\\ " + sym + "' = " + (bit->second ? "TRUE" : "FALSE") + "\n";
        } else if (const auto sit = parsed_states[i].strings.find(raw);
                   sit != parsed_states[i].strings.end()) {
          tla += "       /\\ " + sym + "' = \"" + EscapeTlaString(sit->second) + "\"\n";
        } else {
          tla += "       /\\ " + sym + "' = " + sym + "\n";
        }
      }
      tla += "     )\n";
    }
    tla += "  \\/ (step = TraceLen /\\ UNCHANGED vars)\n\n";
  }

  tla += "Spec == Init /\\ [][Next]_vars\n\n";
  tla += "KnownOps == {";
  bool first_op = true;
  for (const std::string& op : op_names) {
    if (!first_op) {
      tla += ", ";
    }
    first_op = false;
    tla += "\"" + EscapeTlaString(op) + "\"";
  }
  tla += "}\n\n";
  tla += "TypeOK ==\n";
  tla += "  /\\ step \\in 0..TraceLen\n";
  tla += "  /\\ saw_gap \\in BOOLEAN\n";
  tla += "  /\\ saw_trunc \\in BOOLEAN\n";
  tla += "  /\\ (step = 0 \\/ last_op \\in KnownOps)\n\n";
  tla += "NoGapCertified == ~saw_gap\n";
  tla += "NoTruncationCertified == ~saw_trunc\n";
  tla += "TraceValidated == TypeOK\n\n";
  tla += "====\n";
  out.tla_module = std::move(tla);

  // 3. Emit matching TLC configuration file.
  std::string cfg;
  cfg += "SPECIFICATION Spec\n";
  cfg += "INVARIANT TypeOK\n";
  cfg += "INVARIANT TraceValidated\n";
  out.tla_cfg = std::move(cfg);
  return Verdict::kClean;
}

Verdict WriteTlaExportDirectory(const TlaExportArtifacts& artifacts,
                                const std::filesystem::path& out_dir, bool force_overwrite,
                                Diagnostic& error) {
  const Verdict dv = EnsureRealDirectorySafe(out_dir, error);
  if (dv != Verdict::kClean) {
    return dv;
  }
  auto to_span = [](std::string_view s) {
    return std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(s.data()), s.size());
  };
  Verdict v = WriteBytesFileSafe(out_dir / "trace.ndjson", to_span(artifacts.ndjson_trace),
                                 force_overwrite, error);
  if (v != Verdict::kClean) {
    return v;
  }
  v = WriteBytesFileSafe(out_dir / "TraceSpec.tla", to_span(artifacts.tla_module), force_overwrite,
                         error);
  if (v != Verdict::kClean) {
    return v;
  }
  return WriteBytesFileSafe(out_dir / "TraceSpec.cfg", to_span(artifacts.tla_cfg), force_overwrite,
                            error);
}

Verdict ExportSmtLib2(std::span<const CpgEvent> events, const MonitorSpec& spec,
                      SmtExportArtifact& out, Diagnostic& error) {
  out = SmtExportArtifact{};
  MerkleTree tree;
  const Verdict mv = MerkleTree::BuildFromEvents(events, tree, error);
  if (mv != Verdict::kClean) {
    return mv;
  }
  out.trace_merkle_root = tree.Root();
  out.spec_hash = ComputeMonitorSpecHash(spec);
  out.event_count = events.size();

  std::vector<ParsedFlatPayload> states(events.size());
  std::vector<ParsedFlatPayload> inputs(events.size());
  std::vector<ParsedFlatPayload> outputs(events.size());
  std::vector<StepStateVars> step_vars(events.size());
  std::map<std::string, std::string> state_sym;
  std::set<std::string> used_syms;
  std::unordered_map<EventId, std::size_t> id_to_idx;
  id_to_idx.reserve(events.size());

  auto intern_sym = [&](const std::string& k, std::string_view fallback) -> std::string {
    const auto it = state_sym.find(k);
    if (it != state_sym.end()) {
      return it->second;
    }
    std::string s = SanitizeIdent(k, fallback);
    std::size_t n = 0U;
    while (used_syms.count(s) > 0U) {
      ++n;
      s = SanitizeIdent(k, fallback) + "_" + std::to_string(n);
    }
    used_syms.insert(s);
    state_sym.emplace(k, s);
    return s;
  };

  for (std::size_t i = 0U; i < events.size(); ++i) {
    id_to_idx.emplace(events[i].event_id, i);
    const CpgEvent& ev = events[i];
    if (ev.kind == CpgEventKind::kDiscontinuityGap || ev.gap.has_value()) {
      ++out.gap_count;
    }
    if ((ev.event_flags & kCpgFlagSnapshotTruncated) == 0U) {
      const Verdict pv = ParseFlatJsonStrict(ev.state_snapshot_bytes, states[i], error);
      if (pv != Verdict::kClean) {
        error.event_id = ev.event_id;
        return pv;
      }
      for (const auto& [k, v] : states[i].ints) {
        (void)v;
        const std::string sym = intern_sym(k, "var");
        const std::string vname = "s_" + std::to_string(i) + "_" + sym + "_i";
        step_vars[i].int_var_name.emplace(k, vname);
      }
      for (const auto& [k, v] : states[i].bools) {
        (void)v;
        const std::string sym = intern_sym(k, "flag");
        const std::string vname = "s_" + std::to_string(i) + "_" + sym + "_b";
        step_vars[i].bool_var_name.emplace(k, vname);
      }
    }
    if ((ev.event_flags & kCpgFlagInputTruncated) == 0U) {
      const Verdict pv = ParseFlatJsonStrict(ev.input_bytes, inputs[i], error);
      if (pv != Verdict::kClean) {
        error.event_id = ev.event_id;
        return pv;
      }
    }
    if ((ev.event_flags & kCpgFlagOutputTruncated) == 0U) {
      const Verdict pv = ParseFlatJsonStrict(ev.output_bytes, outputs[i], error);
      if (pv != Verdict::kClean) {
        error.event_id = ev.event_id;
        return pv;
      }
    }
  }

  std::string smt;
  smt += "; Generated deterministically by ReplayFold SMT-LIB2 Exporter\n";
  smt += "; trace_merkle_root: " + DigestToHex(out.trace_merkle_root) + "\n";
  smt += "; spec_id: " + SanitizeComment(spec.spec_id) + "\n";
  smt += "; spec_hash: " + DigestToHex(out.spec_hash) + "\n";
  smt += "; gap_count: " + std::to_string(out.gap_count) + "\n";
  smt += "(set-logic QF_LIA)\n";
  smt += "(set-option :produce-models true)\n\n";

  // Declare causal happens-before position variables, gap/trunc flags, and per-step typed vars.
  for (std::size_t i = 0U; i < events.size(); ++i) {
    const CpgEvent& ev = events[i];
    const bool is_gap = (ev.kind == CpgEventKind::kDiscontinuityGap || ev.gap.has_value());
    const bool is_trunc = (ev.event_flags & (kCpgFlagInputTruncated | kCpgFlagOutputTruncated |
                                             kCpgFlagSnapshotTruncated)) != 0U;
    smt += "(declare-const pos_" + std::to_string(i) + " Int)\n";
    smt += "(declare-const is_gap_" + std::to_string(i) + " Bool)\n";
    smt += "(declare-const is_trunc_" + std::to_string(i) + " Bool)\n";
    smt += std::string("(assert (= is_gap_") + std::to_string(i) + " " +
           (is_gap ? "true" : "false") + "))\n";
    smt += std::string("(assert (= is_trunc_") + std::to_string(i) + " " +
           (is_trunc ? "true" : "false") + "))\n";
    smt += "(assert (and (>= pos_" + std::to_string(i) + " 0) (< pos_" + std::to_string(i) + " " +
           std::to_string(events.size()) + ")))\n";

    for (const auto& [k, vname] : step_vars[i].int_var_name) {
      smt += "(declare-const " + vname + " Int)\n";
      smt += "(assert (= " + vname + " " + FormatSmtInt(states[i].ints.at(k)) + "))\n";
    }
    for (const auto& [k, vname] : step_vars[i].bool_var_name) {
      smt += "(declare-const " + vname + " Bool)\n";
      smt += std::string("(assert (= ") + vname + " " + (states[i].bools.at(k) ? "true" : "false") +
             "))\n";
    }
  }

  // Scoped causal happens-before consistency check so a cyclic DAG cannot mask
  // invariant violations or gap/truncation terms with false unsat.
  smt += "\n; Scoped causal happens-before consistency check (unsat => cycle/self-loop)\n";
  smt += "(push 1)\n";
  for (std::size_t i = 0U; i < events.size(); ++i) {
    for (const EventId dep : events[i].causal_deps) {
      const auto it = id_to_idx.find(dep);
      if (it != id_to_idx.end()) {
        smt +=
            "(assert (< pos_" + std::to_string(it->second) + " pos_" + std::to_string(i) + "))\n";
        ++out.causal_edge_count;
      }
    }
  }
  std::map<ActorId, std::vector<std::size_t>> by_actor;
  for (std::size_t i = 0U; i < events.size(); ++i) {
    by_actor[events[i].actor_id].push_back(i);
  }
  for (auto& [aid, idxs] : by_actor) {
    (void)aid;
    std::sort(idxs.begin(), idxs.end(), [&](std::size_t a, std::size_t b) {
      return events[a].seq_in_actor < events[b].seq_in_actor;
    });
    for (std::size_t k = 1U; k < idxs.size(); ++k) {
      if (events[idxs[k - 1U]].seq_in_actor < events[idxs[k]].seq_in_actor) {
        smt += "(assert (< pos_" + std::to_string(idxs[k - 1U]) + " pos_" +
               std::to_string(idxs[k]) + "))\n";
        ++out.causal_edge_count;
      }
    }
  }
  smt += "(check-sat)\n";
  smt += "(pop 1)\n";

  // Encode negated invariant violation queries (SAT == violation, gap, or truncation).
  std::set<std::string> skipped_notes;
  std::vector<std::string> viol_terms;
  for (const MonitorRule& r : spec.rules) {
    if (r.kind != MonitorRuleKind::kStateInvariant && r.kind != MonitorRuleKind::kAlways &&
        r.kind != MonitorRuleKind::kConservation) {
      skipped_notes.insert(SanitizeComment(r.id) +
                           " (unsupported_rule_kind:" + std::string(ToString(r.kind)) + ")");
    }
  }

  for (std::size_t i = 0U; i < events.size(); ++i) {
    const CpgEvent& ev = events[i];
    const bool is_gap = (ev.kind == CpgEventKind::kDiscontinuityGap || ev.gap.has_value());
    const bool is_trunc = (ev.event_flags & (kCpgFlagInputTruncated | kCpgFlagOutputTruncated |
                                             kCpgFlagSnapshotTruncated)) != 0U;
    if (is_gap) {
      viol_terms.push_back("is_gap_" + std::to_string(i));
      continue;
    }
    if (is_trunc) {
      viol_terms.push_back("is_trunc_" + std::to_string(i));
    }
    for (const MonitorRule& r : spec.rules) {
      if ((r.kind == MonitorRuleKind::kStateInvariant || r.kind == MonitorRuleKind::kAlways) &&
          r.expr.has_value()) {
        if (r.kind == MonitorRuleKind::kStateInvariant && states[i].ints.empty() &&
            states[i].bools.empty()) {
          continue;
        }
        bool grounded = true;
        std::string skip_reason;
        const SmtExprResult res = SmtExprForNode(*r.expr, step_vars[i], states[i], inputs[i],
                                                 outputs[i], grounded, skip_reason);
        if (grounded && res.sort == SmtSort::kBool) {
          viol_terms.push_back("(and (not is_trunc_" + std::to_string(i) + ") (not " + res.text +
                               "))");
        } else {
          skipped_notes.insert(SanitizeComment(r.id) + " (" +
                               (skip_reason.empty() ? "non_boolean_or_ungrounded" : skip_reason) +
                               ")");
        }
      } else if (r.kind == MonitorRuleKind::kConservation) {
        if (r.scope == MonitorScope::kMeta) {
          skipped_notes.insert(SanitizeComment(r.id) + " (meta_scope_unmodeled)");
          continue;
        }
        const ParsedFlatPayload* p =
            (r.scope == MonitorScope::kState)
                ? &states[i]
                : ((r.scope == MonitorScope::kInput) ? &inputs[i] : &outputs[i]);
        if (p->compact_json_or_empty.empty()) {
          continue;
        }
        bool all_ok = true;
        for (const std::string& k : r.lhs_keys) {
          if (p->ints.count(k) == 0U) {
            all_ok = false;
            break;
          }
        }
        for (const std::string& k : r.rhs_keys) {
          if (p->ints.count(k) == 0U) {
            all_ok = false;
            break;
          }
        }
        if (!all_ok) {
          if (r.require_all_keys && !is_trunc) {
            viol_terms.push_back("(and (not is_trunc_" + std::to_string(i) + ") true)");
          }
          continue;
        }
        std::string sum_s = FormatSmtInt(0);
        auto term_for_key = [&](const std::string& k) -> std::string {
          if (r.scope == MonitorScope::kState) {
            return step_vars[i].int_var_name.at(k);
          }
          return FormatSmtInt(p->ints.at(k));
        };
        for (const std::string& k : r.lhs_keys) {
          sum_s = "(+ " + sum_s + " " + term_for_key(k) + ")";
        }
        for (const std::string& k : r.rhs_keys) {
          sum_s = "(- " + sum_s + " " + term_for_key(k) + ")";
        }
        viol_terms.push_back("(and (not is_trunc_" + std::to_string(i) + ") (not (= " + sum_s +
                             " " + FormatSmtInt(r.constant) + ")))");
      }
    }
  }

  smt += "\n; Negated invariant violation / gap / truncation query\n";
  for (const std::string& note : skipped_notes) {
    smt += "; skipped_rule: " + note + "\n";
  }
  if (viol_terms.empty()) {
    smt += "(assert false)\n";
  } else {
    smt += "(assert (or\n";
    for (const std::string& vt : viol_terms) {
      smt += "  " + vt + "\n";
    }
    smt += "))\n";
  }
  smt += "(check-sat)\n";
  smt += "; Run (get-model) only when the preceding (check-sat) returns sat.\n";
  out.smt2_script = std::move(smt);
  return Verdict::kClean;
}

}  // namespace replayfold
