#include "studio_query.hpp"

#include "compare.hpp"
#include "crc32c.hpp"
#include "json_strict.hpp"
#include "pal.hpp"
#include "replayfold/cpg_format.hpp"
#include "replayfold/engine.hpp"
#include "replayfold/fold.hpp"
#include "replayfold/merkle.hpp"
#include "replayfold/monitor.hpp"
#include "replayfold/proof_bundle.hpp"
#include "replayfold/rfspec.hpp"
#include "replayfold/trace.hpp"
#include "replayfold/types.hpp"
#include "safe_io.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <limits>
#include <optional>
#include <queue>
#include <sstream>
#include <streambuf>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace replayfold::studio {
namespace {

constexpr std::uint64_t kMaxStudioFileBytes = 512ULL * 1024ULL * 1024ULL;
constexpr std::size_t kMaxPreviewBytes = 1024U;
constexpr std::size_t kMaxFormalPreviewBytes = 16ULL * 1024ULL;
constexpr std::size_t kMaxBlocksLimit = 1024U;
constexpr std::size_t kDefaultBlocksLimit = 256U;
constexpr std::size_t kMaxRangeCount = 512U;
constexpr std::size_t kDefaultRangeCount = 128U;
constexpr std::size_t kMaxCrossEdgesReturned = 512U;
constexpr std::size_t kMaxConeNodes = 256U;
constexpr std::size_t kMaxConeEdges = 512U;

class MemorySpanStreambuf final : public std::streambuf {
public:
  explicit MemorySpanStreambuf(const std::vector<std::uint8_t>& bytes) noexcept {
    char* begin = const_cast<char*>(reinterpret_cast<const char*>(bytes.data()));
    char* end = begin + static_cast<std::ptrdiff_t>(bytes.size());
    setg(begin, begin, end);
  }

protected:
  pos_type seekoff(off_type off, std::ios_base::seekdir dir,
                   std::ios_base::openmode which) override {
    if ((which & std::ios_base::in) == 0) {
      return pos_type(off_type(-1));
    }
    const off_type size = static_cast<off_type>(egptr() - eback());
    off_type base = 0;
    if (dir == std::ios_base::beg) {
      base = 0;
    } else if (dir == std::ios_base::cur) {
      base = static_cast<off_type>(gptr() - eback());
    } else if (dir == std::ios_base::end) {
      base = size;
    } else {
      return pos_type(off_type(-1));
    }
    if (off < -base || off > size - base) {
      return pos_type(off_type(-1));
    }
    const off_type target = base + off;
    setg(eback(), eback() + target, egptr());
    return pos_type(target);
  }

