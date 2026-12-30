#include "replayfold/otel_interop.hpp"

#include "json_strict.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <iomanip>
#include <limits>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace replayfold {
namespace {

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

std::string Hex64(std::uint64_t v) {
  std::ostringstream os;
  os << std::hex << std::setfill('0') << std::setw(16) << v;
  return os.str();
}

std::string Hex128(std::uint64_t hi, std::uint64_t lo) {
  return Hex64(hi) + Hex64(lo);
}

std::string ActorLabel(const std::map<ActorId, std::string>& labels, ActorId aid) {
  const auto it = labels.find(aid);
  if (it != labels.end() && !it->second.empty()) {
    return it->second;
  }
  return "actor_" + std::to_string(aid);
}

std::optional<std::uint64_t> ParseHexU64(std::string_view s) noexcept {
  if (s.empty() || s.size() > 16U) {
    return std::nullopt;
  }
  std::uint64_t v = 0ULL;
  for (const char ch_raw : s) {
    const unsigned char ch = static_cast<unsigned char>(ch_raw);
    std::uint64_t d = 0ULL;
    if (ch >= '0' && ch <= '9') {
      d = static_cast<std::uint64_t>(ch - '0');
    } else if (ch >= 'a' && ch <= 'f') {
      d = static_cast<std::uint64_t>(10 + (ch - 'a'));
    } else if (ch >= 'A' && ch <= 'F') {
      d = static_cast<std::uint64_t>(10 + (ch - 'A'));
    } else {
      return std::nullopt;
    }
    v = (v << 4U) | d;
  }
  return v;
}

std::optional<std::uint64_t> ExtractU64Attr(const JsonValue& span, std::string_view key) {
  const JsonValue* attrs = span.Find("attributes");
  if (attrs == nullptr || !attrs->IsArray()) {
    return std::nullopt;
  }
  for (const auto& a : attrs->AsArray()) {
    if (!a.IsObject()) {
      continue;
    }
    const JsonValue* k = a.Find("key");
    const JsonValue* v = a.Find("value");
    if (k == nullptr || !k->IsString() || k->AsString() != key || v == nullptr || !v->IsObject()) {
      continue;
    }
    if (const JsonValue* iv = v->Find("intValue"); iv != nullptr) {
      if (iv->IsString()) {
        return ParseUint64Canonical(iv->AsString());
      }
      if (iv->IsNumber() && iv->AsNumber().uint_val.has_value()) {
        return *iv->AsNumber().uint_val;
      }
    }
    if (const JsonValue* sv = v->Find("stringValue"); sv != nullptr && sv->IsString()) {
      return ParseUint64Canonical(sv->AsString());
    }
  }
  return std::nullopt;
}

std::optional<std::string> ExtractStrAttr(const JsonValue& span, std::string_view key) {
  const JsonValue* attrs = span.Find("attributes");
  if (attrs == nullptr || !attrs->IsArray()) {
    return std::nullopt;
  }
  for (const auto& a : attrs->AsArray()) {
    if (!a.IsObject()) {
      continue;
    }
    const JsonValue* k = a.Find("key");
    const JsonValue* v = a.Find("value");
    if (k == nullptr || !k->IsString() || k->AsString() != key || v == nullptr || !v->IsObject()) {
      continue;
    }
    if (const JsonValue* sv = v->Find("stringValue"); sv != nullptr && sv->IsString()) {
      return sv->AsString();
    }
  }
  return std::nullopt;
}

std::uint64_t Fnv1a64(std::string_view sv) noexcept {
  std::uint64_t h = 14695981039346656037ULL;
  for (const char ch_raw : sv) {
    const unsigned char ch = static_cast<unsigned char>(ch_raw);
    h ^= static_cast<std::uint64_t>(ch);
    h *= 1099511628211ULL;
  }
  return h == 0ULL ? 1ULL : h;
}

std::uint64_t SatAddU64(std::uint64_t a, std::uint64_t b) noexcept {
  return (b > (std::numeric_limits<std::uint64_t>::max() - a))
             ? std::numeric_limits<std::uint64_t>::max()
             : (a + b);
}

std::string BytesToSafeUtf8(const std::vector<std::uint8_t>& b) {
  std::string raw(reinterpret_cast<const char*>(b.data()), b.size());
  std::size_t bad_l = 0U;
  std::size_t bad_c = 0U;
  std::string bad_m;
  if (ValidateUtf8(raw, 1U, bad_l, bad_c, bad_m)) {
    return raw;
  }
  static constexpr char kHex[] = "0123456789abcdef";
  std::string hex;
  hex.reserve(b.size() * 2U + 4U);
  hex += "hex:";
  for (const std::uint8_t byte : b) {
    hex.push_back(kHex[(byte >> 4U) & 0x0FU]);
    hex.push_back(kHex[byte & 0x0FU]);
  }
  return hex;
}

bool PrecheckOtlpArrayBounds(std::string_view text, Diagnostic& error) {
  // Count ONLY array openings and commas directly inside JSON arrays (never object-field commas),
  // so valid 200,000-span OTLP batches with rich attributes pass while adversarial arrays are
  // capped.
  constexpr std::size_t kMaxTotalArrayElements = kMaxOtlpSpans * 16U;
  std::array<bool, 33U> in_array{};
  std::size_t depth = 0U;
  std::size_t elems = 0U;
  bool in_str = false;
  bool esc = false;
  for (const char ch : text) {
    if (in_str) {
      if (esc) {
        esc = false;
      } else if (ch == '\\') {
        esc = true;
      } else if (ch == '"') {
        in_str = false;
      }
      continue;
    }
    if (ch == '"') {
      in_str = true;
    } else if (ch == '[' || ch == '{') {
      if (++depth > 32U) {
        error = {"otlp_depth_exceeded", "OTLP JSON nesting exceeds limit (32)", 0U, 0U, 0U};
        return false;
      }
      in_array[depth] = (ch == '[');
      if (ch == '[' && ++elems > kMaxTotalArrayElements) {
        error = {"otlp_array_too_large", "OTLP JSON array elements exceed limit", 0U, 0U, 0U};
        return false;
      }
    } else if (ch == ']' || ch == '}') {
      if (depth > 0U) {
        in_array[depth] = false;
        --depth;
      }
    } else if (ch == ',' && depth > 0U && in_array[depth] && ++elems > kMaxTotalArrayElements) {
      error = {"otlp_array_too_large", "OTLP JSON array elements exceed limit", 0U, 0U, 0U};
      return false;
    }
  }
  return true;
}

std::optional<std::uint64_t> ExtractDurationUsFromEvent(const CpgEvent& ev) {
  if (ev.state_snapshot_bytes.empty()) {
    return std::nullopt;
  }
  const std::string s = BytesToSafeUtf8(ev.state_snapshot_bytes);
  const JsonParseResult pr = ParseStrictJson(s);
  if (pr.verdict != Verdict::kClean || !pr.value.has_value() || !pr.value->IsObject()) {
    return std::nullopt;
  }
  for (const std::string_view k : {"lat_us", "duration_us"}) {
    if (const JsonValue* v = pr.value->Find(k);
        v != nullptr && v->IsNumber() && v->AsNumber().uint_val.has_value()) {
      return *v->AsNumber().uint_val;
    }
  }
  return std::nullopt;
}

}  // namespace

