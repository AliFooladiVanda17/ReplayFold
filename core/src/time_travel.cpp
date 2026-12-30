#include "replayfold/time_travel.hpp"

#include "json_strict.hpp"
#include "replayfold/merkle.hpp"

#include <algorithm>
#include <map>
#include <sstream>
#include <unordered_set>

namespace replayfold {
namespace {

constexpr std::uint64_t kSyntheticCfEventBase = 0x7000000000000000ULL;

std::string SerializeJsonValueCanonical(const JsonValue& v) {
  if (v.IsNull()) {
    return "null";
  }
  if (v.IsBool()) {
    return v.AsBool() ? "true" : "false";
  }
  if (v.IsNumber()) {
    return v.AsNumber().raw;
  }
  if (v.IsString()) {
    return std::string("\"") + JsonEscapeString(v.AsString()) + "\"";
  }
  if (v.IsArray()) {
    std::string out = "[";
    const auto& arr = v.AsArray();
    for (std::size_t i = 0U; i < arr.size(); ++i) {
      if (i > 0U) {
        out.push_back(',');
      }
      out += SerializeJsonValueCanonical(arr[i]);
    }
    out.push_back(']');
    return out;
  }
  std::string out = "{";
  const auto& obj = v.AsObject();
  for (std::size_t i = 0U; i < obj.size(); ++i) {
    if (i > 0U) {
      out.push_back(',');
    }
    out.push_back('"');
    out += JsonEscapeString(obj[i].first);
    out += "\":";
    out += SerializeJsonValueCanonical(obj[i].second);
  }
  out.push_back('}');
  return out;
}

bool TryExtractObjectMap(std::string_view text, std::map<std::string, std::string>& out) {
  out.clear();
  if (text.empty()) {
    return false;
  }
  const JsonParseResult pr = ParseStrictJson(text);
  if (pr.verdict != Verdict::kClean || !pr.value.has_value() || !pr.value->IsObject()) {
    return false;
  }
  for (const auto& [k, val] : pr.value->AsObject()) {
    out[k] = SerializeJsonValueCanonical(val);
  }
  return true;
}

std::string BytesToUtf8String(const std::vector<std::uint8_t>& b) {
  if (b.empty()) {
    return {};
  }
  for (std::uint8_t ch : b) {
    if (ch == 0U || (ch < 0x20U && ch != '\t' && ch != '\n' && ch != '\r')) {
      return {};
    }
  }
  return std::string(reinterpret_cast<const char*>(b.data()), b.size());
}

std::vector<std::uint8_t> StringToBytes(std::string_view s) {
  return std::vector<std::uint8_t>(reinterpret_cast<const std::uint8_t*>(s.data()),
                                   reinterpret_cast<const std::uint8_t*>(s.data()) + s.size());
}

std::string_view ActionToString(SeamPatchAction a) noexcept {
  switch (a) {
    case SeamPatchAction::kDrop:
      return "drop";
    case SeamPatchAction::kDuplicate:
      return "duplicate";
    case SeamPatchAction::kDelaySkewMs:
      return "delay_skew_ms";
    case SeamPatchAction::kInjectError:
      return "inject_error";
    case SeamPatchAction::kOverrideRng:
      return "override_rng";
    case SeamPatchAction::kMutatePayload:
      return "mutate_payload";
  }
  return "unknown";
}

bool ParsePatchAction(std::string_view s, SeamPatchAction& out) noexcept {
  if (s == "drop") {
    out = SeamPatchAction::kDrop;
    return true;
  }
  if (s == "duplicate") {
    out = SeamPatchAction::kDuplicate;
    return true;
  }
  if (s == "delay_skew_ms" || s == "delay" || s == "skew_ms") {
    out = SeamPatchAction::kDelaySkewMs;
    return true;
  }
  if (s == "inject_error" || s == "error_code") {
    out = SeamPatchAction::kInjectError;
    return true;
  }
  if (s == "override_rng" || s == "rng") {
    out = SeamPatchAction::kOverrideRng;
    return true;
  }
  if (s == "mutate_payload" || s == "payload_json") {
    out = SeamPatchAction::kMutatePayload;
    return true;
  }
  return false;
}

bool ParseEventIdField(const JsonValue& v, EventId& out) noexcept {
  if (v.IsNumber() && v.AsNumber().uint_val.has_value()) {
    out = *v.AsNumber().uint_val;
    return out > 0ULL;
  }
  if (v.IsString()) {
    const auto p = ParseUint64Canonical(v.AsString());
    if (p.has_value() && *p > 0ULL) {
      out = *p;
      return true;
    }
  }
  return false;
}

}  // namespace

std::vector<StateKeyDelta> ComputeStateJsonDeltas(std::string_view prev_json,
                                                  std::string_view cur_json) {
  std::vector<StateKeyDelta> out;
  std::map<std::string, std::string> prev_m;
  std::map<std::string, std::string> cur_m;
  const bool has_prev = TryExtractObjectMap(prev_json, prev_m);
  const bool has_cur = TryExtractObjectMap(cur_json, cur_m);
  if (!has_cur) {
    return out;
  }
  if (!has_prev) {
    for (const auto& [k, v] : cur_m) {
      out.push_back(StateKeyDelta{k, "added", "", v});
    }
    return out;
  }
  for (const auto& [k, pv] : prev_m) {
    const auto it = cur_m.find(k);
    if (it == cur_m.end()) {
      out.push_back(StateKeyDelta{k, "removed", pv, ""});
    } else if (it->second != pv) {
      out.push_back(StateKeyDelta{k, "changed", pv, it->second});
    }
  }
  for (const auto& [k, cv] : cur_m) {
    if (prev_m.find(k) == prev_m.end()) {
      out.push_back(StateKeyDelta{k, "added", "", cv});
    }
  }
  return out;
}

Verdict ComputeTimeTravelStep(const std::vector<CpgEvent>& events, std::uint64_t step_index,
                              std::size_t checkpoint_stride,
                              const std::vector<std::string>& watch_keys, TimeTravelStepResult& out,
                              Diagnostic& error) {
  out = TimeTravelStepResult{};
  out.total_events = events.size();
  out.checkpoint_stride = checkpoint_stride == 0U ? 16U : checkpoint_stride;
  if (events.empty()) {
    return Verdict::kClean;
  }
  if (step_index >= events.size()) {
    error = Diagnostic{"step_out_of_range",
                       "step index exceeds trace length (" + std::to_string(events.size()) + ")",
                       0U, 0U, 0U};
    return Verdict::kMalformedInput;
  }
  out.step_index = step_index;
  out.checkpoint_index = (step_index / out.checkpoint_stride) * out.checkpoint_stride;
  out.has_prev = step_index > 0ULL;
  out.has_next = (step_index + 1ULL) < events.size();
  out.has_event = true;
  out.event = events[static_cast<std::size_t>(step_index)];

  // Track latest state snapshot up to step_index - 1 and at step_index deterministically.
  std::string last_state;
  std::string prev_state;
  for (std::size_t i = 0U; i <= static_cast<std::size_t>(step_index); ++i) {
    if (events[i].kind == CpgEventKind::kDiscontinuityGap || events[i].gap.has_value()) {
      out.saw_gap_up_to_step = true;
    }
    const std::string s = BytesToUtf8String(events[i].state_snapshot_bytes);
    if (i == static_cast<std::size_t>(step_index)) {
      prev_state = last_state;
      if (!s.empty()) {
        last_state = s;
      }
    } else if (!s.empty()) {
      last_state = s;
    }
  }
  out.prev_state_json = prev_state;
  out.cur_state_json = last_state;
  out.deltas = ComputeStateJsonDeltas(prev_state, last_state);

  std::map<std::string, std::string> prev_m;
  std::map<std::string, std::string> cur_m;
  (void)TryExtractObjectMap(prev_state, prev_m);
  (void)TryExtractObjectMap(last_state, cur_m);
  for (const auto& wk : watch_keys) {
    WatchEntry we;
    we.key = wk;
    const auto cit = cur_m.find(wk);
    const auto pit = prev_m.find(wk);
    if (cit != cur_m.end()) {
      we.present = true;
      we.value = cit->second;
      we.changed = (pit == prev_m.end() || pit->second != cit->second);
    } else {
      we.present = false;
      we.changed = (pit != prev_m.end());
    }
    out.watches.push_back(std::move(we));
  }
  return Verdict::kClean;
}

Verdict ParseCounterfactualPatchesJson(std::string_view json,
                                       std::vector<CounterfactualPatch>& out_patches,
                                       Diagnostic& error) {
  out_patches.clear();
  const JsonParseResult pr = ParseStrictJson(json);
  if (pr.verdict != Verdict::kClean || !pr.value.has_value() || !pr.value->IsObject()) {
    error = pr.error.code.empty() ? Diagnostic{"invalid_patches_json",
                                               "patches must be a strict JSON object", 0U, 0U, 0U}
                                  : pr.error;
    return Verdict::kMalformedInput;
  }
  const JsonValue* arr_v = pr.value->Find("patches");
  if (arr_v == nullptr || !arr_v->IsArray()) {
    error = Diagnostic{"missing_patches_array", "expected top-level \"patches\" array", 0U, 0U, 0U};
    return Verdict::kMalformedInput;
  }
  if (arr_v->AsArray().size() > kMaxCounterfactualPatches) {
    error = Diagnostic{"too_many_patches", "patch count exceeds limit (64)", 0U, 0U, 0U};
    return Verdict::kResourceExhaustion;
  }
  for (const auto& item : arr_v->AsArray()) {
    if (!item.IsObject()) {
      error = Diagnostic{"invalid_patch_entry", "each patch must be a JSON object", 0U, 0U, 0U};
      return Verdict::kMalformedInput;
    }
    CounterfactualPatch p;
    for (const auto& [field_name, field_val] : item.AsObject()) {
      (void)field_val;
      if (field_name != "target_event_id" && field_name != "action" && field_name != "value" &&
          field_name != "error_code" && field_name != "target_field" && field_name != "payload" &&
          field_name != "payload_json") {
        error = Diagnostic{"unknown_patch_field", "unknown patch field: " + field_name, 0U, 0U, 0U};
        return Verdict::kMalformedInput;
      }
    }
    const JsonValue* tid = item.Find("target_event_id");
    if (tid == nullptr || !ParseEventIdField(*tid, p.target_event_id)) {
      error = Diagnostic{"invalid_target_event_id",
                         "patch requires positive integer/decimal target_event_id", 0U, 0U, 0U};
      return Verdict::kMalformedInput;
    }
    const JsonValue* act = item.Find("action");
    if (act == nullptr || !act->IsString() || !ParsePatchAction(act->AsString(), p.action)) {
      error = Diagnostic{"invalid_patch_action",
                         "action must be one of drop, duplicate, delay_skew_ms, inject_error, "
                         "override_rng, mutate_payload",
                         0U, 0U, 0U};
      return Verdict::kMalformedInput;
    }
    if (const JsonValue* iv = item.Find("value"); iv != nullptr) {
      if (!iv->IsNumber() || !iv->AsNumber().int_val.has_value()) {
        error = Diagnostic{"invalid_patch_value", "patch value must be an integer", 0U, 0U, 0U};
        return Verdict::kMalformedInput;
      }
      p.int_value = *iv->AsNumber().int_val;
    }
    if (const JsonValue* ec = item.Find("error_code"); ec != nullptr) {
      if (!ec->IsString() || ec->AsString().size() > 64U) {
        error =
            Diagnostic{"invalid_error_code", "error_code must be a string <= 64 bytes", 0U, 0U, 0U};
        return Verdict::kMalformedInput;
      }
      p.error_code = ec->AsString();
    }
    if (p.action == SeamPatchAction::kInjectError && p.error_code.empty()) {
      p.error_code = "EIO";
    }
    if (const JsonValue* tf = item.Find("target_field"); tf != nullptr) {
      if (!tf->IsString() ||
          (tf->AsString() != "input" && tf->AsString() != "output" && tf->AsString() != "state")) {
        error = Diagnostic{"invalid_target_field",
                           "target_field must be \"input\", \"output\", or \"state\"", 0U, 0U, 0U};
        return Verdict::kMalformedInput;
      }
      p.target_field = tf->AsString();
    }
    const JsonValue* pl = item.Find("payload");
    const JsonValue* pj = item.Find("payload_json");
    if (pl != nullptr && pj != nullptr) {
      error = Diagnostic{"conflicting_payload_fields",
                         "specify only one of \"payload\" or \"payload_json\"", 0U, 0U, 0U};
      return Verdict::kMalformedInput;
    }
    if (pl != nullptr) {
      p.payload_json = SerializeJsonValueCanonical(*pl);
    } else if (pj != nullptr) {
      if (!pj->IsString()) {
        error =
            Diagnostic{"invalid_payload_json", "payload_json must be a JSON string", 0U, 0U, 0U};
        return Verdict::kMalformedInput;
      }
      const JsonParseResult inner = ParseStrictJson(pj->AsString());
      if (inner.verdict != Verdict::kClean || !inner.value.has_value()) {
        error = Diagnostic{"invalid_payload_json", "payload_json must be valid RFC 8259 JSON", 0U,
                           0U, 0U};
        return Verdict::kMalformedInput;
      }
      p.payload_json = SerializeJsonValueCanonical(*inner.value);
    } else if (p.action == SeamPatchAction::kMutatePayload) {
      error = Diagnostic{"missing_payload",
                         "mutate_payload requires \"payload\" or \"payload_json\"", 0U, 0U, 0U};
      return Verdict::kMalformedInput;
    }
    out_patches.push_back(std::move(p));
  }
  return Verdict::kClean;
}

Verdict RunCounterfactualComparison(const std::vector<CpgEvent>& original_events,
                                    const std::vector<CounterfactualPatch>& patches,
                                    std::uint64_t trace_id, const MonitorSpec* monitor_spec,
                                    CounterfactualComparison& out, Diagnostic& error) {
  out = CounterfactualComparison{};
  out.baseline_events = original_events.size();

  // Compute collision-free synthetic EventId base for duplicated events.
  EventId next_synth_id = kSyntheticCfEventBase;
  std::unordered_set<EventId> existing_ids;
  existing_ids.reserve(original_events.size());
  for (const auto& ev : original_events) {
    existing_ids.insert(ev.event_id);
  }
  auto AllocSynthId = [&]() -> EventId {
    while (existing_ids.contains(next_synth_id)) {
      ++next_synth_id;
    }
    existing_ids.insert(next_synth_id);
    return next_synth_id++;
  };

  std::vector<AppliedPatchRecord> patch_records;
  patch_records.reserve(patches.size());
  for (const auto& p : patches) {
    patch_records.push_back(
        AppliedPatchRecord{p.target_event_id, std::string(ActionToString(p.action)), false, ""});
  }

  std::vector<CpgEvent> cf_events;
  cf_events.reserve(original_events.size() + patches.size());
  std::map<ActorId, std::uint64_t> last_actor_seq;
  for (const auto& ev : original_events) {
    bool drop = false;
    bool duplicate = false;
    CpgEvent cur = ev;

    for (std::size_t pi = 0U; pi < patches.size(); ++pi) {
      const auto& p = patches[pi];
      if (p.target_event_id != ev.event_id) {
        continue;
      }
      patch_records[pi].matched = true;
      switch (p.action) {
        case SeamPatchAction::kDrop:
          drop = true;
          patch_records[pi].detail = "dropped event (discontinuity marker inserted)";
          break;
        case SeamPatchAction::kDuplicate:
          duplicate = true;
          patch_records[pi].detail = "duplicated delivery event deterministically";
          break;
        case SeamPatchAction::kDelaySkewMs: {
          const std::string skew =
              std::string("{\"cf_skew_ms\":") + std::to_string(p.int_value) + "}";
          cur.output_bytes = StringToBytes(skew);
          patch_records[pi].detail = "applied clock skew " + std::to_string(p.int_value) + "ms";
          break;
        }
        case SeamPatchAction::kInjectError: {
          const std::string err_json =
              std::string("{\"cf_error\":\"") + JsonEscapeString(p.error_code) + "\",\"ok\":false}";
          cur.output_bytes = StringToBytes(err_json);
          patch_records[pi].detail = "injected error " + p.error_code;
          break;
        }
        case SeamPatchAction::kOverrideRng: {
          const std::string rng_json =
              std::string("{\"cf_rng\":") + std::to_string(p.int_value) + "}";
          cur.output_bytes = StringToBytes(rng_json);
          patch_records[pi].detail = "overrode PRNG output to " + std::to_string(p.int_value);
          break;
        }
        case SeamPatchAction::kMutatePayload: {
          const std::vector<std::uint8_t> nb = StringToBytes(p.payload_json);
          if (p.target_field == "input") {
            cur.input_bytes = nb;
          } else if (p.target_field == "output") {
            cur.output_bytes = nb;
          } else if (p.target_field == "state" || !cur.state_snapshot_bytes.empty()) {
            cur.state_snapshot_bytes = nb;
            cur.event_flags |= kCpgFlagHasStateSnapshot;
          } else {
            cur.input_bytes = nb;
          }
          patch_records[pi].detail = "mutated payload bytes";
          break;
        }
      }
    }

    if (drop) {
      for (std::size_t pi = 0U; pi < patches.size(); ++pi) {
        if (patches[pi].target_event_id == ev.event_id &&
            patches[pi].action != SeamPatchAction::kDrop) {
          patch_records[pi].detail += " (superseded by drop on same event)";
        }
      }
      // Honest causality: emit an explicit discontinuity gap marker rather than silently erasing.
      const std::uint64_t prev_seq = last_actor_seq[ev.actor_id];
      if (prev_seq == std::numeric_limits<std::uint64_t>::max()) {
        error = Diagnostic{"seq_overflow", "seq_in_actor overflow during counterfactual drop", 0U,
                           0U, ev.event_id};
        return Verdict::kResourceExhaustion;
      }
      CpgEvent gap;
      gap.event_id = AllocSynthId();
      gap.actor_id = ev.actor_id;
      const std::uint64_t seq =
          std::max<std::uint64_t>(ev.seq_in_actor, prev_seq + std::uint64_t{1});
      gap.seq_in_actor = seq;
      last_actor_seq[ev.actor_id] = seq;
      gap.kind = CpgEventKind::kDiscontinuityGap;
      gap.op_descriptor = "cf_dropped";
      gap.gap = CpgGapMetadata{1ULL, seq, seq, DropReason::kConsumerError};
      cf_events.push_back(std::move(gap));
      continue;
    }

    const std::uint64_t prev_seq = last_actor_seq[cur.actor_id];
    if (prev_seq == std::numeric_limits<std::uint64_t>::max()) {
      error = Diagnostic{"seq_overflow", "seq_in_actor overflow during counterfactual replay", 0U,
                         0U, cur.event_id};
      return Verdict::kResourceExhaustion;
    }
    const std::uint64_t seq =
        std::max<std::uint64_t>(cur.seq_in_actor, prev_seq + std::uint64_t{1});
    cur.seq_in_actor = seq;
    last_actor_seq[cur.actor_id] = seq;
    cf_events.push_back(cur);

    if (duplicate) {
      if (seq == std::numeric_limits<std::uint64_t>::max()) {
        error = Diagnostic{"seq_overflow",
                           "seq_in_actor overflow while duplicating event at UINT64_MAX", 0U, 0U,
                           cur.event_id};
        return Verdict::kResourceExhaustion;
      }
      CpgEvent dup = cur;
      dup.event_id = AllocSynthId();
      dup.seq_in_actor = seq + 1ULL;
      last_actor_seq[cur.actor_id] = dup.seq_in_actor;
      dup.causal_deps = {cur.event_id};
      cf_events.push_back(std::move(dup));
    }
  }

  out.counterfactual_events = cf_events.size();
  out.applied_patches = std::move(patch_records);

  FoldOptions fopts;
  fopts.trace_id = trace_id;
  fopts.mode = FoldMode::kBitIdentical;
  FoldedTrace base_fold;
  FoldedTrace cf_fold;
  Verdict v = FoldedTrace::FoldEvents(original_events, fopts, base_fold, error);
  if (v != Verdict::kClean) {
    return v;
  }
  v = FoldedTrace::FoldEvents(cf_events, fopts, cf_fold, error);
  if (v != Verdict::kClean) {
    return v;
  }

  out.baseline_merkle_root = DigestToHex(base_fold.MerkleRoot());
  out.counterfactual_merkle_root = DigestToHex(cf_fold.MerkleRoot());

  MerkleDiffResult diff;
  v = FoldedTrace::Diff(base_fold, cf_fold, MerkleDiffOptions{}, diff, error);
  if (v != Verdict::kClean) {
    return v;
  }
  out.identical_merkle = diff.identical;
  out.subtrees_pruned = diff.subtrees_pruned;
  out.diff_ranges = diff.ranges;
  if (!diff.identical && !diff.ranges.empty()) {
    out.first_divergence_step = diff.ranges.front().start;
  }

  if (monitor_spec != nullptr) {
    MonitorOptions mopts;
    mopts.enforce_causal_order = false;
    MonitorReport orig_rep;
    MonitorReport cf_rep;
    v = CheckTraceWithMonitor(original_events, *monitor_spec, mopts, orig_rep, error);
    if (v != Verdict::kClean) {
      return v;
    }
    v = CheckTraceWithMonitor(cf_events, *monitor_spec, mopts, cf_rep, error);
    if (v != Verdict::kClean) {
      return v;
    }
    out.has_monitor = true;
    out.original_verdict = orig_rep.status;
    out.counterfactual_verdict = cf_rep.status;
    out.original_rule_id = orig_rep.first_violating_rule_id;
    out.counterfactual_rule_id = cf_rep.first_violating_rule_id;
    out.original_violating_event_id = orig_rep.first_violating_event_id;
    out.counterfactual_violating_event_id = cf_rep.first_violating_event_id;
    out.original_saw_gap = orig_rep.saw_gap;
    out.counterfactual_saw_gap = cf_rep.saw_gap;
  }

  out.counterfactual_trace = std::move(cf_events);
  return Verdict::kClean;
}

std::string TimeTravelStepToJson(const TimeTravelStepResult& step) {
  std::ostringstream os;
  os << "{\"command\":\"step\",\"verdict\":\"clean\",\"exit_code\":0,\"total_events\":\""
     << Uint64ToDecimal(step.total_events) << "\",\"step_index\":\""
     << Uint64ToDecimal(step.step_index) << "\",\"checkpoint_stride\":" << step.checkpoint_stride
     << ",\"checkpoint_index\":\"" << Uint64ToDecimal(step.checkpoint_index)
     << "\",\"has_prev\":" << (step.has_prev ? "true" : "false")
     << ",\"has_next\":" << (step.has_next ? "true" : "false")
     << ",\"saw_gap_up_to_step\":" << (step.saw_gap_up_to_step ? "true" : "false") << ",\"event\":";
  if (step.has_event) {
    os << "{\"event_id\":\"" << Uint64ToDecimal(step.event.event_id) << "\",\"actor_id\":\""
       << Uint64ToDecimal(step.event.actor_id) << "\",\"seq_in_actor\":\""
       << Uint64ToDecimal(step.event.seq_in_actor) << "\",\"kind\":\""
       << JsonEscapeString(ToString(step.event.kind)) << "\",\"op\":\""
       << JsonEscapeString(step.event.op_descriptor) << "\"}";
  } else {
    os << "null";
  }
  os << ",\"prev_state\":\"" << JsonEscapeString(step.prev_state_json) << "\",\"cur_state\":\""
     << JsonEscapeString(step.cur_state_json) << "\",\"deltas\":[";
  for (std::size_t i = 0U; i < step.deltas.size(); ++i) {
    if (i > 0U) {
      os << ',';
    }
    const auto& d = step.deltas[i];
    os << "{\"key\":\"" << JsonEscapeString(d.key) << "\",\"kind\":\"" << d.kind
       << "\",\"before\":\"" << JsonEscapeString(d.before) << "\",\"after\":\""
       << JsonEscapeString(d.after) << "\"}";
  }
  os << "],\"watches\":[";
  for (std::size_t i = 0U; i < step.watches.size(); ++i) {
    if (i > 0U) {
      os << ',';
    }
    const auto& w = step.watches[i];
    os << "{\"key\":\"" << JsonEscapeString(w.key)
       << "\",\"present\":" << (w.present ? "true" : "false") << ",\"value\":\""
       << JsonEscapeString(w.value) << "\",\"changed\":" << (w.changed ? "true" : "false") << '}';
  }
  os << "]}";
  return os.str();
}

std::string CounterfactualComparisonToJson(const CounterfactualComparison& cmp) {
  std::ostringstream os;
  os << "{\"command\":\"counterfactual\",\"verdict\":\"clean\",\"exit_code\":0,"
     << "\"identical_merkle\":" << (cmp.identical_merkle ? "true" : "false")
     << ",\"baseline_events\":\"" << Uint64ToDecimal(cmp.baseline_events)
     << "\",\"counterfactual_events\":\"" << Uint64ToDecimal(cmp.counterfactual_events)
     << "\",\"baseline_merkle_root\":\"" << cmp.baseline_merkle_root
     << "\",\"counterfactual_merkle_root\":\"" << cmp.counterfactual_merkle_root
     << "\",\"subtrees_pruned\":\"" << Uint64ToDecimal(cmp.subtrees_pruned)
     << "\",\"first_divergence_step\":";
  if (cmp.first_divergence_step.has_value()) {
    os << '"' << Uint64ToDecimal(*cmp.first_divergence_step) << '"';
  } else {
    os << "null";
  }
  os << ",\"diff_ranges\":[";
  for (std::size_t i = 0U; i < cmp.diff_ranges.size(); ++i) {
    if (i > 0U) {
      os << ',';
    }
    os << "{\"start\":\"" << Uint64ToDecimal(cmp.diff_ranges[i].start) << "\",\"count\":\""
       << Uint64ToDecimal(cmp.diff_ranges[i].count) << "\"}";
  }
  os << "],\"has_monitor\":" << (cmp.has_monitor ? "true" : "false") << ",\"original_verdict\":\""
     << (cmp.has_monitor ? JsonEscapeString(ToString(cmp.original_verdict)) : "")
     << "\",\"counterfactual_verdict\":\""
     << (cmp.has_monitor ? JsonEscapeString(ToString(cmp.counterfactual_verdict)) : "")
     << "\",\"original_rule_id\":\"" << JsonEscapeString(cmp.original_rule_id)
     << "\",\"counterfactual_rule_id\":\"" << JsonEscapeString(cmp.counterfactual_rule_id)
     << "\",\"original_violating_event_id\":\"" << Uint64ToDecimal(cmp.original_violating_event_id)
     << "\",\"counterfactual_violating_event_id\":\""
     << Uint64ToDecimal(cmp.counterfactual_violating_event_id)
     << "\",\"original_saw_gap\":" << (cmp.original_saw_gap ? "true" : "false")
     << ",\"counterfactual_saw_gap\":" << (cmp.counterfactual_saw_gap ? "true" : "false")
     << ",\"applied_patches\":[";
  for (std::size_t i = 0U; i < cmp.applied_patches.size(); ++i) {
    if (i > 0U) {
      os << ',';
    }
    const auto& p = cmp.applied_patches[i];
    os << "{\"target_event_id\":\"" << Uint64ToDecimal(p.target_event_id) << "\",\"action\":\""
       << JsonEscapeString(p.action) << "\",\"matched\":" << (p.matched ? "true" : "false")
       << ",\"detail\":\"" << JsonEscapeString(p.detail) << "\"}";
  }
  os << "]}";
  return os.str();
}

}  // namespace replayfold
