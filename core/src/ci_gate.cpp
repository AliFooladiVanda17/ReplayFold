#include "replayfold/ci_gate.hpp"

#include "json_strict.hpp"
#include "replayfold/fold.hpp"

#include <algorithm>
#include <cstdint>
#include <iomanip>
#include <limits>
#include <sstream>
#include <string>
#include <string_view>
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

std::string MdEsc(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (const char ch_raw : s) {
    const unsigned char ch = static_cast<unsigned char>(ch_raw);
    if (ch == '\n' || ch == '\r') {
      out.push_back(' ');
    } else if (ch == '`' || ch == '|' || ch == '\\' || ch == '<' || ch == '>' || ch == '[' ||
               ch == ']' || ch == '*' || ch == '_') {
      out.push_back('\\');
      out.push_back(static_cast<char>(ch));
    } else if (ch >= 0x20U) {
      out.push_back(static_cast<char>(ch));
    }
  }
  return out;
}

CiGateLatencyStats ExtractLatencyStats(std::span<const CpgEvent> events) {
  std::vector<std::uint64_t> samples;
  Limits jlim;
  jlim.max_nesting_depth = 32U;
  jlim.max_object_keys = 128U;
  jlim.max_string_bytes = 64ULL * 1024ULL;
  for (const auto& ev : events) {
    if (ev.state_snapshot_bytes.empty()) {
      continue;
    }
    const std::string_view sv(reinterpret_cast<const char*>(ev.state_snapshot_bytes.data()),
                              ev.state_snapshot_bytes.size());
    const JsonParseResult pr = ParseStrictJson(sv, jlim);
    if (pr.verdict != Verdict::kClean || !pr.value.has_value() || !pr.value->IsObject()) {
      continue;
    }
    for (const std::string_view k : {"lat_us", "duration_us"}) {
      if (const JsonValue* v = pr.value->Find(k);
          v != nullptr && v->IsNumber() && v->AsNumber().uint_val.has_value()) {
        samples.push_back(*v->AsNumber().uint_val);
        break;
      }
    }
  }
  CiGateLatencyStats stats;
  if (samples.empty()) {
    return stats;
  }
  std::sort(samples.begin(), samples.end());
  stats.available = true;
  stats.sample_count = samples.size();
  const auto Pct = [&](double q) -> std::uint64_t {
    const std::size_t idx = std::min<std::size_t>(
        samples.size() - 1U,
        static_cast<std::size_t>(q * static_cast<double>(samples.size() - 1U)));
    return samples[idx];
  };
  stats.p50_us = Pct(0.50);
  stats.p99_us = Pct(0.99);
  stats.max_us = samples.back();
  return stats;
}

std::string BuildMarkdownScorecard(const CiGateReport& rep) {
  std::ostringstream md;
  const std::string icon = (rep.verdict == "PASS")   ? "PASS"
                           : (rep.verdict == "FAIL") ? "FAIL"
                                                     : "INCONCLUSIVE_DUE_TO_GAP";
  md << "### ReplayFold CI Regression Gate: **" << icon << "**\n\n";
  md << "| Metric | Baseline (`" << MdEsc(rep.baseline_label) << "`) | Candidate (`"
     << MdEsc(rep.candidate_label) << "`) |\n";
  md << "| --- | ---: | ---: |\n";
  md << "| Events | " << rep.baseline_events << " | " << rep.candidate_events << " |\n";
  md << "| Merkle Root | `" << DigestToHex(rep.baseline_merkle_root).substr(0, 16) << "` | `"
     << DigestToHex(rep.candidate_merkle_root).substr(0, 16) << "` |\n";
  md << "| Monitor Verdict | — | `" << ToString(rep.monitor_status) << "` |\n";
  md << "| Divergent Ranges | — | " << rep.diff_segments << " (pruned " << rep.subtrees_pruned
     << " subtrees) |\n";
  if (rep.baseline_latency.available || rep.candidate_latency.available) {
    md << "| p50 Latency | "
       << (rep.baseline_latency.available ? (std::to_string(rep.baseline_latency.p50_us) + " us")
                                          : "n/a")
       << " | "
       << (rep.candidate_latency.available ? (std::to_string(rep.candidate_latency.p50_us) + " us")
                                           : "n/a")
       << " |\n";
    md << "| p99 Latency | "
       << (rep.baseline_latency.available ? (std::to_string(rep.baseline_latency.p99_us) + " us")
                                          : "n/a")
       << " | "
       << (rep.candidate_latency.available ? (std::to_string(rep.candidate_latency.p99_us) + " us")
                                           : "n/a")
       << " |\n";
  } else {
    md << "| Latency (p50 / p99) | n/a | n/a |\n";
  }
  if (!rep.failure_reasons.empty()) {
    md << "\n**Gate findings:**\n";
    for (const auto& r : rep.failure_reasons) {
      md << "- " << MdEsc(r) << "\n";
    }
  }
  return md.str();
}

}  // namespace