Verdict ExportChromeTraceJson(std::span<const CpgEvent> events,
                              const std::map<ActorId, std::string>& actor_labels,
                              std::uint64_t trace_id, std::string& out_json, Diagnostic& error) {
  (void)error;
  std::ostringstream os;
  os << "{\"traceEvents\":[";
  bool first = true;
  auto Comma = [&]() {
    if (!first) {
      os << ',';
    }
    first = false;
  };

  // Emit metadata thread names for readable Perfetto lanes.
  std::map<ActorId, bool> seen_actors;
  for (const auto& ev : events) {
    if (seen_actors.emplace(ev.actor_id, true).second) {
      Comma();
      os << "{\"name\":\"thread_name\",\"ph\":\"M\",\"pid\":"
         << (trace_id == 0ULL ? 1ULL : trace_id) << ",\"tid\":\"" << ev.actor_id
         << "\",\"args\":{\"name\":\"" << JsonEsc(ActorLabel(actor_labels, ev.actor_id)) << "\"}}";
    }
  }

  std::unordered_map<EventId, std::uint64_t> event_ts_us;
  std::unordered_map<EventId, ActorId> event_actor;
  event_ts_us.reserve(events.size());
  event_actor.reserve(events.size());

  std::uint64_t cursor_us = 0ULL;
  std::uint64_t flow_id = 1ULL;
  for (std::size_t idx = 0U; idx < events.size(); ++idx) {
    const auto& ev = events[idx];
    const std::uint64_t dur_us = ExtractDurationUsFromEvent(ev).value_or(100ULL);
    const std::uint64_t ts_us = cursor_us;
    cursor_us = SatAddU64(cursor_us, SatAddU64(dur_us, 20ULL));
    event_ts_us[ev.event_id] = ts_us;
    event_actor[ev.event_id] = ev.actor_id;

    Comma();
    const std::string name =
        ev.op_descriptor.empty() ? std::string(ToString(ev.kind)) : ev.op_descriptor;
    os << "{\"name\":\"" << JsonEsc(name) << "\",\"cat\":\"" << ToString(ev.kind)
       << "\",\"ph\":\"X\",\"ts\":" << ts_us << ",\"dur\":" << dur_us
       << ",\"pid\":" << (trace_id == 0ULL ? 1ULL : trace_id) << ",\"tid\":\"" << ev.actor_id
       << "\",\"args\":{\"event_id\":\"" << ev.event_id << "\",\"seq_in_actor\":\""
       << ev.seq_in_actor
       << "\",\"is_gap\":" << (ev.kind == CpgEventKind::kDiscontinuityGap ? "true" : "false")
       << "}}";

    // Emit Perfetto causal flow arrows (s -> f) for explicit causal_deps.
    for (const EventId dep : ev.causal_deps) {
      const auto it_ts = event_ts_us.find(dep);
      const auto it_ac = event_actor.find(dep);
      if (it_ts == event_ts_us.end() || it_ac == event_actor.end()) {
        continue;
      }
      const std::uint64_t fid = flow_id++;
      Comma();
      os << "{\"name\":\"causal\",\"cat\":\"cpg\",\"ph\":\"s\",\"id\":\"" << fid
         << "\",\"ts\":" << it_ts->second << ",\"pid\":" << (trace_id == 0ULL ? 1ULL : trace_id)
         << ",\"tid\":\"" << it_ac->second << "\"}";
      Comma();
      os << "{\"name\":\"causal\",\"cat\":\"cpg\",\"ph\":\"f\",\"bp\":\"e\",\"id\":\"" << fid
         << "\",\"ts\":" << ts_us << ",\"pid\":" << (trace_id == 0ULL ? 1ULL : trace_id)
         << ",\"tid\":\"" << ev.actor_id << "\"}";
    }
  }
  os << "],\"displayTimeUnit\":\"ms\"}\n";
  out_json = os.str();
  return Verdict::kClean;
}

