#include "replayfold/trace.hpp"

#include "json_strict.hpp"
#include "trace_internal.hpp"

#include <algorithm>
#include <atomic>
#include <fstream>
#include <limits>
#include <unordered_set>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <process.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#include <cerrno>
#include <cstring>
#endif

namespace replayfold {
namespace {

std::atomic<std::uint64_t> g_tmp_counter{0};

std::string PathToUtf8(const std::filesystem::path& path) {
  const std::u8string u8 = path.u8string();
  return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}

std::filesystem::path Utf8ToPath(std::string_view utf8) {
  std::u8string u8;
  u8.reserve(utf8.size());
  for (const char ch : utf8) {
    u8.push_back(static_cast<char8_t>(static_cast<unsigned char>(ch)));
  }
  return std::filesystem::path(u8);
}

unsigned long CurrentProcessId() noexcept {
#ifdef _WIN32
  return static_cast<unsigned long>(_getpid());
#else
  return static_cast<unsigned long>(getpid());
#endif
}

bool IsValidIdentifier(std::string_view text) noexcept {
  if (text.empty() || text.size() > 64U) {
    return false;
  }
  for (const char ch : text) {
    const auto byte = static_cast<unsigned char>(ch);
    if (byte < 0x20U || byte == 0x7FU) {
      return false;
    }
  }
  return true;
}

std::optional<Action> ParseAction(std::string_view text) noexcept {
  if (text == "STEP") {
    return Action::kStep;
  }
  if (text == "SAVE") {
    return Action::kSave;
  }
  if (text == "RESTART") {
    return Action::kRestart;
  }
  if (text == "REQUEST") {
    return Action::kRequest;
  }
  if (text == "RELEASE") {
    return Action::kRelease;
  }
  if (text == "REDELIVER") {
    return Action::kRedeliver;
  }
  return std::nullopt;
}

std::optional<FaultKind> ParseFaultKind(std::string_view text) noexcept {
  if (text == "interrupted_write") {
    return FaultKind::kInterruptedWrite;
  }
  if (text == "drop") {
    return FaultKind::kDrop;
  }
  return std::nullopt;
}

ParseResult MakeError(Verdict verdict, std::string code, std::string message, std::size_t line,
                      std::size_t col, EventId event_id = 0) {
  ParseResult res;
  res.verdict = verdict;
  res.error = Diagnostic{std::move(code), std::move(message), line, col, event_id};
  return res;
}

bool HasOnlyAllowedKeys(const JsonValue::Object& obj,
                        std::initializer_list<std::string_view> allowed, std::string& bad_key) {
  for (const auto& [k, v] : obj) {
    (void)v;
    bool ok = false;
    for (const std::string_view a : allowed) {
      if (k == a) {
        ok = true;
        break;
      }
    }
    if (!ok) {
      bad_key = k;
      return false;
    }
  }
  return true;
}

bool ParseHeaderRecord(const JsonValue& root, std::size_t line_num, const Limits& limits,
                       TraceHeader& out_header, ParseResult& out_error) {
  if (!root.IsObject()) {
    out_error = MakeError(Verdict::kMalformedInput, "header_not_object",
                          "line 1 header record must be a JSON object", line_num, 1U);
    return false;
  }
  const auto& obj = root.AsObject();
  std::string bad_key;
  if (!HasOnlyAllowedKeys(obj,
                          {"record_type", "format", "schema_version", "model", "seed",
                           "event_count", "generator", "queue_limit", "ordered"},
                          bad_key)) {
    out_error = MakeError(Verdict::kMalformedInput, "unknown_header_field",
                          "unknown header field '" + bad_key + "'", line_num, 1U);
    return false;
  }

  const JsonValue* rec_type = root.Find("record_type");
  if (rec_type == nullptr || !rec_type->IsString() || rec_type->AsString() != "header") {
    out_error = MakeError(Verdict::kMalformedInput, "invalid_record_type",
                          "line 1 must have \"record_type\":\"header\"", line_num, 1U);
    return false;
  }

  const JsonValue* format = root.Find("format");
  if (format == nullptr || !format->IsString() || format->AsString() != "replayfold.trace") {
    out_error = MakeError(Verdict::kMalformedInput, "invalid_format",
                          "header \"format\" must be \"replayfold.trace\"", line_num, 1U);
    return false;
  }

  const JsonValue* schema_ver = root.Find("schema_version");
  if (schema_ver == nullptr || !schema_ver->IsNumber() || !schema_ver->AsNumber().is_integer ||
      schema_ver->AsNumber().is_negative || !schema_ver->AsNumber().uint_val.has_value() ||
      *schema_ver->AsNumber().uint_val != kTraceSchemaVersion) {
    out_error = MakeError(Verdict::kMalformedInput, "unsupported_schema_version",
                          "header \"schema_version\" must be integer 1", line_num, 1U);
    return false;
  }

  const JsonValue* model_val = root.Find("model");
  if (model_val == nullptr || !model_val->IsString()) {
    out_error = MakeError(Verdict::kMalformedInput, "missing_model",
                          "header \"model\" must be \"retry\" or \"dispatch\"", line_num, 1U);
    return false;
  }
  const auto model = ParseModel(model_val->AsString());
  if (!model.has_value()) {
    out_error = MakeError(Verdict::kMalformedInput, "invalid_model",
                          "unsupported header \"model\": " + model_val->AsString(), line_num, 1U);
    return false;
  }

  const JsonValue* seed_val = root.Find("seed");
  if (seed_val == nullptr || !seed_val->IsString()) {
    out_error =
        MakeError(Verdict::kMalformedInput, "invalid_seed",
                  "header \"seed\" must be a canonical uint64 decimal string", line_num, 1U);
    return false;
  }
  const auto seed = ParseUint64Canonical(seed_val->AsString());
  if (!seed.has_value()) {
    out_error = MakeError(Verdict::kMalformedInput, "invalid_seed",
                          "header \"seed\" is not a canonical uint64 decimal string", line_num, 1U);
    return false;
  }

  const JsonValue* count_val = root.Find("event_count");
  if (count_val == nullptr || !count_val->IsNumber() || !count_val->AsNumber().is_integer ||
      count_val->AsNumber().is_negative || !count_val->AsNumber().uint_val.has_value()) {
    out_error =
        MakeError(Verdict::kMalformedInput, "invalid_event_count",
                  "header \"event_count\" must be a non-negative JSON integer", line_num, 1U);
    return false;
  }
  const std::uint64_t event_count = *count_val->AsNumber().uint_val;
  if (event_count > static_cast<std::uint64_t>(limits.max_events)) {
    out_error =
        MakeError(Verdict::kResourceExhaustion, "max_events_exceeded",
                  "header \"event_count\" exceeds configured max_events limit", line_num, 1U);
    return false;
  }

  out_header.schema_version = kTraceSchemaVersion;
  out_header.model = *model;
  out_header.seed = *seed;
  out_header.event_count = event_count;
  out_header.queue_limit = limits.default_queue_limit;
  out_header.ordered = true;

  if (const JsonValue* gen = root.Find("generator"); gen != nullptr) {
    if (!gen->IsString() || gen->AsString().size() > 128U) {
      out_error = MakeError(Verdict::kMalformedInput, "invalid_generator",
                            "header \"generator\" must be a string up to 128 bytes", line_num, 1U);
      return false;
    }
    out_header.generator = gen->AsString();
  }

  if (const JsonValue* ql = root.Find("queue_limit"); ql != nullptr) {
    if (!ql->IsNumber() || !ql->AsNumber().is_integer || ql->AsNumber().is_negative ||
        !ql->AsNumber().uint_val.has_value() || *ql->AsNumber().uint_val == 0ULL) {
      out_error = MakeError(Verdict::kMalformedInput, "invalid_queue_limit",
                            "header \"queue_limit\" must be a positive JSON integer", line_num, 1U);
      return false;
    }
    if (*ql->AsNumber().uint_val > static_cast<std::uint64_t>(limits.max_queue_limit)) {
      out_error =
          MakeError(Verdict::kResourceExhaustion, "max_queue_limit_exceeded",
                    "header \"queue_limit\" exceeds configured max_queue_limit", line_num, 1U);
      return false;
    }
    out_header.queue_limit = static_cast<std::size_t>(*ql->AsNumber().uint_val);
  }

  if (const JsonValue* ord = root.Find("ordered"); ord != nullptr) {
    if (!ord->IsBool()) {
      out_error = MakeError(Verdict::kMalformedInput, "invalid_ordered",
                            "header \"ordered\" must be a boolean", line_num, 1U);
      return false;
    }
    out_header.ordered = ord->AsBool();
  }

  return true;
}

bool InsertIntoUnorderedSet(void* ctx, EventId id) {
  auto* seen_ids = static_cast<std::unordered_set<EventId>*>(ctx);
  return seen_ids->insert(id).second;
}

bool ParseEventRecord(const JsonValue& root, std::size_t line_num, Model model,
                      EventIdInsertFn insert_id, void* insert_ctx, Event& out_event,
                      ParseResult& out_error) {
  if (!root.IsObject()) {
    out_error = MakeError(Verdict::kMalformedInput, "event_not_object",
                          "event record must be a JSON object", line_num, 1U);
    return false;
  }
  const auto& obj = root.AsObject();
  std::string bad_key;
  if (!HasOnlyAllowedKeys(obj,
                          {"record_type", "event_id", "tick", "emit_tick", "actor", "action",
                           "payload", "causal_ref", "fault"},
                          bad_key)) {
    out_error = MakeError(Verdict::kMalformedInput, "unknown_event_field",
                          "unknown event field '" + bad_key + "'", line_num, 1U);
    return false;
  }

  const JsonValue* rec_type = root.Find("record_type");
  if (rec_type == nullptr || !rec_type->IsString() || rec_type->AsString() != "event") {
    out_error = MakeError(Verdict::kMalformedInput, "invalid_record_type",
                          "event record must have \"record_type\":\"event\"", line_num, 1U);
    return false;
  }

  const JsonValue* id_val = root.Find("event_id");
  if (id_val == nullptr || !id_val->IsString()) {
    out_error = MakeError(Verdict::kMalformedInput, "invalid_event_id",
                          "event \"event_id\" must be a canonical uint64 decimal string >= 1",
                          line_num, 1U);
    return false;
  }
  const auto event_id = ParseUint64Canonical(id_val->AsString());
  if (!event_id.has_value() || *event_id == 0ULL) {
    out_error = MakeError(Verdict::kMalformedInput, "invalid_event_id",
                          "event \"event_id\" must be a canonical uint64 decimal string >= 1",
                          line_num, 1U);
    return false;
  }
  if (insert_id != nullptr && !insert_id(insert_ctx, *event_id)) {
    out_error =
        MakeError(Verdict::kMalformedInput, "duplicate_event_id",
                  "duplicate event_id '" + id_val->AsString() + "'", line_num, 1U, *event_id);
    return false;
  }

  const JsonValue* tick_val = root.Find("tick");
  if (tick_val == nullptr || !tick_val->IsString()) {
    out_error = MakeError(Verdict::kMalformedInput, "invalid_tick",
                          "event \"tick\" must be a canonical uint64 decimal string", line_num, 1U,
                          *event_id);
    return false;
  }
  const auto tick = ParseUint64Canonical(tick_val->AsString());
  if (!tick.has_value()) {
    out_error = MakeError(Verdict::kMalformedInput, "invalid_tick",
                          "event \"tick\" is not a canonical uint64 decimal string", line_num, 1U,
                          *event_id);
    return false;
  }

  std::optional<VirtualTick> emit_tick;
  if (const JsonValue* emit_val = root.Find("emit_tick"); emit_val != nullptr) {
    if (!emit_val->IsString()) {
      out_error = MakeError(Verdict::kMalformedInput, "invalid_emit_tick",
                            "event \"emit_tick\" must be a canonical uint64 decimal string",
                            line_num, 1U, *event_id);
      return false;
    }
    emit_tick = ParseUint64Canonical(emit_val->AsString());
    if (!emit_tick.has_value()) {
      out_error = MakeError(Verdict::kMalformedInput, "invalid_emit_tick",
                            "event \"emit_tick\" is not a canonical uint64 decimal string",
                            line_num, 1U, *event_id);
      return false;
    }
    if (*emit_tick > *tick) {
      out_error =
          MakeError(Verdict::kMalformedInput, "emit_tick_after_tick",
                    "event \"emit_tick\" must satisfy emit_tick <= tick", line_num, 1U, *event_id);
      return false;
    }
  }

  const JsonValue* actor_val = root.Find("actor");
  if (actor_val == nullptr || !actor_val->IsString() || !IsValidIdentifier(actor_val->AsString())) {
    out_error = MakeError(Verdict::kMalformedInput, "invalid_actor",
                          "event \"actor\" must be 1..64 UTF-8 bytes without control characters",
                          line_num, 1U, *event_id);
    return false;
  }

  const JsonValue* action_val = root.Find("action");
  if (action_val == nullptr || !action_val->IsString()) {
    out_error =
        MakeError(Verdict::kMalformedInput, "invalid_action",
                  "event \"action\" must be a valid action string", line_num, 1U, *event_id);
    return false;
  }
  const auto action = ParseAction(action_val->AsString());
  if (!action.has_value()) {
    out_error =
        MakeError(Verdict::kMalformedInput, "invalid_action",
                  "unknown action '" + action_val->AsString() + "'", line_num, 1U, *event_id);
    return false;
  }

  const bool action_matches_model =
      (model == Model::kRetry &&
       (*action == Action::kStep || *action == Action::kSave || *action == Action::kRestart)) ||
      (model == Model::kDispatch && (*action == Action::kRequest || *action == Action::kRelease ||
                                     *action == Action::kRedeliver));
  if (!action_matches_model) {
    out_error = MakeError(Verdict::kMalformedInput, "action_model_mismatch",
                          "action '" + action_val->AsString() + "' is not valid for model '" +
                              std::string(ToString(model)) + "'",
                          line_num, 1U, *event_id);
    return false;
  }

  const JsonValue* payload = root.Find("payload");
  if (payload == nullptr || !payload->IsObject()) {
    out_error = MakeError(Verdict::kMalformedInput, "invalid_payload",
                          "event \"payload\" must be a JSON object", line_num, 1U, *event_id);
    return false;
  }

  const JsonValue* causal_val = root.Find("causal_ref");
  std::optional<EventId> causal_ref;
  if (*action == Action::kRedeliver) {
    if (causal_val == nullptr || !causal_val->IsString()) {
      out_error = MakeError(Verdict::kMalformedInput, "missing_causal_ref",
                            "REDELIVER requires canonical uint64 string \"causal_ref\" >= 1",
                            line_num, 1U, *event_id);
      return false;
    }
    causal_ref = ParseUint64Canonical(causal_val->AsString());
    if (!causal_ref.has_value() || *causal_ref == 0ULL) {
      out_error = MakeError(Verdict::kMalformedInput, "invalid_causal_ref",
                            "event \"causal_ref\" must be a canonical uint64 decimal string >= 1",
                            line_num, 1U, *event_id);
      return false;
    }
  } else if (causal_val != nullptr) {
    out_error =
        MakeError(Verdict::kMalformedInput, "forbidden_causal_ref",
                  "\"causal_ref\" is only allowed on REDELIVER events", line_num, 1U, *event_id);
    return false;
  }

  FaultKind fault = FaultKind::kNone;
  if (const JsonValue* fault_val = root.Find("fault"); fault_val != nullptr) {
    if (!fault_val->IsString()) {
      out_error = MakeError(Verdict::kMalformedInput, "invalid_fault",
                            "event \"fault\" must be \"interrupted_write\" or \"drop\"", line_num,
                            1U, *event_id);
      return false;
    }
    const auto parsed_fault = ParseFaultKind(fault_val->AsString());
    if (!parsed_fault.has_value()) {
      out_error =
          MakeError(Verdict::kMalformedInput, "invalid_fault",
                    "unknown fault '" + fault_val->AsString() + "'", line_num, 1U, *event_id);
      return false;
    }
    fault = *parsed_fault;
    if (fault == FaultKind::kInterruptedWrite && *action != Action::kSave) {
      out_error =
          MakeError(Verdict::kMalformedInput, "invalid_fault_for_action",
                    "fault \"interrupted_write\" is only allowed on SAVE", line_num, 1U, *event_id);
      return false;
    }
    if (fault == FaultKind::kDrop &&
        (*action == Action::kRequest || *action == Action::kRedeliver)) {
      out_error = MakeError(Verdict::kMalformedInput, "invalid_fault_for_action",
                            "fault \"drop\" is not allowed on " + action_val->AsString(), line_num,
                            1U, *event_id);
      return false;
    }
  }

  out_event = Event{};
  out_event.event_id = *event_id;
  out_event.tick = *tick;
  out_event.emit_tick = emit_tick;
  out_event.actor = actor_val->AsString();
  out_event.action = *action;
  out_event.causal_ref = causal_ref;
  out_event.fault = fault;

  const auto& pobj = payload->AsObject();
  switch (*action) {
    case Action::kStep: {
      if (!HasOnlyAllowedKeys(pobj, {"command_id"}, bad_key)) {
        out_error =
            MakeError(Verdict::kMalformedInput, "unknown_payload_field",
                      "unknown STEP payload field '" + bad_key + "'", line_num, 1U, *event_id);
        return false;
      }
      const JsonValue* cmd_val = payload->Find("command_id");
      if (cmd_val == nullptr || !cmd_val->IsString()) {
        out_error = MakeError(Verdict::kMalformedInput, "invalid_command_id",
                              "STEP payload requires canonical int64 string \"command_id\"",
                              line_num, 1U, *event_id);
        return false;
      }
      const auto cmd_id = ParseInt64Canonical(cmd_val->AsString());
      if (!cmd_id.has_value()) {
        out_error = MakeError(Verdict::kMalformedInput, "invalid_command_id",
                              "STEP \"command_id\" is not a canonical int64 decimal string",
                              line_num, 1U, *event_id);
        return false;
      }
      out_event.command_id = *cmd_id;
      break;
    }
    case Action::kSave:
    case Action::kRestart:
    case Action::kRedeliver: {
      if (!pobj.empty()) {
        out_error = MakeError(Verdict::kMalformedInput, "unexpected_payload_field",
                              action_val->AsString() + " payload must be empty object {}", line_num,
                              1U, *event_id);
        return false;
      }
      break;
    }
    case Action::kRequest:
    case Action::kRelease: {
      if (!HasOnlyAllowedKeys(pobj, {"bay", "reservation_id"}, bad_key)) {
        out_error =
            MakeError(Verdict::kMalformedInput, "unknown_payload_field",
                      "unknown " + action_val->AsString() + " payload field '" + bad_key + "'",
                      line_num, 1U, *event_id);
        return false;
      }
      const JsonValue* bay_val = payload->Find("bay");
      if (bay_val == nullptr || !bay_val->IsString() || !IsValidIdentifier(bay_val->AsString())) {
        out_error = MakeError(Verdict::kMalformedInput, "invalid_bay",
                              "payload \"bay\" must be 1..64 UTF-8 bytes without control chars",
                              line_num, 1U, *event_id);
        return false;
      }
      const JsonValue* res_val = payload->Find("reservation_id");
      if (res_val == nullptr || !res_val->IsString()) {
        out_error = MakeError(Verdict::kMalformedInput, "invalid_reservation_id",
                              "payload requires canonical int64 string \"reservation_id\"",
                              line_num, 1U, *event_id);
        return false;
      }
      const auto res_id = ParseInt64Canonical(res_val->AsString());
      if (!res_id.has_value()) {
        out_error = MakeError(Verdict::kMalformedInput, "invalid_reservation_id",
                              "\"reservation_id\" is not a canonical int64 decimal string",
                              line_num, 1U, *event_id);
        return false;
      }
      out_event.bay = bay_val->AsString();
      out_event.reservation_id = *res_id;
      break;
    }
  }

  return true;
}

bool EventPairLess(const Event& a, const Event& b) noexcept {
  if (a.tick != b.tick) {
    return a.tick < b.tick;
  }
  return a.event_id < b.event_id;
}

}  // namespace

std::string_view ToString(Action action) noexcept {
  switch (action) {
    case Action::kStep:
      return "STEP";
    case Action::kSave:
      return "SAVE";
    case Action::kRestart:
      return "RESTART";
    case Action::kRequest:
      return "REQUEST";
    case Action::kRelease:
      return "RELEASE";
    case Action::kRedeliver:
      return "REDELIVER";
  }
  return "STEP";
}

std::string_view ToString(FaultKind fault) noexcept {
  switch (fault) {
    case FaultKind::kNone:
      return "none";
    case FaultKind::kInterruptedWrite:
      return "interrupted_write";
    case FaultKind::kDrop:
      return "drop";
  }
  return "none";
}

Verdict NormalizeTraceLine(std::string_view& line, std::size_t line_num, Diagnostic& out_error) {
  if (!line.empty() && line.back() == '\r') {
    line.remove_suffix(1U);
  }
  if (const std::size_t cr = line.find('\r'); cr != std::string_view::npos) {
    out_error =
        Diagnostic{"bare_cr", "bare carriage return (\\r) is forbidden", line_num, cr + 1U, 0U};
    return Verdict::kMalformedInput;
  }
  if (line.empty()) {
    out_error =
        Diagnostic{"blank_line", "blank lines are forbidden in JSONL traces", line_num, 1U, 0U};
    return Verdict::kMalformedInput;
  }
  return Verdict::kClean;
}

bool ParseTraceHeaderLine(std::string_view raw_line, std::size_t line_num, const Limits& limits,
                          TraceHeader& out_header, ParseResult& out_error) {
  std::string_view line = raw_line;
  Diagnostic norm_err;
  const Verdict nv = NormalizeTraceLine(line, line_num, norm_err);
  if (nv != Verdict::kClean) {
    out_error.verdict = nv;
    out_error.error = std::move(norm_err);
    return false;
  }

  JsonParseResult parsed = ParseStrictJsonLine(line, line_num, limits);
  if (parsed.verdict != Verdict::kClean || !parsed.value.has_value()) {
    out_error.verdict = parsed.verdict;
    out_error.error = std::move(parsed.error);
    return false;
  }

  return ParseHeaderRecord(*parsed.value, line_num, limits, out_header, out_error);
}

bool ParseTraceEventLine(std::string_view raw_line, std::size_t line_num, Model model,
                         const Limits& limits, EventIdInsertFn insert_id, void* insert_ctx,
                         Event& out_event, ParseResult& out_error) {
  std::string_view line = raw_line;
  Diagnostic norm_err;
  const Verdict nv = NormalizeTraceLine(line, line_num, norm_err);
  if (nv != Verdict::kClean) {
    out_error.verdict = nv;
    out_error.error = std::move(norm_err);
    return false;
  }

  JsonParseResult parsed = ParseStrictJsonLine(line, line_num, limits);
  if (parsed.verdict != Verdict::kClean || !parsed.value.has_value()) {
    out_error.verdict = parsed.verdict;
    out_error.error = std::move(parsed.error);
    return false;
  }

  return ParseEventRecord(*parsed.value, line_num, model, insert_id, insert_ctx, out_event,
                          out_error);
}

void AppendTraceHeaderJsonl(const TraceHeader& header, std::uint64_t event_count, bool is_ordered,
                            std::string& out) {
  out += "{\"record_type\":\"header\",\"format\":\"replayfold.trace\",\"schema_version\":";
  out += Uint64ToDecimal(kTraceSchemaVersion);
  out += ",\"model\":\"";
  out += JsonEscapeString(ToString(header.model));
  out += "\",\"seed\":\"";
  out += Uint64ToDecimal(header.seed);
  out += "\",\"event_count\":";
  out += Uint64ToDecimal(event_count);
  if (!header.generator.empty()) {
    out += ",\"generator\":\"";
    out += JsonEscapeString(header.generator);
    out.push_back('"');
  }
  if (header.queue_limit != Limits{}.default_queue_limit) {
    out += ",\"queue_limit\":";
    out += Uint64ToDecimal(static_cast<std::uint64_t>(header.queue_limit));
  }
  if (!is_ordered) {
    out += ",\"ordered\":false";
  }
  out += "}\n";
}

void AppendTraceEventJsonl(const Event& ev, std::string& out) {
  out += "{\"record_type\":\"event\",\"event_id\":\"";
  out += Uint64ToDecimal(ev.event_id);
  out += "\",\"tick\":\"";
  out += Uint64ToDecimal(ev.tick);
  out.push_back('"');
  if (ev.emit_tick.has_value()) {
    out += ",\"emit_tick\":\"";
    out += Uint64ToDecimal(*ev.emit_tick);
    out.push_back('"');
  }
  out += ",\"actor\":\"";
  out += JsonEscapeString(ev.actor);
  out += "\",\"action\":\"";
  out += JsonEscapeString(ToString(ev.action));
  out += "\",\"payload\":{";
  switch (ev.action) {
    case Action::kStep:
      out += "\"command_id\":\"";
      out += Int64ToDecimal(ev.command_id);
      out.push_back('"');
      break;
    case Action::kSave:
    case Action::kRestart:
    case Action::kRedeliver:
      break;
    case Action::kRequest:
    case Action::kRelease:
      out += "\"bay\":\"";
      out += JsonEscapeString(ev.bay);
      out += "\",\"reservation_id\":\"";
      out += Int64ToDecimal(ev.reservation_id);
      out.push_back('"');
      break;
  }
  out.push_back('}');
  if (ev.causal_ref.has_value()) {
    out += ",\"causal_ref\":\"";
    out += Uint64ToDecimal(*ev.causal_ref);
    out.push_back('"');
  }
  if (ev.fault != FaultKind::kNone) {
    out += ",\"fault\":\"";
    out += JsonEscapeString(ToString(ev.fault));
    out.push_back('"');
  }
  out += "}\n";
}

ParseResult ParseTraceJsonl(std::string_view content, const Limits& limits) {
  if (content.size() > limits.max_file_bytes) {
    return MakeError(Verdict::kResourceExhaustion, "max_file_bytes_exceeded",
                     "trace exceeds configured max_file_bytes limit", 1U, 1U);
  }
  if (content.empty()) {
    return MakeError(Verdict::kMalformedInput, "empty_trace",
                     "trace file is empty; header line is required", 1U, 1U);
  }
  if (content.size() >= 3U && static_cast<unsigned char>(content[0]) == 0xEFU &&
      static_cast<unsigned char>(content[1]) == 0xBBU &&
      static_cast<unsigned char>(content[2]) == 0xBFU) {
    return MakeError(Verdict::kMalformedInput, "utf8_bom", "UTF-8 BOM is forbidden", 1U, 1U);
  }
  if (content.back() != '\n') {
    std::size_t line_num = 1U;
    std::size_t last_start = 0U;
    for (std::size_t i = 0; i < content.size(); ++i) {
      if (content[i] == '\n') {
        ++line_num;
        last_start = i + 1U;
      }
    }
    return MakeError(Verdict::kMalformedInput, "missing_trailing_newline",
                     "non-empty trace file must end with a trailing newline", line_num,
                     content.size() - last_start + 1U);
  }

  Trace trace;
  std::unordered_set<EventId> seen_ids;
  bool header_parsed = false;
  bool has_prev_event = false;
  VirtualTick prev_tick = 0ULL;
  EventId prev_event_id = 0ULL;

  std::size_t start = 0U;
  std::size_t line_num = 0U;
  while (start < content.size()) {
    const std::size_t nl = content.find('\n', start);
    ++line_num;
    std::string_view line = content.substr(start, nl - start);
    start = nl + 1U;

    if (!header_parsed) {
      ParseResult err;
      if (!ParseTraceHeaderLine(line, line_num, limits, trace.header, err)) {
        return err;
      }
      const auto initial_reserve =
          static_cast<std::size_t>(std::min<std::uint64_t>(trace.header.event_count, 4096ULL));
      trace.events.reserve(initial_reserve);
      seen_ids.reserve(initial_reserve);
      header_parsed = true;
    } else {
      if (trace.events.size() >= limits.max_events) {
        return MakeError(Verdict::kResourceExhaustion, "max_events_exceeded",
                         "trace exceeds configured max_events limit", line_num, 1U);
      }
      Event ev;
      ParseResult err;
      if (!ParseTraceEventLine(line, line_num, trace.header.model, limits, &InsertIntoUnorderedSet,
                               &seen_ids, ev, err)) {
        return err;
      }
      if (trace.header.ordered && has_prev_event &&
          (ev.tick < prev_tick || (ev.tick == prev_tick && ev.event_id < prev_event_id))) {
        return MakeError(
            Verdict::kMalformedInput, "out_of_order_event",
            "event violates monotonic (tick, event_id) order while header \"ordered\" is true",
            line_num, 1U, ev.event_id);
      }
      prev_tick = ev.tick;
      prev_event_id = ev.event_id;
      has_prev_event = true;
      trace.events.push_back(std::move(ev));
    }
  }

  if (trace.events.size() != static_cast<std::size_t>(trace.header.event_count)) {
    return MakeError(Verdict::kMalformedInput, "event_count_mismatch",
                     "header event_count (" + Uint64ToDecimal(trace.header.event_count) +
                         ") does not match parsed event count (" +
                         Uint64ToDecimal(static_cast<std::uint64_t>(trace.events.size())) + ")",
                     1U, 1U);
  }

  ParseResult ok;
  ok.verdict = Verdict::kClean;
  ok.trace = std::move(trace);
  return ok;
}

ParseResult ParseTraceFile(const std::filesystem::path& path, const Limits& limits) {
  std::error_code ec;
  const auto status = std::filesystem::status(path, ec);
  if (ec || !std::filesystem::exists(status)) {
    return MakeError(Verdict::kMalformedInput, "file_not_found",
                     "trace file does not exist: " + PathToUtf8(path), 0U, 0U);
  }
  if (!std::filesystem::is_regular_file(status)) {
    return MakeError(Verdict::kMalformedInput, "not_regular_file",
                     "trace path is not a regular file: " + PathToUtf8(path), 0U, 0U);
  }
  const std::uintmax_t file_size = std::filesystem::file_size(path, ec);
  if (ec) {
    return MakeError(Verdict::kInternalError, "stat_failed",
                     "failed to inspect trace file size: " + PathToUtf8(path), 0U, 0U);
  }
  if (file_size > static_cast<std::uintmax_t>(limits.max_file_bytes)) {
    return MakeError(Verdict::kResourceExhaustion, "max_file_bytes_exceeded",
                     "trace file exceeds configured max_file_bytes limit", 0U, 0U);
  }

  std::ifstream ifs(path, std::ios::binary);
  if (!ifs.is_open()) {
    return MakeError(Verdict::kMalformedInput, "file_open_failed",
                     "failed to open trace file: " + PathToUtf8(path), 0U, 0U);
  }

  std::string buffer;
  buffer.reserve(static_cast<std::size_t>(file_size));
  std::vector<char> chunk(std::size_t{64U} * std::size_t{1024U});
  while (ifs) {
    ifs.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
    const std::streamsize got = ifs.gcount();
    if (got <= 0) {
      break;
    }
    const auto got_sz = static_cast<std::size_t>(got);
    if (got_sz > limits.max_file_bytes - buffer.size()) {
      return MakeError(Verdict::kResourceExhaustion, "max_file_bytes_exceeded",
                       "trace file grew beyond configured max_file_bytes limit while reading", 0U,
                       0U);
    }
    buffer.append(chunk.data(), got_sz);
  }
  if (ifs.bad()) {
    return MakeError(Verdict::kInternalError, "file_read_failed",
                     "I/O error while reading trace file: " + PathToUtf8(path), 0U, 0U);
  }

  return ParseTraceJsonl(buffer, limits);
}

std::string SerializeTraceJsonl(const Trace& trace) {
  std::string out;
  out.reserve(128U + trace.events.size() * 112U);

  const bool is_ordered = trace.header.ordered &&
                          std::is_sorted(trace.events.begin(), trace.events.end(), EventPairLess);

  AppendTraceHeaderJsonl(trace.header, static_cast<std::uint64_t>(trace.events.size()), is_ordered,
                         out);

  for (const Event& ev : trace.events) {
    AppendTraceEventJsonl(ev, out);
  }

  return out;
}

void CanonicalizeOrder(std::vector<Event>& events) {
  std::sort(events.begin(), events.end(), EventPairLess);
}

Verdict WriteFileAtomic(const std::filesystem::path& path, std::string_view content, bool force,
                        Diagnostic& error) {
  if (path.empty()) {
    error = Diagnostic{"empty_output_path", "output path must not be empty", 0U, 0U, 0U};
    return Verdict::kMalformedInput;
  }

  std::error_code ec;
  const auto sym_status = std::filesystem::symlink_status(path, ec);
  if (!ec && std::filesystem::exists(sym_status)) {
    if (std::filesystem::is_directory(sym_status)) {
      error = Diagnostic{"output_is_directory", "output path is a directory: " + PathToUtf8(path),
                         0U, 0U, 0U};
      return Verdict::kMalformedInput;
    }
    if (!force) {
      error = Diagnostic{
          "output_exists",
          "output file already exists (use --force to overwrite): " + PathToUtf8(path), 0U, 0U, 0U};
      return Verdict::kMalformedInput;
    }
    if (std::filesystem::is_symlink(sym_status)) {
      std::error_code target_ec;
      const auto target_status = std::filesystem::status(path, target_ec);
      if (!target_ec && std::filesystem::is_directory(target_status)) {
        error =
            Diagnostic{"output_is_directory",
                       "output symlink resolves to a directory: " + PathToUtf8(path), 0U, 0U, 0U};
        return Verdict::kMalformedInput;
      }
    }
  }

  const std::filesystem::path parent =
      path.has_parent_path() ? path.parent_path() : std::filesystem::path(".");
  const auto parent_status = std::filesystem::status(parent, ec);
  if (ec || !std::filesystem::exists(parent_status) ||
      !std::filesystem::is_directory(parent_status)) {
    error = Diagnostic{"parent_dir_missing",
                       "parent directory does not exist: " + PathToUtf8(parent), 0U, 0U, 0U};
    return Verdict::kMalformedInput;
  }

  const std::string base_tmp = "." + PathToUtf8(path.filename()) + ".tmp." +
                               Uint64ToDecimal(static_cast<std::uint64_t>(CurrentProcessId())) +
                               ".";
  std::filesystem::path tmp_path;
  constexpr int kMaxTmpAttempts = 64;

#ifdef _WIN32
  HANDLE handle = INVALID_HANDLE_VALUE;
  for (int attempt = 0; attempt < kMaxTmpAttempts; ++attempt) {
    const std::uint64_t seq = g_tmp_counter.fetch_add(1U, std::memory_order_relaxed) + 1U;
    tmp_path = parent / Utf8ToPath(base_tmp + Uint64ToDecimal(seq));
    handle = CreateFileW(tmp_path.c_str(), GENERIC_WRITE, 0UL, nullptr, CREATE_NEW,
                         FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle != INVALID_HANDLE_VALUE) {
      break;
    }
    const DWORD create_err = GetLastError();
    if (create_err != ERROR_FILE_EXISTS && create_err != ERROR_ALREADY_EXISTS) {
      error =
          Diagnostic{"tmp_open_failed",
                     "failed to create temporary file: " + PathToUtf8(tmp_path) + " (Win32 error " +
                         Uint64ToDecimal(static_cast<std::uint64_t>(create_err)) + ")",
                     0U, 0U, 0U};
      return Verdict::kInternalError;
    }
  }
  if (handle == INVALID_HANDLE_VALUE) {
    error = Diagnostic{"tmp_open_failed",
                       "failed to allocate unique temporary file in: " + PathToUtf8(parent), 0U, 0U,
                       0U};
    return Verdict::kInternalError;
  }

  std::size_t offset = 0U;
  while (offset < content.size()) {
    const std::size_t chunk_sz =
        std::min<std::size_t>(content.size() - offset, 16ULL * 1024ULL * 1024ULL);
    DWORD written = 0UL;
    if (!WriteFile(handle, content.data() + offset, static_cast<DWORD>(chunk_sz), &written,
                   nullptr) ||
        written == 0UL) {
      const DWORD write_err = GetLastError();
      CloseHandle(handle);
      std::error_code rm_ec;
      std::filesystem::remove(tmp_path, rm_ec);
      error =
          Diagnostic{"file_write_failed",
                     "failed to write temporary file: " + PathToUtf8(tmp_path) + " (Win32 error " +
                         Uint64ToDecimal(static_cast<std::uint64_t>(write_err)) + ")",
                     0U, 0U, 0U};
      return Verdict::kInternalError;
    }
    offset += static_cast<std::size_t>(written);
  }
  if (!CloseHandle(handle)) {
    const DWORD close_err = GetLastError();
    std::error_code rm_ec;
    std::filesystem::remove(tmp_path, rm_ec);
    error =
        Diagnostic{"file_close_failed",
                   "failed to close temporary file: " + PathToUtf8(tmp_path) + " (Win32 error " +
                       Uint64ToDecimal(static_cast<std::uint64_t>(close_err)) + ")",
                   0U, 0U, 0U};
    return Verdict::kInternalError;
  }

  const DWORD flags = MOVEFILE_WRITE_THROUGH | (force ? MOVEFILE_REPLACE_EXISTING : 0UL);
  if (!MoveFileExW(tmp_path.c_str(), path.c_str(), flags)) {
    const DWORD win_err = GetLastError();
    std::error_code rm_ec;
    std::filesystem::remove(tmp_path, rm_ec);
    if (!force && (win_err == ERROR_ALREADY_EXISTS || win_err == ERROR_FILE_EXISTS)) {
      error = Diagnostic{
          "output_exists",
          "output file already exists (use --force to overwrite): " + PathToUtf8(path), 0U, 0U, 0U};
      return Verdict::kMalformedInput;
    }
    error = Diagnostic{"atomic_rename_failed",
                       "failed to move temporary file into place (Win32 error " +
                           Uint64ToDecimal(static_cast<std::uint64_t>(win_err)) + ")",
                       0U, 0U, 0U};
    return Verdict::kInternalError;
  }
#else
  int fd = -1;
  for (int attempt = 0; attempt < kMaxTmpAttempts; ++attempt) {
    const std::uint64_t seq = g_tmp_counter.fetch_add(1U, std::memory_order_relaxed) + 1U;
    tmp_path = parent / Utf8ToPath(base_tmp + Uint64ToDecimal(seq));
    fd = ::open(tmp_path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (fd >= 0) {
      break;
    }
    if (errno != EEXIST) {
      error = Diagnostic{"tmp_open_failed",
                         "failed to create temporary file: " + PathToUtf8(tmp_path) + " (" +
                             std::strerror(errno) + ")",
                         0U, 0U, 0U};
      return Verdict::kInternalError;
    }
  }
  if (fd < 0) {
    error = Diagnostic{"tmp_open_failed",
                       "failed to allocate unique temporary file in: " + PathToUtf8(parent), 0U, 0U,
                       0U};
    return Verdict::kInternalError;
  }

  std::size_t offset = 0U;
  while (offset < content.size()) {
    const ssize_t written = ::write(fd, content.data() + offset, content.size() - offset);
    if (written < 0) {
      if (errno == EINTR) {
        continue;
      }
      const int write_err = errno;
      ::close(fd);
      std::error_code rm_ec;
      std::filesystem::remove(tmp_path, rm_ec);
      error = Diagnostic{"file_write_failed",
                         "failed to write temporary file: " + PathToUtf8(tmp_path) + " (" +
                             std::strerror(write_err) + ")",
                         0U, 0U, 0U};
      return Verdict::kInternalError;
    }
    offset += static_cast<std::size_t>(written);
  }
  if (::close(fd) != 0) {
    const int close_err = errno;
    std::error_code rm_ec;
    std::filesystem::remove(tmp_path, rm_ec);
    error = Diagnostic{"file_close_failed",
                       "failed to close temporary file: " + PathToUtf8(tmp_path) + " (" +
                           std::strerror(close_err) + ")",
                       0U, 0U, 0U};
    return Verdict::kInternalError;
  }

  if (!force) {
    if (::link(tmp_path.c_str(), path.c_str()) != 0) {
      const int link_err = errno;
      std::error_code rm_ec;
      std::filesystem::remove(tmp_path, rm_ec);
      if (link_err == EEXIST) {
        error =
            Diagnostic{"output_exists",
                       "output file already exists (use --force to overwrite): " + PathToUtf8(path),
                       0U, 0U, 0U};
        return Verdict::kMalformedInput;
      }
      error = Diagnostic{
          "atomic_rename_failed",
          "failed to publish temporary file: " + std::string(std::strerror(link_err)), 0U, 0U, 0U};
      return Verdict::kInternalError;
    }
    ::unlink(tmp_path.c_str());
  } else {
    std::filesystem::rename(tmp_path, path, ec);
    if (ec) {
      std::error_code rm_ec;
      std::filesystem::remove(tmp_path, rm_ec);
      error = Diagnostic{"atomic_rename_failed",
                         "failed to rename temporary file into place: " + ec.message(), 0U, 0U, 0U};
      return Verdict::kInternalError;
    }
  }
#endif

  return Verdict::kClean;
}

}  // namespace replayfold