Verdict RunCiGate(std::span<const CpgEvent> baseline_events,
                  std::span<const CpgEvent> candidate_events, const MonitorSpec& spec,
                  const CiGateOptions& options, CiGateReport& out_report, Diagnostic& error) {
  out_report = CiGateReport{};
  out_report.baseline_label = options.baseline_label;
  out_report.candidate_label = options.candidate_label;
  out_report.spec_id = spec.spec_id;
  out_report.baseline_events = baseline_events.size();
  out_report.candidate_events = candidate_events.size();

  FoldOptions fopts;
  fopts.trace_id = options.trace_id;
  fopts.mode = FoldMode::kBitIdentical;
  FoldedTrace base_fold;
  FoldedTrace cand_fold;
  Verdict v = FoldedTrace::FoldEvents(baseline_events, fopts, base_fold, error);
  if (v != Verdict::kClean) {
    return v;
  }
  v = FoldedTrace::FoldEvents(candidate_events, fopts, cand_fold, error);
  if (v != Verdict::kClean) {
    return v;
  }
  out_report.baseline_merkle_root = base_fold.MerkleRoot();
  out_report.candidate_merkle_root = cand_fold.MerkleRoot();

  MerkleDiffResult diff;
  v = FoldedTrace::Diff(base_fold, cand_fold, MerkleDiffOptions{}, diff, error);
  if (v != Verdict::kClean) {
    return v;
  }
  out_report.identical_merkle = diff.identical;
  out_report.diff_segments = static_cast<std::uint64_t>(diff.ranges.size());
  out_report.subtrees_pruned = diff.subtrees_pruned;

  MonitorOptions mopts;
  mopts.enforce_causal_order = options.enforce_causal_order;
  MonitorReport mrep;
  v = CheckTraceWithMonitor(candidate_events, spec, mopts, mrep, error);
  if (v != Verdict::kClean) {
    return v;
  }
  out_report.spec_hash = mrep.spec_hash;
  out_report.monitor_status = mrep.status;
  out_report.saw_gap = mrep.saw_gap;
  out_report.saw_truncation = mrep.saw_truncation;
  out_report.first_violating_rule_id = mrep.first_violating_rule_id;
  out_report.first_violating_event_id = mrep.first_violating_event_id;

  out_report.baseline_latency = ExtractLatencyStats(baseline_events);
  out_report.candidate_latency = ExtractLatencyStats(candidate_events);

  bool fail_hard = false;
  bool fail_gap = false;

  if (mrep.status == MonitorStatus::kViolated) {
    fail_hard = true;
    out_report.failure_reasons.push_back("Invariant violated: " + mrep.first_violating_rule_id +
                                         " at e" + std::to_string(mrep.first_violating_event_id));
  }
  if (options.strict_gaps && (mrep.status == MonitorStatus::kInconclusiveDueToGap || mrep.saw_gap ||
                              mrep.saw_truncation)) {
    fail_gap = true;
    out_report.failure_reasons.push_back(
        "Strict gap gate blocked PASS due to discontinuity gap or truncation");
  }
  if (options.max_diff_segments.has_value() &&
      out_report.diff_segments > *options.max_diff_segments) {
    fail_hard = true;
    out_report.failure_reasons.push_back(
        "Merkle diff segments (" + std::to_string(out_report.diff_segments) +
        ") exceeded budget (" + std::to_string(*options.max_diff_segments) + ")");
  }
  if (options.max_p99_us.has_value()) {
    if (!out_report.candidate_latency.available) {
      fail_hard = true;
      out_report.failure_reasons.push_back(
          "Latency budget max-p99-us set, but candidate trace has no latency samples");
    } else if (out_report.candidate_latency.p99_us > *options.max_p99_us) {
      fail_hard = true;
      out_report.failure_reasons.push_back(
          "Candidate p99 latency (" + std::to_string(out_report.candidate_latency.p99_us) +
          " us) exceeded max-p99-us (" + std::to_string(*options.max_p99_us) + " us)");
    }
  }
  if (options.max_p99_regression_pct.has_value()) {
    if (!out_report.baseline_latency.available || !out_report.candidate_latency.available ||
        out_report.baseline_latency.p99_us == 0ULL) {
      fail_hard = true;
      out_report.failure_reasons.push_back(
          "Latency budget max-p99-regression-pct set, but baseline/candidate latency samples are "
          "missing or zero");
    } else if (out_report.candidate_latency.p99_us > out_report.baseline_latency.p99_us) {
      const std::uint64_t base_p99 = out_report.baseline_latency.p99_us;
      const std::uint64_t delta = out_report.candidate_latency.p99_us - base_p99;
      // Exact overflow-safe integer percentage: floor(delta * 100 / base_p99) for all uint64_t.
      constexpr std::uint64_t kMaxSafe = std::numeric_limits<std::uint64_t>::max() / 100ULL;
      const std::uint64_t q = delta / base_p99;
      const std::uint64_t r = delta % base_p99;
      const bool overflow = (q > kMaxSafe);
      std::uint64_t pct = std::numeric_limits<std::uint64_t>::max();
      if (!overflow) {
        std::uint64_t rem_pct = 0ULL;
        std::uint64_t cur = 0ULL;
        for (int step = 0; step < 100; ++step) {
          if (base_p99 - cur <= r) {
            ++rem_pct;
            cur = r - (base_p99 - cur);
          } else {
            cur += r;
          }
        }
        const std::uint64_t base_pct = q * 100ULL;
        if (rem_pct > std::numeric_limits<std::uint64_t>::max() - base_pct) {
          pct = std::numeric_limits<std::uint64_t>::max();
        } else {
          pct = base_pct + rem_pct;
        }
      }
      if (overflow || pct > *options.max_p99_regression_pct) {
        fail_hard = true;
        out_report.failure_reasons.push_back(
            "Candidate p99 regressed +" + (overflow ? std::string(">10^17") : std::to_string(pct)) +
            "% (budget +" + std::to_string(*options.max_p99_regression_pct) + "%)");
      }
    }
  }

  if (fail_hard) {
    out_report.passed = false;
    out_report.verdict = "FAIL";
  } else if (fail_gap) {
    out_report.passed = false;
    out_report.verdict = "INCONCLUSIVE_DUE_TO_GAP";
  } else {
    out_report.passed = true;
    out_report.verdict = "PASS";
  }

  out_report.markdown_summary = BuildMarkdownScorecard(out_report);
  return Verdict::kClean;
}