  pos_type seekpos(pos_type pos, std::ios_base::openmode which) override {
    return seekoff(off_type(pos), std::ios_base::beg, which);
  }
};

void EmitError(Verdict v, const Diagnostic& diag) {
  std::cerr << "error [" << diag.code << "]: " << diag.message << "\n";
  std::cout << "{\"verdict\":\"" << JsonEscapeString(ToString(v))
            << "\",\"exit_code\":" << ReplayExitCode(v)
            << ",\"diagnostic\":" << DiagnosticToJson(diag) << "}\n";
}

bool MatchFlag(const std::vector<std::string_view>& args, std::size_t& idx, std::string_view flag,
               std::optional<std::string_view>& out, std::string& err_msg) {
  const std::string_view arg = args[idx];
  if (arg == flag) {
    if (idx + 1U >= args.size()) {
      err_msg = "missing value for option " + std::string(flag);
      return true;
    }
    out = args[++idx];
    return true;
  }
  if (arg.size() > flag.size() && arg.substr(0U, flag.size()) == flag && arg[flag.size()] == '=') {
    out = arg.substr(flag.size() + 1U);
    return true;
  }
  return false;
}

std::string PreviewUtf8OrHex(std::span<const std::uint8_t> bytes, std::size_t cap,
                             bool& out_truncated) {
  out_truncated = bytes.size() > cap;
  const std::size_t n = std::min(bytes.size(), cap);
  if (n == 0U) {
    return {};
  }
  bool printable_utf8 = true;
  for (std::size_t i = 0U; i < n; ++i) {
    const unsigned char b = bytes[i];
    if (b == 0U || (b < 0x20U && b != '\t' && b != '\n' && b != '\r')) {
      printable_utf8 = false;
      break;
    }
  }
  if (printable_utf8) {
    std::string_view sv(reinterpret_cast<const char*>(bytes.data()), n);
    std::size_t utf8_line = 0U;
    std::size_t utf8_col = 0U;
    std::string utf8_err;
    if (ValidateUtf8(sv, 1U, utf8_line, utf8_col, utf8_err)) {
      return std::string(sv);
    }
  }
  static constexpr std::string_view kHex = "0123456789abcdef";
  std::string out = "0x";
  out.reserve(2U + n * 2U);
  for (std::size_t i = 0U; i < n; ++i) {
    out.push_back(kHex[(bytes[i] >> 4U) & 0x0FU]);
    out.push_back(kHex[bytes[i] & 0x0FU]);
  }
  return out;
}

struct BundleFormalPreviews {
  std::string tla_preview;
  bool tla_truncated = false;
  std::string smt_preview;
  bool smt_truncated = false;
};

void ExtractVerifiedBundlePreviews(const std::vector<std::uint8_t>& raw,
                                   BundleFormalPreviews& out) {
  out = BundleFormalPreviews{};
  if (raw.size() < kRfbdHeaderBytes) {
    return;
  }
  if (raw[0] != 'R' || raw[1] != 'F' || raw[2] != 'B' || raw[3] != 'D') {
    return;
  }
  std::size_t off = pal::ReadLe16(raw.data() + 12U);
  if (off < kRfbdHeaderBytes || off > raw.size()) {
    return;
  }
  while (off + 20U <= raw.size()) {
    const std::uint16_t ctype = pal::ReadLe16(raw.data() + off);
    const std::uint32_t plen = pal::ReadLe32(raw.data() + off + 4U);
    if (plen > raw.size() - off - 20U) {
      break;
    }
    const std::span<const std::uint8_t> crc_region(raw.data() + off, 16U + plen);
    const std::uint32_t expected_crc = pal::ReadLe32(raw.data() + off + 16U + plen);
    if (cpg_detail::Crc32cComputeConstexpr(crc_region) != expected_crc) {
      break;
    }
    const std::span<const std::uint8_t> payload(raw.data() + off + 16U, plen);
    if (ctype == static_cast<std::uint16_t>(RfbdChunkType::kTlaExport)) {
      out.tla_preview = PreviewUtf8OrHex(payload, kMaxFormalPreviewBytes, out.tla_truncated);
    } else if (ctype == static_cast<std::uint16_t>(RfbdChunkType::kSmtExport)) {
      out.smt_preview = PreviewUtf8OrHex(payload, kMaxFormalPreviewBytes, out.smt_truncated);
    } else if (ctype == static_cast<std::uint16_t>(RfbdChunkType::kEofTrailer)) {
      break;
    }
    off += 20U + plen;
  }
}

struct BackwardCone {
  std::vector<EventId> node_ids;
  std::vector<std::pair<EventId, EventId>> edges;
  bool truncated = false;
  bool gap_obscured = false;
};

BackwardCone ComputeBackwardCone(const std::vector<CpgEvent>& events, EventId target_id) {
  BackwardCone cone;
  if (target_id == 0ULL || events.empty()) {
    return cone;
  }
  std::unordered_map<EventId, std::size_t> id_to_idx;
  id_to_idx.reserve(events.size());
  std::vector<std::optional<std::size_t>> prev_same_actor(events.size(), std::nullopt);
  std::unordered_map<ActorId, std::size_t> last_by_actor;
  bool global_gap_seen_before = false;
  std::vector<bool> actor_saw_gap(events.size(), false);
  std::unordered_set<ActorId> gap_actors;

  for (std::size_t i = 0U; i < events.size(); ++i) {
    const auto& ev = events[i];
    if (ev.kind == CpgEventKind::kDiscontinuityGap) {
      global_gap_seen_before = true;
      gap_actors.insert(ev.actor_id);
    }
    actor_saw_gap[i] = global_gap_seen_before || gap_actors.contains(ev.actor_id);
    if (auto it = last_by_actor.find(ev.actor_id); it != last_by_actor.end()) {
      prev_same_actor[i] = it->second;
    }
    last_by_actor[ev.actor_id] = i;
    id_to_idx.emplace(ev.event_id, i);
  }

  auto start_it = id_to_idx.find(target_id);
  if (start_it == id_to_idx.end()) {
    cone.gap_obscured = true;
    return cone;
  }

  std::queue<std::size_t> q;
  std::unordered_set<std::size_t> visited;
  q.push(start_it->second);
  visited.insert(start_it->second);

  while (!q.empty()) {
    const std::size_t cur_idx = q.front();
    q.pop();
    const CpgEvent& cur = events[cur_idx];
    cone.node_ids.push_back(cur.event_id);
    if (cur.kind == CpgEventKind::kDiscontinuityGap || actor_saw_gap[cur_idx]) {
      cone.gap_obscured = true;
    }

    auto visit_pred = [&](EventId pred_id, std::size_t pred_idx) {
      if (!visited.contains(pred_idx)) {
        if (visited.size() >= kMaxConeNodes) {
          cone.truncated = true;
          return;
        }
        visited.insert(pred_idx);
        q.push(pred_idx);
      }
      if (cone.edges.size() >= kMaxConeEdges) {
        cone.truncated = true;
        return;
      }
      cone.edges.emplace_back(pred_id, cur.event_id);
    };

    for (EventId dep : cur.causal_deps) {
      auto dit = id_to_idx.find(dep);
      if (dit == id_to_idx.end()) {
        cone.gap_obscured = true;
        continue;
      }
      if (dit->second >= cur_idx) {
        cone.gap_obscured = true;
      }
      if (dit->second != cur_idx) {
        visit_pred(dep, dit->second);
      }
    }
    if (prev_same_actor[cur_idx].has_value()) {
      const std::size_t pidx = *prev_same_actor[cur_idx];
      visit_pred(events[pidx].event_id, pidx);
    }
  }

  std::sort(cone.node_ids.begin(), cone.node_ids.end());
  cone.node_ids.erase(std::unique(cone.node_ids.begin(), cone.node_ids.end()), cone.node_ids.end());
  std::sort(cone.edges.begin(), cone.edges.end());
  cone.edges.erase(std::unique(cone.edges.begin(), cone.edges.end()), cone.edges.end());
  return cone;
}

Verdict DecodeRftbEvents(const std::vector<std::uint8_t>& raw, const CpgLimits& limits,
                         std::vector<CpgEvent>& out_events, std::uint64_t& out_trace_id,
                         Diagnostic& err) {
  out_events.clear();
  out_trace_id = 0ULL;
  if (raw.size() > static_cast<std::size_t>(std::numeric_limits<std::ptrdiff_t>::max())) {
    err = {"trace_too_large", "trace exceeds addressable stream buffer", 0U, 0U, 0U};
    return Verdict::kResourceExhaustion;
  }
  MemorySpanStreambuf sbuf(raw);
  std::istream is(&sbuf);
  CpgStreamReader reader;
  const Verdict ov = reader.OpenStream(is, limits, false, &err);
  if (ov != Verdict::kClean) {
    return ov;
  }
  out_trace_id = reader.Header().trace_id;
  CpgEvent ev;
  for (;;) {
    CpgReadStatus st = CpgReadStatus::kEvent;
    const Verdict nv = reader.NextEvent(ev, st, err);
    if (nv != Verdict::kClean) {
      return nv;
    }
    if (st == CpgReadStatus::kEndOfFile) {
      break;
    }
    out_events.push_back(std::move(ev));
  }
  if (reader.EofStatus() != CpgEofStatus::kEofComplete) {
    err = {"incomplete_rftb_trace", "RFTB trace is truncated or missing EOF trailer", 0U, 0U, 0U};
    return Verdict::kMalformedInput;
  }
  return Verdict::kClean;
}

void WriteActorsArray(std::ostream& os, const std::vector<ActorId>& actors) {
  os << '[';
  for (std::size_t i = 0U; i < actors.size(); ++i) {
    if (i > 0U) {
      os << ',';
    }
    os << '"' << Uint64ToDecimal(actors[i]) << '"';
  }
  os << ']';
}

void WriteEventJson(std::ostream& os, std::uint64_t pos, const CpgEvent& ev) {
  bool op_trunc = false;
  bool in_trunc = false;
  bool out_trunc = false;
  bool st_trunc = false;
  const std::span<const std::uint8_t> op_bytes(
      reinterpret_cast<const std::uint8_t*>(ev.op_descriptor.data()), ev.op_descriptor.size());
  const std::string op_p = PreviewUtf8OrHex(op_bytes, kMaxPreviewBytes, op_trunc);
  const std::string in_p = PreviewUtf8OrHex(ev.input_bytes, kMaxPreviewBytes, in_trunc);
  const std::string out_p = PreviewUtf8OrHex(ev.output_bytes, kMaxPreviewBytes, out_trunc);
  const std::string st_p = PreviewUtf8OrHex(ev.state_snapshot_bytes, kMaxPreviewBytes, st_trunc);
  const bool flag_trunc = (ev.event_flags & (kCpgFlagInputTruncated | kCpgFlagOutputTruncated |
                                             kCpgFlagSnapshotTruncated)) != 0U;

  os << "{\"pos\":\"" << Uint64ToDecimal(pos) << "\",\"event_id\":\""
     << Uint64ToDecimal(ev.event_id) << "\",\"actor_id\":\"" << Uint64ToDecimal(ev.actor_id)
     << "\",\"seq_in_actor\":\"" << Uint64ToDecimal(ev.seq_in_actor) << "\",\"kind\":\""
     << JsonEscapeString(ToString(ev.kind))
     << "\",\"event_flags\":" << static_cast<unsigned int>(ev.event_flags) << ",\"clock_tag\":\""
     << JsonEscapeString(ToString(ev.clock_tag))
     << "\",\"truncated\":" << (flag_trunc ? "true" : "false") << ",\"op\":\""
     << JsonEscapeString(op_p) << "\",\"op_truncated\":" << (op_trunc ? "true" : "false")
     << ",\"deps\":[";
  for (std::size_t j = 0U; j < ev.causal_deps.size(); ++j) {
    if (j > 0U) {
      os << ',';
    }
    os << '"' << Uint64ToDecimal(ev.causal_deps[j]) << '"';
  }
  os << "],\"input\":\"" << JsonEscapeString(in_p)
     << "\",\"input_truncated\":" << (in_trunc ? "true" : "false") << ",\"output\":\""
     << JsonEscapeString(out_p) << "\",\"output_truncated\":" << (out_trunc ? "true" : "false")
     << ",\"state\":\"" << JsonEscapeString(st_p)
     << "\",\"state_truncated\":" << (st_trunc ? "true" : "false") << ",\"gap\":";
  if (ev.gap.has_value()) {
    os << "{\"dropped_count\":\"" << Uint64ToDecimal(ev.gap->dropped_count) << "\",\"first_seq\":\""
       << Uint64ToDecimal(ev.gap->first_dropped_seq) << "\",\"last_seq\":\""
       << Uint64ToDecimal(ev.gap->last_dropped_seq) << "\",\"reason\":\""
       << JsonEscapeString(ToString(ev.gap->drop_reason)) << "\"}";
  } else {
    os << "null";
  }
  os << '}';
}

}  // namespace