Verdict ExportOtlpJson(std::span<const CpgEvent> events,
                       const std::map<ActorId, std::string>& actor_labels, std::uint64_t trace_id,
                       std::string& out_json, Diagnostic& error) {
  (void)error;
  const std::string trace_hex = Hex128(0ULL, trace_id == 0ULL ? 1ULL : trace_id);
  std::map<ActorId, std::vector<const CpgEvent*>> by_actor;
  std::unordered_map<EventId, std::uint64_t> ev_ts_ns;
  std::uint64_t cursor_ns = 1767225600000000000ULL;  // Deterministic epoch 2026-01-01T00:00:00Z
  for (const auto& ev : events) {
    by_actor[ev.actor_id].push_back(&ev);
    ev_ts_ns[ev.event_id] = cursor_ns;
    const std::uint64_t dur_us = ExtractDurationUsFromEvent(ev).value_or(100ULL);
    const std::uint64_t step_us = SatAddU64(dur_us, 20ULL);
    const std::uint64_t step_ns = (step_us > (std::numeric_limits<std::uint64_t>::max() / 1000ULL))
                                      ? std::numeric_limits<std::uint64_t>::max()
                                      : (step_us * 1000ULL);
    cursor_ns = SatAddU64(cursor_ns, step_ns);
  }

  std::ostringstream os;
  os << "{\"resourceSpans\":[";
  bool first_res = true;
  for (const auto& [aid, ev_list] : by_actor) {
    if (!first_res) {
      os << ',';
    }
    first_res = false;
    os << "{\"resource\":{\"attributes\":[{\"key\":\"service.name\",\"value\":{\"stringValue\":\""
       << JsonEsc(ActorLabel(actor_labels, aid))
       << "\"}},{\"key\":\"replayfold.actor_id\",\"value\":{\"stringValue\":\"" << aid
       << "\"}}]},\"scopeSpans\":[{\"scope\":{\"name\":\"replayfold\",\"version\":\"1.0.0\"},"
          "\"spans\":[";
    for (std::size_t i = 0U; i < ev_list.size(); ++i) {
      if (i > 0U) {
        os << ',';
      }
      const CpgEvent& ev = *ev_list[i];
      const std::uint64_t start_ns = ev_ts_ns[ev.event_id];
      const std::uint64_t dur_us_ev = ExtractDurationUsFromEvent(ev).value_or(100ULL);
      const std::uint64_t dur_ns =
          (dur_us_ev > (std::numeric_limits<std::uint64_t>::max() / 1000ULL))
              ? std::numeric_limits<std::uint64_t>::max()
              : (dur_us_ev * 1000ULL);
      const std::uint64_t end_ns = SatAddU64(start_ns, dur_ns);
      const std::string span_id = Hex64(ev.event_id);
      const std::string parent_id =
          ev.causal_deps.empty() ? std::string("") : Hex64(ev.causal_deps.front());
      const std::string name =
          ev.op_descriptor.empty() ? std::string(ToString(ev.kind)) : ev.op_descriptor;
      const int kind_num = (ev.kind == CpgEventKind::kSend)   ? 4
                           : (ev.kind == CpgEventKind::kRecv) ? 5
                                                              : 1;
      os << "{\"traceId\":\"" << trace_hex << "\",\"spanId\":\"" << span_id << "\"";
      if (!parent_id.empty()) {
        os << ",\"parentSpanId\":\"" << parent_id << "\"";
      }
      os << ",\"name\":\"" << JsonEsc(name) << "\",\"kind\":" << kind_num
         << ",\"startTimeUnixNano\":\"" << start_ns << "\",\"endTimeUnixNano\":\"" << end_ns
         << "\",\"attributes\":[{\"key\":\"replayfold.event_id\",\"value\":{\"stringValue\":\""
         << ev.event_id << "\"}},{\"key\":\"replayfold.seq_in_actor\",\"value\":{\"stringValue\":\""
         << ev.seq_in_actor << "\"}},{\"key\":\"replayfold.kind\",\"value\":{\"stringValue\":\""
         << ToString(ev.kind) << "\"}}";
      if (ev.kind == CpgEventKind::kDiscontinuityGap) {
        os << ",{\"key\":\"replayfold.gap\",\"value\":{\"boolValue\":true}}";
      }
      if (!ev.state_snapshot_bytes.empty()) {
        os << ",{\"key\":\"replayfold.state_json\",\"value\":{\"stringValue\":\""
           << JsonEsc(BytesToSafeUtf8(ev.state_snapshot_bytes)) << "\"}}";
      }
      os << "]}";
    }
    os << "]}]}";
  }
  os << "]}\n";
  out_json = os.str();
  return Verdict::kClean;
}