std::string SerializeCiGateJson(const CiGateReport& report) {
  std::ostringstream os;
  os << "{\"command\":\"gate\",\"passed\":" << (report.passed ? "true" : "false")
     << ",\"verdict\":\"" << report.verdict << "\",\"baseline_label\":\""
     << JsonEsc(report.baseline_label) << "\",\"candidate_label\":\""
     << JsonEsc(report.candidate_label) << "\",\"spec_id\":\"" << JsonEsc(report.spec_id)
     << "\",\"spec_hash\":\"" << DigestToHex(report.spec_hash) << "\",\"monitor_status\":\""
     << ToString(report.monitor_status) << "\",\"saw_gap\":" << (report.saw_gap ? "true" : "false")
     << ",\"saw_truncation\":" << (report.saw_truncation ? "true" : "false")
     << ",\"first_violating_rule_id\":\"" << JsonEsc(report.first_violating_rule_id)
     << "\",\"first_violating_event_id\":\"" << report.first_violating_event_id
     << "\",\"baseline_events\":" << report.baseline_events
     << ",\"candidate_events\":" << report.candidate_events << ",\"baseline_merkle_root\":\""
     << DigestToHex(report.baseline_merkle_root) << "\",\"candidate_merkle_root\":\""
     << DigestToHex(report.candidate_merkle_root)
     << "\",\"identical_merkle\":" << (report.identical_merkle ? "true" : "false")
     << ",\"diff_segments\":" << report.diff_segments
     << ",\"subtrees_pruned\":" << report.subtrees_pruned << ",\"baseline_latency\":{\"available\":"
     << (report.baseline_latency.available ? "true" : "false")
     << ",\"samples\":" << report.baseline_latency.sample_count
     << ",\"p50_us\":" << report.baseline_latency.p50_us
     << ",\"p99_us\":" << report.baseline_latency.p99_us
     << ",\"max_us\":" << report.baseline_latency.max_us
     << "},\"candidate_latency\":{\"available\":"
     << (report.candidate_latency.available ? "true" : "false")
     << ",\"samples\":" << report.candidate_latency.sample_count
     << ",\"p50_us\":" << report.candidate_latency.p50_us
     << ",\"p99_us\":" << report.candidate_latency.p99_us
     << ",\"max_us\":" << report.candidate_latency.max_us << "},\"failure_reasons\":[";
  for (std::size_t i = 0U; i < report.failure_reasons.size(); ++i) {
    if (i > 0U) {
      os << ',';
    }
    os << '"' << JsonEsc(report.failure_reasons[i]) << '"';
  }
  os << "],\"markdown\":\"" << JsonEsc(report.markdown_summary) << "\"}";
  return os.str();
}

}  // namespace replayfold