int HandleStudioSummary(const std::vector<std::string_view>& args) {
  std::optional<std::string_view> trace_arg;
  std::optional<std::string_view> spec_arg;
  std::optional<std::string_view> bundle_arg;
  bool enforce_causal = false;

  for (std::size_t i = 0U; i < args.size(); ++i) {
    std::string parse_err;
    if (MatchFlag(args, i, "--spec", spec_arg, parse_err) ||
        MatchFlag(args, i, "--bundle", bundle_arg, parse_err)) {
      if (!parse_err.empty()) {
        EmitError(Verdict::kMalformedInput, {"cli_error", parse_err, 0U, 0U, 0U});
        return 2;
      }
      continue;
    }
    const std::string_view arg = args[i];
    if (arg == "--enforce-causal-order") {
      enforce_causal = true;
    } else if (!arg.empty() && arg[0] == '-') {
      EmitError(Verdict::kMalformedInput,
                {"cli_error", "unknown argument: " + std::string(arg), 0U, 0U, 0U});
      return 2;
    } else if (!trace_arg.has_value()) {
      trace_arg = arg;
    } else {
      EmitError(Verdict::kMalformedInput,
                {"cli_error", "unexpected positional argument: " + std::string(arg), 0U, 0U, 0U});
      return 2;
    }
  }

  if (!trace_arg.has_value() && !bundle_arg.has_value()) {
    EmitError(Verdict::kMalformedInput,
              {"cli_error", "studio-summary requires <trace> and/or --bundle <path.rfbundle>", 0U,
               0U, 0U});
    return 2;
  }

  Diagnostic err;
  std::string fmt_str = "none";
  std::uint64_t trace_id = 0ULL;
  std::uint64_t event_count = 0ULL;
  std::uint64_t leaf_count = 0ULL;
  std::uint64_t block_events = 0ULL;
  std::string merkle_hex;
  bool saw_gap = false;
  bool saw_trunc = false;
  bool lossy = false;
  bool flight_recorder = false;
  bool window_wrapped = false;
  std::uint64_t evicted_events = 0ULL;
  std::string trigger_reason;
  std::uint64_t trigger_event_id = 0ULL;
  std::optional<std::uint64_t> trigger_step;
  std::uint64_t trigger_latency_us = 0ULL;
  std::uint64_t trigger_threshold_us = 0ULL;
  std::uint64_t gap_events = 0ULL;
  std::uint64_t dropped_events = 0ULL;
  std::size_t distinct_actors = 0U;
  std::vector<ActorId> actors;

  bool has_monitor = false;
  MonitorReport mrep;
  BackwardCone cone;

  if (trace_arg.has_value()) {
    std::vector<std::uint8_t> raw;
    Verdict v = ReadRegularFileSafe(pal::Utf8ToPath(*trace_arg), kMaxStudioFileBytes, raw, err);
    if (v != Verdict::kClean) {
      EmitError(v, err);
      return ReplayExitCode(v);
    }
    if (raw.size() < 4U) {
      EmitError(Verdict::kMalformedInput,
                {"truncated_header", "trace shorter than 4-byte magic", 0U, 0U, 0U});
      return 2;
    }

    std::vector<CpgEvent> events_for_monitor;
    bool loaded_events = false;

    if (raw[0] == 'R' && raw[1] == 'F' && raw[2] == 'T' && raw[3] == 'F') {
      fmt_str = "rftf";
      FoldedTrace folded;
      v = FoldedTrace::DecodeBytes(raw, FoldLimits{}, true, folded, err);
      if (v != Verdict::kClean) {
        EmitError(v, err);
        return ReplayExitCode(v);
      }
      constexpr std::uint32_t kLossyFlags =
          kFoldFlagLossyCanonicalized | kFoldFlagDropMetadata | kFoldFlagDropSnapshots;
      lossy = ((folded.FeatureFlags() & kLossyFlags) != 0U) ||
              (folded.Mode() != FoldMode::kBitIdentical);
      trace_id = folded.TraceId();
      event_count = folded.EventCount();
      leaf_count = folded.LeafCount();
      block_events = folded.BlockEvents();
      merkle_hex = DigestToHex(folded.MerkleRoot());
      if (event_count > 0ULL) {
        const auto& root = folded.RootSummary();
        saw_gap = root.has_gap;
        gap_events = root.gap_event_count;
        dropped_events = root.dropped_event_count;
        saw_trunc = (root.fault_flags & (kFaultFlagInputTruncated | kFaultFlagOutputTruncated |
                                         kFaultFlagSnapshotTruncated)) != 0U;
        distinct_actors = root.distinct_actor_count;
        actors = root.actors_inline_exact;
      }
      if (spec_arg.has_value() || saw_gap) {
        if (spec_arg.has_value() && lossy) {
          EmitError(Verdict::kMalformedInput,
                    {"lossy_folded_trace", "cannot run monitor on lossy RFTF trace", 0U, 0U, 0U});
          return 2;
        }
        if (spec_arg.has_value()) {
          v = folded.Unfold(events_for_monitor, err);
          if (v != Verdict::kClean) {
            EmitError(v, err);
            return ReplayExitCode(v);
          }
          loaded_events = true;
        }
      }
      // Inspect leading event & small metadata efficiently for Flight-Recorder flags on RFTF.
      if (event_count > 0ULL && !lossy) {
        std::vector<CpgEvent> head_evs;
        Diagnostic h_err;
        if (folded.RangeUnfold(0ULL, std::min<std::uint64_t>(event_count, 2U), head_evs, h_err) ==
            Verdict::kClean) {
          for (const auto& he : head_evs) {
            if (he.kind == CpgEventKind::kDiscontinuityGap && he.gap.has_value() &&
                he.gap->drop_reason == DropReason::kWindowWrapped) {
              flight_recorder = true;
              window_wrapped = true;
              saw_gap = true;
              evicted_events = he.gap->dropped_count;
            }
          }
        }
      }
    } else if (raw[0] == 'R' && raw[1] == 'F' && raw[2] == 'T' && raw[3] == 'B') {
      fmt_str = "rftb";
      // Also parse RFTB metadata entries for Flight-Recorder trigger/wrap attributes.
      {
        MemorySpanStreambuf msbuf(raw);
        std::istream mis(&msbuf);
        CpgStreamReader mreader;
        Diagnostic merr;
        if (mreader.OpenStream(mis, CpgLimits{}, false, &merr) == Verdict::kClean) {
          CpgEvent mev;
          CpgReadStatus mst = CpgReadStatus::kEvent;
          while (mreader.NextEvent(mev, mst, merr) == Verdict::kClean &&
                 mst != CpgReadStatus::kEndOfFile) {
          }
          for (const auto& md : mreader.Metadata()) {
            const std::string val(reinterpret_cast<const char*>(md.value.data()), md.value.size());
            if (md.key == "flight_recorder" && val == "1") {
              flight_recorder = true;
            } else if (md.key == "window_wrapped" && val == "1") {
              window_wrapped = true;
              saw_gap = true;
            } else if (md.key == "evicted_events") {
              if (auto p = ParseUint64Canonical(val); p.has_value()) {
                evicted_events = *p;
              }
            } else if (md.key == "trigger_reason" && val != "none") {
              trigger_reason = val;
            } else if (md.key == "trigger_event_id") {
              if (auto p = ParseUint64Canonical(val); p.has_value()) {
                trigger_event_id = *p;
              }
            } else if (md.key == "trigger_latency_us") {
              if (auto p = ParseUint64Canonical(val); p.has_value()) {
                trigger_latency_us = *p;
              }
            } else if (md.key == "trigger_threshold_us") {
              if (auto p = ParseUint64Canonical(val); p.has_value()) {
                trigger_threshold_us = *p;
              }
            }
          }
        }
      }
      v = DecodeRftbEvents(raw, CpgLimits{}, events_for_monitor, trace_id, err);
      if (v != Verdict::kClean) {
        EmitError(v, err);
        return ReplayExitCode(v);
      }
      loaded_events = true;
      event_count = events_for_monitor.size();
      std::unordered_set<ActorId> aset;
      MerkleBuilder mb;
      std::optional<std::uint64_t> fallback_trigger_step;
      EventId fallback_trigger_event_id = 0ULL;
      for (std::size_t idx = 0U; idx < events_for_monitor.size(); ++idx) {
        const auto& ev = events_for_monitor[idx];
        aset.insert(ev.actor_id);
        if (ev.kind == CpgEventKind::kDiscontinuityGap) {
          saw_gap = true;
          ++gap_events;
          if (ev.gap.has_value()) {
            const std::uint64_t avail = std::numeric_limits<std::uint64_t>::max() - dropped_events;
            dropped_events += std::min(ev.gap->dropped_count, avail);
            if (ev.gap->drop_reason == DropReason::kWindowWrapped) {
              flight_recorder = true;
              window_wrapped = true;
              evicted_events = std::max(evicted_events, ev.gap->dropped_count);
            }
          }
        }
        if (ev.kind == CpgEventKind::kTrigger && !fallback_trigger_step.has_value()) {
          fallback_trigger_step = static_cast<std::uint64_t>(idx);
          fallback_trigger_event_id = ev.event_id;
          if (trigger_reason.empty()) {
            trigger_reason = "host_trigger";
          }
        }
        if (trigger_event_id != 0ULL && ev.event_id == trigger_event_id &&
            !trigger_step.has_value()) {
          trigger_step = static_cast<std::uint64_t>(idx);
        }
        if ((ev.event_flags & (kCpgFlagInputTruncated | kCpgFlagOutputTruncated |
                               kCpgFlagSnapshotTruncated)) != 0U) {
          saw_trunc = true;
        }
        mb.PushEvent(ev);
      }
      if (!trigger_step.has_value() && fallback_trigger_step.has_value()) {
        trigger_step = fallback_trigger_step;
        if (trigger_event_id == 0ULL) {
          trigger_event_id = fallback_trigger_event_id;
        }
      }
      merkle_hex = DigestToHex(mb.FinalizeRoot());
      distinct_actors = aset.size();
      actors.assign(aset.begin(), aset.end());
      std::sort(actors.begin(), actors.end());
      if (actors.size() > 64U) {
        actors.resize(64U);
      }
    } else {
      EmitError(Verdict::kMalformedInput,
                {"unknown_magic", "expected RFTB or RFTF magic header", 0U, 0U, 0U});
      return 2;
    }

    if (spec_arg.has_value() && loaded_events) {
      std::vector<std::uint8_t> spec_raw;
      MonitorOptions mopts;
      mopts.enforce_causal_order = enforce_causal;
      v = ReadRegularFileSafe(pal::Utf8ToPath(*spec_arg), mopts.limits.max_spec_bytes, spec_raw,
                              err);
      if (v != Verdict::kClean) {
        EmitError(v, err);
        return ReplayExitCode(v);
      }
      MonitorSpec spec;
      v = ParseMonitorSpecAuto(
          std::string_view(reinterpret_cast<const char*>(spec_raw.data()), spec_raw.size()),
          *spec_arg, spec, err, mopts.limits);
      if (v != Verdict::kClean) {
        EmitError(v, err);
        return ReplayExitCode(v);
      }
      v = CheckTraceWithMonitor(events_for_monitor, spec, mopts, mrep, err);
      if (v != Verdict::kClean) {
        EmitError(v, err);
        return ReplayExitCode(v);
      }
      has_monitor = true;
      if (window_wrapped) {
        mrep.saw_gap = true;
        if (mrep.status == MonitorStatus::kSatisfied) {
          mrep.status = MonitorStatus::kInconclusiveDueToGap;
        }
      }
      saw_gap = saw_gap || mrep.saw_gap;
      saw_trunc = saw_trunc || mrep.saw_truncation;
      if (mrep.status == MonitorStatus::kViolated && mrep.first_violating_event_id != 0ULL) {
        cone = ComputeBackwardCone(events_for_monitor, mrep.first_violating_event_id);
      }
    }
  }

  bool has_bundle = false;
  ProofBundleSummary bsum;
  BundleFormalPreviews bprev;
  if (bundle_arg.has_value()) {
    std::vector<std::uint8_t> braw;
    ProofBundleVerifyOptions vopts;
    vopts.recheck_monitor = true;
    Verdict bv =
        ReadRegularFileSafe(pal::Utf8ToPath(*bundle_arg), vopts.limits.max_bundle_bytes, braw, err);
    if (bv != Verdict::kClean) {
      EmitError(bv, err);
      return ReplayExitCode(bv);
    }
    bv = VerifyProofBundleBytes(braw, vopts, bsum, err);
    if (bv != Verdict::kClean) {
      EmitError(bv, err);
      return ReplayExitCode(bv);
    }
    ExtractVerifiedBundlePreviews(braw, bprev);
    has_bundle = true;
  }

  std::cout << "{\"command\":\"studio-summary\",\"verdict\":\"clean\",\"exit_code\":0,\"trace\":{"
            << "\"format\":\"" << fmt_str << "\",\"trace_id\":\"" << Uint64ToDecimal(trace_id)
            << "\",\"event_count\":\"" << Uint64ToDecimal(event_count) << "\",\"leaf_count\":\""
            << Uint64ToDecimal(leaf_count) << "\",\"block_events\":\""
            << Uint64ToDecimal(block_events) << "\",\"merkle_root\":\"" << merkle_hex
            << "\",\"saw_gap\":" << (saw_gap ? "true" : "false")
            << ",\"saw_truncation\":" << (saw_trunc ? "true" : "false")
            << ",\"lossy\":" << (lossy ? "true" : "false")
            << ",\"flight_recorder\":" << (flight_recorder ? "true" : "false")
            << ",\"window_wrapped\":" << (window_wrapped ? "true" : "false")
            << ",\"evicted_events\":\"" << Uint64ToDecimal(evicted_events)
            << "\",\"trigger_reason\":\"" << JsonEscapeString(trigger_reason)
            << "\",\"trigger_event_id\":\"" << Uint64ToDecimal(trigger_event_id)
            << "\",\"trigger_step\":";
  if (trigger_step.has_value()) {
    std::cout << '"' << Uint64ToDecimal(*trigger_step) << '"';
  } else {
    std::cout << "null";
  }
  std::cout << ",\"trigger_latency_us\":\"" << Uint64ToDecimal(trigger_latency_us)
            << "\",\"trigger_threshold_us\":\"" << Uint64ToDecimal(trigger_threshold_us)
            << "\",\"gap_events\":\"" << Uint64ToDecimal(gap_events) << "\",\"dropped_events\":\""
            << Uint64ToDecimal(dropped_events) << "\",\"distinct_actors\":\""
            << Uint64ToDecimal(distinct_actors) << "\",\"actors\":";
  WriteActorsArray(std::cout, actors);
  std::cout << "},\"monitor\":";
  if (has_monitor) {
    std::cout << "{\"status\":\"" << ToString(mrep.status) << "\",\"spec_id\":\""
              << JsonEscapeString(mrep.spec_id) << "\",\"spec_hash\":\""
              << DigestToHex(mrep.spec_hash)
              << "\",\"saw_gap\":" << (mrep.saw_gap ? "true" : "false")
              << ",\"saw_truncation\":" << (mrep.saw_truncation ? "true" : "false")
              << ",\"causal_order_checked\":" << (mrep.causal_order_checked ? "true" : "false")
              << ",\"causal_order_valid\":" << (mrep.causal_order_valid ? "true" : "false")
              << ",\"gap_events\":\"" << Uint64ToDecimal(mrep.gap_events)
              << "\",\"dropped_events\":\"" << Uint64ToDecimal(mrep.dropped_events)
              << "\",\"truncated_events\":\"" << Uint64ToDecimal(mrep.truncated_events)
              << "\",\"first_violating_rule_id\":\""
              << JsonEscapeString(mrep.first_violating_rule_id)
              << "\",\"first_violating_event_id\":\""
              << Uint64ToDecimal(mrep.first_violating_event_id) << "\",\"first_violating_step\":\""
              << Uint64ToDecimal(mrep.first_violating_step) << "\",\"first_violation_reason\":\""
              << JsonEscapeString(mrep.first_violation_reason) << "\",\"backward_cone_ids\":[";
    for (std::size_t i = 0U; i < cone.node_ids.size(); ++i) {
      if (i > 0U) {
        std::cout << ',';
      }
      std::cout << '"' << Uint64ToDecimal(cone.node_ids[i]) << '"';
    }
    std::cout << "],\"backward_cone_edges\":[";
    for (std::size_t i = 0U; i < cone.edges.size(); ++i) {
      if (i > 0U) {
        std::cout << ',';
      }
      std::cout << "{\"src\":\"" << Uint64ToDecimal(cone.edges[i].first) << "\",\"dst\":\""
                << Uint64ToDecimal(cone.edges[i].second) << "\"}";
    }
    std::cout << "],\"cone_truncated\":" << (cone.truncated ? "true" : "false")
              << ",\"cone_gap_obscured\":" << (cone.gap_obscured ? "true" : "false") << '}';
  } else {
    std::cout << "null";
  }
  std::cout << ",\"bundle\":";
  if (has_bundle) {
    std::cout << "{\"verified\":true,\"trace_format\":\""
              << (bsum.trace_format == RfbdTraceFormat::kRftb ? "rftb" : "rftf")
              << "\",\"trace_id\":\"" << Uint64ToDecimal(bsum.trace_id)
              << "\",\"trace_event_count\":\"" << Uint64ToDecimal(bsum.trace_event_count)
              << "\",\"monitor_status\":\"" << ToString(bsum.verdict)
              << "\",\"monitor_rechecked\":" << (bsum.monitor_rechecked ? "true" : "false")
              << ",\"causal_order_checked\":" << (bsum.causal_order_checked ? "true" : "false")
              << ",\"minimized\":" << (bsum.minimized ? "true" : "false")
              << ",\"saw_gap\":" << (bsum.saw_gap ? "true" : "false")
              << ",\"saw_truncation\":" << (bsum.saw_truncation ? "true" : "false")
              << ",\"spec_id\":\"" << JsonEscapeString(bsum.spec_id) << "\",\"spec_hash\":\""
              << DigestToHex(bsum.spec_hash) << "\",\"trace_merkle_root\":\""
              << DigestToHex(bsum.trace_merkle_root) << "\",\"binding_hash\":\""
              << DigestToHex(bsum.binding_hash) << "\",\"original_merkle_root\":\""
              << JsonEscapeString(bsum.original_merkle_root_hex)
              << "\",\"first_violating_rule_id\":\""
              << JsonEscapeString(bsum.first_violating_rule_id)
              << "\",\"first_violating_event_id\":\""
              << Uint64ToDecimal(bsum.first_violating_event_id)
              << "\",\"has_tla\":" << (bsum.has_tla ? "true" : "false")
              << ",\"has_smt\":" << (bsum.has_smt ? "true" : "false") << ",\"tla_preview\":\""
              << JsonEscapeString(bprev.tla_preview)
              << "\",\"tla_truncated\":" << (bprev.tla_truncated ? "true" : "false")
              << ",\"smt_preview\":\"" << JsonEscapeString(bprev.smt_preview)
              << "\",\"smt_truncated\":" << (bprev.smt_truncated ? "true" : "false") << '}';
  } else {
    std::cout << "null";
  }
  std::cout << "}\n";
  return 0;
}