Verdict ImportOtlpJson(std::string_view json_text, std::vector<CpgEvent>& out_events,
                       OtlpImportSummary& out_summary, Diagnostic& error) {
  out_events.clear();
  out_summary = OtlpImportSummary{};
  if (json_text.size() > kMaxOtlpImportBytes) {
    error = {"otlp_too_large", "OTLP JSON exceeds 64 MiB limit", 0U, 0U, 0U};
    return Verdict::kResourceExhaustion;
  }
  if (!PrecheckOtlpArrayBounds(json_text, error)) {
    return Verdict::kResourceExhaustion;
  }

  Limits jlim;
  jlim.max_file_bytes = kMaxOtlpImportBytes;
  jlim.max_nesting_depth = 32U;
  jlim.max_object_keys = 128U;
  jlim.max_string_bytes = 64ULL * 1024ULL;
  const JsonParseResult pr = ParseStrictJson(json_text, jlim);
  if (pr.verdict != Verdict::kClean || !pr.value.has_value() || !pr.value->IsObject()) {
    error = pr.error.code.empty()
                ? Diagnostic{"invalid_otlp_json", "OTLP payload must be a strict JSON object", 0U,
                             0U, 0U}
                : pr.error;
    return Verdict::kMalformedInput;
  }
  const JsonValue* res_spans = pr.value->Find("resourceSpans");
  if (res_spans == nullptr || !res_spans->IsArray()) {
    error = {"missing_resource_spans", "OTLP JSON requires top-level resourceSpans array", 0U, 0U,
             0U};
    return Verdict::kMalformedInput;
  }

  struct RawSpan {
    std::uint64_t span_id = 0ULL;
    std::uint64_t parent_id = 0ULL;
    std::uint64_t start_ns = 0ULL;
    std::uint64_t end_ns = 0ULL;
    ActorId actor_id = 1ULL;
    std::string service_name;
    std::string op_name;
    std::string state_json;
    bool is_gap = false;
  };
  std::vector<RawSpan> spans;
  std::unordered_map<std::string, ActorId> svc_to_actor;
  ActorId next_actor_fallback = 1ULL;

  for (const auto& rs : res_spans->AsArray()) {
    if (!rs.IsObject()) {
      error = {"invalid_resource_span", "resourceSpans entry must be an object", 0U, 0U, 0U};
      return Verdict::kMalformedInput;
    }
    std::string svc_name = "otlp_service";
    ActorId res_actor = 0ULL;
    if (const JsonValue* res = rs.Find("resource"); res != nullptr && res->IsObject()) {
      if (auto sn = ExtractStrAttr(*res, "service.name"); sn.has_value() && !sn->empty()) {
        svc_name = *sn;
      }
      if (auto aid = ExtractU64Attr(*res, "replayfold.actor_id"); aid.has_value() && *aid != 0ULL) {
        res_actor = *aid;
      }
    }
    if (res_actor == 0ULL) {
      const auto it = svc_to_actor.find(svc_name);
      if (it != svc_to_actor.end()) {
        res_actor = it->second;
      } else {
        res_actor = Fnv1a64(svc_name) & 0x7FFFFFFFFFFFFFFULL;
        if (res_actor == 0ULL) {
          res_actor = next_actor_fallback++;
        }
        svc_to_actor[svc_name] = res_actor;
      }
    }
    out_summary.actor_labels[res_actor] = svc_name;

    const JsonValue* ss_arr = rs.Find("scopeSpans");
    if (ss_arr == nullptr || !ss_arr->IsArray()) {
      continue;
    }
    for (const auto& ss : ss_arr->AsArray()) {
      if (!ss.IsObject()) {
        error = {"invalid_scope_span", "scopeSpans entry must be an object", 0U, 0U, 0U};
        return Verdict::kMalformedInput;
      }
      const JsonValue* sp_arr = ss.Find("spans");
      if (sp_arr == nullptr || !sp_arr->IsArray()) {
        continue;
      }
      for (const auto& sp : sp_arr->AsArray()) {
        if (spans.size() >= kMaxOtlpSpans) {
          error = {"too_many_spans", "OTLP span count exceeds limit (200000)", 0U, 0U, 0U};
          return Verdict::kResourceExhaustion;
        }
        if (!sp.IsObject()) {
          error = {"invalid_span", "span entry must be an object", 0U, 0U, 0U};
          return Verdict::kMalformedInput;
        }
        RawSpan r;
        const JsonValue* sid = sp.Find("spanId");
        if (sid == nullptr || !sid->IsString()) {
          error = {"invalid_span_id", "span requires hex spanId string", 0U, 0U, 0U};
          return Verdict::kMalformedInput;
        }
        auto parsed_sid = ParseHexU64(sid->AsString());
        if (!parsed_sid.has_value() || *parsed_sid == 0ULL) {
          error = {"invalid_span_id", "spanId must be non-zero 1..16 hex digits", 0U, 0U, 0U};
          return Verdict::kMalformedInput;
        }
        r.span_id = *parsed_sid;
        if (const JsonValue* pid = sp.Find("parentSpanId");
            pid != nullptr && pid->IsString() && !pid->AsString().empty()) {
          auto parsed_pid = ParseHexU64(pid->AsString());
          if (!parsed_pid.has_value()) {
            error = {"invalid_parent_span_id", "parentSpanId must be valid hex", 0U, 0U, 0U};
            return Verdict::kMalformedInput;
          }
          r.parent_id = *parsed_pid;
        }
        if (const JsonValue* nm = sp.Find("name"); nm != nullptr && nm->IsString()) {
          r.op_name = nm->AsString();
        }
        if (const JsonValue* st = sp.Find("startTimeUnixNano"); st != nullptr && st->IsString()) {
          if (auto ts = ParseUint64Canonical(st->AsString()); ts.has_value()) {
            r.start_ns = *ts;
          }
        }
        if (const JsonValue* et = sp.Find("endTimeUnixNano"); et != nullptr && et->IsString()) {
          if (auto ts = ParseUint64Canonical(et->AsString()); ts.has_value()) {
            r.end_ns = *ts;
          }
        }
        r.actor_id = res_actor;
        r.service_name = svc_name;
        if (auto sj = ExtractStrAttr(sp, "replayfold.state_json"); sj.has_value()) {
          r.state_json = *sj;
        } else {
          // Record duration in us cleanly when timestamps are valid so CI Gate can analyze OTLP!
          const std::uint64_t dur_us =
              (r.end_ns >= r.start_ns) ? ((r.end_ns - r.start_ns) / 1000ULL) : 0ULL;
          r.state_json = "{\"lat_us\":" + std::to_string(dur_us) + "}";
        }
        spans.push_back(std::move(r));
      }
    }
  }

  // Deterministic order by (start_ns, span_id).
  std::sort(spans.begin(), spans.end(), [](const RawSpan& a, const RawSpan& b) {
    if (a.start_ns != b.start_ns) {
      return a.start_ns < b.start_ns;
    }
    return a.span_id < b.span_id;
  });

  // Assign unique EventIds and verify parentSpanId presence.
  std::unordered_map<std::uint64_t, EventId> span_to_ev;
  span_to_ev.reserve(spans.size());
  for (std::size_t i = 0U; i < spans.size(); ++i) {
    if (!span_to_ev.emplace(spans[i].span_id, static_cast<EventId>(i + 1ULL)).second) {
      error = {"duplicate_span_id", "duplicate spanId in OTLP batch", 0U, 0U, 0U};
      return Verdict::kMalformedInput;
    }
  }

  std::map<ActorId, std::uint64_t> actor_seq;
  constexpr ActorId kOtlpGapActor = 0xFFFFFF0000000004ULL;
  EventId next_gap_id = 0x8000000000000000ULL;

  for (const auto& sp : spans) {
    std::vector<EventId> deps;
    if (sp.parent_id != 0ULL) {
      const auto it = span_to_ev.find(sp.parent_id);
      if (it != span_to_ev.end()) {
        // Link backward/prior events cleanly; flag out-of-order / self-cycle parent refs honestly.
        const EventId target_ev = span_to_ev[sp.span_id];
        if (it->second < target_ev) {
          deps.push_back(it->second);
          ++out_summary.matched_parent_edges;
        } else {
          CpgEvent gap;
          gap.event_id = next_gap_id++;
          gap.actor_id = kOtlpGapActor;
          const std::uint64_t gs = ++actor_seq[kOtlpGapActor];
          gap.seq_in_actor = gs;
          gap.kind = CpgEventKind::kDiscontinuityGap;
          gap.op_descriptor = "otlp_parent_cycle_or_skew";
          gap.gap = CpgGapMetadata{1ULL, gs, gs, DropReason::kConsumerError};
          out_events.push_back(std::move(gap));
          ++out_summary.orphan_parent_gaps;
          out_summary.has_gaps = true;
        }
      } else {
        // Honest orphan-parent gap marker: never fabricate missing parent causality.
        CpgEvent gap;
        gap.event_id = next_gap_id++;
        gap.actor_id = kOtlpGapActor;
        const std::uint64_t gs = ++actor_seq[kOtlpGapActor];
        gap.seq_in_actor = gs;
        gap.kind = CpgEventKind::kDiscontinuityGap;
        gap.op_descriptor = "otlp_orphan_parent";
        gap.gap = CpgGapMetadata{1ULL, gs, gs, DropReason::kConsumerError};
        out_events.push_back(std::move(gap));
        ++out_summary.orphan_parent_gaps;
        out_summary.has_gaps = true;
      }
    }

    CpgEvent ev;
    ev.event_id = span_to_ev[sp.span_id];
    ev.actor_id = sp.actor_id;
    ev.seq_in_actor = ++actor_seq[sp.actor_id];
    ev.kind = CpgEventKind::kOp;
    ev.op_descriptor = sp.op_name.empty() ? "otlp_span" : sp.op_name;
    ev.causal_deps = std::move(deps);
    if (!sp.state_json.empty()) {
      ev.event_flags |= kCpgFlagHasStateSnapshot;
      ev.state_snapshot_bytes.assign(sp.state_json.begin(), sp.state_json.end());
    }
    out_events.push_back(std::move(ev));
  }

  out_summary.span_count = spans.size();
  out_summary.actor_count = out_summary.actor_labels.size();
  return Verdict::kClean;
}

}  // namespace replayfold