int HandleStudioBlocks(const std::vector<std::string_view>& args) {
  std::optional<std::string_view> trace_arg;
  std::optional<std::string_view> start_arg;
  std::optional<std::string_view> limit_arg;

  for (std::size_t i = 0U; i < args.size(); ++i) {
    std::string parse_err;
    if (MatchFlag(args, i, "--start-leaf", start_arg, parse_err) ||
        MatchFlag(args, i, "--limit", limit_arg, parse_err)) {
      if (!parse_err.empty()) {
        EmitError(Verdict::kMalformedInput, {"cli_error", parse_err, 0U, 0U, 0U});
        return 2;
      }
      continue;
    }
    const std::string_view arg = args[i];
    if (!arg.empty() && arg[0] == '-') {
      EmitError(Verdict::kMalformedInput,
                {"cli_error", "unknown argument: " + std::string(arg), 0U, 0U, 0U});
      return 2;
    }
    if (!trace_arg.has_value()) {
      trace_arg = arg;
    } else {
      EmitError(Verdict::kMalformedInput,
                {"cli_error", "unexpected positional argument: " + std::string(arg), 0U, 0U, 0U});
      return 2;
    }
  }
  if (!trace_arg.has_value()) {
    EmitError(Verdict::kMalformedInput,
              {"cli_error", "studio-blocks requires <trace.rftb|trace.rftf>", 0U, 0U, 0U});
    return 2;
  }

  std::size_t start_leaf = 0U;
  std::size_t limit = kDefaultBlocksLimit;
  if (start_arg.has_value()) {
    const auto p = ParseUint64Canonical(*start_arg);
    if (!p.has_value() ||
        *p > static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max())) {
      EmitError(
          Verdict::kMalformedInput,
          {"invalid_start_leaf", "--start-leaf must be a valid unsigned integer", 0U, 0U, 0U});
      return 2;
    }
    start_leaf = static_cast<std::size_t>(*p);
  }
  if (limit_arg.has_value()) {
    const auto p = ParseUint64Canonical(*limit_arg);
    if (!p.has_value() || *p == 0ULL || *p > kMaxBlocksLimit) {
      EmitError(Verdict::kMalformedInput,
                {"invalid_limit", "--limit must be in [1, 1024]", 0U, 0U, 0U});
      return 2;
    }
    limit = static_cast<std::size_t>(*p);
  }

  std::vector<std::uint8_t> raw;
  Diagnostic err;
  Verdict v = ReadRegularFileSafe(pal::Utf8ToPath(*trace_arg), kMaxStudioFileBytes, raw, err);
  if (v != Verdict::kClean) {
    EmitError(v, err);
    return ReplayExitCode(v);
  }
  if (raw.size() < 4U) {
    EmitError(Verdict::kMalformedInput,
              {"truncated_header", "trace shorter than 4-byte magic", 0U, 0U, 0U});
    return 2;
  }

  FoldedTrace folded;
  if (raw[0] == 'R' && raw[1] == 'F' && raw[2] == 'T' && raw[3] == 'F') {
    v = FoldedTrace::DecodeBytes(raw, FoldLimits{}, true, folded, err);
  } else if (raw[0] == 'R' && raw[1] == 'F' && raw[2] == 'T' && raw[3] == 'B') {
    MemorySpanStreambuf sbuf(raw);
    std::istream is(&sbuf);
    CpgStreamReader reader;
    v = reader.OpenStream(is, {}, false, &err);
    if (v == Verdict::kClean) {
      FoldOptions fopts;
      fopts.mode = FoldMode::kBitIdentical;
      v = FoldedTrace::FoldFromReader(reader, fopts, folded, err);
    }
  } else {
    EmitError(Verdict::kMalformedInput,
              {"unknown_magic", "expected RFTB or RFTF magic header", 0U, 0U, 0U});
    return 2;
  }
  if (v != Verdict::kClean) {
    EmitError(v, err);
    return ReplayExitCode(v);
  }

  const std::size_t leaf_total = folded.LeafCount();
  const std::size_t begin = std::min(start_leaf, leaf_total);
  const std::size_t end = std::min(leaf_total, begin + limit);

  std::cout << "{\"command\":\"studio-blocks\",\"verdict\":\"clean\",\"exit_code\":0,"
            << "\"trace_id\":\"" << Uint64ToDecimal(folded.TraceId()) << "\",\"event_count\":\""
            << Uint64ToDecimal(folded.EventCount()) << "\",\"block_events\":\""
            << Uint64ToDecimal(folded.BlockEvents()) << "\",\"leaf_count\":\""
            << Uint64ToDecimal(leaf_total) << "\",\"start_leaf\":\"" << Uint64ToDecimal(begin)
            << "\",\"merkle_root\":\"" << DigestToHex(folded.MerkleRoot()) << "\",\"blocks\":[";
  std::uint64_t running_pos = 0ULL;
  for (std::size_t idx = 0U; idx < begin; ++idx) {
    running_pos += folded.LeafSummary(idx).event_count;
  }
  for (std::size_t idx = begin; idx < end; ++idx) {
    if (idx > begin) {
      std::cout << ',';
    }
    const auto& b = folded.LeafSummary(idx);
    const std::uint64_t global_start = running_pos;
    running_pos += b.event_count;
    const bool b_trunc = (b.fault_flags & (kFaultFlagInputTruncated | kFaultFlagOutputTruncated |
                                           kFaultFlagSnapshotTruncated)) != 0U;
    std::cout << "{\"leaf_index\":\"" << Uint64ToDecimal(idx) << "\",\"start_pos\":\""
              << Uint64ToDecimal(global_start) << "\",\"event_count\":\""
              << Uint64ToDecimal(b.event_count) << "\",\"min_seq\":\"" << Uint64ToDecimal(b.min_seq)
              << "\",\"max_seq\":\"" << Uint64ToDecimal(b.max_seq) << "\",\"min_event_id\":\""
              << Uint64ToDecimal(b.min_event_id) << "\",\"max_event_id\":\""
              << Uint64ToDecimal(b.max_event_id) << "\",\"state_hash\":\""
              << DigestToHex(b.state_hash) << "\",\"has_gap\":" << (b.has_gap ? "true" : "false")
              << ",\"gap_event_count\":\"" << Uint64ToDecimal(b.gap_event_count)
              << "\",\"dropped_event_count\":\"" << Uint64ToDecimal(b.dropped_event_count)
              << "\",\"has_truncation\":" << (b_trunc ? "true" : "false")
              << ",\"has_fault\":" << (b.has_fault ? "true" : "false")
              << ",\"fault_flags\":" << b.fault_flags << ",\"inbound_cross_count\":\""
              << Uint64ToDecimal(b.inbound_cross_count) << "\",\"outbound_cross_count\":\""
              << Uint64ToDecimal(b.outbound_cross_count) << "\",\"dangling_dep_count\":\""
              << Uint64ToDecimal(b.dangling_dep_count) << "\",\"distinct_actor_count\":\""
              << Uint64ToDecimal(b.distinct_actor_count) << "\",\"actors\":";
    WriteActorsArray(std::cout, b.actors_inline_exact);
    std::cout << '}';
  }
  std::cout << "]}\n";
  return 0;
}

int HandleStudioRange(const std::vector<std::string_view>& args) {
  std::optional<std::string_view> trace_arg;
  std::optional<std::string_view> start_arg;
  std::optional<std::string_view> count_arg;

  for (std::size_t i = 0U; i < args.size(); ++i) {
    std::string parse_err;
    if (MatchFlag(args, i, "--start", start_arg, parse_err) ||
        MatchFlag(args, i, "--count", count_arg, parse_err)) {
      if (!parse_err.empty()) {
        EmitError(Verdict::kMalformedInput, {"cli_error", parse_err, 0U, 0U, 0U});
        return 2;
      }
      continue;
    }
    const std::string_view arg = args[i];
    if (!arg.empty() && arg[0] == '-') {
      EmitError(Verdict::kMalformedInput,
                {"cli_error", "unknown argument: " + std::string(arg), 0U, 0U, 0U});
      return 2;
    }
    if (!trace_arg.has_value()) {
      trace_arg = arg;
    } else {
      EmitError(Verdict::kMalformedInput,
                {"cli_error", "unexpected positional argument: " + std::string(arg), 0U, 0U, 0U});
      return 2;
    }
  }
  if (!trace_arg.has_value()) {
    EmitError(Verdict::kMalformedInput,
              {"cli_error", "studio-range requires <trace.rftb|trace.rftf>", 0U, 0U, 0U});
    return 2;
  }

  std::uint64_t start = 0ULL;
  std::uint64_t count = kDefaultRangeCount;
  if (start_arg.has_value()) {
    const auto p = ParseUint64Canonical(*start_arg);
    if (!p.has_value()) {
      EmitError(Verdict::kMalformedInput,
                {"invalid_start", "--start must be a non-negative integer", 0U, 0U, 0U});
      return 2;
    }
    start = *p;
  }
  if (count_arg.has_value()) {
    const auto p = ParseUint64Canonical(*count_arg);
    if (!p.has_value() || *p == 0ULL || *p > kMaxRangeCount) {
      EmitError(Verdict::kMalformedInput,
                {"invalid_count", "--count must be in [1, 512]", 0U, 0U, 0U});
      return 2;
    }
    count = *p;
  }

  std::vector<std::uint8_t> raw;
  Diagnostic err;
  Verdict v = ReadRegularFileSafe(pal::Utf8ToPath(*trace_arg), kMaxStudioFileBytes, raw, err);
  if (v != Verdict::kClean) {
    EmitError(v, err);
    return ReplayExitCode(v);
  }
  if (raw.size() < 4U) {
    EmitError(Verdict::kMalformedInput,
              {"truncated_header", "trace shorter than 4-byte magic", 0U, 0U, 0U});
    return 2;
  }

  std::vector<CpgEvent> slice;
  std::vector<CrossEdge> cross_edges;
  std::uint64_t total_events = 0ULL;
  bool cross_truncated = false;

  bool cross_computed = true;

  if (raw[0] == 'R' && raw[1] == 'F' && raw[2] == 'T' && raw[3] == 'F') {
    FoldedTrace folded;
    v = FoldedTrace::DecodeBytes(raw, FoldLimits{}, true, folded, err);
    if (v != Verdict::kClean) {
      EmitError(v, err);
      return ReplayExitCode(v);
    }
    total_events = folded.EventCount();
    if (start < total_events) {
      const std::uint64_t eff_count = std::min(count, total_events - start);
      v = folded.RangeUnfold(start, eff_count, slice, err);
      if (v != Verdict::kClean) {
        EmitError(v, err);
        return ReplayExitCode(v);
      }
      v = folded.QueryCrossingEdges(start, eff_count, false, cross_edges, err);
      if (v != Verdict::kClean) {
        EmitError(v, err);
        return ReplayExitCode(v);
      }
      if (cross_edges.size() > kMaxCrossEdgesReturned) {
        cross_edges.resize(kMaxCrossEdgesReturned);
        cross_truncated = true;
      }
    }
  } else if (raw[0] == 'R' && raw[1] == 'F' && raw[2] == 'T' && raw[3] == 'B') {
    MemorySpanStreambuf sbuf(raw);
    std::istream is(&sbuf);
    CpgStreamReader reader;
    v = reader.OpenStream(is, {}, false, &err);
    if (v != Verdict::kClean) {
      EmitError(v, err);
      return ReplayExitCode(v);
    }
    CpgEvent ev;
    std::uint64_t idx = 0ULL;
    for (;;) {
      CpgReadStatus st = CpgReadStatus::kEvent;
      v = reader.NextEvent(ev, st, err);
      if (v != Verdict::kClean) {
        EmitError(v, err);
        return ReplayExitCode(v);
      }
      if (st == CpgReadStatus::kEndOfFile) {
        break;
      }
      if (idx >= start && slice.size() < static_cast<std::size_t>(count)) {
        slice.push_back(std::move(ev));
      }
      ++idx;
    }
    if (reader.EofStatus() != CpgEofStatus::kEofComplete) {
      EmitError(Verdict::kMalformedInput,
                {"incomplete_rftb_trace", "RFTB trace is truncated", 0U, 0U, 0U});
      return 2;
    }
    total_events = idx;
    cross_computed = false;
  } else {
    EmitError(Verdict::kMalformedInput,
              {"unknown_magic", "expected RFTB or RFTF magic header", 0U, 0U, 0U});
    return 2;
  }

  std::cout << "{\"command\":\"studio-range\",\"verdict\":\"clean\",\"exit_code\":0,"
            << "\"total_events\":\"" << Uint64ToDecimal(total_events) << "\",\"start\":\""
            << Uint64ToDecimal(start) << "\",\"returned\":" << slice.size() << ",\"events\":[";
  for (std::size_t i = 0U; i < slice.size(); ++i) {
    if (i > 0U) {
      std::cout << ',';
    }
    WriteEventJson(std::cout, start + static_cast<std::uint64_t>(i), slice[i]);
  }
  std::cout << "],\"cross_edges\":[";
  for (std::size_t i = 0U; i < cross_edges.size(); ++i) {
    if (i > 0U) {
      std::cout << ',';
    }
    std::cout << "{\"src_event_id\":\"" << Uint64ToDecimal(cross_edges[i].src_event_id)
              << "\",\"src_pos\":\"" << Uint64ToDecimal(cross_edges[i].src_pos)
              << "\",\"dst_event_id\":\"" << Uint64ToDecimal(cross_edges[i].dst_event_id)
              << "\",\"dst_pos\":\"" << Uint64ToDecimal(cross_edges[i].dst_pos) << "\"}";
  }
  std::cout << "],\"cross_edges_truncated\":" << (cross_truncated ? "true" : "false")
            << ",\"cross_edges_computed\":" << (cross_computed ? "true" : "false") << "}\n";
  return 0;
}

}  // namespace replayfold::studio
