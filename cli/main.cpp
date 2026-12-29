#include "compare.hpp"
#include "export_test.hpp"
#include "json_strict.hpp"
#include "reduce.hpp"
#include "replayfold/chaos_explore.hpp"
#include "replayfold/ci_gate.hpp"
#include "replayfold/cpg_format.hpp"
#include "replayfold/distributed.hpp"
#include "replayfold/engine.hpp"
#include "replayfold/flight_recorder.hpp"
#include "replayfold/fold.hpp"
#include "replayfold/formal_export.hpp"
#include "replayfold/merkle.hpp"
#include "replayfold/monitor.hpp"
#include "replayfold/otel_interop.hpp"
#include "replayfold/plugin.hpp"
#include "replayfold/proof_bundle.hpp"
#include "replayfold/rfspec.hpp"
#include "replayfold/shm_ring.hpp"
#include "replayfold/solver_prove.hpp"
#include "replayfold/stitch.hpp"
#include "replayfold/time_travel.hpp"
#include "replayfold/trace.hpp"
#include "replayfold/types.hpp"
#include "safe_io.hpp"
#include "scheduler.hpp"
#include "stream.hpp"
#include "studio_query.hpp"
#include "timetravel.hpp"
#include "trace_internal.hpp"

#include <algorithm>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <tuple>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace {

volatile std::sig_atomic_t g_cancelled = 0;

void SignalHandler(int /*signum*/) {
  g_cancelled = 1;
}

bool IsCancelled() noexcept {
  return g_cancelled != 0;
}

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

std::string SanitizeStderrText(std::string_view text) {
  static constexpr std::string_view kHexDigits = "0123456789abcdef";
  std::string out;
  out.reserve(text.size());
  for (const char ch : text) {
    const auto byte = static_cast<unsigned char>(ch);
    if (byte < 0x20U || byte == 0x7FU) {
      out += "\\x";
      out.push_back(kHexDigits[(byte >> 4U) & 0x0FU]);
      out.push_back(kHexDigits[byte & 0x0FU]);
    } else {
      out.push_back(ch);
    }
  }
  return out;
}

void PrintDiagnosticStderr(const replayfold::Diagnostic& diag) {
  std::cerr << "error";
  if (!diag.code.empty()) {
    std::cerr << " [" << SanitizeStderrText(diag.code) << "]";
  }
  if (diag.line > 0U) {
    std::cerr << " (line " << diag.line;
    if (diag.col > 0U) {
      std::cerr << ", col " << diag.col;
    }
    std::cerr << ")";
  }
  if (diag.event_id > 0U) {
    std::cerr << " [event_id=" << diag.event_id << "]";
  }
  std::cerr << ": " << SanitizeStderrText(diag.message) << "\n";
}

void PrintErrorJsonAndStderr(replayfold::Verdict verdict, const replayfold::Diagnostic& diag,
                             std::optional<int> exit_override = std::nullopt) {
  const int code = exit_override.value_or(replayfold::ReplayExitCode(verdict));
  PrintDiagnosticStderr(diag);
  std::cout << "{\"verdict\":\"" << replayfold::JsonEscapeString(replayfold::ToString(verdict))
            << "\",\"exit_code\":" << code
            << ",\"diagnostic\":" << replayfold::DiagnosticToJson(diag) << "}\n";
}

std::string FormatReplayJsonWithExitCode(const replayfold::ReplayResult& result,
                                         replayfold::Model model, replayfold::Policy policy,
                                         int exit_code) {
  std::string out;
  out.reserve(256U);
  out += "{\"model\":\"";
  out += replayfold::JsonEscapeString(replayfold::ToString(model));
  out += "\",\"policy\":\"";
  out += replayfold::JsonEscapeString(replayfold::ToString(policy));
  out += "\",\"verdict\":\"";
  out += replayfold::JsonEscapeString(replayfold::ToString(result.verdict));
  out += "\",\"exit_code\":";
  out += replayfold::Int64ToDecimal(static_cast<std::int64_t>(exit_code));
  out += ",\"events_processed\":\"";
  out += replayfold::Uint64ToDecimal(result.events_processed);
  out += "\",\"failure_key\":";
  out +=
      result.failure_key.has_value() ? replayfold::FailureKeyToJson(*result.failure_key) : "null";
  out += ",\"stale_release_event_id\":";
  out += replayfold::OptionalEventIdToJson(result.stale_release_event_id);
  out += ",\"incumbent\":";
  out += replayfold::OptionalClaimPairToJson(result.incumbent);
  out += ",\"challenger\":";
  out += replayfold::OptionalClaimPairToJson(result.challenger);
  out += ",\"diagnostic\":";
  out += replayfold::DiagnosticToJson(result.diagnostic);
  out.push_back('}');
  return out;
}

void PrintUsage(std::ostream& os) {
  os << "ReplayFold " << replayfold::kToolVersion << " (simulation evidence CLI)\n"
     << "Usage:\n"
     << "  replayfold --help | --version\n"
     << "  replayfold generate --case retry|dispatch [--golden | --seed <u64> --events "
        "<u64> [--rovers <u64>] [--profile standard|competing|clean|drop|interrupted|overflow] "
        "[--stream]] --out <path> [--force]\n"
     << "  replayfold replay <trace.jsonl> --policy faulty|fixed [--expect <verdict>] "
        "[--validate-full-history] [--stream]\n"
     << "  replayfold reduce <trace.jsonl> --strategy "
        "single_delete|ddmin|hierarchical|dependency|probdd|wprobdd --out <path> "
        "[--verification-out <path>] [--budget <u64>] [--checkpoint-cache] [--force]\n"
     << "  replayfold compare <trace.jsonl> --out <path> [--validate-full-history] "
        "[--force]\n"
     << "  replayfold export-test <trace.jsonl> --out <dir> [--force]\n"
     << "  replayfold report <trace.jsonl> --out <path.html> [--force]\n"
     << "  replayfold verify-cpg <trace.rftb> [--check-dag]\n"
     << "  replayfold inspect-cpg <trace.rftb> [--summary-only] [--limit <u64>] [--actor <u64>]\n"
     << "  replayfold fold-cpg <in.rftb> --out <out.rftf> [--mode bit-identical|observational] "
        "[--drop-metadata] [--drop-snapshots] [--block-events <pow2>] [--force]\n"
     << "  replayfold unfold-cpg <in.rftf> --out <out.rftb> [--no-verify-merkle] [--force]\n"
     << "  replayfold diff-cpg <a.rftb|a.rftf> <b.rftb|b.rftf> [--max-ranges <u64>]\n"
     << "  replayfold check-cpg <trace.rftb|trace.rftf> --spec <spec.json> "
        "[--enforce-causal-order] [--out <report.json>] [--force]\n"
     << "  replayfold export-tla <trace.rftb|trace.rftf> [--spec <spec.json>] --out-dir <dir> "
        "[--force]\n"
     << "  replayfold export-smt <trace.rftb|trace.rftf> --spec <spec.json> --out <path.smt2> "
        "[--force]\n"
     << "  replayfold bundle-create <trace.rftb|trace.rftf> --spec <spec.json> "
        "--out <path.rfbundle> [--include-tla] [--include-smt] [--minimized] "
        "[--original-root <hex>] [--enforce-causal-order] [--force]\n"
     << "  replayfold bundle-verify <path.rfbundle> [--expected-spec-hash <hex>] "
        "[--expected-root <hex>] [--require-causal-order] [--no-recheck-monitor]\n"
     << "  replayfold studio-summary [<trace.rftb|trace.rftf>] [--spec <spec.json>] "
        "[--bundle <path.rfbundle>] [--enforce-causal-order]\n"
     << "  replayfold studio-blocks <trace.rftb|trace.rftf> [--start-leaf <u64>] "
        "[--limit <1..1024>]\n"
     << "  replayfold studio-range <trace.rftb|trace.rftf> [--start <u64>] [--count <1..512>]\n"
     << "  replayfold stitch <node1.rftb> [<node2.rftb> ...] --out <stitched.rftb> "
        "[--report <stitch.json>] [--strict-no-gaps] [--force]\n"
     << "  replayfold replay-service <service.rftb> [--spec <spec.json>]\n"
     << "  replayfold trigger --ring <name> [--reason <1..4>]\n"
     << "  replayfold step <trace.rftb|trace.rftf> [--index <u64>] [--watch <k1,k2,...>] "
        "[--stride <u64>]\n"
     << "  replayfold counterfactual <trace.rftb|trace.rftf> --patches <file.json> "
        "[--spec <spec.json>] [--out <cf.rftb>] [--force]\n"
     << "  replayfold plugin list [--plugin-dir <dir>]... [--config <path>] [--json]\n"
     << "  replayfold plugin inspect <id> [--plugin-dir <dir>]... [--config <path>] [--json]\n"
     << "  replayfold plugin validate <path> [--json]\n"
     << "  replayfold plugin run <id> <command> [--arg key=val]... [--args-json <json> | "
        "--args-file <path>] [--plugin-dir <dir>]... [--config <path>] [--allow-exec] "
        "[--timeout-ms <u64>] [--json]\n"
     << "  replayfold explore --workload bounded_queue|distributed_exchange "
        "[--seeds <start..end>] [--depth <u32>] [--reorder-pct <0..100>] [--drop-pct <0..100>] "
        "[--dup-pct <0..100>] [--skew-pct <0..100>] [--ops <u64>] [--spec <spec.rfspec|json>] "
        "[--out-dir <dir>] [--all] [--no-minimize] [--clean-control] [--force]\n"
     << "  replayfold parse-spec <spec.rfspec|spec.json>\n"
     << "  replayfold prove --bundle <path.rfbundle> [--solver auto|z3|cvc5|tlc] "
        "[--timeout-ms <u32>]\n"
     << "  replayfold export-trace <trace.rftb|trace.rftf> --format chrome-trace|otlp "
        "[--out <file.json>] [--force]\n"
     << "  replayfold import-trace <file.json> --format otlp --out <file.rftb> [--force]\n"
     << "  replayfold gate <baseline> <candidate> --spec <spec.rfspec|json> "
        "[--max-diff-segments <u64>] [--max-p99-us <u64>] [--max-p99-regression-pct <u32>] "
        "[--no-strict-gaps] [--enforce-causal-order] [--out <gate.json>] [--markdown-out <md>] "
        "[--force]\n";
}

bool MatchFlagValue(const std::vector<std::string_view>& args, std::size_t& idx,
                    std::string_view flag, std::optional<std::string_view>& out,
                    std::string& err_msg) {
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

replayfold::Verdict CheckOutputAllowed(const std::filesystem::path& path, bool force,
                                       replayfold::Diagnostic& err) {
  if (path.empty()) {
    err = replayfold::Diagnostic{"empty_output_path", "output path must not be empty", 0U, 0U, 0U};
    return replayfold::Verdict::kMalformedInput;
  }
  std::error_code ec;
  const auto sym_status = std::filesystem::symlink_status(path, ec);
  if (!ec && std::filesystem::exists(sym_status)) {
    if (std::filesystem::is_directory(sym_status)) {
      err = replayfold::Diagnostic{"output_is_directory",
                                   "output path is a directory: " + PathToUtf8(path), 0U, 0U, 0U};
      return replayfold::Verdict::kMalformedInput;
    }
    if (!force) {
      err = replayfold::Diagnostic{
          "output_exists",
          "output file already exists (use --force to overwrite): " + PathToUtf8(path), 0U, 0U, 0U};
      return replayfold::Verdict::kMalformedInput;
    }
    if (std::filesystem::is_symlink(sym_status)) {
      std::error_code target_ec;
      const auto target_status = std::filesystem::status(path, target_ec);
      if (!target_ec && std::filesystem::is_directory(target_status)) {
        err = replayfold::Diagnostic{"output_is_directory",
                                     "output symlink resolves to a directory: " + PathToUtf8(path),
                                     0U, 0U, 0U};
        return replayfold::Verdict::kMalformedInput;
      }
    }
  }

  const std::filesystem::path parent =
      path.has_parent_path() ? path.parent_path() : std::filesystem::path(".");
  const auto parent_status = std::filesystem::status(parent, ec);
  if (ec || !std::filesystem::exists(parent_status) ||
      !std::filesystem::is_directory(parent_status)) {
    err = replayfold::Diagnostic{
        "parent_dir_missing", "parent directory does not exist: " + PathToUtf8(parent), 0U, 0U, 0U};
    return replayfold::Verdict::kMalformedInput;
  }

  return replayfold::Verdict::kClean;
}

std::string EscapeJsonForHtmlScript(std::string_view json) {
  std::string out;
  out.reserve(json.size() + 64U);
  for (std::size_t i = 0; i < json.size(); ++i) {
    const unsigned char b = static_cast<unsigned char>(json[i]);
    if (b == '<') {
      out += "\\u003c";
    } else if (b == '>') {
      out += "\\u003e";
    } else if (b == '&') {
      out += "\\u0026";
    } else if (b == 0xE2U && i + 2U < json.size() &&
               static_cast<unsigned char>(json[i + 1U]) == 0x80U &&
               static_cast<unsigned char>(json[i + 2U]) == 0xA8U) {
      out += "\\u2028";
      i += 2U;
    } else if (b == 0xE2U && i + 2U < json.size() &&
               static_cast<unsigned char>(json[i + 1U]) == 0x80U &&
               static_cast<unsigned char>(json[i + 2U]) == 0xA9U) {
      out += "\\u2029";
      i += 2U;
    } else {
      out.push_back(json[i]);
    }
  }
  return out;
}

std::string BuildMinimalHtmlReport(std::string_view comparison_json) {
  const std::string safe_json = EscapeJsonForHtmlScript(comparison_json);
  std::string html;
  html.reserve(safe_json.size() + 4096U);
  html += R"HTML(<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<meta http-equiv="Content-Security-Policy" content="default-src 'none'; img-src 'none'; style-src 'unsafe-inline'; script-src 'unsafe-inline';">
<title>ReplayFold Simulation Evidence Report</title>
<style>
  :root { color-scheme: light dark; font-family: system-ui, -apple-system, sans-serif; }
  body { margin: 1.5rem; max-width: 1120px; line-height: 1.45; }
  .badge { display: inline-block; padding: 0.15rem 0.5rem; border: 1px solid currentColor; border-radius: 4px; font-size: 0.85rem; }
  .summary { display: grid; grid-template-columns: repeat(auto-fit, minmax(220px, 1fr)); gap: 0.75rem; margin: 1rem 0; }
  .card { border: 1px solid #8886; border-radius: 6px; padding: 0.75rem; }
  table { border-collapse: collapse; width: 100%; font-size: 0.9rem; margin-top: 1rem; }
  th, td { border: 1px solid #8885; padding: 0.35rem 0.5rem; text-align: left; vertical-align: top; }
  tr.div { background: rgba(217, 119, 6, 0.18); }
  tr.viol { background: rgba(220, 38, 38, 0.22); }
  code, pre { font-family: ui-monospace, SFMono-Regular, Menlo, Consolas, monospace; font-size: 0.85rem; }
  pre { white-space: pre-wrap; word-break: break-word; margin: 0.25rem 0 0; }
</style>
</head>
<body>
<h1>ReplayFold Simulation Evidence Report</h1>
<p class="badge">Synthetic discrete-event simulation evidence (offline, zero external assets)</p>
<div id="summary" class="summary"></div>
<div id="failure-box" class="card"></div>
<table>
  <thead>
    <tr>
      <th>#</th>
      <th>Event ID</th>
      <th>Tick</th>
      <th>Actor</th>
      <th>Action</th>
      <th>Payload / Fault</th>
      <th>Faulty State</th>
      <th>Fixed State</th>
      <th>Flags</th>
    </tr>
  </thead>
  <tbody id="frames-body"></tbody>
</table>
<script id="replayfold-data" type="application/json">)HTML";
  html += safe_json;
  html += R"HTML(</script>
<script>
(function() {
  "use strict";
  const raw = document.getElementById("replayfold-data").textContent;
  const data = JSON.parse(raw);

  function addCard(parent, title, text) {
    const card = document.createElement("div");
    card.className = "card";
    const h = document.createElement("strong");
    h.textContent = title;
    const p = document.createElement("div");
    p.textContent = text;
    card.appendChild(h);
    card.appendChild(p);
    parent.appendChild(card);
  }

  const summary = document.getElementById("summary");
  addCard(summary, "Model / Seed", data.metadata.model + " / seed=" + data.metadata.seed);
  addCard(summary, "Verdicts", "faulty=" + data.verdict.faulty_verdict + " | fixed=" + data.verdict.fixed_verdict);
  addCard(summary, "Events", String(data.metadata.reduced_event_count));
  addCard(summary, "First Divergence",
    data.verdict.first_divergence
      ? "event " + data.verdict.first_divergence.event_id + " (tick " + data.verdict.first_divergence.tick + "): " + data.verdict.first_divergence.summary
      : "none");
  addCard(summary, "First Violation",
    data.verdict.first_violation
      ? "event " + data.verdict.first_violation.event_id + " (tick " + data.verdict.first_violation.tick + "): " + data.verdict.first_violation.summary
      : "none");

  const fbox = document.getElementById("failure-box");
  const fh = document.createElement("strong");
  fh.textContent = "Failure Key";
  const fpre = document.createElement("pre");
  fpre.textContent = data.verdict.failure_key ? JSON.stringify(data.verdict.failure_key, null, 2) : "null";
  fbox.appendChild(fh);
  fbox.appendChild(fpre);
  if (data.verdict.stale_release_event_id !== null || data.verdict.incumbent !== null || data.verdict.challenger !== null) {
    const metaPre = document.createElement("pre");
    metaPre.textContent = "Diagnostic metadata (excluded from failure_key): " + JSON.stringify({
      stale_release_event_id: data.verdict.stale_release_event_id,
      incumbent: data.verdict.incumbent,
      challenger: data.verdict.challenger
    }, null, 2);
    fbox.appendChild(metaPre);
  }

  function formatPolicyState(snap) {
    if (!snap) return "";
    const parts = [snap.status + " (" + snap.outcome + ")"];
    if (snap.state && snap.state.actors) {
      for (const actor of Object.keys(snap.state.actors)) {
        const st = snap.state.actors[actor];
        parts.push("actor " + actor + ": pos=" + st.position + " last_cmd=" + String(st.last_cmd_id) +
          " ckpt=" + (st.checkpoint ? "{" + st.checkpoint.position + "," + String(st.checkpoint.last_cmd_id) + "}" : "null"));
      }
    }
    if (snap.state && snap.state.dispatcher) {
      const claimMap = snap.state.local_claims || {};
      const bays = Object.keys(snap.state.dispatcher);
      for (const bay of bays) {
        const d = snap.state.dispatcher[bay];
        const dispText = d ? (d.actor + "/" + d.reservation_id) : "free";
        const claims = Object.prototype.hasOwnProperty.call(claimMap, bay) && Array.isArray(claimMap[bay]) ? claimMap[bay].map((c) => c.actor + "/" + c.reservation_id).join(",") : "";
        parts.push("bay " + bay + ": dispatcher=" + dispText + " claims=[" + claims + "]");
      }
      if (snap.state.in_flight_release) {
        const r = snap.state.in_flight_release;
        parts.push("in_flight_release: #" + r.release_event_id + " " + r.actor + " " + r.bay + "/" + r.reservation_id +
          " active=" + String(r.matched_active_res_id));
      }
    }
    if (snap.observer_violation) {
      parts.push("violation=" + snap.observer_violation);
    }
    return parts.join("\n");
  }

  function addCell(tr, text) {
    const td = document.createElement("td");
    td.textContent = text;
    tr.appendChild(td);
  }

  const tbody = document.getElementById("frames-body");
  for (const fr of data.frames) {
    const tr = document.createElement("tr");
    if (fr.is_violation) tr.className = "viol";
    else if (fr.is_divergence) tr.className = "div";

    addCell(tr, String(fr.display_index));
    addCell(tr, fr.event_id);
    addCell(tr, fr.tick);
    addCell(tr, fr.actor);
    addCell(tr, fr.action);
    const meta = [];
    if (fr.causal_ref !== null && fr.causal_ref !== undefined) meta.push("causal_ref=" + fr.causal_ref);
    if (fr.emit_tick !== null && fr.emit_tick !== undefined) meta.push("emit_tick=" + fr.emit_tick);
    if (fr.fault) meta.push("fault=" + fr.fault);
    addCell(tr, JSON.stringify(fr.payload) + (meta.length ? " [" + meta.join(", ") + "]" : ""));
    addCell(tr, formatPolicyState(fr.faulty));
    addCell(tr, formatPolicyState(fr.fixed));
    const flags = [];
    if (fr.is_divergence) flags.push("DIVERGED");
    if (fr.is_violation) flags.push("VIOLATION");
    addCell(tr, flags.join(", "));
    tbody.appendChild(tr);
  }
})();
</script>
</body>
</html>
)HTML";
  return html;
}

int HandleGenerate(const std::vector<std::string_view>& args) {
  std::optional<std::string_view> case_str;
  std::optional<std::string_view> seed_str;
  std::optional<std::string_view> events_str;
  std::optional<std::string_view> rovers_str;
  std::optional<std::string_view> profile_str;
  std::optional<std::string_view> out_str;
  bool golden = false;
  bool force = false;
  bool stream = false;
  std::string err_msg;

  for (std::size_t i = 0; i < args.size(); ++i) {
    if (args[i] == "--golden") {
      golden = true;
    } else if (args[i] == "--force") {
      force = true;
    } else if (args[i] == "--stream") {
      stream = true;
    } else if (MatchFlagValue(args, i, "--case", case_str, err_msg) ||
               MatchFlagValue(args, i, "--seed", seed_str, err_msg) ||
               MatchFlagValue(args, i, "--events", events_str, err_msg) ||
               MatchFlagValue(args, i, "--rovers", rovers_str, err_msg) ||
               MatchFlagValue(args, i, "--profile", profile_str, err_msg) ||
               MatchFlagValue(args, i, "--out", out_str, err_msg)) {
      if (!err_msg.empty()) {
        PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                                {"cli_error", err_msg, 0U, 0U, 0U});
        return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
      }
    } else {
      PrintErrorJsonAndStderr(
          replayfold::Verdict::kMalformedInput,
          {"cli_error", "unknown argument: " + std::string(args[i]), 0U, 0U, 0U});
      return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
    }
  }

  if (!case_str.has_value() || !out_str.has_value()) {
    PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                            {"cli_error", "generate requires --case and --out", 0U, 0U, 0U});
    return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
  }
  const auto model = replayfold::ParseModel(*case_str);
  if (!model.has_value()) {
    PrintErrorJsonAndStderr(
        replayfold::Verdict::kMalformedInput,
        {"invalid_model", "expected --case retry|dispatch, got: " + std::string(*case_str), 0U, 0U,
         0U});
    return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
  }

  const std::filesystem::path out_path = Utf8ToPath(*out_str);
  replayfold::Diagnostic err;
  const replayfold::Verdict out_ok = CheckOutputAllowed(out_path, force, err);
  if (out_ok != replayfold::Verdict::kClean) {
    PrintErrorJsonAndStderr(out_ok, err);
    return replayfold::ReplayExitCode(out_ok);
  }

  if (stream) {
    if (golden) {
      PrintErrorJsonAndStderr(
          replayfold::Verdict::kMalformedInput,
          {"cli_error", "--stream cannot be combined with --golden", 0U, 0U, 0U});
      return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
    }
    if (!seed_str.has_value() || !events_str.has_value()) {
      PrintErrorJsonAndStderr(
          replayfold::Verdict::kMalformedInput,
          {"cli_error", "generate --stream requires --seed and --events", 0U, 0U, 0U});
      return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
    }
    const auto seed = replayfold::ParseUint64Canonical(*seed_str);
    const auto events = replayfold::ParseUint64Canonical(*events_str);
    if (!seed.has_value() || !events.has_value()) {
      PrintErrorJsonAndStderr(
          replayfold::Verdict::kMalformedInput,
          {"cli_error", "--seed and --events must be canonical unsigned 64-bit decimal integers",
           0U, 0U, 0U});
      return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
    }
    std::size_t rover_count = 0U;
    if (rovers_str.has_value()) {
      const auto parsed_rovers = replayfold::ParseUint64Canonical(*rovers_str);
      const replayfold::Limits defaults;
      if (!parsed_rovers.has_value()) {
        PrintErrorJsonAndStderr(
            replayfold::Verdict::kMalformedInput,
            {"cli_error", "--rovers must be a canonical unsigned 64-bit decimal integer", 0U, 0U,
             0U});
        return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
      }
      if (*parsed_rovers > static_cast<std::uint64_t>(defaults.max_actors) ||
          *parsed_rovers > static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max())) {
        PrintErrorJsonAndStderr(
            replayfold::Verdict::kResourceExhaustion,
            {"max_actors_exceeded", "requested --rovers exceeds default max_actors (4096)", 0U, 0U,
             0U});
        return replayfold::ReplayExitCode(replayfold::Verdict::kResourceExhaustion);
      }
      rover_count = static_cast<std::size_t>(*parsed_rovers);
    }
    const std::string_view profile = profile_str.value_or("standard");
    const replayfold::Verdict gen_v = replayfold::GenerateStreamFile(
        *model, *seed, *events, rover_count, profile, out_path, force, err);
    if (gen_v != replayfold::Verdict::kClean) {
      PrintErrorJsonAndStderr(gen_v, err);
      return replayfold::ReplayExitCode(gen_v);
    }
    std::cout << "{\"command\":\"generate\",\"model\":\""
              << replayfold::JsonEscapeString(replayfold::ToString(*model)) << "\",\"seed\":\""
              << replayfold::Uint64ToDecimal(*seed)
              << "\",\"event_count\":" << replayfold::Uint64ToDecimal(*events) << ",\"out\":\""
              << replayfold::JsonEscapeString(PathToUtf8(out_path)) << "\"}\n";
    return 0;
  }

  replayfold::Trace trace;
  if (golden) {
    if (rovers_str.has_value() || profile_str.has_value()) {
      PrintErrorJsonAndStderr(
          replayfold::Verdict::kMalformedInput,
          {"cli_error", "--golden cannot be combined with --rovers or --profile", 0U, 0U, 0U});
      return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
    }
    trace = replayfold::GenerateGoldenTrace(*model);
  } else {
    if (!seed_str.has_value() || !events_str.has_value()) {
      PrintErrorJsonAndStderr(
          replayfold::Verdict::kMalformedInput,
          {"cli_error", "generate requires --seed and --events (or --golden)", 0U, 0U, 0U});
      return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
    }
    const auto seed = replayfold::ParseUint64Canonical(*seed_str);
    const auto events = replayfold::ParseUint64Canonical(*events_str);
    if (!seed.has_value() || !events.has_value()) {
      PrintErrorJsonAndStderr(
          replayfold::Verdict::kMalformedInput,
          {"cli_error", "--seed and --events must be canonical unsigned 64-bit decimal integers",
           0U, 0U, 0U});
      return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
    }
    std::size_t rover_count = 0U;
    if (rovers_str.has_value()) {
      const auto parsed_rovers = replayfold::ParseUint64Canonical(*rovers_str);
      const replayfold::Limits defaults;
      if (!parsed_rovers.has_value()) {
        PrintErrorJsonAndStderr(
            replayfold::Verdict::kMalformedInput,
            {"cli_error", "--rovers must be a canonical unsigned 64-bit decimal integer", 0U, 0U,
             0U});
        return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
      }
      if (*parsed_rovers > static_cast<std::uint64_t>(defaults.max_actors) ||
          *parsed_rovers > static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max())) {
        PrintErrorJsonAndStderr(
            replayfold::Verdict::kResourceExhaustion,
            {"max_actors_exceeded", "requested --rovers exceeds default max_actors (4096)", 0U, 0U,
             0U});
        return replayfold::ReplayExitCode(replayfold::Verdict::kResourceExhaustion);
      }
      rover_count = static_cast<std::size_t>(*parsed_rovers);
    }
    const std::string_view profile = profile_str.value_or("standard");
    replayfold::GenerateResult gen =
        replayfold::GenerateWithProfile(*model, *seed, *events, rover_count, profile);
    if (gen.verdict != replayfold::Verdict::kClean || !gen.trace.has_value()) {
      PrintErrorJsonAndStderr(gen.verdict, gen.error);
      return replayfold::ReplayExitCode(gen.verdict);
    }
    trace = std::move(*gen.trace);
  }

  const std::string content = replayfold::SerializeTraceJsonl(trace);
  const replayfold::Verdict write_v = replayfold::WriteFileAtomic(out_path, content, force, err);
  if (write_v != replayfold::Verdict::kClean) {
    PrintErrorJsonAndStderr(write_v, err);
    return replayfold::ReplayExitCode(write_v);
  }

  std::cout << "{\"command\":\"generate\",\"model\":\""
            << replayfold::JsonEscapeString(replayfold::ToString(trace.header.model))
            << "\",\"seed\":\"" << replayfold::Uint64ToDecimal(trace.header.seed)
            << "\",\"event_count\":"
            << replayfold::Uint64ToDecimal(static_cast<std::uint64_t>(trace.events.size()))
            << ",\"out\":\"" << replayfold::JsonEscapeString(PathToUtf8(out_path)) << "\"}\n";
  return 0;
}

int HandleReplay(const std::vector<std::string_view>& args) {
  std::optional<std::string_view> trace_arg;
  std::optional<std::string_view> policy_str;
  std::optional<std::string_view> expect_str;
  bool validate_full = false;
  bool stream = false;
  std::string err_msg;

  for (std::size_t i = 0; i < args.size(); ++i) {
    if (args[i] == "--validate-full-history") {
      validate_full = true;
    } else if (args[i] == "--stream") {
      stream = true;
    } else if (MatchFlagValue(args, i, "--policy", policy_str, err_msg) ||
               MatchFlagValue(args, i, "--expect", expect_str, err_msg)) {
      if (!err_msg.empty()) {
        PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                                {"cli_error", err_msg, 0U, 0U, 0U});
        return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
      }
    } else if (!args[i].empty() && args[i][0] == '-') {
      PrintErrorJsonAndStderr(
          replayfold::Verdict::kMalformedInput,
          {"cli_error", "unknown argument: " + std::string(args[i]), 0U, 0U, 0U});
      return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
    } else if (!trace_arg.has_value()) {
      trace_arg = args[i];
    } else {
      PrintErrorJsonAndStderr(
          replayfold::Verdict::kMalformedInput,
          {"cli_error", "unexpected positional argument: " + std::string(args[i]), 0U, 0U, 0U});
      return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
    }
  }

  if (!trace_arg.has_value() || !policy_str.has_value()) {
    PrintErrorJsonAndStderr(
        replayfold::Verdict::kMalformedInput,
        {"cli_error", "replay requires <trace.jsonl> and --policy", 0U, 0U, 0U});
    return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
  }
  const auto policy = replayfold::ParsePolicy(*policy_str);
  if (!policy.has_value()) {
    PrintErrorJsonAndStderr(
        replayfold::Verdict::kMalformedInput,
        {"invalid_policy", "expected --policy faulty|fixed, got: " + std::string(*policy_str), 0U,
         0U, 0U});
    return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
  }
  std::optional<replayfold::Verdict> expected;
  if (expect_str.has_value()) {
    expected = replayfold::ParseVerdict(*expect_str);
    if (!expected.has_value()) {
      PrintErrorJsonAndStderr(
          replayfold::Verdict::kMalformedInput,
          {"invalid_verdict", "unknown --expect verdict: " + std::string(*expect_str), 0U, 0U, 0U});
      return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
    }
  }

  if (IsCancelled()) {
    const replayfold::Diagnostic diag{"cancelled", "execution cancelled by signal", 0U, 0U, 0U};
    PrintErrorJsonAndStderr(replayfold::Verdict::kCancelled, diag);
    return replayfold::ReplayExitCode(replayfold::Verdict::kCancelled);
  }

  if (stream) {
    const replayfold::Limits stream_limits = replayfold::StreamingLimits();
    replayfold::ReplayOptions opts;
    opts.policy = *policy;
    opts.validate_full_history = validate_full;
    opts.record_frames = false;
    opts.queue_limit = stream_limits.max_queue_limit;
    opts.max_actors = stream_limits.max_actors;
    opts.max_bays = stream_limits.max_bays;

    const replayfold::StreamReplayResult stream_res =
        replayfold::ReplayStreamFileWithModel(Utf8ToPath(*trace_arg), opts, stream_limits);
    if (IsCancelled()) {
      const replayfold::Diagnostic diag{"cancelled", "execution cancelled by signal", 0U, 0U, 0U};
      PrintErrorJsonAndStderr(replayfold::Verdict::kCancelled, diag);
      return replayfold::ReplayExitCode(replayfold::Verdict::kCancelled);
    }

    const replayfold::ReplayResult& res = stream_res.result;
    if (stream_res.input_error || !stream_res.has_model) {
      const int exit_code = expected.has_value() ? (res.verdict == *expected ? 0 : 1)
                                                 : replayfold::ReplayExitCode(res.verdict);
      PrintErrorJsonAndStderr(res.verdict, res.diagnostic, exit_code);
      return exit_code;
    }

    if (res.verdict == replayfold::Verdict::kInvalidHistory ||
        res.verdict == replayfold::Verdict::kResourceExhaustion ||
        res.verdict == replayfold::Verdict::kInternalError) {
      PrintDiagnosticStderr(res.diagnostic);
    }

    if (expected.has_value()) {
      const int exit_code = (res.verdict == *expected) ? 0 : 1;
      std::cout << FormatReplayJsonWithExitCode(res, stream_res.model, *policy, exit_code) << "\n";
      return exit_code;
    }
    std::cout << replayfold::SerializeReplayJson(res, stream_res.model, *policy) << "\n";
    return replayfold::ReplayExitCode(res.verdict);
  }

  replayfold::ParseResult parsed = replayfold::ParseTraceFile(Utf8ToPath(*trace_arg));
  if (parsed.verdict != replayfold::Verdict::kClean || !parsed.trace.has_value()) {
    const int exit_code = expected.has_value() ? (parsed.verdict == *expected ? 0 : 1)
                                               : replayfold::ReplayExitCode(parsed.verdict);
    PrintErrorJsonAndStderr(parsed.verdict, parsed.error, exit_code);
    return exit_code;
  }

  if (IsCancelled()) {
    const replayfold::Diagnostic diag{"cancelled", "execution cancelled by signal", 0U, 0U, 0U};
    PrintErrorJsonAndStderr(replayfold::Verdict::kCancelled, diag);
    return replayfold::ReplayExitCode(replayfold::Verdict::kCancelled);
  }

  const replayfold::Limits defaults;
  replayfold::ReplayOptions opts;
  opts.policy = *policy;
  opts.validate_full_history = validate_full;
  opts.record_frames = false;
  opts.queue_limit = std::min(parsed.trace->header.queue_limit, defaults.max_queue_limit);
  opts.max_actors = defaults.max_actors;
  opts.max_bays = defaults.max_bays;

  const replayfold::ReplayResult res = replayfold::ReplayTrace(*parsed.trace, opts);
  if (IsCancelled()) {
    const replayfold::Diagnostic diag{"cancelled", "execution cancelled by signal", 0U, 0U, 0U};
    PrintErrorJsonAndStderr(replayfold::Verdict::kCancelled, diag);
    return replayfold::ReplayExitCode(replayfold::Verdict::kCancelled);
  }

  if (res.verdict == replayfold::Verdict::kInvalidHistory ||
      res.verdict == replayfold::Verdict::kResourceExhaustion ||
      res.verdict == replayfold::Verdict::kInternalError) {
    PrintDiagnosticStderr(res.diagnostic);
  }

  if (expected.has_value()) {
    const int exit_code = (res.verdict == *expected) ? 0 : 1;
    std::cout << FormatReplayJsonWithExitCode(res, parsed.trace->header.model, *policy, exit_code)
              << "\n";
    return exit_code;
  }
  std::cout << replayfold::SerializeReplayJson(res, parsed.trace->header.model, *policy) << "\n";
  return replayfold::ReplayExitCode(res.verdict);
}

replayfold::DependencyHint BuildDependencyHint(const std::vector<replayfold::Event>& events,
                                               replayfold::Model model,
                                               const replayfold::FailureKey& target) {
  replayfold::DependencyHint hint;
  hint.removal_priority.assign(events.size(), 0U);
  if (events.empty()) {
    return hint;
  }

  std::size_t trigger_idx = events.size() - 1U;
  for (std::size_t i = 0U; i < events.size(); ++i) {
    if (events[i].event_id == target.trigger_event_id) {
      trigger_idx = i;
      break;
    }
  }

  if (model == replayfold::Model::kRetry) {
    std::map<std::string, std::size_t> prev_actor_idx;
    std::map<std::string, std::size_t> last_save_idx;
    std::map<std::pair<std::string, replayfold::CommandId>, std::size_t> prev_cmd_idx;

    for (std::size_t i = 0U; i < events.size(); ++i) {
      const replayfold::Event& ev = events[i];
      if (const auto ait = prev_actor_idx.find(ev.actor); ait != prev_actor_idx.end()) {
        hint.edges.emplace_back(i, ait->second);
      }
      prev_actor_idx[ev.actor] = i;

      if (ev.action == replayfold::Action::kSave) {
        if (ev.fault == replayfold::FaultKind::kNone) {
          last_save_idx[ev.actor] = i;
        }
      } else if (ev.action == replayfold::Action::kRestart) {
        if (const auto sit = last_save_idx.find(ev.actor); sit != last_save_idx.end()) {
          hint.edges.emplace_back(i, sit->second);
        }
      } else if (ev.action == replayfold::Action::kStep) {
        const auto cmd_key = std::make_pair(ev.actor, ev.command_id);
        if (const auto cit = prev_cmd_idx.find(cmd_key); cit != prev_cmd_idx.end()) {
          hint.edges.emplace_back(i, cit->second);
        }
        prev_cmd_idx[cmd_key] = i;
      }

      if (ev.actor == target.actor) {
        hint.removal_priority[i] = (i <= trigger_idx) ? 2U : 1U;
      }
    }
    return hint;
  }

  // Case B (dispatch): explicit REDELIVER->RELEASE causal edges and intra-bay
  // RELEASE->REQUEST edges, keeping unrelated bays at priority 0.
  std::map<replayfold::EventId, std::size_t> id_to_idx;
  std::map<std::tuple<std::string, std::string, replayfold::ReservationId>, std::size_t>
      prior_req_idx;
  std::vector<std::string> effective_bay(events.size());

  for (std::size_t i = 0U; i < events.size(); ++i) {
    const replayfold::Event& ev = events[i];
    id_to_idx.emplace(ev.event_id, i);

    if (ev.action == replayfold::Action::kRequest) {
      effective_bay[i] = ev.bay;
      prior_req_idx[std::make_tuple(ev.actor, ev.bay, ev.reservation_id)] = i;
    } else if (ev.action == replayfold::Action::kRelease) {
      effective_bay[i] = ev.bay;
      const auto rkey = std::make_tuple(ev.actor, ev.bay, ev.reservation_id);
      if (const auto rit = prior_req_idx.find(rkey); rit != prior_req_idx.end()) {
        hint.edges.emplace_back(i, rit->second);
      }
    } else if (ev.action == replayfold::Action::kRedeliver && ev.causal_ref.has_value()) {
      if (const auto cit = id_to_idx.find(*ev.causal_ref); cit != id_to_idx.end()) {
        hint.edges.emplace_back(i, cit->second);
        if (events[cit->second].action == replayfold::Action::kRelease) {
          effective_bay[i] = events[cit->second].bay;
        }
      }
    }
  }

  // Build adjacency for reverse causal walk so referenced RELEASE/REQUEST
  // ancestors of target.bay events up to trigger_idx are also priority 2.
  std::vector<std::vector<std::size_t>> deps(events.size());
  for (const auto& [from_idx, to_idx] : hint.edges) {
    if (from_idx < events.size() && to_idx < events.size() && from_idx != to_idx) {
      deps[from_idx].push_back(to_idx);
    }
  }

  std::vector<std::size_t> stack;
  for (std::size_t i = 0U; i < events.size(); ++i) {
    if (!effective_bay[i].empty() && effective_bay[i] == target.bay) {
      if (i <= trigger_idx) {
        hint.removal_priority[i] = 2U;
        stack.push_back(i);
      } else {
        hint.removal_priority[i] = 1U;
      }
    }
  }

  while (!stack.empty()) {
    const std::size_t cur = stack.back();
    stack.pop_back();
    for (const std::size_t anc : deps[cur]) {
      if (hint.removal_priority[anc] < 2U) {
        hint.removal_priority[anc] = 2U;
        stack.push_back(anc);
      }
    }
  }

  return hint;
}

int HandleReduce(const std::vector<std::string_view>& args) {
  std::optional<std::string_view> trace_arg;
  std::optional<std::string_view> strategy_str;
  std::optional<std::string_view> out_str;
  std::optional<std::string_view> verif_out_str;
  std::optional<std::string_view> budget_str;
  bool use_checkpoint_cache = false;
  bool force = false;
  std::string err_msg;

  for (std::size_t i = 0; i < args.size(); ++i) {
    if (args[i] == "--force") {
      force = true;
    } else if (args[i] == "--checkpoint-cache") {
      use_checkpoint_cache = true;
    } else if (MatchFlagValue(args, i, "--strategy", strategy_str, err_msg) ||
               MatchFlagValue(args, i, "--out", out_str, err_msg) ||
               MatchFlagValue(args, i, "--verification-out", verif_out_str, err_msg) ||
               MatchFlagValue(args, i, "--budget", budget_str, err_msg)) {
      if (!err_msg.empty()) {
        PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                                {"cli_error", err_msg, 0U, 0U, 0U});
        return replayfold::ReduceExitCode(replayfold::Verdict::kMalformedInput);
      }
    } else if (!args[i].empty() && args[i][0] == '-') {
      PrintErrorJsonAndStderr(
          replayfold::Verdict::kMalformedInput,
          {"cli_error", "unknown argument: " + std::string(args[i]), 0U, 0U, 0U});
      return replayfold::ReduceExitCode(replayfold::Verdict::kMalformedInput);
    } else if (!trace_arg.has_value()) {
      trace_arg = args[i];
    } else {
      PrintErrorJsonAndStderr(
          replayfold::Verdict::kMalformedInput,
          {"cli_error", "unexpected positional argument: " + std::string(args[i]), 0U, 0U, 0U});
      return replayfold::ReduceExitCode(replayfold::Verdict::kMalformedInput);
    }
  }

  if (!trace_arg.has_value() || !strategy_str.has_value() || !out_str.has_value()) {
    PrintErrorJsonAndStderr(
        replayfold::Verdict::kMalformedInput,
        {"cli_error", "reduce requires <trace.jsonl>, --strategy, and --out", 0U, 0U, 0U});
    return replayfold::ReduceExitCode(replayfold::Verdict::kMalformedInput);
  }

  const auto strategy = replayfold::ParseReductionStrategy(*strategy_str);
  if (!strategy.has_value()) {
    PrintErrorJsonAndStderr(
        replayfold::Verdict::kMalformedInput,
        {"invalid_strategy",
         "expected single_delete|ddmin|hierarchical|dependency|probdd|wprobdd, got: " +
             std::string(*strategy_str),
         0U, 0U, 0U});
    return replayfold::ReduceExitCode(replayfold::Verdict::kMalformedInput);
  }

  std::optional<std::uint64_t> budget;
  if (budget_str.has_value()) {
    budget = replayfold::ParseUint64Canonical(*budget_str);
    if (!budget.has_value()) {
      PrintErrorJsonAndStderr(
          replayfold::Verdict::kMalformedInput,
          {"invalid_budget", "--budget must be a canonical unsigned 64-bit decimal integer", 0U, 0U,
           0U});
      return replayfold::ReduceExitCode(replayfold::Verdict::kMalformedInput);
    }
  }

  const std::filesystem::path out_path = Utf8ToPath(*out_str);
  replayfold::Diagnostic err;
  replayfold::Verdict out_ok = CheckOutputAllowed(out_path, force, err);
  if (out_ok != replayfold::Verdict::kClean) {
    PrintErrorJsonAndStderr(out_ok, err);
    return replayfold::ReduceExitCode(out_ok);
  }
  std::optional<std::filesystem::path> verif_path;
  if (verif_out_str.has_value()) {
    verif_path = Utf8ToPath(*verif_out_str);
    out_ok = CheckOutputAllowed(*verif_path, force, err);
    if (out_ok != replayfold::Verdict::kClean) {
      PrintErrorJsonAndStderr(out_ok, err);
      return replayfold::ReduceExitCode(out_ok);
    }
    std::error_code ec1;
    std::error_code ec2;
    const auto canon_out = std::filesystem::weakly_canonical(out_path, ec1);
    const auto canon_verif = std::filesystem::weakly_canonical(*verif_path, ec2);
    if (!ec1 && !ec2 && canon_out == canon_verif) {
      PrintErrorJsonAndStderr(
          replayfold::Verdict::kMalformedInput,
          {"same_output_paths", "--out and --verification-out must refer to distinct files", 0U, 0U,
           0U});
      return replayfold::ReduceExitCode(replayfold::Verdict::kMalformedInput);
    }
  }

  replayfold::ParseResult parsed = replayfold::ParseTraceFile(Utf8ToPath(*trace_arg));
  if (parsed.verdict != replayfold::Verdict::kClean || !parsed.trace.has_value()) {
    PrintErrorJsonAndStderr(parsed.verdict, parsed.error);
    return replayfold::ReduceExitCode(parsed.verdict);
  }

  replayfold::Trace trace = std::move(*parsed.trace);
  replayfold::CanonicalizeOrder(trace.events);

  const auto id_of = [](const replayfold::Event& ev) noexcept -> std::uint64_t {
    return ev.event_id;
  };
  const auto key_to_json = [](const replayfold::FailureKey& k) -> std::string {
    return replayfold::FailureKeyToJson(k);
  };

  replayfold::PrefixCheckpointCache checkpoint_cache;
  replayfold::CacheStats cache_stats;

  auto emit_verification = [&](const std::string& verif_json) -> bool {
    if (verif_path.has_value()) {
      replayfold::Diagnostic v_err;
      const replayfold::Verdict vv =
          replayfold::WriteFileAtomic(*verif_path, verif_json + "\n", force, v_err);
      if (vv != replayfold::Verdict::kClean) {
        PrintErrorJsonAndStderr(vv, v_err);
        return false;
      }
    }
    if (use_checkpoint_cache) {
      std::cerr << "[checkpoint-cache] enabled=true hits=" << cache_stats.hits
                << " misses=" << cache_stats.misses << "\n";
    }
    std::cout << verif_json << "\n";
    return true;
  };

  replayfold::Limits defaults;
  auto make_replay_opts = [&]() {
    replayfold::ReplayOptions opts;
    opts.policy = replayfold::Policy::kFaulty;
    opts.validate_full_history = false;
    opts.record_frames = false;
    opts.queue_limit = std::min(trace.header.queue_limit, defaults.max_queue_limit);
    opts.max_actors = defaults.max_actors;
    opts.max_bays = defaults.max_bays;
    return opts;
  };

  if (trace.events.empty()) {
    replayfold::ReductionResult<replayfold::Event, replayfold::FailureKey> empty_res;
    empty_res.strategy = *strategy;
    empty_res.outcome = replayfold::ReductionOutcome::kEmptyTrace;
    empty_res.budget_limit = budget;
    const std::string verif_json =
        replayfold::SerializeVerificationJson(empty_res, key_to_json, id_of);
    const std::string out_content = replayfold::SerializeTraceJsonl(trace);
    const replayfold::Verdict wv = replayfold::WriteFileAtomic(out_path, out_content, force, err);
    if (wv != replayfold::Verdict::kClean) {
      PrintErrorJsonAndStderr(wv, err);
      return replayfold::ReduceExitCode(wv);
    }
    if (!emit_verification(verif_json)) {
      return 1;
    }
    return 0;
  }

  // Enforce cancellation and zero budget BEFORE invoking the baseline replay.
  if (IsCancelled()) {
    replayfold::ReductionResult<replayfold::Event, replayfold::FailureKey> cancel_res;
    cancel_res.strategy = *strategy;
    cancel_res.outcome = replayfold::ReductionOutcome::kCancelled;
    cancel_res.original_count = trace.events.size();
    cancel_res.reduced_count = trace.events.size();
    cancel_res.evaluations_used = 0ULL;
    cancel_res.budget_limit = budget;
    cancel_res.reduced_items = trace.events;
    const std::string verif_json =
        replayfold::SerializeVerificationJson(cancel_res, key_to_json, id_of);
    PrintDiagnosticStderr({"cancelled", "execution cancelled before baseline replay", 0U, 0U, 0U});
    if (!emit_verification(verif_json)) {
      return 1;
    }
    return replayfold::ReduceExitCode(replayfold::Verdict::kCancelled);
  }
  if (budget.has_value() && *budget == 0ULL) {
    replayfold::ReductionResult<replayfold::Event, replayfold::FailureKey> budget_res;
    budget_res.strategy = *strategy;
    budget_res.outcome = replayfold::ReductionOutcome::kBudgetExhausted;
    budget_res.original_count = trace.events.size();
    budget_res.reduced_count = trace.events.size();
    budget_res.evaluations_used = 0ULL;
    budget_res.budget_limit = budget;
    budget_res.reduced_items = trace.events;
    const std::string verif_json =
        replayfold::SerializeVerificationJson(budget_res, key_to_json, id_of);
    if (!emit_verification(verif_json)) {
      return 1;
    }
    return replayfold::ReduceExitCode(replayfold::Verdict::kBudgetExhausted);
  }

  const replayfold::ReplayResult baseline = replayfold::ReplayTrace(trace, make_replay_opts());
  if (baseline.verdict == replayfold::Verdict::kTargetReproduced &&
      !baseline.failure_key.has_value()) {
    PrintErrorJsonAndStderr(
        replayfold::Verdict::kInternalError,
        {"missing_failure_key", "baseline returned target_reproduced without a failure_key", 0U, 0U,
         0U});
    return replayfold::ReduceExitCode(replayfold::Verdict::kInternalError);
  }
  if (baseline.verdict != replayfold::Verdict::kTargetReproduced) {
    replayfold::ReductionResult<replayfold::Event, replayfold::FailureKey> fail_res;
    fail_res.strategy = *strategy;
    fail_res.outcome = replayfold::ReductionOutcome::kBaselineNotReproduced;
    fail_res.original_count = trace.events.size();
    fail_res.reduced_count = trace.events.size();
    fail_res.evaluations_used = 1ULL;
    fail_res.budget_limit = budget;
    fail_res.reduced_items = trace.events;
    const std::string verif_json =
        replayfold::SerializeVerificationJson(fail_res, key_to_json, id_of);
    if (baseline.verdict == replayfold::Verdict::kClean) {
      PrintDiagnosticStderr(
          {"no_target_failure",
           "non-empty trace is clean under faulty policy; output trace left untouched", 0U, 0U,
           0U});
    } else {
      PrintDiagnosticStderr(baseline.diagnostic);
    }
    if (!emit_verification(verif_json)) {
      return 1;
    }
    return replayfold::ReduceExitCode(baseline.verdict);
  }

  const replayfold::FailureKey baseline_target = *baseline.failure_key;
  const replayfold::PredicateResult<replayfold::FailureKey> baseline_pred{
      baseline.verdict, baseline.failure_key, 1ULL, baseline.diagnostic.message};

  const auto predicate = [&](const std::vector<replayfold::Event>& candidate)
      -> replayfold::PredicateResult<replayfold::FailureKey> {
    replayfold::Trace cand_trace;
    cand_trace.header = trace.header;
    cand_trace.header.event_count = static_cast<std::uint64_t>(candidate.size());
    cand_trace.header.ordered = true;
    cand_trace.events = candidate;
    const replayfold::ReplayResult r =
        use_checkpoint_cache ? replayfold::ReplayWithCheckpointCache(cand_trace, make_replay_opts(),
                                                                     checkpoint_cache, &cache_stats)
                             : replayfold::ReplayTrace(cand_trace, make_replay_opts());
    return replayfold::PredicateResult<replayfold::FailureKey>{r.verdict, r.failure_key, 1ULL,
                                                               r.diagnostic.message};
  };

  const auto dep_provider =
      [&](const std::vector<replayfold::Event>& items,
          const replayfold::FailureKey& target) -> replayfold::DependencyHint {
    return BuildDependencyHint(items, trace.header.model, target);
  };

  replayfold::ReduceOptions reduce_opts;
  reduce_opts.strategy = *strategy;
  reduce_opts.max_evaluations = budget;
  reduce_opts.max_trial_log_entries = 256U;
  reduce_opts.is_cancelled = IsCancelled;
  if (*strategy == replayfold::ReductionStrategy::kWprobdd) {
    // Per WDD (Zhou et al., ICSE 2025), weight each event by its serialized JSONL byte size.
    reduce_opts.element_weights.reserve(trace.events.size());
    std::string line_buf;
    line_buf.reserve(256U);
    for (const replayfold::Event& ev : trace.events) {
      line_buf.clear();
      replayfold::AppendTraceEventJsonl(ev, line_buf);
      reduce_opts.element_weights.push_back(static_cast<double>(line_buf.size()));
    }
  }

  auto result = replayfold::ReduceSequenceWithBaselineAndDependencies(
      trace.events, baseline_target, baseline_pred, predicate, key_to_json, id_of, dep_provider,
      reduce_opts);

  replayfold::Trace reduced_trace;
  reduced_trace.header = trace.header;
  reduced_trace.header.event_count = static_cast<std::uint64_t>(result.reduced_items.size());
  reduced_trace.header.ordered = true;
  reduced_trace.events = result.reduced_items;

  const std::string reduced_jsonl = replayfold::SerializeTraceJsonl(reduced_trace);
  const replayfold::Verdict write_v =
      replayfold::WriteFileAtomic(out_path, reduced_jsonl, force, err);
  if (write_v != replayfold::Verdict::kClean) {
    PrintErrorJsonAndStderr(write_v, err);
    return replayfold::ReduceExitCode(write_v);
  }

  // Cold replay verification from disk.
  if (result.outcome == replayfold::ReductionOutcome::kVerified1Minimal) {
    replayfold::ParseResult cold_parsed = replayfold::ParseTraceFile(out_path);
    if (cold_parsed.verdict != replayfold::Verdict::kClean || !cold_parsed.trace.has_value()) {
      result.one_minimal_verified = false;
      result.cold_replay_verified = false;
      result.outcome = replayfold::ReductionOutcome::kColdReplayMismatch;
      PrintDiagnosticStderr(cold_parsed.error);
    } else {
      const replayfold::ReplayResult cold_res =
          replayfold::ReplayTrace(*cold_parsed.trace, make_replay_opts());
      if (cold_res.verdict == replayfold::Verdict::kTargetReproduced &&
          cold_res.failure_key == baseline_target) {
        result.cold_replay_verified = true;
      } else {
        result.one_minimal_verified = false;
        result.cold_replay_verified = false;
        result.outcome = replayfold::ReductionOutcome::kColdReplayMismatch;
        PrintDiagnosticStderr(
            {"cold_replay_mismatch",
             "cold replay of reduced trace failed to reproduce exact baseline FailureKey", 0U, 0U,
             0U});
      }
    }
  }

  const std::string verif_json = replayfold::SerializeVerificationJson(result, key_to_json, id_of);
  if (!emit_verification(verif_json)) {
    return 1;
  }

  switch (result.outcome) {
    case replayfold::ReductionOutcome::kVerified1Minimal:
      return (result.one_minimal_verified && result.cold_replay_verified) ? 0 : 1;
    case replayfold::ReductionOutcome::kEmptyTrace:
      return 0;
    case replayfold::ReductionOutcome::kBudgetExhausted:
      return replayfold::ReduceExitCode(replayfold::Verdict::kBudgetExhausted);
    case replayfold::ReductionOutcome::kCancelled:
      return replayfold::ReduceExitCode(replayfold::Verdict::kCancelled);
    case replayfold::ReductionOutcome::kBaselineNotReproduced:
    case replayfold::ReductionOutcome::kColdReplayMismatch:
    case replayfold::ReductionOutcome::kInternalError:
      return 1;
  }
  return 1;
}

int HandleCompare(const std::vector<std::string_view>& args) {
  std::optional<std::string_view> trace_arg;
  std::optional<std::string_view> out_str;
  bool validate_full = false;
  bool force = false;
  std::string err_msg;

  for (std::size_t i = 0; i < args.size(); ++i) {
    if (args[i] == "--validate-full-history") {
      validate_full = true;
    } else if (args[i] == "--force") {
      force = true;
    } else if (MatchFlagValue(args, i, "--out", out_str, err_msg)) {
      if (!err_msg.empty()) {
        PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                                {"cli_error", err_msg, 0U, 0U, 0U});
        return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
      }
    } else if (!args[i].empty() && args[i][0] == '-') {
      PrintErrorJsonAndStderr(
          replayfold::Verdict::kMalformedInput,
          {"cli_error", "unknown argument: " + std::string(args[i]), 0U, 0U, 0U});
      return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
    } else if (!trace_arg.has_value()) {
      trace_arg = args[i];
    } else {
      PrintErrorJsonAndStderr(
          replayfold::Verdict::kMalformedInput,
          {"cli_error", "unexpected positional argument: " + std::string(args[i]), 0U, 0U, 0U});
      return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
    }
  }

  if (!trace_arg.has_value() || !out_str.has_value()) {
    PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                            {"cli_error", "compare requires <trace.jsonl> and --out", 0U, 0U, 0U});
    return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
  }

  const std::filesystem::path out_path = Utf8ToPath(*out_str);
  replayfold::Diagnostic err;
  const replayfold::Verdict out_ok = CheckOutputAllowed(out_path, force, err);
  if (out_ok != replayfold::Verdict::kClean) {
    PrintErrorJsonAndStderr(out_ok, err);
    return replayfold::ReplayExitCode(out_ok);
  }

  replayfold::ParseResult parsed = replayfold::ParseTraceFile(Utf8ToPath(*trace_arg));
  if (parsed.verdict != replayfold::Verdict::kClean || !parsed.trace.has_value()) {
    PrintErrorJsonAndStderr(parsed.verdict, parsed.error);
    return replayfold::ReplayExitCode(parsed.verdict);
  }

  const replayfold::ComparisonResult comp =
      replayfold::CompareTrace(*parsed.trace, /*record_frames=*/true, validate_full);
  if (comp.faulty_verdict == replayfold::Verdict::kInternalError ||
      comp.fixed_verdict == replayfold::Verdict::kInternalError) {
    PrintErrorJsonAndStderr(replayfold::Verdict::kInternalError, comp.diagnostic);
    return replayfold::ReplayExitCode(replayfold::Verdict::kInternalError);
  }

  if (comp.faulty_verdict == replayfold::Verdict::kInvalidHistory ||
      comp.faulty_verdict == replayfold::Verdict::kResourceExhaustion ||
      comp.fixed_verdict == replayfold::Verdict::kInvalidHistory ||
      comp.fixed_verdict == replayfold::Verdict::kResourceExhaustion) {
    PrintDiagnosticStderr(comp.diagnostic);
  }

  const std::string report_json =
      replayfold::SerializeComparisonJson(comp, *parsed.trace, "null", /*static_precomputed=*/true);
  const replayfold::Verdict write_v =
      replayfold::WriteFileAtomic(out_path, report_json + "\n", force, err);
  if (write_v != replayfold::Verdict::kClean) {
    PrintErrorJsonAndStderr(write_v, err);
    return replayfold::ReplayExitCode(write_v);
  }

  std::cout << "{\"command\":\"compare\",\"out\":\""
            << replayfold::JsonEscapeString(PathToUtf8(out_path)) << "\",\"faulty_verdict\":\""
            << replayfold::JsonEscapeString(replayfold::ToString(comp.faulty_verdict))
            << "\",\"fixed_verdict\":\""
            << replayfold::JsonEscapeString(replayfold::ToString(comp.fixed_verdict))
            << "\",\"first_divergence\":" << replayfold::DivergenceInfoToJson(comp.first_divergence)
            << ",\"first_violation\":" << replayfold::DivergenceInfoToJson(comp.first_violation)
            << ",\"failure_key\":"
            << (comp.failure_key.has_value() ? replayfold::FailureKeyToJson(*comp.failure_key)
                                             : "null")
            << ",\"stale_release_event_id\":"
            << replayfold::OptionalEventIdToJson(comp.stale_release_event_id)
            << ",\"incumbent\":" << replayfold::OptionalClaimPairToJson(comp.incumbent)
            << ",\"challenger\":" << replayfold::OptionalClaimPairToJson(comp.challenger) << "}\n";
  return replayfold::ReplayExitCode(comp.faulty_verdict);
}

int HandleExportTest(const std::vector<std::string_view>& args) {
  std::optional<std::string_view> trace_arg;
  std::optional<std::string_view> out_str;
  bool force = false;
  std::string err_msg;

  for (std::size_t i = 0; i < args.size(); ++i) {
    if (args[i] == "--force") {
      force = true;
    } else if (MatchFlagValue(args, i, "--out", out_str, err_msg)) {
      if (!err_msg.empty()) {
        PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                                {"cli_error", err_msg, 0U, 0U, 0U});
        return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
      }
    } else if (!args[i].empty() && args[i][0] == '-') {
      PrintErrorJsonAndStderr(
          replayfold::Verdict::kMalformedInput,
          {"cli_error", "unknown argument: " + std::string(args[i]), 0U, 0U, 0U});
      return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
    } else if (!trace_arg.has_value()) {
      trace_arg = args[i];
    } else {
      PrintErrorJsonAndStderr(
          replayfold::Verdict::kMalformedInput,
          {"cli_error", "unexpected positional argument: " + std::string(args[i]), 0U, 0U, 0U});
      return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
    }
  }

  if (!trace_arg.has_value() || !out_str.has_value()) {
    PrintErrorJsonAndStderr(
        replayfold::Verdict::kMalformedInput,
        {"cli_error", "export-test requires <trace.jsonl> and --out", 0U, 0U, 0U});
    return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
  }

  replayfold::ParseResult parsed = replayfold::ParseTraceFile(Utf8ToPath(*trace_arg));
  if (parsed.verdict != replayfold::Verdict::kClean || !parsed.trace.has_value()) {
    PrintErrorJsonAndStderr(parsed.verdict, parsed.error);
    return replayfold::ReplayExitCode(parsed.verdict);
  }

  const std::filesystem::path out_dir = Utf8ToPath(*out_str);
  replayfold::Diagnostic err;
  const replayfold::Verdict v =
      replayfold::ExportRegressionBundle(*parsed.trace, out_dir, force, err);
  if (v != replayfold::Verdict::kClean) {
    PrintErrorJsonAndStderr(v, err);
    return replayfold::ReplayExitCode(v);
  }

  std::cout << "{\"command\":\"export-test\",\"out\":\""
            << replayfold::JsonEscapeString(PathToUtf8(out_dir)) << "\",\"trace\":\""
            << replayfold::JsonEscapeString(PathToUtf8(out_dir / "trace.jsonl"))
            << "\",\"manifest\":\""
            << replayfold::JsonEscapeString(PathToUtf8(out_dir / "manifest.json"))
            << "\",\"test\":\""
            << replayfold::JsonEscapeString(PathToUtf8(out_dir / "test_regression.py")) << "\"}\n";
  return 0;
}

int HandleReport(const std::vector<std::string_view>& args) {
  std::optional<std::string_view> trace_arg;
  std::optional<std::string_view> out_str;
  bool force = false;
  std::string err_msg;

  for (std::size_t i = 0; i < args.size(); ++i) {
    if (args[i] == "--force") {
      force = true;
    } else if (MatchFlagValue(args, i, "--out", out_str, err_msg)) {
      if (!err_msg.empty()) {
        PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                                {"cli_error", err_msg, 0U, 0U, 0U});
        return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
      }
    } else if (!args[i].empty() && args[i][0] == '-') {
      PrintErrorJsonAndStderr(
          replayfold::Verdict::kMalformedInput,
          {"cli_error", "unknown argument: " + std::string(args[i]), 0U, 0U, 0U});
      return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
    } else if (!trace_arg.has_value()) {
      trace_arg = args[i];
    } else {
      PrintErrorJsonAndStderr(
          replayfold::Verdict::kMalformedInput,
          {"cli_error", "unexpected positional argument: " + std::string(args[i]), 0U, 0U, 0U});
      return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
    }
  }

  if (!trace_arg.has_value() || !out_str.has_value()) {
    PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                            {"cli_error", "report requires <trace.jsonl> and --out", 0U, 0U, 0U});
    return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
  }

  const std::filesystem::path out_path = Utf8ToPath(*out_str);
  replayfold::Diagnostic err;
  const replayfold::Verdict out_ok = CheckOutputAllowed(out_path, force, err);
  if (out_ok != replayfold::Verdict::kClean) {
    PrintErrorJsonAndStderr(out_ok, err);
    return replayfold::ReplayExitCode(out_ok);
  }

  replayfold::ParseResult parsed = replayfold::ParseTraceFile(Utf8ToPath(*trace_arg));
  if (parsed.verdict != replayfold::Verdict::kClean || !parsed.trace.has_value()) {
    PrintErrorJsonAndStderr(parsed.verdict, parsed.error);
    return replayfold::ReplayExitCode(parsed.verdict);
  }

  const replayfold::ComparisonResult comp = replayfold::CompareTrace(
      *parsed.trace, /*record_frames=*/true, /*validate_full_history=*/false);
  if (comp.faulty_verdict == replayfold::Verdict::kInternalError ||
      comp.fixed_verdict == replayfold::Verdict::kInternalError) {
    PrintErrorJsonAndStderr(replayfold::Verdict::kInternalError, comp.diagnostic);
    return replayfold::ReplayExitCode(replayfold::Verdict::kInternalError);
  }
  if (comp.faulty_verdict == replayfold::Verdict::kInvalidHistory ||
      comp.faulty_verdict == replayfold::Verdict::kResourceExhaustion ||
      comp.fixed_verdict == replayfold::Verdict::kInvalidHistory ||
      comp.fixed_verdict == replayfold::Verdict::kResourceExhaustion) {
    PrintDiagnosticStderr(comp.diagnostic);
  }

  const std::string comp_json =
      replayfold::SerializeComparisonJson(comp, *parsed.trace, "null", /*static_precomputed=*/true);
  const std::string html = BuildMinimalHtmlReport(comp_json);
  const replayfold::Verdict write_v = replayfold::WriteFileAtomic(out_path, html, force, err);
  if (write_v != replayfold::Verdict::kClean) {
    PrintErrorJsonAndStderr(write_v, err);
    return replayfold::ReplayExitCode(write_v);
  }

  std::cout << "{\"command\":\"report\",\"out\":\""
            << replayfold::JsonEscapeString(PathToUtf8(out_path)) << "\",\"frames\":"
            << replayfold::Uint64ToDecimal(static_cast<std::uint64_t>(comp.frames.size()))
            << ",\"faulty_verdict\":\""
            << replayfold::JsonEscapeString(replayfold::ToString(comp.faulty_verdict))
            << "\",\"fixed_verdict\":\""
            << replayfold::JsonEscapeString(replayfold::ToString(comp.fixed_verdict)) << "\"}\n";
  return 0;
}

std::string CpgEventToJson(const replayfold::CpgEvent& ev) {
  std::string out;
  out.reserve(192U);
  out += "{\"event_id\":\"";
  out += replayfold::Uint64ToDecimal(ev.event_id);
  out += "\",\"actor_id\":\"";
  out += replayfold::Uint64ToDecimal(ev.actor_id);
  out += "\",\"seq_in_actor\":\"";
  out += replayfold::Uint64ToDecimal(ev.seq_in_actor);
  out += "\",\"kind\":\"";
  out += replayfold::JsonEscapeString(replayfold::ToString(ev.kind));
  out += "\",\"event_flags\":";
  out += replayfold::Uint64ToDecimal(static_cast<std::uint64_t>(ev.event_flags));
  out += ",\"clock_tag\":\"";
  out += replayfold::JsonEscapeString(replayfold::ToString(ev.clock_tag));
  out += "\",\"gap\":";
  if (ev.gap.has_value()) {
    out += "{\"dropped_count\":\"";
    out += replayfold::Uint64ToDecimal(ev.gap->dropped_count);
    out += "\",\"first_dropped_seq\":\"";
    out += replayfold::Uint64ToDecimal(ev.gap->first_dropped_seq);
    out += "\",\"last_dropped_seq\":\"";
    out += replayfold::Uint64ToDecimal(ev.gap->last_dropped_seq);
    out += "\",\"drop_reason\":\"";
    out += replayfold::JsonEscapeString(replayfold::ToString(ev.gap->drop_reason));
    out += "\"}";
  } else {
    out += "null";
  }
  out += ",\"causal_deps\":[";
  for (std::size_t i = 0U; i < ev.causal_deps.size(); ++i) {
    if (i > 0U) {
      out.push_back(',');
    }
    out.push_back('"');
    out += replayfold::Uint64ToDecimal(ev.causal_deps[i]);
    out.push_back('"');
  }
  out += "],\"op_descriptor\":\"";
  out += replayfold::JsonEscapeString(ev.op_descriptor);
  out += "\",\"clock_bytes_len\":";
  out += replayfold::Uint64ToDecimal(static_cast<std::uint64_t>(ev.clock_bytes.size()));
  out += ",\"input_bytes_len\":";
  out += replayfold::Uint64ToDecimal(static_cast<std::uint64_t>(ev.input_bytes.size()));
  out += ",\"output_bytes_len\":";
  out += replayfold::Uint64ToDecimal(static_cast<std::uint64_t>(ev.output_bytes.size()));
  out += ",\"snapshot_bytes_len\":";
  out += replayfold::Uint64ToDecimal(static_cast<std::uint64_t>(ev.state_snapshot_bytes.size()));
  out.push_back('}');
  return out;
}

std::string CpgHeaderToJson(const replayfold::CpgFileHeader& hdr) {
  std::string out;
  out.reserve(192U);
  out += "{\"format_major\":";
  out += replayfold::Uint64ToDecimal(static_cast<std::uint64_t>(hdr.format_major));
  out += ",\"format_minor\":";
  out += replayfold::Uint64ToDecimal(static_cast<std::uint64_t>(hdr.format_minor));
  out += ",\"schema_major\":";
  out += replayfold::Uint64ToDecimal(static_cast<std::uint64_t>(hdr.schema_major));
  out += ",\"schema_minor\":";
  out += replayfold::Uint64ToDecimal(static_cast<std::uint64_t>(hdr.schema_minor));
  out += ",\"header_len\":";
  out += replayfold::Uint64ToDecimal(static_cast<std::uint64_t>(hdr.header_len));
  out += ",\"feature_flags\":";
  out += replayfold::Uint64ToDecimal(static_cast<std::uint64_t>(hdr.feature_flags));
  out += ",\"trace_id\":\"";
  out += replayfold::Uint64ToDecimal(hdr.trace_id);
  out += "\",\"seed\":\"";
  out += replayfold::Uint64ToDecimal(hdr.seed);
  out += "\",\"created_unix_ns\":\"";
  out += replayfold::Uint64ToDecimal(hdr.created_unix_ns);
  out += "\",\"max_chunk_hint\":";
  out += replayfold::Uint64ToDecimal(static_cast<std::uint64_t>(hdr.max_chunk_hint));
  out.push_back('}');
  return out;
}

std::string CpgSummaryToJson(const replayfold::CpgStreamSummary& sum) {
  std::string out;
  out.reserve(192U);
  out += "{\"bytes_read\":\"";
  out += replayfold::Uint64ToDecimal(sum.bytes_read);
  out += "\",\"total_chunks\":\"";
  out += replayfold::Uint64ToDecimal(sum.total_chunks);
  out += "\",\"event_chunks\":\"";
  out += replayfold::Uint64ToDecimal(sum.event_chunks);
  out += "\",\"unknown_optional_chunks_skipped\":\"";
  out += replayfold::Uint64ToDecimal(sum.unknown_optional_chunks_skipped);
  out += "\",\"total_events\":\"";
  out += replayfold::Uint64ToDecimal(sum.total_events);
  out += "\",\"total_gap_events\":\"";
  out += replayfold::Uint64ToDecimal(sum.total_gap_events);
  out += "\",\"total_dropped_events\":\"";
  out += replayfold::Uint64ToDecimal(sum.total_dropped_events);
  out += "\",\"unique_actors\":\"";
  out += replayfold::Uint64ToDecimal(sum.unique_actors);
  out += "\",\"eof_status\":\"";
  out += replayfold::JsonEscapeString(replayfold::ToString(sum.eof_status));
  out += "\"}";
  return out;
}

int HandleVerifyCpg(const std::vector<std::string_view>& args) {
  std::optional<std::string_view> trace_arg;
  bool check_dag = false;

  for (const std::string_view arg : args) {
    if (arg == "--check-dag") {
      check_dag = true;
    } else if (!arg.empty() && arg[0] == '-') {
      PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                              {"cli_error", "unknown argument: " + std::string(arg), 0U, 0U, 0U});
      return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
    } else if (!trace_arg.has_value()) {
      trace_arg = arg;
    } else {
      PrintErrorJsonAndStderr(
          replayfold::Verdict::kMalformedInput,
          {"cli_error", "unexpected positional argument: " + std::string(arg), 0U, 0U, 0U});
      return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
    }
  }

  if (!trace_arg.has_value()) {
    PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                            {"cli_error", "verify-cpg requires <trace.rftb>", 0U, 0U, 0U});
    return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
  }

  const replayfold::CpgLimits limits;
  replayfold::CpgStreamReader reader;
  replayfold::Diagnostic err;
  const replayfold::Verdict open_v =
      reader.OpenFile(Utf8ToPath(*trace_arg), limits, /*validate_unique_ids=*/true, &err);
  if (open_v != replayfold::Verdict::kClean) {
    PrintErrorJsonAndStderr(open_v, err);
    return replayfold::ReplayExitCode(open_v);
  }

  std::vector<replayfold::CpgEvent> events;
  replayfold::CpgEvent ev;
  replayfold::CpgReadStatus status = replayfold::CpgReadStatus::kEvent;
  while (true) {
    if (IsCancelled()) {
      const replayfold::Diagnostic diag{"cancelled", "execution cancelled by signal", 0U, 0U, 0U};
      PrintErrorJsonAndStderr(replayfold::Verdict::kCancelled, diag);
      return replayfold::ReplayExitCode(replayfold::Verdict::kCancelled);
    }
    const replayfold::Verdict next_v = reader.NextEvent(ev, status, err);
    if (next_v != replayfold::Verdict::kClean) {
      PrintErrorJsonAndStderr(next_v, err);
      return replayfold::ReplayExitCode(next_v);
    }
    if (status == replayfold::CpgReadStatus::kEndOfFile) {
      break;
    }
    if (check_dag) {
      // Discard payload fields not consumed by ValidateCpgDag to bound peak RSS.
      ev.op_descriptor.clear();
      ev.op_descriptor.shrink_to_fit();
      ev.input_bytes.clear();
      ev.input_bytes.shrink_to_fit();
      ev.output_bytes.clear();
      ev.output_bytes.shrink_to_fit();
      ev.state_snapshot_bytes.clear();
      ev.state_snapshot_bytes.shrink_to_fit();
      events.push_back(std::move(ev));
    }
  }

  const replayfold::CpgStreamSummary& sum = reader.Summary();
  replayfold::Verdict final_verdict = replayfold::Verdict::kClean;
  replayfold::Diagnostic final_diag;
  bool valid = true;
  if (sum.eof_status != replayfold::CpgEofStatus::kEofComplete) {
    valid = false;
    final_verdict = replayfold::Verdict::kMalformedInput;
    final_diag = replayfold::Diagnostic{std::string(replayfold::ToString(sum.eof_status)),
                                        "RFTB trace is incomplete or missing verified EOF trailer",
                                        0U, 0U, 0U};
  }

  std::optional<replayfold::CpgDagValidationResult> dag_res;
  if (valid && check_dag) {
    dag_res = replayfold::ValidateCpgDag(events, limits);
    if (dag_res->verdict != replayfold::Verdict::kClean) {
      valid = false;
      final_verdict = dag_res->verdict;
      final_diag = dag_res->error;
    }
  }

  const int exit_code = replayfold::ReplayExitCode(final_verdict);
  if (!valid) {
    PrintDiagnosticStderr(final_diag);
  }

  std::cout << "{\"command\":\"verify-cpg\",\"valid\":" << (valid ? "true" : "false")
            << ",\"verdict\":\""
            << replayfold::JsonEscapeString(replayfold::ToString(final_verdict))
            << "\",\"exit_code\":" << exit_code
            << ",\"header\":" << CpgHeaderToJson(reader.Header())
            << ",\"summary\":" << CpgSummaryToJson(sum) << ",\"has_chunk_index\":"
            << ((reader.Trailer().has_value() && reader.Trailer()->index_chunk_offset != 0ULL)
                    ? "true"
                    : "false")
            << ",\"dag_checked\":" << (dag_res.has_value() ? "true" : "false") << ",\"dag_valid\":";
  if (dag_res.has_value()) {
    std::cout << (dag_res->verdict == replayfold::Verdict::kClean ? "true" : "false");
  } else {
    std::cout << "null";
  }
  std::cout << ",\"dag_edges\":";
  if (dag_res.has_value()) {
    std::cout << "\""
              << replayfold::Uint64ToDecimal(static_cast<std::uint64_t>(dag_res->edge_count))
              << "\"";
  } else {
    std::cout << "null";
  }
  std::cout << ",\"has_gaps\":"
            << ((sum.total_gap_events > 0ULL || (dag_res.has_value() && dag_res->has_gaps))
                    ? "true"
                    : "false")
            << ",\"missing_dep_with_trace_gap\":"
            << ((dag_res.has_value() && dag_res->missing_dep_with_trace_gap) ? "true" : "false")
            << ",\"diagnostic\":" << replayfold::DiagnosticToJson(final_diag) << "}\n";
  return exit_code;
}

int HandleInspectCpg(const std::vector<std::string_view>& args) {
  std::optional<std::string_view> trace_arg;
  std::optional<std::string_view> limit_str;
  std::optional<std::string_view> actor_str;
  bool summary_only = false;
  std::string err_msg;

  for (std::size_t i = 0U; i < args.size(); ++i) {
    if (args[i] == "--summary-only") {
      summary_only = true;
    } else if (MatchFlagValue(args, i, "--limit", limit_str, err_msg) ||
               MatchFlagValue(args, i, "--actor", actor_str, err_msg)) {
      if (!err_msg.empty()) {
        PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                                {"cli_error", err_msg, 0U, 0U, 0U});
        return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
      }
    } else if (!args[i].empty() && args[i][0] == '-') {
      PrintErrorJsonAndStderr(
          replayfold::Verdict::kMalformedInput,
          {"cli_error", "unknown argument: " + std::string(args[i]), 0U, 0U, 0U});
      return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
    } else if (!trace_arg.has_value()) {
      trace_arg = args[i];
    } else {
      PrintErrorJsonAndStderr(
          replayfold::Verdict::kMalformedInput,
          {"cli_error", "unexpected positional argument: " + std::string(args[i]), 0U, 0U, 0U});
      return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
    }
  }

  if (!trace_arg.has_value()) {
    PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                            {"cli_error", "inspect-cpg requires <trace.rftb>", 0U, 0U, 0U});
    return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
  }

  std::optional<std::uint64_t> limit;
  if (limit_str.has_value()) {
    limit = replayfold::ParseUint64Canonical(*limit_str);
    if (!limit.has_value()) {
      PrintErrorJsonAndStderr(
          replayfold::Verdict::kMalformedInput,
          {"invalid_limit", "--limit must be a canonical unsigned 64-bit decimal integer", 0U, 0U,
           0U});
      return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
    }
  }
  std::optional<replayfold::ActorId> actor_filter;
  if (actor_str.has_value()) {
    actor_filter = replayfold::ParseUint64Canonical(*actor_str);
    if (!actor_filter.has_value()) {
      PrintErrorJsonAndStderr(
          replayfold::Verdict::kMalformedInput,
          {"invalid_actor", "--actor must be a canonical unsigned 64-bit decimal integer", 0U, 0U,
           0U});
      return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
    }
  }

  const replayfold::CpgLimits limits;
  replayfold::CpgStreamReader reader;
  replayfold::Diagnostic err;
  const replayfold::Verdict open_v =
      reader.OpenFile(Utf8ToPath(*trace_arg), limits, /*validate_unique_ids=*/true, &err);
  if (open_v != replayfold::Verdict::kClean) {
    PrintErrorJsonAndStderr(open_v, err);
    return replayfold::ReplayExitCode(open_v);
  }

  std::vector<replayfold::CpgEvent> shown_events;
  replayfold::CpgEvent ev;
  replayfold::CpgReadStatus status = replayfold::CpgReadStatus::kEvent;
  while (true) {
    if (IsCancelled()) {
      const replayfold::Diagnostic diag{"cancelled", "execution cancelled by signal", 0U, 0U, 0U};
      PrintErrorJsonAndStderr(replayfold::Verdict::kCancelled, diag);
      return replayfold::ReplayExitCode(replayfold::Verdict::kCancelled);
    }
    const replayfold::Verdict next_v = reader.NextEvent(ev, status, err);
    if (next_v != replayfold::Verdict::kClean) {
      PrintErrorJsonAndStderr(next_v, err);
      return replayfold::ReplayExitCode(next_v);
    }
    if (status == replayfold::CpgReadStatus::kEndOfFile) {
      break;
    }
    if (!summary_only && (!actor_filter.has_value() || ev.actor_id == *actor_filter) &&
        (!limit.has_value() || static_cast<std::uint64_t>(shown_events.size()) < *limit)) {
      shown_events.push_back(std::move(ev));
    }
  }

  const replayfold::CpgStreamSummary& sum = reader.Summary();
  const bool valid = (sum.eof_status == replayfold::CpgEofStatus::kEofComplete);
  const replayfold::Verdict final_verdict =
      valid ? replayfold::Verdict::kClean : replayfold::Verdict::kMalformedInput;
  const replayfold::Diagnostic final_diag =
      valid ? replayfold::Diagnostic{}
            : replayfold::Diagnostic{std::string(replayfold::ToString(sum.eof_status)),
                                     "RFTB trace is incomplete or missing verified EOF trailer", 0U,
                                     0U, 0U};
  const int exit_code = replayfold::ReplayExitCode(final_verdict);
  if (!valid) {
    PrintDiagnosticStderr(final_diag);
  }

  std::cout << "{\"command\":\"inspect-cpg\",\"valid\":" << (valid ? "true" : "false")
            << ",\"verdict\":\""
            << replayfold::JsonEscapeString(replayfold::ToString(final_verdict))
            << "\",\"exit_code\":" << exit_code
            << ",\"header\":" << CpgHeaderToJson(reader.Header())
            << ",\"summary\":" << CpgSummaryToJson(sum) << ",\"actors\":[";
  const auto& actors = reader.Actors();
  for (std::size_t i = 0U; i < actors.size(); ++i) {
    if (i > 0U) {
      std::cout << ',';
    }
    std::cout << "{\"actor_id\":\"" << replayfold::Uint64ToDecimal(actors[i].actor_id)
              << "\",\"label\":\"" << replayfold::JsonEscapeString(actors[i].label) << "\"}";
  }
  std::cout << "],\"metadata\":[";
  const auto& metadata = reader.Metadata();
  for (std::size_t i = 0U; i < metadata.size(); ++i) {
    if (i > 0U) {
      std::cout << ',';
    }
    std::cout << "{\"key\":\"" << replayfold::JsonEscapeString(metadata[i].key)
              << "\",\"value_bytes_len\":"
              << replayfold::Uint64ToDecimal(static_cast<std::uint64_t>(metadata[i].value.size()))
              << "}";
  }
  std::cout << "],\"events\":[";
  for (std::size_t i = 0U; i < shown_events.size(); ++i) {
    if (i > 0U) {
      std::cout << ',';
    }
    std::cout << CpgEventToJson(shown_events[i]);
  }
  std::cout << "],\"diagnostic\":" << replayfold::DiagnosticToJson(final_diag) << "}\n";
  return exit_code;
}

int HandleFoldCpg(const std::vector<std::string_view>& args) {
  std::optional<std::string_view> in_arg;
  std::optional<std::string_view> out_arg;
  std::optional<std::string_view> mode_arg;
  std::optional<std::string_view> block_arg;
  bool drop_metadata = false;
  bool drop_snapshots = false;
  bool force = false;

  for (std::size_t i = 0U; i < args.size(); ++i) {
    std::string parse_err;
    if (MatchFlagValue(args, i, "--out", out_arg, parse_err) ||
        MatchFlagValue(args, i, "--mode", mode_arg, parse_err) ||
        MatchFlagValue(args, i, "--block-events", block_arg, parse_err)) {
      if (!parse_err.empty()) {
        PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                                {"cli_error", parse_err, 0U, 0U, 0U});
        return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
      }
      continue;
    }
    const std::string_view arg = args[i];
    if (arg == "--drop-metadata") {
      drop_metadata = true;
    } else if (arg == "--drop-snapshots") {
      drop_snapshots = true;
    } else if (arg == "--force") {
      force = true;
    } else if (!arg.empty() && arg[0] == '-') {
      PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                              {"cli_error", "unknown argument: " + std::string(arg), 0U, 0U, 0U});
      return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
    } else if (!in_arg.has_value()) {
      in_arg = arg;
    } else {
      PrintErrorJsonAndStderr(
          replayfold::Verdict::kMalformedInput,
          {"cli_error", "unexpected positional argument: " + std::string(arg), 0U, 0U, 0U});
      return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
    }
  }

  if (!in_arg.has_value() || !out_arg.has_value()) {
    PrintErrorJsonAndStderr(
        replayfold::Verdict::kMalformedInput,
        {"cli_error", "fold-cpg requires <in.rftb> --out <out.rftf>", 0U, 0U, 0U});
    return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
  }

  replayfold::FoldOptions opts;
  opts.force_overwrite = force;
  opts.drop_metadata_events = drop_metadata;
  opts.drop_state_snapshots = drop_snapshots;
  if (mode_arg.has_value()) {
    if (*mode_arg == "bit-identical") {
      opts.mode = replayfold::FoldMode::kBitIdentical;
    } else if (*mode_arg == "observational") {
      opts.mode = replayfold::FoldMode::kObservationalEquivalence;
    } else {
      PrintErrorJsonAndStderr(
          replayfold::Verdict::kMalformedInput,
          {"invalid_mode", "--mode must be bit-identical or observational", 0U, 0U, 0U});
      return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
    }
  }
  if (block_arg.has_value()) {
    const auto parsed = replayfold::ParseUint64Canonical(*block_arg);
    if (!parsed.has_value() || *parsed < 64ULL || *parsed > 65536ULL ||
        (*parsed & (*parsed - 1ULL)) != 0ULL) {
      PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                              {"invalid_block_events",
                               "--block-events must be a power of 2 in [64, 65536]", 0U, 0U, 0U});
      return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
    }
    opts.limits.block_events = static_cast<std::size_t>(*parsed);
    if (opts.limits.window_events < opts.limits.block_events ||
        (opts.limits.window_events % opts.limits.block_events) != 0U) {
      opts.limits.window_events = opts.limits.block_events;
    }
  }

  const std::filesystem::path out_path = Utf8ToPath(*out_arg);
  if (!force) {
    std::error_code ec;
    if (std::filesystem::exists(out_path, ec)) {
      PrintErrorJsonAndStderr(
          replayfold::Verdict::kMalformedInput,
          {"output_exists", "output file already exists: " + std::string(*out_arg), 0U, 0U, 0U});
      return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
    }
  }

  replayfold::CpgStreamReader reader;
  replayfold::Diagnostic err;
  const replayfold::Verdict open_v = reader.OpenFile(Utf8ToPath(*in_arg), opts.limits.cpg_limits,
                                                     /*validate_unique_ids=*/false, &err);
  if (open_v != replayfold::Verdict::kClean) {
    PrintErrorJsonAndStderr(open_v, err);
    return replayfold::ReplayExitCode(open_v);
  }

  replayfold::FoldedTrace folded;
  const replayfold::Verdict fold_v =
      replayfold::FoldedTrace::FoldFromReader(reader, opts, folded, err);
  if (fold_v != replayfold::Verdict::kClean) {
    PrintErrorJsonAndStderr(fold_v, err);
    return replayfold::ReplayExitCode(fold_v);
  }

  const replayfold::Verdict write_v = folded.WriteFile(out_path, force, err);
  if (write_v != replayfold::Verdict::kClean) {
    PrintErrorJsonAndStderr(write_v, err);
    return replayfold::ReplayExitCode(write_v);
  }

  const replayfold::FoldStats& st = folded.Stats();
  std::cout << "{\"command\":\"fold-cpg\",\"verdict\":\"clean\",\"exit_code\":0,\"mode\":\""
            << replayfold::JsonEscapeString(replayfold::ToString(st.mode))
            << "\",\"bit_identical\":" << (st.bit_identical ? "true" : "false")
            << ",\"original_events\":\"" << replayfold::Uint64ToDecimal(st.original_events)
            << "\",\"folded_events\":\"" << replayfold::Uint64ToDecimal(st.folded_events)
            << "\",\"block_events\":"
            << replayfold::Uint64ToDecimal(static_cast<std::uint64_t>(folded.BlockEvents()))
            << ",\"leaf_blocks\":\"" << replayfold::Uint64ToDecimal(st.leaf_blocks)
            << "\",\"unique_templates\":\"" << replayfold::Uint64ToDecimal(st.unique_templates)
            << "\",\"grammar_rules\":\"" << replayfold::Uint64ToDecimal(st.grammar_rules)
            << "\",\"repeat_nodes\":\"" << replayfold::Uint64ToDecimal(st.repeat_nodes)
            << "\",\"cross_edges_indexed\":\""
            << replayfold::Uint64ToDecimal(st.cross_edges_indexed) << "\",\"root_state_hash\":\""
            << replayfold::DigestToHex(folded.MerkleRoot()) << "\",\"out\":\""
            << replayfold::JsonEscapeString(*out_arg) << "\"}\n";
  return 0;
}

int HandleUnfoldCpg(const std::vector<std::string_view>& args) {
  std::optional<std::string_view> in_arg;
  std::optional<std::string_view> out_arg;
  bool verify_merkle = true;
  bool force = false;

  for (std::size_t i = 0U; i < args.size(); ++i) {
    std::string parse_err;
    if (MatchFlagValue(args, i, "--out", out_arg, parse_err)) {
      if (!parse_err.empty()) {
        PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                                {"cli_error", parse_err, 0U, 0U, 0U});
        return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
      }
      continue;
    }
    const std::string_view arg = args[i];
    if (arg == "--no-verify-merkle") {
      verify_merkle = false;
    } else if (arg == "--force") {
      force = true;
    } else if (!arg.empty() && arg[0] == '-') {
      PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                              {"cli_error", "unknown argument: " + std::string(arg), 0U, 0U, 0U});
      return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
    } else if (!in_arg.has_value()) {
      in_arg = arg;
    } else {
      PrintErrorJsonAndStderr(
          replayfold::Verdict::kMalformedInput,
          {"cli_error", "unexpected positional argument: " + std::string(arg), 0U, 0U, 0U});
      return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
    }
  }

  if (!in_arg.has_value() || !out_arg.has_value()) {
    PrintErrorJsonAndStderr(
        replayfold::Verdict::kMalformedInput,
        {"cli_error", "unfold-cpg requires <in.rftf> --out <out.rftb>", 0U, 0U, 0U});
    return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
  }

  const std::filesystem::path out_path = Utf8ToPath(*out_arg);
  if (!force) {
    std::error_code ec;
    if (std::filesystem::exists(out_path, ec)) {
      PrintErrorJsonAndStderr(
          replayfold::Verdict::kMalformedInput,
          {"output_exists", "output file already exists: " + std::string(*out_arg), 0U, 0U, 0U});
      return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
    }
  }

  const replayfold::FoldLimits limits;
  replayfold::FoldedTrace folded;
  replayfold::Diagnostic err;
  const replayfold::Verdict read_v =
      replayfold::FoldedTrace::ReadFile(Utf8ToPath(*in_arg), limits, verify_merkle, folded, err);
  if (read_v != replayfold::Verdict::kClean) {
    PrintErrorJsonAndStderr(read_v, err);
    return replayfold::ReplayExitCode(read_v);
  }

  // Derive RFTB header feature flags directly from the unfolded events.
  std::uint32_t rftb_flags = 0U;
  if ((folded.FeatureFlags() & replayfold::kRftfFeatVectorClock) != 0U) {
    rftb_flags |= replayfold::kRftbFeatVectorClock;
  }
  if ((folded.FeatureFlags() & replayfold::kRftfFeatIntervalTreeClock) != 0U) {
    rftb_flags |= replayfold::kRftbFeatIntervalTreeClock;
  }

  replayfold::CpgWriterOptions wopts;
  wopts.header.trace_id = folded.TraceId();
  wopts.header.feature_flags = rftb_flags;
  wopts.limits = limits.cpg_limits;
  wopts.force_overwrite = force;

  replayfold::CpgStreamWriter writer;
  const replayfold::Verdict open_v = writer.OpenFile(out_path, wopts, err);
  if (open_v != replayfold::Verdict::kClean) {
    PrintErrorJsonAndStderr(open_v, err);
    return replayfold::ReplayExitCode(open_v);
  }

  std::uint64_t written = 0ULL;
  const replayfold::Verdict unfold_v = folded.UnfoldToCallback(
      [&](const replayfold::CpgEvent& ev, replayfold::Diagnostic& cb_err) {
        if (IsCancelled()) {
          cb_err = replayfold::Diagnostic{"cancelled", "execution cancelled by signal", 0U, 0U, 0U};
          return replayfold::Verdict::kCancelled;
        }
        const replayfold::Verdict wv = writer.WriteEvent(ev, cb_err);
        if (wv == replayfold::Verdict::kClean) {
          ++written;
        }
        return wv;
      },
      err);
  if (unfold_v != replayfold::Verdict::kClean) {
    PrintErrorJsonAndStderr(unfold_v, err);
    return replayfold::ReplayExitCode(unfold_v);
  }

  const replayfold::Verdict fin_v = writer.Finalize(/*sync_storage=*/true, err);
  if (fin_v != replayfold::Verdict::kClean) {
    PrintErrorJsonAndStderr(fin_v, err);
    return replayfold::ReplayExitCode(fin_v);
  }

  std::cout << "{\"command\":\"unfold-cpg\",\"verdict\":\"clean\",\"exit_code\":0,\"mode\":\""
            << replayfold::JsonEscapeString(replayfold::ToString(folded.Mode()))
            << "\",\"merkle_verified\":" << (verify_merkle ? "true" : "false")
            << ",\"events_written\":\"" << replayfold::Uint64ToDecimal(written)
            << "\",\"root_state_hash\":\"" << replayfold::DigestToHex(folded.MerkleRoot())
            << "\",\"out\":\"" << replayfold::JsonEscapeString(*out_arg) << "\"}\n";
  return 0;
}

replayfold::Verdict LoadFoldedAutoDetect(const std::filesystem::path& path,
                                         const replayfold::FoldLimits& limits,
                                         replayfold::FoldedTrace& out,
                                         replayfold::Diagnostic& err) {
  std::error_code ec;
  if (!std::filesystem::exists(path, ec) || ec) {
    err = {"file_not_found", "trace file not found: " + PathToUtf8(path), 0U, 0U, 0U};
    return replayfold::Verdict::kMalformedInput;
  }
  std::ifstream in(path, std::ios::binary);
  if (!in.is_open()) {
    err = {"file_open_failed", "failed to open trace file: " + PathToUtf8(path), 0U, 0U, 0U};
    return replayfold::Verdict::kInternalError;
  }
  char magic[4]{};
  in.read(magic, 4);
  const std::streamsize got = in.gcount();
  in.close();
  if (got < 4) {
    err = {"truncated_header", "file shorter than 4-byte magic header: " + PathToUtf8(path), 0U, 0U,
           0U};
    return replayfold::Verdict::kMalformedInput;
  }
  if (magic[0] == 'R' && magic[1] == 'F' && magic[2] == 'T' && magic[3] == 'F') {
    return replayfold::FoldedTrace::ReadFile(path, limits, /*verify_merkle=*/true, out, err);
  }
  if (magic[0] == 'R' && magic[1] == 'F' && magic[2] == 'T' && magic[3] == 'B') {
    replayfold::CpgStreamReader reader;
    const replayfold::Verdict open_v =
        reader.OpenFile(path, limits.cpg_limits, /*validate_unique_ids=*/false, &err);
    if (open_v != replayfold::Verdict::kClean) {
      return open_v;
    }
    replayfold::FoldOptions opts;
    opts.limits = limits;
    return replayfold::FoldedTrace::FoldFromReader(reader, opts, out, err);
  }
  err = {"unknown_magic", "expected RFTB or RFTF magic header: " + PathToUtf8(path), 0U, 0U, 0U};
  return replayfold::Verdict::kMalformedInput;
}

int HandleDiffCpg(const std::vector<std::string_view>& args) {
  std::optional<std::string_view> path_a;
  std::optional<std::string_view> path_b;
  std::optional<std::string_view> max_ranges_arg;

  for (std::size_t i = 0U; i < args.size(); ++i) {
    std::string parse_err;
    if (MatchFlagValue(args, i, "--max-ranges", max_ranges_arg, parse_err)) {
      if (!parse_err.empty()) {
        PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                                {"cli_error", parse_err, 0U, 0U, 0U});
        return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
      }
      continue;
    }
    const std::string_view arg = args[i];
    if (!arg.empty() && arg[0] == '-') {
      PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                              {"cli_error", "unknown argument: " + std::string(arg), 0U, 0U, 0U});
      return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
    }
    if (!path_a.has_value()) {
      path_a = arg;
    } else if (!path_b.has_value()) {
      path_b = arg;
    } else {
      PrintErrorJsonAndStderr(
          replayfold::Verdict::kMalformedInput,
          {"cli_error", "unexpected positional argument: " + std::string(arg), 0U, 0U, 0U});
      return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
    }
  }

  if (!path_a.has_value() || !path_b.has_value()) {
    PrintErrorJsonAndStderr(
        replayfold::Verdict::kMalformedInput,
        {"cli_error", "diff-cpg requires <a.rftb|a.rftf> <b.rftb|b.rftf>", 0U, 0U, 0U});
    return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
  }

  replayfold::MerkleDiffOptions diff_opts;
  if (max_ranges_arg.has_value()) {
    const auto parsed = replayfold::ParseUint64Canonical(*max_ranges_arg);
    if (!parsed.has_value() || *parsed == 0ULL) {
      PrintErrorJsonAndStderr(
          replayfold::Verdict::kMalformedInput,
          {"invalid_max_ranges", "--max-ranges must be a positive unsigned 64-bit decimal integer",
           0U, 0U, 0U});
      return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
    }
    diff_opts.max_diff_ranges = static_cast<std::size_t>(*parsed);
  }

  const replayfold::FoldLimits limits;
  replayfold::FoldedTrace base;
  replayfold::FoldedTrace cand;
  replayfold::Diagnostic err;
  replayfold::Verdict v = LoadFoldedAutoDetect(Utf8ToPath(*path_a), limits, base, err);
  if (v != replayfold::Verdict::kClean) {
    PrintErrorJsonAndStderr(v, err);
    return replayfold::ReplayExitCode(v);
  }
  v = LoadFoldedAutoDetect(Utf8ToPath(*path_b), limits, cand, err);
  if (v != replayfold::Verdict::kClean) {
    PrintErrorJsonAndStderr(v, err);
    return replayfold::ReplayExitCode(v);
  }

  replayfold::MerkleDiffResult diff;
  v = replayfold::FoldedTrace::Diff(base, cand, diff_opts, diff, err);
  if (v != replayfold::Verdict::kClean) {
    PrintErrorJsonAndStderr(v, err);
    return replayfold::ReplayExitCode(v);
  }

  std::cout << "{\"command\":\"diff-cpg\",\"verdict\":\"clean\",\"exit_code\":0,\"identical\":"
            << (diff.identical ? "true" : "false")
            << ",\"truncated\":" << (diff.truncated ? "true" : "false") << ",\"baseline_events\":\""
            << replayfold::Uint64ToDecimal(base.EventCount()) << "\",\"candidate_events\":\""
            << replayfold::Uint64ToDecimal(cand.EventCount()) << "\",\"baseline_root\":\""
            << replayfold::DigestToHex(base.MerkleRoot()) << "\",\"candidate_root\":\""
            << replayfold::DigestToHex(cand.MerkleRoot()) << "\",\"node_comparisons\":\""
            << replayfold::Uint64ToDecimal(diff.node_comparisons) << "\",\"subtrees_pruned\":\""
            << replayfold::Uint64ToDecimal(diff.subtrees_pruned) << "\",\"ranges\":[";
  for (std::size_t i = 0U; i < diff.ranges.size(); ++i) {
    if (i > 0U) {
      std::cout << ',';
    }
    std::cout << "{\"start\":\"" << replayfold::Uint64ToDecimal(diff.ranges[i].start)
              << "\",\"count\":\"" << replayfold::Uint64ToDecimal(diff.ranges[i].count) << "\"}";
  }
  std::cout << "]}\n";
  return 0;
}

replayfold::Verdict ReadAllBinaryBytes(const std::filesystem::path& path, std::uint64_t max_bytes,
                                       std::vector<std::uint8_t>& out,
                                       replayfold::Diagnostic& err) {
  return replayfold::ReadRegularFileSafe(path, max_bytes, out, err);
}

replayfold::Verdict LoadMonitorSpecFile(const std::filesystem::path& path,
                                        const replayfold::MonitorLimits& limits,
                                        replayfold::MonitorSpec& out, replayfold::Diagnostic& err) {
  std::vector<std::uint8_t> raw;
  const replayfold::Verdict rv = ReadAllBinaryBytes(path, limits.max_spec_bytes, raw, err);
  if (rv != replayfold::Verdict::kClean) {
    return rv;
  }
  return replayfold::ParseMonitorSpecAuto(
      std::string_view(reinterpret_cast<const char*>(raw.data()), raw.size()), PathToUtf8(path),
      out, err, limits);
}

replayfold::Verdict LoadCpgEventsAutoDetect(const std::filesystem::path& path,
                                            const replayfold::FoldLimits& limits,
                                            std::vector<replayfold::CpgEvent>& out_events,
                                            replayfold::RfbdTraceFormat& out_format,
                                            std::vector<std::uint8_t>& out_raw_bytes,
                                            std::uint64_t& out_trace_id,
                                            replayfold::Diagnostic& err) {
  out_events.clear();
  out_trace_id = 0ULL;
  const replayfold::Verdict rv =
      ReadAllBinaryBytes(path, 512ULL * 1024ULL * 1024ULL, out_raw_bytes, err);
  if (rv != replayfold::Verdict::kClean) {
    return rv;
  }
  if (out_raw_bytes.size() < 4U) {
    err = {"truncated_header", "file shorter than 4-byte magic header: " + PathToUtf8(path), 0U, 0U,
           0U};
    return replayfold::Verdict::kMalformedInput;
  }
  if (out_raw_bytes[0] == 'R' && out_raw_bytes[1] == 'F' && out_raw_bytes[2] == 'T' &&
      out_raw_bytes[3] == 'B') {
    out_format = replayfold::RfbdTraceFormat::kRftb;
    const std::string bytes_str(reinterpret_cast<const char*>(out_raw_bytes.data()),
                                out_raw_bytes.size());
    std::istringstream iss(bytes_str, std::ios::binary);
    replayfold::CpgStreamReader reader;
    const replayfold::Verdict ov =
        reader.OpenStream(iss, limits.cpg_limits, /*validate_unique_ids=*/false, &err);
    if (ov != replayfold::Verdict::kClean) {
      return ov;
    }
    out_trace_id = reader.Header().trace_id;
    replayfold::CpgEvent ev;
    for (;;) {
      replayfold::CpgReadStatus st = replayfold::CpgReadStatus::kEvent;
      const replayfold::Verdict next_v = reader.NextEvent(ev, st, err);
      if (next_v != replayfold::Verdict::kClean) {
        return next_v;
      }
      if (st == replayfold::CpgReadStatus::kEndOfFile) {
        break;
      }
      out_events.push_back(std::move(ev));
    }
    if (reader.EofStatus() != replayfold::CpgEofStatus::kEofComplete) {
      err = {"incomplete_rftb_trace", "RFTB trace is truncated or missing EOF trailer", 0U, 0U, 0U};
      return replayfold::Verdict::kMalformedInput;
    }
    return replayfold::Verdict::kClean;
  }
  if (out_raw_bytes[0] == 'R' && out_raw_bytes[1] == 'F' && out_raw_bytes[2] == 'T' &&
      out_raw_bytes[3] == 'F') {
    out_format = replayfold::RfbdTraceFormat::kRftf;
    replayfold::FoldedTrace folded;
    const replayfold::Verdict dv =
        replayfold::FoldedTrace::DecodeBytes(out_raw_bytes, limits, true, folded, err);
    if (dv != replayfold::Verdict::kClean) {
      return dv;
    }
    constexpr std::uint32_t kLossyFlags = replayfold::kFoldFlagLossyCanonicalized |
                                          replayfold::kFoldFlagDropMetadata |
                                          replayfold::kFoldFlagDropSnapshots;
    if ((folded.FeatureFlags() & kLossyFlags) != 0U ||
        folded.Mode() != replayfold::FoldMode::kBitIdentical) {
      err = {"lossy_folded_trace",
             "cannot validate or certify lossy RFTF trace; fold with kBitIdentical", 0U, 0U, 0U};
      return replayfold::Verdict::kMalformedInput;
    }
    out_trace_id = folded.TraceId();
    return folded.Unfold(out_events, err);
  }
  err = {"unknown_magic", "expected RFTB or RFTF magic header: " + PathToUtf8(path), 0U, 0U, 0U};
  return replayfold::Verdict::kMalformedInput;
}

int HandleCheckCpg(const std::vector<std::string_view>& args) {
  std::optional<std::string_view> trace_arg;
  std::optional<std::string_view> spec_arg;
  std::optional<std::string_view> out_arg;
  bool enforce_causal = false;
  bool force = false;

  for (std::size_t i = 0U; i < args.size(); ++i) {
    std::string parse_err;
    if (MatchFlagValue(args, i, "--spec", spec_arg, parse_err) ||
        MatchFlagValue(args, i, "--out", out_arg, parse_err)) {
      if (!parse_err.empty()) {
        PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                                {"cli_error", parse_err, 0U, 0U, 0U});
        return 2;
      }
      continue;
    }
    const std::string_view arg = args[i];
    if (arg == "--enforce-causal-order") {
      enforce_causal = true;
    } else if (arg == "--force") {
      force = true;
    } else if (!arg.empty() && arg[0] == '-') {
      PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                              {"cli_error", "unknown argument: " + std::string(arg), 0U, 0U, 0U});
      return 2;
    } else if (!trace_arg.has_value()) {
      trace_arg = arg;
    } else {
      PrintErrorJsonAndStderr(
          replayfold::Verdict::kMalformedInput,
          {"cli_error", "unexpected positional argument: " + std::string(arg), 0U, 0U, 0U});
      return 2;
    }
  }
  if (!trace_arg.has_value() || !spec_arg.has_value()) {
    PrintErrorJsonAndStderr(
        replayfold::Verdict::kMalformedInput,
        {"cli_error", "check-cpg requires <trace.rftb|trace.rftf> --spec <spec.json>", 0U, 0U, 0U});
    return 2;
  }

  replayfold::MonitorSpec spec;
  replayfold::Diagnostic err;
  replayfold::MonitorOptions mopts;
  mopts.enforce_causal_order = enforce_causal;
  replayfold::Verdict v = LoadMonitorSpecFile(Utf8ToPath(*spec_arg), mopts.limits, spec, err);
  if (v != replayfold::Verdict::kClean) {
    PrintErrorJsonAndStderr(v, err);
    return replayfold::ReplayExitCode(v);
  }

  std::vector<replayfold::CpgEvent> events;
  replayfold::RfbdTraceFormat fmt = replayfold::RfbdTraceFormat::kRftb;
  std::vector<std::uint8_t> raw;
  std::uint64_t trace_id = 0ULL;
  v = LoadCpgEventsAutoDetect(Utf8ToPath(*trace_arg), replayfold::FoldLimits{}, events, fmt, raw,
                              trace_id, err);
  if (v != replayfold::Verdict::kClean) {
    PrintErrorJsonAndStderr(v, err);
    return replayfold::ReplayExitCode(v);
  }

  replayfold::MonitorReport report;
  v = replayfold::CheckTraceWithMonitor(events, spec, mopts, report, err);
  if (v != replayfold::Verdict::kClean) {
    PrintErrorJsonAndStderr(v, err);
    return replayfold::ReplayExitCode(v);
  }
  const std::string report_json = replayfold::SerializeMonitorReportCanonicalJson(report);
  if (out_arg.has_value()) {
    const std::filesystem::path op = Utf8ToPath(*out_arg);
    const replayfold::Verdict wv = replayfold::WriteProofBundleFile(
        op,
        std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(report_json.data()),
                                      report_json.size()),
        force, err);
    if (wv != replayfold::Verdict::kClean) {
      PrintErrorJsonAndStderr(wv, err);
      return replayfold::ReplayExitCode(wv);
    }
  }
  const int ec = replayfold::MonitorExitCode(report.status);
  std::cout << "{\"command\":\"check-cpg\",\"exit_code\":" << ec << ",\"report\":" << report_json
            << "}\n";
  return ec;
}

int HandleExportTla(const std::vector<std::string_view>& args) {
  std::optional<std::string_view> trace_arg;
  std::optional<std::string_view> spec_arg;
  std::optional<std::string_view> out_dir_arg;
  bool force = false;

  for (std::size_t i = 0U; i < args.size(); ++i) {
    std::string parse_err;
    if (MatchFlagValue(args, i, "--spec", spec_arg, parse_err) ||
        MatchFlagValue(args, i, "--out-dir", out_dir_arg, parse_err)) {
      if (!parse_err.empty()) {
        PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                                {"cli_error", parse_err, 0U, 0U, 0U});
        return 2;
      }
      continue;
    }
    const std::string_view arg = args[i];
    if (arg == "--force") {
      force = true;
    } else if (!arg.empty() && arg[0] == '-') {
      PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                              {"cli_error", "unknown argument: " + std::string(arg), 0U, 0U, 0U});
      return 2;
    } else if (!trace_arg.has_value()) {
      trace_arg = arg;
    } else {
      PrintErrorJsonAndStderr(
          replayfold::Verdict::kMalformedInput,
          {"cli_error", "unexpected positional argument: " + std::string(arg), 0U, 0U, 0U});
      return 2;
    }
  }
  if (!trace_arg.has_value() || !out_dir_arg.has_value()) {
    PrintErrorJsonAndStderr(
        replayfold::Verdict::kMalformedInput,
        {"cli_error", "export-tla requires <trace.rftb|trace.rftf> --out-dir <dir>", 0U, 0U, 0U});
    return 2;
  }

  replayfold::Diagnostic err;
  std::optional<replayfold::MonitorSpec> opt_spec;
  if (spec_arg.has_value()) {
    replayfold::MonitorSpec spec;
    const replayfold::Verdict sv =
        LoadMonitorSpecFile(Utf8ToPath(*spec_arg), replayfold::MonitorLimits{}, spec, err);
    if (sv != replayfold::Verdict::kClean) {
      PrintErrorJsonAndStderr(sv, err);
      return replayfold::ReplayExitCode(sv);
    }
    opt_spec = std::move(spec);
  }

  std::vector<replayfold::CpgEvent> events;
  replayfold::RfbdTraceFormat fmt = replayfold::RfbdTraceFormat::kRftb;
  std::vector<std::uint8_t> raw;
  std::uint64_t trace_id = 0ULL;
  replayfold::Verdict v = LoadCpgEventsAutoDetect(Utf8ToPath(*trace_arg), replayfold::FoldLimits{},
                                                  events, fmt, raw, trace_id, err);
  if (v != replayfold::Verdict::kClean) {
    PrintErrorJsonAndStderr(v, err);
    return replayfold::ReplayExitCode(v);
  }

  replayfold::TlaExportArtifacts artifacts;
  v = replayfold::ExportTlaTrace(events, opt_spec.has_value() ? &(*opt_spec) : nullptr, "TraceSpec",
                                 artifacts, err);
  if (v != replayfold::Verdict::kClean) {
    PrintErrorJsonAndStderr(v, err);
    return replayfold::ReplayExitCode(v);
  }
  v = replayfold::WriteTlaExportDirectory(artifacts, Utf8ToPath(*out_dir_arg), force, err);
  if (v != replayfold::Verdict::kClean) {
    PrintErrorJsonAndStderr(v, err);
    return replayfold::ReplayExitCode(v);
  }
  std::cout << "{\"command\":\"export-tla\",\"verdict\":\"clean\",\"exit_code\":0,"
            << "\"events\":\"" << replayfold::Uint64ToDecimal(events.size())
            << "\",\"trace_merkle_root\":\"" << replayfold::DigestToHex(artifacts.trace_merkle_root)
            << "\",\"out_dir\":\"" << replayfold::JsonEscapeString(*out_dir_arg) << "\"}\n";
  return 0;
}

int HandleExportSmt(const std::vector<std::string_view>& args) {
  std::optional<std::string_view> trace_arg;
  std::optional<std::string_view> spec_arg;
  std::optional<std::string_view> out_arg;
  bool force = false;

  for (std::size_t i = 0U; i < args.size(); ++i) {
    std::string parse_err;
    if (MatchFlagValue(args, i, "--spec", spec_arg, parse_err) ||
        MatchFlagValue(args, i, "--out", out_arg, parse_err)) {
      if (!parse_err.empty()) {
        PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                                {"cli_error", parse_err, 0U, 0U, 0U});
        return 2;
      }
      continue;
    }
    const std::string_view arg = args[i];
    if (arg == "--force") {
      force = true;
    } else if (!arg.empty() && arg[0] == '-') {
      PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                              {"cli_error", "unknown argument: " + std::string(arg), 0U, 0U, 0U});
      return 2;
    } else if (!trace_arg.has_value()) {
      trace_arg = arg;
    } else {
      PrintErrorJsonAndStderr(
          replayfold::Verdict::kMalformedInput,
          {"cli_error", "unexpected positional argument: " + std::string(arg), 0U, 0U, 0U});
      return 2;
    }
  }
  if (!trace_arg.has_value() || !spec_arg.has_value() || !out_arg.has_value()) {
    PrintErrorJsonAndStderr(
        replayfold::Verdict::kMalformedInput,
        {"cli_error",
         "export-smt requires <trace.rftb|trace.rftf> --spec <spec.json> --out <path.smt2>", 0U, 0U,
         0U});
    return 2;
  }

  replayfold::Diagnostic err;
  replayfold::MonitorSpec spec;
  replayfold::Verdict v =
      LoadMonitorSpecFile(Utf8ToPath(*spec_arg), replayfold::MonitorLimits{}, spec, err);
  if (v != replayfold::Verdict::kClean) {
    PrintErrorJsonAndStderr(v, err);
    return replayfold::ReplayExitCode(v);
  }
  std::vector<replayfold::CpgEvent> events;
  replayfold::RfbdTraceFormat fmt = replayfold::RfbdTraceFormat::kRftb;
  std::vector<std::uint8_t> raw;
  std::uint64_t trace_id = 0ULL;
  v = LoadCpgEventsAutoDetect(Utf8ToPath(*trace_arg), replayfold::FoldLimits{}, events, fmt, raw,
                              trace_id, err);
  if (v != replayfold::Verdict::kClean) {
    PrintErrorJsonAndStderr(v, err);
    return replayfold::ReplayExitCode(v);
  }
  replayfold::SmtExportArtifact smt;
  v = replayfold::ExportSmtLib2(events, spec, smt, err);
  if (v != replayfold::Verdict::kClean) {
    PrintErrorJsonAndStderr(v, err);
    return replayfold::ReplayExitCode(v);
  }
  v = replayfold::WriteProofBundleFile(
      Utf8ToPath(*out_arg),
      std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(smt.smt2_script.data()),
                                    smt.smt2_script.size()),
      force, err);
  if (v != replayfold::Verdict::kClean) {
    PrintErrorJsonAndStderr(v, err);
    return replayfold::ReplayExitCode(v);
  }
  std::cout << "{\"command\":\"export-smt\",\"verdict\":\"clean\",\"exit_code\":0,"
            << "\"events\":\"" << replayfold::Uint64ToDecimal(smt.event_count)
            << "\",\"causal_edges\":\"" << replayfold::Uint64ToDecimal(smt.causal_edge_count)
            << "\",\"gaps\":\"" << replayfold::Uint64ToDecimal(smt.gap_count)
            << "\",\"trace_merkle_root\":\"" << replayfold::DigestToHex(smt.trace_merkle_root)
            << "\",\"spec_hash\":\"" << replayfold::DigestToHex(smt.spec_hash) << "\",\"out\":\""
            << replayfold::JsonEscapeString(*out_arg) << "\"}\n";
  return 0;
}

int HandleBundleCreate(const std::vector<std::string_view>& args) {
  std::optional<std::string_view> trace_arg;
  std::optional<std::string_view> spec_arg;
  std::optional<std::string_view> out_arg;
  std::optional<std::string_view> orig_root_arg;
  bool include_tla = false;
  bool include_smt = false;
  bool minimized = false;
  bool enforce_causal = false;
  bool force = false;

  for (std::size_t i = 0U; i < args.size(); ++i) {
    std::string parse_err;
    if (MatchFlagValue(args, i, "--spec", spec_arg, parse_err) ||
        MatchFlagValue(args, i, "--out", out_arg, parse_err) ||
        MatchFlagValue(args, i, "--original-root", orig_root_arg, parse_err)) {
      if (!parse_err.empty()) {
        PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                                {"cli_error", parse_err, 0U, 0U, 0U});
        return 2;
      }
      continue;
    }
    const std::string_view arg = args[i];
    if (arg == "--include-tla") {
      include_tla = true;
    } else if (arg == "--include-smt") {
      include_smt = true;
    } else if (arg == "--minimized") {
      minimized = true;
    } else if (arg == "--enforce-causal-order") {
      enforce_causal = true;
    } else if (arg == "--force") {
      force = true;
    } else if (!arg.empty() && arg[0] == '-') {
      PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                              {"cli_error", "unknown argument: " + std::string(arg), 0U, 0U, 0U});
      return 2;
    } else if (!trace_arg.has_value()) {
      trace_arg = arg;
    } else {
      PrintErrorJsonAndStderr(
          replayfold::Verdict::kMalformedInput,
          {"cli_error", "unexpected positional argument: " + std::string(arg), 0U, 0U, 0U});
      return 2;
    }
  }
  if (!trace_arg.has_value() || !spec_arg.has_value() || !out_arg.has_value()) {
    PrintErrorJsonAndStderr(
        replayfold::Verdict::kMalformedInput,
        {"cli_error",
         "bundle-create requires <trace.rftb|trace.rftf> --spec <spec.json> --out <path.rfbundle>",
         0U, 0U, 0U});
    return 2;
  }

  replayfold::Diagnostic err;
  replayfold::ProofBundleCreateOptions opts;
  opts.include_tla = include_tla;
  opts.include_smt = include_smt;
  opts.minimized = minimized;
  opts.monitor_options.enforce_causal_order = enforce_causal;
  if (orig_root_arg.has_value()) {
    replayfold::Digest256 d{};
    if (!replayfold::HexToDigest(*orig_root_arg, d)) {
      PrintErrorJsonAndStderr(
          replayfold::Verdict::kMalformedInput,
          {"invalid_root_hex", "--original-root must be 64 hex chars", 0U, 0U, 0U});
      return 2;
    }
    opts.original_merkle_root = d;
  }

  replayfold::Verdict v =
      LoadMonitorSpecFile(Utf8ToPath(*spec_arg), opts.limits.monitor_limits, opts.spec, err);
  if (v != replayfold::Verdict::kClean) {
    PrintErrorJsonAndStderr(v, err);
    return replayfold::ReplayExitCode(v);
  }
  std::vector<replayfold::CpgEvent> events_ignored;
  std::vector<std::uint8_t> raw_trace;
  v = LoadCpgEventsAutoDetect(Utf8ToPath(*trace_arg), opts.limits.fold_limits, events_ignored,
                              opts.trace_format, raw_trace, opts.trace_id, err);
  if (v != replayfold::Verdict::kClean) {
    PrintErrorJsonAndStderr(v, err);
    return replayfold::ReplayExitCode(v);
  }
  opts.trace_bytes = raw_trace;

  std::vector<std::uint8_t> bundle_bytes;
  replayfold::ProofBundleSummary sum;
  v = replayfold::CreateProofBundleBytes(opts, bundle_bytes, sum, err);
  if (v != replayfold::Verdict::kClean) {
    PrintErrorJsonAndStderr(v, err);
    return replayfold::ReplayExitCode(v);
  }
  v = replayfold::WriteProofBundleFile(Utf8ToPath(*out_arg), bundle_bytes, force, err);
  if (v != replayfold::Verdict::kClean) {
    PrintErrorJsonAndStderr(v, err);
    return replayfold::ReplayExitCode(v);
  }
  std::cout << "{\"command\":\"bundle-create\",\"verdict\":\"clean\",\"exit_code\":0,"
            << "\"monitor_status\":\"" << replayfold::ToString(sum.verdict)
            << "\",\"trace_merkle_root\":\"" << replayfold::DigestToHex(sum.trace_merkle_root)
            << "\",\"spec_hash\":\"" << replayfold::DigestToHex(sum.spec_hash)
            << "\",\"binding_hash\":\"" << replayfold::DigestToHex(sum.binding_hash)
            << "\",\"bundle_bytes\":\"" << replayfold::Uint64ToDecimal(bundle_bytes.size())
            << "\",\"out\":\"" << replayfold::JsonEscapeString(*out_arg) << "\"}\n";
  return 0;
}

int HandleBundleVerify(const std::vector<std::string_view>& args) {
  std::optional<std::string_view> bundle_arg;
  std::optional<std::string_view> exp_spec_arg;
  std::optional<std::string_view> exp_root_arg;
  bool recheck_monitor = true;
  bool require_causal_order = false;

  for (std::size_t i = 0U; i < args.size(); ++i) {
    std::string parse_err;
    if (MatchFlagValue(args, i, "--expected-spec-hash", exp_spec_arg, parse_err) ||
        MatchFlagValue(args, i, "--expected-root", exp_root_arg, parse_err)) {
      if (!parse_err.empty()) {
        PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                                {"cli_error", parse_err, 0U, 0U, 0U});
        return 2;
      }
      continue;
    }
    const std::string_view arg = args[i];
    if (arg == "--no-recheck-monitor") {
      recheck_monitor = false;
    } else if (arg == "--require-causal-order") {
      require_causal_order = true;
    } else if (!arg.empty() && arg[0] == '-') {
      PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                              {"cli_error", "unknown argument: " + std::string(arg), 0U, 0U, 0U});
      return 2;
    } else if (!bundle_arg.has_value()) {
      bundle_arg = arg;
    } else {
      PrintErrorJsonAndStderr(
          replayfold::Verdict::kMalformedInput,
          {"cli_error", "unexpected positional argument: " + std::string(arg), 0U, 0U, 0U});
      return 2;
    }
  }
  if (!bundle_arg.has_value()) {
    PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                            {"cli_error", "bundle-verify requires <path.rfbundle>", 0U, 0U, 0U});
    return 2;
  }

  replayfold::ProofBundleVerifyOptions opts;
  opts.recheck_monitor = recheck_monitor;
  opts.require_causal_order_checked = require_causal_order;
  if (exp_spec_arg.has_value()) {
    replayfold::Digest256 d{};
    if (!replayfold::HexToDigest(*exp_spec_arg, d)) {
      PrintErrorJsonAndStderr(
          replayfold::Verdict::kMalformedInput,
          {"invalid_spec_hash_hex", "--expected-spec-hash must be 64 hex chars", 0U, 0U, 0U});
      return 2;
    }
    opts.expected_spec_hash = d;
  }
  if (exp_root_arg.has_value()) {
    replayfold::Digest256 d{};
    if (!replayfold::HexToDigest(*exp_root_arg, d)) {
      PrintErrorJsonAndStderr(
          replayfold::Verdict::kMalformedInput,
          {"invalid_root_hex", "--expected-root must be 64 hex chars", 0U, 0U, 0U});
      return 2;
    }
    opts.expected_trace_root = d;
  }

  replayfold::ProofBundleSummary sum;
  replayfold::Diagnostic err;
  const replayfold::Verdict v =
      replayfold::ReadAndVerifyProofBundleFile(Utf8ToPath(*bundle_arg), opts, sum, err);
  if (v != replayfold::Verdict::kClean) {
    PrintErrorJsonAndStderr(v, err);
    return replayfold::ReplayExitCode(v);
  }
  std::cout << "{\"command\":\"bundle-verify\",\"verdict\":\"clean\",\"exit_code\":0,"
            << "\"trace_format\":\""
            << (sum.trace_format == replayfold::RfbdTraceFormat::kRftb ? "rftb" : "rftf")
            << "\",\"trace_id\":\"" << replayfold::Uint64ToDecimal(sum.trace_id)
            << "\",\"monitor_status\":\"" << replayfold::ToString(sum.verdict)
            << "\",\"monitor_rechecked\":" << (sum.monitor_rechecked ? "true" : "false")
            << ",\"causal_order_checked\":" << (sum.causal_order_checked ? "true" : "false")
            << ",\"trace_event_count\":\"" << replayfold::Uint64ToDecimal(sum.trace_event_count)
            << "\",\"trace_merkle_root\":\"" << replayfold::DigestToHex(sum.trace_merkle_root)
            << "\",\"spec_id\":\"" << replayfold::JsonEscapeString(sum.spec_id)
            << "\",\"spec_hash\":\"" << replayfold::DigestToHex(sum.spec_hash)
            << "\",\"binding_hash\":\"" << replayfold::DigestToHex(sum.binding_hash)
            << "\",\"original_merkle_root\":\""
            << replayfold::JsonEscapeString(sum.original_merkle_root_hex)
            << "\",\"saw_gap\":" << (sum.saw_gap ? "true" : "false")
            << ",\"saw_truncation\":" << (sum.saw_truncation ? "true" : "false")
            << ",\"minimized\":" << (sum.minimized ? "true" : "false")
            << ",\"has_tla\":" << (sum.has_tla ? "true" : "false")
            << ",\"has_smt\":" << (sum.has_smt ? "true" : "false")
            << ",\"first_violating_rule_id\":\""
            << replayfold::JsonEscapeString(sum.first_violating_rule_id)
            << "\",\"first_violating_event_id\":\""
            << replayfold::Uint64ToDecimal(sum.first_violating_event_id) << "\"}\n";
  return 0;
}

int HandleStitch(const std::vector<std::string_view>& args) {
  std::vector<std::string_view> inputs;
  std::optional<std::string_view> out_arg;
  std::optional<std::string_view> report_arg;
  bool strict_no_gaps = false;
  bool force = false;
  for (std::size_t i = 0U; i < args.size(); ++i) {
    std::string err_msg;
    if (args[i] == "--strict-no-gaps") {
      strict_no_gaps = true;
    } else if (args[i] == "--force") {
      force = true;
    } else if (MatchFlagValue(args, i, "--out", out_arg, err_msg)) {
      if (!err_msg.empty()) {
        PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                                {"invalid_args", err_msg, 0U, 0U, 0U});
        return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
      }
    } else if (MatchFlagValue(args, i, "--report", report_arg, err_msg)) {
      if (!err_msg.empty()) {
        PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                                {"invalid_args", err_msg, 0U, 0U, 0U});
        return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
      }
    } else if (!args[i].empty() && args[i][0] == '-') {
      PrintErrorJsonAndStderr(
          replayfold::Verdict::kMalformedInput,
          {"invalid_args", "unknown option: " + std::string(args[i]), 0U, 0U, 0U});
      return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
    } else {
      inputs.push_back(args[i]);
    }
  }
  if (inputs.empty() || !out_arg.has_value()) {
    PrintErrorJsonAndStderr(
        replayfold::Verdict::kMalformedInput,
        {"invalid_args", "stitch requires <node.rftb>... and --out <path>", 0U, 0U, 0U});
    return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
  }
  std::vector<replayfold::NodeTraceInput> nodes;
  nodes.reserve(inputs.size());
  replayfold::CpgLimits lim;
  for (std::string_view p : inputs) {
    replayfold::NodeTraceInput node;
    replayfold::Diagnostic err;
    const replayfold::Verdict lv = replayfold::LoadNodeTraceFile(Utf8ToPath(p), node, lim, err);
    if (lv != replayfold::Verdict::kClean) {
      PrintErrorJsonAndStderr(lv, err);
      return replayfold::ReplayExitCode(lv);
    }
    nodes.push_back(std::move(node));
  }
  replayfold::StitchOptions sopts;
  sopts.strict_no_gaps = strict_no_gaps;
  const replayfold::StitchResult res = replayfold::StitchDistributedTraces(nodes, sopts);
  if (res.verdict != replayfold::Verdict::kClean) {
    PrintErrorJsonAndStderr(res.verdict, res.error);
    return replayfold::ReplayExitCode(res.verdict);
  }
  replayfold::Diagnostic werr;
  const replayfold::Verdict wv =
      replayfold::WriteStitchedRftbFile(Utf8ToPath(*out_arg), res, force, werr);
  if (wv != replayfold::Verdict::kClean) {
    PrintErrorJsonAndStderr(wv, werr);
    return replayfold::ReplayExitCode(wv);
  }
  const std::string json = replayfold::SerializeStitchSummaryJson(res) + "\n";
  if (report_arg.has_value()) {
    const replayfold::Verdict rv =
        replayfold::WriteFileAtomic(Utf8ToPath(*report_arg), json, force, werr);
    if (rv != replayfold::Verdict::kClean) {
      PrintErrorJsonAndStderr(rv, werr);
      return replayfold::ReplayExitCode(rv);
    }
  }
  std::cout << json;
  return 0;
}

int HandleReplayService(const std::vector<std::string_view>& args) {
  std::optional<std::string_view> trace_arg;
  std::optional<std::string_view> spec_arg;
  for (std::size_t i = 0U; i < args.size(); ++i) {
    std::string err_msg;
    if (MatchFlagValue(args, i, "--spec", spec_arg, err_msg)) {
      if (!err_msg.empty()) {
        PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                                {"invalid_args", err_msg, 0U, 0U, 0U});
        return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
      }
    } else if (!args[i].empty() && args[i][0] == '-') {
      PrintErrorJsonAndStderr(
          replayfold::Verdict::kMalformedInput,
          {"invalid_args", "unknown option: " + std::string(args[i]), 0U, 0U, 0U});
      return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
    } else if (!trace_arg.has_value()) {
      trace_arg = args[i];
    } else {
      PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                              {"invalid_args", "unexpected extra positional argument", 0U, 0U, 0U});
      return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
    }
  }
  if (!trace_arg.has_value()) {
    PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                            {"invalid_args", "replay-service requires <service.rftb>", 0U, 0U, 0U});
    return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
  }
  replayfold::IsolatedServiceReplayer replayer;
  replayfold::Diagnostic err;
  const replayfold::Verdict v =
      replayfold::IsolatedServiceReplayer::LoadFromFile(Utf8ToPath(*trace_arg), replayer, err);
  if (v != replayfold::Verdict::kClean) {
    PrintErrorJsonAndStderr(v, err);
    return replayfold::ReplayExitCode(v);
  }
  int exit_code = 0;
  std::optional<replayfold::MonitorReport> monitor_rep;
  if (spec_arg.has_value()) {
    std::vector<std::uint8_t> spec_bytes;
    const replayfold::Verdict srv =
        replayfold::ReadRegularFileSafe(Utf8ToPath(*spec_arg), 1024U * 1024U, spec_bytes, err);
    if (srv != replayfold::Verdict::kClean) {
      PrintErrorJsonAndStderr(srv, err);
      return replayfold::ReplayExitCode(srv);
    }
    replayfold::MonitorSpec spec;
    const replayfold::Verdict spv = replayfold::ParseMonitorSpecAuto(
        std::string_view(reinterpret_cast<const char*>(spec_bytes.data()), spec_bytes.size()),
        *spec_arg, spec, err);
    if (spv != replayfold::Verdict::kClean) {
      PrintErrorJsonAndStderr(spv, err);
      return replayfold::ReplayExitCode(spv);
    }
    replayfold::CpgStreamReader reader;
    const replayfold::Verdict ov = reader.OpenFile(Utf8ToPath(*trace_arg), {}, false, &err);
    if (ov != replayfold::Verdict::kClean) {
      PrintErrorJsonAndStderr(ov, err);
      return replayfold::ReplayExitCode(ov);
    }
    replayfold::MonitorReport rep;
    const replayfold::Verdict mv =
        replayfold::CheckCpgReaderWithMonitor(reader, spec, {}, rep, err);
    if (mv != replayfold::Verdict::kClean) {
      PrintErrorJsonAndStderr(mv, err);
      return replayfold::ReplayExitCode(mv);
    }
    exit_code = replayfold::MonitorExitCode(rep.status);
    monitor_rep = std::move(rep);
  }
  std::cout << "{\"command\":\"replay-service\",\"node_id\":\""
            << replayfold::Uint64ToDecimal(replayer.NodeId()) << "\",\"service\":\""
            << replayfold::JsonEscapeString(replayer.ServiceName())
            << "\",\"inbound_messages\":" << replayer.MessageCount()
            << ",\"saw_gaps\":" << (replayer.SawGaps() ? "true" : "false")
            << ",\"trace_merkle_root\":\"" << replayfold::DigestToHex(replayer.TraceMerkleRoot())
            << "\"";
  if (monitor_rep.has_value()) {
    std::cout << ",\"monitor_status\":\"" << replayfold::ToString(monitor_rep->status)
              << "\",\"first_violating_rule_id\":\""
              << replayfold::JsonEscapeString(monitor_rep->first_violating_rule_id)
              << "\",\"first_violating_event_id\":\""
              << replayfold::Uint64ToDecimal(monitor_rep->first_violating_event_id) << "\"";
  }
  std::cout << "}\n";
  return exit_code;
}

int HandleTrigger(const std::vector<std::string_view>& args) {
  std::optional<std::string_view> ring_arg;
  std::optional<std::string_view> reason_arg;
  for (std::size_t i = 0U; i < args.size(); ++i) {
    std::string parse_err;
    if (MatchFlagValue(args, i, "--ring", ring_arg, parse_err) ||
        MatchFlagValue(args, i, "--reason", reason_arg, parse_err)) {
      if (!parse_err.empty()) {
        PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                                {"cli_error", parse_err, 0U, 0U, 0U});
        return 2;
      }
      continue;
    }
    PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                            {"cli_error", "unknown argument: " + std::string(args[i]), 0U, 0U, 0U});
    return 2;
  }
  if (!ring_arg.has_value() || !replayfold::ShmRing::IsValidName(*ring_arg)) {
    PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                            {"invalid_ring", "trigger requires valid --ring <name>", 0U, 0U, 0U});
    return 2;
  }
  std::uint32_t reason = static_cast<std::uint32_t>(replayfold::ShmTriggerReason::kOperator);
  if (reason_arg.has_value()) {
    const auto parsed = replayfold::ParseUint64Canonical(*reason_arg);
    if (!parsed.has_value() || *parsed < 1ULL || *parsed > 4ULL) {
      PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                              {"invalid_reason", "--reason must be in [1, 4]", 0U, 0U, 0U});
      return 2;
    }
    reason = static_cast<std::uint32_t>(*parsed);
  }
  std::unique_ptr<replayfold::ShmRing> ring;
  replayfold::Diagnostic err;
  const replayfold::Verdict v = replayfold::ShmRing::Open(*ring_arg, ring, err);
  if (v != replayfold::Verdict::kClean) {
    PrintErrorJsonAndStderr(v, err);
    return replayfold::ReplayExitCode(v);
  }
  ring->RequestDumpTrigger(reason);
  const replayfold::ShmTriggerSignal sig = ring->PollDumpTrigger();
  std::cout << "{\"command\":\"trigger\",\"verdict\":\"clean\",\"exit_code\":0,\"ring\":\""
            << replayfold::JsonEscapeString(*ring_arg) << "\",\"reason_code\":" << reason
            << ",\"reason\":\""
            << replayfold::TriggerReasonToString(static_cast<replayfold::ShmTriggerReason>(reason))
            << "\",\"trigger_epoch\":\"" << replayfold::Uint64ToDecimal(sig.epoch) << "\"}\n";
  return 0;
}

int HandleStep(const std::vector<std::string_view>& args) {
  std::optional<std::string_view> trace_arg;
  std::optional<std::string_view> idx_arg;
  std::optional<std::string_view> watch_arg;
  std::optional<std::string_view> stride_arg;
  for (std::size_t i = 0U; i < args.size(); ++i) {
    std::string parse_err;
    if (MatchFlagValue(args, i, "--index", idx_arg, parse_err) ||
        MatchFlagValue(args, i, "--watch", watch_arg, parse_err) ||
        MatchFlagValue(args, i, "--stride", stride_arg, parse_err)) {
      if (!parse_err.empty()) {
        PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                                {"cli_error", parse_err, 0U, 0U, 0U});
        return 2;
      }
      continue;
    }
    const std::string_view arg = args[i];
    if (!arg.empty() && arg[0] == '-') {
      PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                              {"cli_error", "unknown argument: " + std::string(arg), 0U, 0U, 0U});
      return 2;
    }
    if (!trace_arg.has_value()) {
      trace_arg = arg;
    } else {
      PrintErrorJsonAndStderr(
          replayfold::Verdict::kMalformedInput,
          {"cli_error", "unexpected positional argument: " + std::string(arg), 0U, 0U, 0U});
      return 2;
    }
  }
  if (!trace_arg.has_value()) {
    PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                            {"cli_error", "step requires <trace.rftb|trace.rftf>", 0U, 0U, 0U});
    return 2;
  }
  std::uint64_t step_idx = 0ULL;
  if (idx_arg.has_value()) {
    const auto p = replayfold::ParseUint64Canonical(*idx_arg);
    if (!p.has_value()) {
      PrintErrorJsonAndStderr(
          replayfold::Verdict::kMalformedInput,
          {"invalid_index", "--index must be a non-negative integer", 0U, 0U, 0U});
      return 2;
    }
    step_idx = *p;
  }
  std::size_t stride = 16U;
  if (stride_arg.has_value()) {
    const auto p = replayfold::ParseUint64Canonical(*stride_arg);
    if (!p.has_value() || *p == 0ULL || *p > 4096ULL) {
      PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                              {"invalid_stride", "--stride must be in [1, 4096]", 0U, 0U, 0U});
      return 2;
    }
    stride = static_cast<std::size_t>(*p);
  }
  std::vector<std::string> watch_keys;
  if (watch_arg.has_value() && !watch_arg->empty()) {
    std::size_t pos = 0U;
    while (pos <= watch_arg->size() && watch_keys.size() < 32U) {
      const std::size_t comma = watch_arg->find(',', pos);
      const std::string_view part = (comma == std::string_view::npos)
                                        ? watch_arg->substr(pos)
                                        : watch_arg->substr(pos, comma - pos);
      if (!part.empty()) {
        watch_keys.emplace_back(part);
      }
      if (comma == std::string_view::npos) {
        break;
      }
      pos = comma + 1U;
    }
  }
  std::vector<replayfold::CpgEvent> events;
  replayfold::RfbdTraceFormat fmt = replayfold::RfbdTraceFormat::kRftb;
  std::vector<std::uint8_t> raw;
  std::uint64_t tid = 0ULL;
  replayfold::Diagnostic err;
  replayfold::Verdict v = LoadCpgEventsAutoDetect(Utf8ToPath(*trace_arg), replayfold::FoldLimits{},
                                                  events, fmt, raw, tid, err);
  if (v != replayfold::Verdict::kClean) {
    PrintErrorJsonAndStderr(v, err);
    return replayfold::ReplayExitCode(v);
  }
  replayfold::TimeTravelStepResult res;
  v = replayfold::ComputeTimeTravelStep(events, step_idx, stride, watch_keys, res, err);
  if (v != replayfold::Verdict::kClean) {
    PrintErrorJsonAndStderr(v, err);
    return replayfold::ReplayExitCode(v);
  }
  std::cout << replayfold::TimeTravelStepToJson(res) << "\n";
  return 0;
}

int HandleCounterfactual(const std::vector<std::string_view>& args) {
  std::optional<std::string_view> trace_arg;
  std::optional<std::string_view> patches_arg;
  std::optional<std::string_view> spec_arg;
  std::optional<std::string_view> out_arg;
  bool force = false;
  for (std::size_t i = 0U; i < args.size(); ++i) {
    std::string parse_err;
    if (MatchFlagValue(args, i, "--patches", patches_arg, parse_err) ||
        MatchFlagValue(args, i, "--spec", spec_arg, parse_err) ||
        MatchFlagValue(args, i, "--out", out_arg, parse_err)) {
      if (!parse_err.empty()) {
        PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                                {"cli_error", parse_err, 0U, 0U, 0U});
        return 2;
      }
      continue;
    }
    const std::string_view arg = args[i];
    if (arg == "--force") {
      force = true;
    } else if (!arg.empty() && arg[0] == '-') {
      PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                              {"cli_error", "unknown argument: " + std::string(arg), 0U, 0U, 0U});
      return 2;
    } else if (!trace_arg.has_value()) {
      trace_arg = arg;
    } else {
      PrintErrorJsonAndStderr(
          replayfold::Verdict::kMalformedInput,
          {"cli_error", "unexpected positional argument: " + std::string(arg), 0U, 0U, 0U});
      return 2;
    }
  }
  if (!trace_arg.has_value() || !patches_arg.has_value()) {
    PrintErrorJsonAndStderr(
        replayfold::Verdict::kMalformedInput,
        {"cli_error", "counterfactual requires <trace> --patches <file.json>", 0U, 0U, 0U});
    return 2;
  }
  replayfold::Diagnostic err;
  std::vector<std::uint8_t> events_raw;
  std::vector<replayfold::CpgEvent> events;
  replayfold::RfbdTraceFormat fmt = replayfold::RfbdTraceFormat::kRftb;
  std::uint64_t tid = 0ULL;
  replayfold::Verdict v = LoadCpgEventsAutoDetect(Utf8ToPath(*trace_arg), replayfold::FoldLimits{},
                                                  events, fmt, events_raw, tid, err);
  if (v != replayfold::Verdict::kClean) {
    PrintErrorJsonAndStderr(v, err);
    return replayfold::ReplayExitCode(v);
  }
  std::vector<std::uint8_t> patch_bytes;
  v = ReadAllBinaryBytes(Utf8ToPath(*patches_arg), 1024ULL * 1024ULL, patch_bytes, err);
  if (v != replayfold::Verdict::kClean) {
    PrintErrorJsonAndStderr(v, err);
    return replayfold::ReplayExitCode(v);
  }
  std::vector<replayfold::CounterfactualPatch> patches;
  v = replayfold::ParseCounterfactualPatchesJson(
      std::string_view(reinterpret_cast<const char*>(patch_bytes.data()), patch_bytes.size()),
      patches, err);
  if (v != replayfold::Verdict::kClean) {
    PrintErrorJsonAndStderr(v, err);
    return replayfold::ReplayExitCode(v);
  }
  replayfold::MonitorSpec spec;
  const replayfold::MonitorSpec* spec_ptr = nullptr;
  if (spec_arg.has_value()) {
    v = LoadMonitorSpecFile(Utf8ToPath(*spec_arg), replayfold::MonitorLimits{}, spec, err);
    if (v != replayfold::Verdict::kClean) {
      PrintErrorJsonAndStderr(v, err);
      return replayfold::ReplayExitCode(v);
    }
    spec_ptr = &spec;
  }
  replayfold::CounterfactualComparison cmp;
  v = replayfold::RunCounterfactualComparison(events, patches, tid, spec_ptr, cmp, err);
  if (v != replayfold::Verdict::kClean) {
    PrintErrorJsonAndStderr(v, err);
    return replayfold::ReplayExitCode(v);
  }
  if (out_arg.has_value()) {
    replayfold::CpgWriterOptions wopts;
    wopts.header.trace_id = tid;
    wopts.header.created_unix_ns = 0ULL;
    wopts.force_overwrite = force;
    wopts.write_index = true;
    replayfold::CpgStreamWriter writer;
    v = writer.OpenFile(Utf8ToPath(*out_arg), wopts, err);
    if (v == replayfold::Verdict::kClean) {
      for (const auto& ev : cmp.counterfactual_trace) {
        v = writer.WriteEvent(ev, err);
        if (v != replayfold::Verdict::kClean) {
          break;
        }
      }
    }
    if (v == replayfold::Verdict::kClean) {
      v = writer.Finalize(true, err);
    }
    if (v != replayfold::Verdict::kClean) {
      PrintErrorJsonAndStderr(v, err);
      return replayfold::ReplayExitCode(v);
    }
  }
  std::cout << replayfold::CounterfactualComparisonToJson(cmp) << "\n";
  return 0;
}

int HandlePlugin(const std::vector<std::string_view>& args, const std::string& exe_path_str) {
  if (args.empty()) {
    PrintErrorJsonAndStderr(
        replayfold::Verdict::kMalformedInput,
        {"invalid_args", "plugin requires subcommand: list|inspect|validate|run", 0U, 0U, 0U});
    return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
  }

  const std::string_view sub = args[0];
  std::vector<std::filesystem::path> plugin_dirs;
  std::optional<std::string_view> config_arg;
  std::optional<std::string_view> args_json_arg;
  std::optional<std::string_view> args_file_arg;
  std::optional<std::string_view> timeout_arg;
  std::vector<std::pair<std::string, std::string>> kv_args;
  std::vector<std::string_view> pos_args;
  bool as_json = false;
  bool allow_exec = false;
  bool end_of_opts = false;

  for (std::size_t i = 1U; i < args.size(); ++i) {
    std::string err_msg;
    std::optional<std::string_view> val;
    if (!end_of_opts && args[i] == "--") {
      end_of_opts = true;
      continue;
    }
    if (end_of_opts) {
      pos_args.push_back(args[i]);
      continue;
    }
    if (args[i] == "--json") {
      as_json = true;
    } else if (args[i] == "--allow-exec") {
      allow_exec = true;
    } else if (MatchFlagValue(args, i, "--plugin-dir", val, err_msg)) {
      if (!err_msg.empty()) {
        PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                                {"invalid_args", err_msg, 0U, 0U, 0U});
        return 2;
      }
      plugin_dirs.push_back(Utf8ToPath(*val));
    } else if (MatchFlagValue(args, i, "--config", config_arg, err_msg) ||
               MatchFlagValue(args, i, "--args-json", args_json_arg, err_msg) ||
               MatchFlagValue(args, i, "--args-file", args_file_arg, err_msg) ||
               MatchFlagValue(args, i, "--timeout-ms", timeout_arg, err_msg)) {
      if (!err_msg.empty()) {
        PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                                {"invalid_args", err_msg, 0U, 0U, 0U});
        return 2;
      }
    } else if (MatchFlagValue(args, i, "--arg", val, err_msg)) {
      if (!err_msg.empty()) {
        PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                                {"invalid_args", err_msg, 0U, 0U, 0U});
        return 2;
      }
      const std::size_t eq = val->find('=');
      if (eq == std::string_view::npos || eq == 0U) {
        PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                                {"invalid_args", "--arg expects key=value", 0U, 0U, 0U});
        return 2;
      }
      kv_args.emplace_back(std::string(val->substr(0U, eq)), std::string(val->substr(eq + 1U)));
    } else if (!args[i].empty() && args[i][0] == '-') {
      PrintErrorJsonAndStderr(
          replayfold::Verdict::kMalformedInput,
          {"invalid_args", "unknown option: " + std::string(args[i]), 0U, 0U, 0U});
      return 2;
    } else {
      pos_args.push_back(args[i]);
    }
  }

  const bool has_run_only_flags = allow_exec || args_json_arg.has_value() ||
                                  args_file_arg.has_value() || timeout_arg.has_value() ||
                                  !kv_args.empty();
  if (sub != "run" && has_run_only_flags) {
    PrintErrorJsonAndStderr(
        replayfold::Verdict::kMalformedInput,
        {"invalid_args", "execution flags are valid only with 'plugin run'", 0U, 0U, 0U});
    return 2;
  }

  if (sub == "validate") {
    if (config_arg.has_value() || !plugin_dirs.empty()) {
      PrintErrorJsonAndStderr(
          replayfold::Verdict::kMalformedInput,
          {"invalid_args", "--config and --plugin-dir are not valid with 'plugin validate'", 0U, 0U,
           0U});
      return 2;
    }
    if (pos_args.size() != 1U) {
      PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                              {"invalid_args", "plugin validate requires <path>", 0U, 0U, 0U});
      return 2;
    }
    replayfold::PluginManifest manifest;
    replayfold::Diagnostic err;
    const replayfold::Verdict v =
        replayfold::ValidatePluginDirectory(Utf8ToPath(pos_args[0]), manifest, err);
    if (v != replayfold::Verdict::kClean) {
      PrintErrorJsonAndStderr(v, err);
      return replayfold::ReplayExitCode(v);
    }
    replayfold::LoadedPluginRecord rec;
    rec.manifest = std::move(manifest);
    rec.enabled = true;
    rec.effective_capability_mask = rec.manifest.capability_mask;
    if (as_json) {
      std::cout << "{\"command\":\"plugin-validate\",\"valid\":true,\"plugin\":"
                << replayfold::SerializePluginRecordJson(rec) << "}\n";
    } else {
      std::cout << "VALID plugin: " << rec.manifest.id << " v" << rec.manifest.version << " ("
                << replayfold::ToString(rec.manifest.runtime) << ")\n";
    }
    return 0;
  }

  // Validate subcommand and positional arity BEFORE touching config files or plugin directories.
  if (sub == "list") {
    if (!pos_args.empty()) {
      PrintErrorJsonAndStderr(
          replayfold::Verdict::kMalformedInput,
          {"invalid_args", "plugin list takes no positional arguments", 0U, 0U, 0U});
      return 2;
    }
  } else if (sub == "inspect") {
    if (pos_args.size() != 1U) {
      PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                              {"invalid_args", "plugin inspect requires <id>", 0U, 0U, 0U});
      return 2;
    }
  } else if (sub == "run") {
    if (pos_args.size() != 2U) {
      PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                              {"invalid_args", "plugin run requires <id> <command>", 0U, 0U, 0U});
      return 2;
    }
  } else {
    PrintErrorJsonAndStderr(
        replayfold::Verdict::kMalformedInput,
        {"invalid_args", "unknown plugin subcommand: " + std::string(sub), 0U, 0U, 0U});
    return 2;
  }

  if (plugin_dirs.empty()) {
    plugin_dirs = replayfold::DefaultPluginSearchDirs(Utf8ToPath(exe_path_str));
  }
  replayfold::PluginConfig cfg;
  if (config_arg.has_value()) {
    replayfold::Diagnostic cfg_err;
    const replayfold::Verdict cv =
        replayfold::LoadPluginConfigFile(Utf8ToPath(*config_arg), cfg, cfg_err);
    if (cv != replayfold::Verdict::kClean) {
      PrintErrorJsonAndStderr(cv, cfg_err);
      return replayfold::ReplayExitCode(cv);
    }
  }
  const replayfold::PluginDiscoveryResult disc = replayfold::DiscoverPlugins(plugin_dirs, cfg);

  if (sub == "list") {
    if (as_json) {
      std::cout << "{\"command\":\"plugin-list\","
                << replayfold::SerializePluginListJson(disc).substr(1U) << "\n";
    } else {
      std::cout << "Discovered " << disc.plugins.size() << " plugin(s):\n";
      for (const auto& p : disc.plugins) {
        std::cout << "  - " << p.manifest.id << " v" << p.manifest.version << " ["
                  << replayfold::ToString(p.manifest.runtime) << "] "
                  << (p.enabled ? "enabled" : ("disabled:" + p.disabled_reason)) << "\n";
        for (const auto& m : p.manifest.menus) {
          std::cout << "      menu: " << m.path << " -> " << m.command << " (" << m.context
                    << ")\n";
        }
        for (const auto& pn : p.manifest.panels) {
          std::cout << "      panel: " << pn.title << " [" << pn.view_type << ", "
                    << pn.default_region << "]\n";
        }
      }
      for (const auto& e : disc.errors) {
        PrintDiagnosticStderr(e);
      }
    }
    return 0;
  }

  if (sub == "inspect") {
    for (const auto& p : disc.plugins) {
      if (p.manifest.id == pos_args[0]) {
        if (as_json) {
          std::cout << "{\"command\":\"plugin-inspect\",\"plugin\":"
                    << replayfold::SerializePluginRecordJson(p) << "}\n";
        } else {
          std::cout << p.manifest.id << " (" << p.manifest.name << ") v" << p.manifest.version
                    << "\n  runtime: " << replayfold::ToString(p.manifest.runtime)
                    << "\n  enabled: " << (p.enabled ? "true" : "false")
                    << "\n  entrypoint: " << p.manifest.entrypoint << "\n";
        }
        return 0;
      }
    }
    PrintErrorJsonAndStderr(
        replayfold::Verdict::kMalformedInput,
        {"plugin_not_found", "plugin not found: " + std::string(pos_args[0]), 0U, 0U, 0U});
    return 2;
  }

  if (sub == "run") {
    const replayfold::LoadedPluginRecord* target = nullptr;
    for (const auto& p : disc.plugins) {
      if (p.manifest.id == pos_args[0]) {
        target = &p;
        break;
      }
    }
    if (target == nullptr) {
      PrintErrorJsonAndStderr(
          replayfold::Verdict::kMalformedInput,
          {"plugin_not_found", "plugin not found: " + std::string(pos_args[0]), 0U, 0U, 0U});
      return 2;
    }
    std::string final_args_json = "{}";
    const int arg_modes = (args_json_arg.has_value() ? 1 : 0) +
                          (args_file_arg.has_value() ? 1 : 0) + (!kv_args.empty() ? 1 : 0);
    if (arg_modes > 1) {
      PrintErrorJsonAndStderr(
          replayfold::Verdict::kMalformedInput,
          {"invalid_args", "pass only one of --args-json, --args-file, or --arg", 0U, 0U, 0U});
      return 2;
    }
    if (args_json_arg.has_value()) {
      final_args_json = std::string(*args_json_arg);
    } else if (args_file_arg.has_value()) {
      std::vector<std::uint8_t> raw;
      replayfold::Diagnostic rerr;
      const replayfold::Verdict rv =
          replayfold::ReadRegularFileSafe(Utf8ToPath(*args_file_arg), 256U * 1024U, raw, rerr);
      if (rv != replayfold::Verdict::kClean) {
        PrintErrorJsonAndStderr(rv, rerr);
        return replayfold::ReplayExitCode(rv);
      }
      final_args_json.assign(reinterpret_cast<const char*>(raw.data()), raw.size());
    } else if (!kv_args.empty()) {
      final_args_json = "{";
      for (std::size_t k = 0U; k < kv_args.size(); ++k) {
        if (k > 0U) {
          final_args_json.push_back(',');
        }
        final_args_json += "\"" + replayfold::JsonEscapeString(kv_args[k].first) + "\":\"" +
                           replayfold::JsonEscapeString(kv_args[k].second) + "\"";
      }
      final_args_json.push_back('}');
    }
    replayfold::PluginRunOptions ropts;
    ropts.allow_exec = allow_exec;
    if (timeout_arg.has_value()) {
      const auto t = replayfold::ParseUint64Canonical(*timeout_arg);
      if (!t.has_value() || *t < 50ULL || *t > replayfold::kMaxPluginTimeoutMs) {
        PrintErrorJsonAndStderr(
            replayfold::Verdict::kMalformedInput,
            {"invalid_timeout", "--timeout-ms must be in [50, 60000]", 0U, 0U, 0U});
        return 2;
      }
      ropts.timeout_ms = *t;
    }
    const replayfold::PluginRunResult rr =
        replayfold::RunPluginCommand(*target, pos_args[1], final_args_json, ropts);
    if (rr.verdict != replayfold::Verdict::kClean) {
      PrintErrorJsonAndStderr(rr.verdict, rr.error);
      return replayfold::ReplayExitCode(rr.verdict);
    }
    if (as_json) {
      std::cout << "{\"command\":\"plugin-run\",\"verdict\":\"clean\",\"exit_code\":0,\"plugin\":\""
                << replayfold::JsonEscapeString(target->manifest.id) << "\",\"command_id\":\""
                << replayfold::JsonEscapeString(pos_args[1]) << "\",\"result\":" << rr.output_json
                << "}\n";
    } else {
      std::cout << rr.output_json << "\n";
    }
    return 0;
  }

  PrintErrorJsonAndStderr(
      replayfold::Verdict::kMalformedInput,
      {"invalid_args", "unknown plugin subcommand: " + std::string(sub), 0U, 0U, 0U});
  return 2;
}

int HandleParseSpec(const std::vector<std::string_view>& args) {
  std::optional<std::string_view> spec_arg;
  for (const auto& arg : args) {
    if (!arg.empty() && arg[0] == '-') {
      PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                              {"cli_error", "unknown argument: " + std::string(arg), 0U, 0U, 0U});
      return 2;
    }
    if (!spec_arg.has_value()) {
      spec_arg = arg;
    } else {
      PrintErrorJsonAndStderr(
          replayfold::Verdict::kMalformedInput,
          {"cli_error", "unexpected positional argument: " + std::string(arg), 0U, 0U, 0U});
      return 2;
    }
  }
  if (!spec_arg.has_value()) {
    PrintErrorJsonAndStderr(
        replayfold::Verdict::kMalformedInput,
        {"cli_error", "parse-spec requires <spec.rfspec|spec.json>", 0U, 0U, 0U});
    return 2;
  }
  replayfold::Diagnostic err;
  std::vector<std::uint8_t> raw;
  replayfold::MonitorLimits limits;
  replayfold::Verdict v =
      ReadAllBinaryBytes(Utf8ToPath(*spec_arg), limits.max_spec_bytes, raw, err);
  if (v != replayfold::Verdict::kClean) {
    PrintErrorJsonAndStderr(v, err);
    return replayfold::ReplayExitCode(v);
  }
  replayfold::MonitorSpec spec;
  replayfold::RfSpecParseMetadata meta;
  v = replayfold::ParseMonitorSpecAuto(
      std::string_view(reinterpret_cast<const char*>(raw.data()), raw.size()), *spec_arg, spec, err,
      limits, &meta);
  if (v != replayfold::Verdict::kClean) {
    PrintErrorJsonAndStderr(v, err);
    return replayfold::ReplayExitCode(v);
  }
  const replayfold::Digest256 spec_hash = replayfold::ComputeMonitorSpecHash(spec);
  std::cout << replayfold::SerializeRfSpecSummaryJson(spec, spec_hash, &meta) << "\n";
  return 0;
}

int HandleExplore(const std::vector<std::string_view>& args) {
  std::optional<std::string_view> workload_arg;
  std::optional<std::string_view> seeds_arg;
  std::optional<std::string_view> depth_arg;
  std::optional<std::string_view> reorder_arg;
  std::optional<std::string_view> drop_arg;
  std::optional<std::string_view> dup_arg;
  std::optional<std::string_view> skew_arg;
  std::optional<std::string_view> ops_arg;
  std::optional<std::string_view> spec_arg;
  std::optional<std::string_view> out_dir_arg;
  bool stop_on_first = true;
  bool minimize = true;
  bool clean_control = false;
  bool force = false;

  for (std::size_t i = 0U; i < args.size(); ++i) {
    std::string pe;
    if (MatchFlagValue(args, i, "--workload", workload_arg, pe) ||
        MatchFlagValue(args, i, "--seeds", seeds_arg, pe) ||
        MatchFlagValue(args, i, "--depth", depth_arg, pe) ||
        MatchFlagValue(args, i, "--reorder-pct", reorder_arg, pe) ||
        MatchFlagValue(args, i, "--drop-pct", drop_arg, pe) ||
        MatchFlagValue(args, i, "--dup-pct", dup_arg, pe) ||
        MatchFlagValue(args, i, "--skew-pct", skew_arg, pe) ||
        MatchFlagValue(args, i, "--ops", ops_arg, pe) ||
        MatchFlagValue(args, i, "--spec", spec_arg, pe) ||
        MatchFlagValue(args, i, "--out-dir", out_dir_arg, pe)) {
      if (!pe.empty()) {
        PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                                {"cli_error", pe, 0U, 0U, 0U});
        return 2;
      }
      continue;
    }
    if (args[i] == "--all") {
      stop_on_first = false;
    } else if (args[i] == "--stop-on-first") {
      stop_on_first = true;
    } else if (args[i] == "--no-minimize") {
      minimize = false;
    } else if (args[i] == "--clean-control") {
      clean_control = true;
    } else if (args[i] == "--force") {
      force = true;
    } else {
      PrintErrorJsonAndStderr(
          replayfold::Verdict::kMalformedInput,
          {"cli_error", "unknown argument: " + std::string(args[i]), 0U, 0U, 0U});
      return 2;
    }
  }

  replayfold::ChaosExploreConfig cfg;
  cfg.stop_on_first = stop_on_first;
  cfg.minimize_failure = minimize;
  cfg.inject_bug = !clean_control;
  if (workload_arg.has_value()) {
    if (*workload_arg == "bounded_queue") {
      cfg.workload = replayfold::ExploreWorkload::kBoundedQueue;
    } else if (*workload_arg == "distributed_exchange") {
      cfg.workload = replayfold::ExploreWorkload::kDistributedExchange;
    } else {
      PrintErrorJsonAndStderr(
          replayfold::Verdict::kMalformedInput,
          {"cli_error", "workload must be bounded_queue or distributed_exchange", 0U, 0U, 0U});
      return 2;
    }
  }
  if (seeds_arg.has_value()) {
    const std::size_t dots = seeds_arg->find("..");
    if (dots == std::string_view::npos) {
      const auto s = replayfold::ParseUint64Canonical(*seeds_arg);
      if (!s.has_value()) {
        PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                                {"cli_error", "invalid --seeds value", 0U, 0U, 0U});
        return 2;
      }
      cfg.seed_start = *s;
      cfg.seed_end = *s;
    } else {
      const auto a = replayfold::ParseUint64Canonical(seeds_arg->substr(0U, dots));
      const auto b = replayfold::ParseUint64Canonical(seeds_arg->substr(dots + 2U));
      if (!a.has_value() || !b.has_value() || *b < *a) {
        PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                                {"cli_error", "--seeds expects <start..end>", 0U, 0U, 0U});
        return 2;
      }
      cfg.seed_start = *a;
      cfg.seed_end = *b;
    }
  }
  auto ParseU32Flag = [&](const std::optional<std::string_view>& opt, std::uint32_t max_val,
                          const char* name, std::uint32_t& dst) -> bool {
    if (!opt.has_value()) {
      return true;
    }
    const auto v = replayfold::ParseUint64Canonical(*opt);
    if (!v.has_value() || *v > max_val) {
      PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                              {"cli_error", std::string("invalid ") + name, 0U, 0U, 0U});
      return false;
    }
    dst = static_cast<std::uint32_t>(*v);
    return true;
  };
  if (!ParseU32Flag(depth_arg, 16U, "--depth", cfg.preemption_depth) ||
      !ParseU32Flag(reorder_arg, 100U, "--reorder-pct", cfg.reorder_pct) ||
      !ParseU32Flag(drop_arg, 100U, "--drop-pct", cfg.drop_pct) ||
      !ParseU32Flag(dup_arg, 100U, "--dup-pct", cfg.dup_pct) ||
      !ParseU32Flag(skew_arg, 100U, "--skew-pct", cfg.skew_pct)) {
    return 2;
  }
  if (ops_arg.has_value()) {
    const auto o = replayfold::ParseUint64Canonical(*ops_arg);
    if (!o.has_value() || *o == 0ULL || *o > 4096ULL) {
      PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                              {"cli_error", "--ops must be in [1..4096]", 0U, 0U, 0U});
      return 2;
    }
    cfg.ops_per_trial = static_cast<std::size_t>(*o);
  }

  replayfold::Diagnostic err;
  replayfold::MonitorSpec custom_spec;
  const replayfold::MonitorSpec* spec_ptr = nullptr;
  if (spec_arg.has_value()) {
    const replayfold::Verdict sv =
        LoadMonitorSpecFile(Utf8ToPath(*spec_arg), replayfold::MonitorLimits{}, custom_spec, err);
    if (sv != replayfold::Verdict::kClean) {
      PrintErrorJsonAndStderr(sv, err);
      return replayfold::ReplayExitCode(sv);
    }
    spec_ptr = &custom_spec;
  }

  replayfold::ChaosExploreReport rep;
  replayfold::Verdict v = replayfold::RunChaosExplore(cfg, spec_ptr, rep, err);
  if (v != replayfold::Verdict::kClean) {
    PrintErrorJsonAndStderr(v, err);
    return replayfold::ReplayExitCode(v);
  }

  std::string bundle_rel;
  if (out_dir_arg.has_value()) {
    const std::filesystem::path od = Utf8ToPath(*out_dir_arg);
    v = replayfold::EnsureRealDirectorySafe(od, err);
    if (v != replayfold::Verdict::kClean) {
      PrintErrorJsonAndStderr(v, err);
      return replayfold::ReplayExitCode(v);
    }
    auto WriteRftb = [&](const std::filesystem::path& p,
                         const std::vector<replayfold::CpgEvent>& evs) -> replayfold::Verdict {
      replayfold::CpgWriterOptions wopts;
      wopts.header.trace_id = rep.winning_seed == 0ULL ? 1ULL : rep.winning_seed;
      wopts.header.created_unix_ns = 0ULL;
      wopts.force_overwrite = force;
      wopts.write_index = true;
      replayfold::CpgStreamWriter w;
      replayfold::Verdict wv = w.OpenFile(p, wopts, err);
      if (wv != replayfold::Verdict::kClean) {
        return wv;
      }
      for (const auto& e : evs) {
        wv = w.WriteEvent(e, err);
        if (wv != replayfold::Verdict::kClean) {
          return wv;
        }
      }
      return w.Finalize(true, err);
    };
    if (rep.found_violation && !rep.winning_minimized_trace.empty()) {
      const std::filesystem::path orig_p = od / "winning_original.rftb";
      const std::filesystem::path min_p = od / "winning_minimized.rftb";
      const std::filesystem::path bun_p = od / "chaos_win.rfbundle";
      v = WriteRftb(orig_p, rep.winning_original_trace);
      if (v == replayfold::Verdict::kClean) {
        v = WriteRftb(min_p, rep.winning_minimized_trace);
      }
      if (v != replayfold::Verdict::kClean) {
        PrintErrorJsonAndStderr(v, err);
        return replayfold::ReplayExitCode(v);
      }
      std::vector<std::uint8_t> min_bytes;
      v = ReadAllBinaryBytes(min_p, 64ULL * 1024ULL * 1024ULL, min_bytes, err);
      if (v == replayfold::Verdict::kClean) {
        replayfold::ProofBundleCreateOptions bopts;
        bopts.trace_format = replayfold::RfbdTraceFormat::kRftb;
        bopts.trace_bytes = min_bytes;
        bopts.spec = rep.effective_spec;
        bopts.monitor_options.enforce_causal_order = false;
        bopts.trace_id = rep.winning_seed == 0ULL ? 1ULL : rep.winning_seed;
        bopts.include_tla = true;
        bopts.include_smt = true;
        bopts.minimized = (rep.minimized_failing_events < rep.original_failing_events);
        bopts.original_merkle_root = rep.original_merkle_root;
        std::vector<std::uint8_t> bun_bytes;
        replayfold::ProofBundleSummary bsum;
        v = replayfold::CreateProofBundleBytes(bopts, bun_bytes, bsum, err);
        if (v == replayfold::Verdict::kClean) {
          v = replayfold::WriteProofBundleFile(bun_p, bun_bytes, force, err);
        }
      }
      if (v != replayfold::Verdict::kClean) {
        PrintErrorJsonAndStderr(v, err);
        return replayfold::ReplayExitCode(v);
      }
      bundle_rel = "chaos_win.rfbundle";
    }
    const std::string rep_json = replayfold::SerializeChaosExploreJson(rep, bundle_rel) + "\n";
    v = replayfold::WriteBytesFileSafe(
        od / "explore_report.json",
        std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(rep_json.data()),
                                      rep_json.size()),
        force, err);
    if (v != replayfold::Verdict::kClean) {
      PrintErrorJsonAndStderr(v, err);
      return replayfold::ReplayExitCode(v);
    }
    std::cout << rep_json;
    return rep.found_violation ? 1 : 0;
  }

  std::cout << replayfold::SerializeChaosExploreJson(rep, bundle_rel) << "\n";
  return rep.found_violation ? 1 : 0;
}

int HandleProve(const std::vector<std::string_view>& args) {
  std::optional<std::string_view> bundle_arg;
  std::optional<std::string_view> solver_arg;
  std::optional<std::string_view> timeout_arg;
  for (std::size_t i = 0U; i < args.size(); ++i) {
    std::string pe;
    if (MatchFlagValue(args, i, "--bundle", bundle_arg, pe) ||
        MatchFlagValue(args, i, "--solver", solver_arg, pe) ||
        MatchFlagValue(args, i, "--timeout-ms", timeout_arg, pe)) {
      if (!pe.empty()) {
        PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                                {"cli_error", pe, 0U, 0U, 0U});
        return 2;
      }
      continue;
    }
    PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                            {"cli_error", "unknown argument: " + std::string(args[i]), 0U, 0U, 0U});
    return 2;
  }
  if (!bundle_arg.has_value()) {
    PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                            {"cli_error", "prove requires --bundle <path.rfbundle>", 0U, 0U, 0U});
    return 2;
  }
  replayfold::SolverProveOptions opts;
  if (solver_arg.has_value()) {
    if (*solver_arg == "auto") {
      opts.solver = replayfold::SolverKind::kAuto;
    } else if (*solver_arg == "z3") {
      opts.solver = replayfold::SolverKind::kZ3;
    } else if (*solver_arg == "cvc5") {
      opts.solver = replayfold::SolverKind::kCvc5;
    } else if (*solver_arg == "tlc") {
      opts.solver = replayfold::SolverKind::kTlc;
    } else {
      PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                              {"cli_error", "--solver must be auto|z3|cvc5|tlc", 0U, 0U, 0U});
      return 2;
    }
  }
  if (timeout_arg.has_value()) {
    const auto t = replayfold::ParseUint64Canonical(*timeout_arg);
    if (!t.has_value() || *t == 0ULL || *t > 120000ULL) {
      PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                              {"cli_error", "--timeout-ms must be in [1..120000]", 0U, 0U, 0U});
      return 2;
    }
    opts.timeout_ms = static_cast<std::uint32_t>(*t);
  }
  replayfold::SolverProveResult res;
  replayfold::Diagnostic err;
  const replayfold::Verdict v =
      replayfold::RunBundleSolverProve(Utf8ToPath(*bundle_arg), opts, res, err);
  if (v != replayfold::Verdict::kClean) {
    PrintErrorJsonAndStderr(v, err);
    return replayfold::ReplayExitCode(v);
  }
  std::cout << replayfold::SerializeSolverProveJson(res) << "\n";
  if (res.status == "COUNTEREXAMPLE_SAT") {
    return 1;
  }
  if (res.status == "ERROR" || res.status == "TIMEOUT") {
    return 2;
  }
  return 0;
}

int HandleExportTrace(const std::vector<std::string_view>& args) {
  std::optional<std::string_view> trace_arg;
  std::optional<std::string_view> fmt_arg;
  std::optional<std::string_view> out_arg;
  bool force = false;
  for (std::size_t i = 0U; i < args.size(); ++i) {
    std::string pe;
    if (MatchFlagValue(args, i, "--format", fmt_arg, pe) ||
        MatchFlagValue(args, i, "--out", out_arg, pe)) {
      if (!pe.empty()) {
        PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                                {"cli_error", pe, 0U, 0U, 0U});
        return 2;
      }
      continue;
    }
    if (args[i] == "--force") {
      force = true;
    } else if (!args[i].empty() && args[i][0] == '-') {
      PrintErrorJsonAndStderr(
          replayfold::Verdict::kMalformedInput,
          {"cli_error", "unknown argument: " + std::string(args[i]), 0U, 0U, 0U});
      return 2;
    } else if (!trace_arg.has_value()) {
      trace_arg = args[i];
    } else {
      PrintErrorJsonAndStderr(
          replayfold::Verdict::kMalformedInput,
          {"cli_error", "unexpected positional argument: " + std::string(args[i]), 0U, 0U, 0U});
      return 2;
    }
  }
  if (!trace_arg.has_value() || !fmt_arg.has_value() ||
      (*fmt_arg != "chrome-trace" && *fmt_arg != "otlp")) {
    PrintErrorJsonAndStderr(
        replayfold::Verdict::kMalformedInput,
        {"cli_error", "export-trace requires <trace> --format chrome-trace|otlp", 0U, 0U, 0U});
    return 2;
  }
  replayfold::Diagnostic err;
  std::vector<replayfold::CpgEvent> events;
  replayfold::RfbdTraceFormat fmt = replayfold::RfbdTraceFormat::kRftb;
  std::vector<std::uint8_t> raw;
  std::uint64_t tid = 0ULL;
  replayfold::Verdict v = LoadCpgEventsAutoDetect(Utf8ToPath(*trace_arg), replayfold::FoldLimits{},
                                                  events, fmt, raw, tid, err);
  if (v != replayfold::Verdict::kClean) {
    PrintErrorJsonAndStderr(v, err);
    return replayfold::ReplayExitCode(v);
  }
  std::string out_json;
  const std::map<replayfold::ActorId, std::string> labels;
  v = (*fmt_arg == "otlp") ? replayfold::ExportOtlpJson(events, labels, tid, out_json, err)
                           : replayfold::ExportChromeTraceJson(events, labels, tid, out_json, err);
  if (v != replayfold::Verdict::kClean) {
    PrintErrorJsonAndStderr(v, err);
    return replayfold::ReplayExitCode(v);
  }
  if (out_arg.has_value()) {
    v = replayfold::WriteBytesFileSafe(
        Utf8ToPath(*out_arg),
        std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(out_json.data()),
                                      out_json.size()),
        force, err);
    if (v != replayfold::Verdict::kClean) {
      PrintErrorJsonAndStderr(v, err);
      return replayfold::ReplayExitCode(v);
    }
    std::cout << "{\"command\":\"export-trace\",\"format\":\"" << *fmt_arg
              << "\",\"events\":" << events.size() << ",\"bytes\":" << out_json.size()
              << ",\"out\":\"" << replayfold::JsonEscapeString(*out_arg) << "\"}\n";
    return 0;
  }
  std::cout << out_json;
  return 0;
}

int HandleImportTrace(const std::vector<std::string_view>& args) {
  std::optional<std::string_view> in_arg;
  std::optional<std::string_view> fmt_arg;
  std::optional<std::string_view> out_arg;
  bool force = false;
  for (std::size_t i = 0U; i < args.size(); ++i) {
    std::string pe;
    if (MatchFlagValue(args, i, "--format", fmt_arg, pe) ||
        MatchFlagValue(args, i, "--out", out_arg, pe)) {
      if (!pe.empty()) {
        PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                                {"cli_error", pe, 0U, 0U, 0U});
        return 2;
      }
      continue;
    }
    if (args[i] == "--force") {
      force = true;
    } else if (!args[i].empty() && args[i][0] == '-') {
      PrintErrorJsonAndStderr(
          replayfold::Verdict::kMalformedInput,
          {"cli_error", "unknown argument: " + std::string(args[i]), 0U, 0U, 0U});
      return 2;
    } else if (!in_arg.has_value()) {
      in_arg = args[i];
    } else {
      PrintErrorJsonAndStderr(
          replayfold::Verdict::kMalformedInput,
          {"cli_error", "unexpected positional argument: " + std::string(args[i]), 0U, 0U, 0U});
      return 2;
    }
  }
  if (!in_arg.has_value() || !out_arg.has_value() || !fmt_arg.has_value() || *fmt_arg != "otlp") {
    PrintErrorJsonAndStderr(
        replayfold::Verdict::kMalformedInput,
        {"cli_error", "import-trace requires <file.json> --format otlp --out <file.rftb>", 0U, 0U,
         0U});
    return 2;
  }
  replayfold::Diagnostic err;
  std::vector<std::uint8_t> raw;
  replayfold::Verdict v =
      ReadAllBinaryBytes(Utf8ToPath(*in_arg), replayfold::kMaxOtlpImportBytes, raw, err);
  if (v != replayfold::Verdict::kClean) {
    PrintErrorJsonAndStderr(v, err);
    return replayfold::ReplayExitCode(v);
  }
  std::vector<replayfold::CpgEvent> events;
  replayfold::OtlpImportSummary sum;
  v = replayfold::ImportOtlpJson(
      std::string_view(reinterpret_cast<const char*>(raw.data()), raw.size()), events, sum, err);
  if (v != replayfold::Verdict::kClean) {
    PrintErrorJsonAndStderr(v, err);
    return replayfold::ReplayExitCode(v);
  }
  replayfold::CpgWriterOptions wopts;
  wopts.header.trace_id = 1ULL;
  wopts.header.created_unix_ns = 0ULL;
  wopts.force_overwrite = force;
  wopts.write_index = true;
  replayfold::CpgStreamWriter w;
  v = w.OpenFile(Utf8ToPath(*out_arg), wopts, err);
  if (v == replayfold::Verdict::kClean) {
    for (const auto& ev : events) {
      v = w.WriteEvent(ev, err);
      if (v != replayfold::Verdict::kClean) {
        break;
      }
    }
  }
  if (v == replayfold::Verdict::kClean) {
    v = w.Finalize(true, err);
  }
  if (v != replayfold::Verdict::kClean) {
    PrintErrorJsonAndStderr(v, err);
    return replayfold::ReplayExitCode(v);
  }
  std::cout << "{\"command\":\"import-trace\",\"format\":\"otlp\",\"spans\":" << sum.span_count
            << ",\"events\":" << events.size() << ",\"actors\":" << sum.actor_count
            << ",\"matched_parent_edges\":" << sum.matched_parent_edges
            << ",\"orphan_parent_gaps\":" << sum.orphan_parent_gaps
            << ",\"has_gaps\":" << (sum.has_gaps ? "true" : "false") << ",\"out\":\""
            << replayfold::JsonEscapeString(*out_arg) << "\"}\n";
  return 0;
}

int HandleGate(const std::vector<std::string_view>& args) {
  std::optional<std::string_view> base_arg;
  std::optional<std::string_view> cand_arg;
  std::optional<std::string_view> spec_arg;
  std::optional<std::string_view> max_diff_arg;
  std::optional<std::string_view> max_p99_arg;
  std::optional<std::string_view> max_reg_arg;
  std::optional<std::string_view> out_arg;
  std::optional<std::string_view> md_out_arg;
  bool strict_gaps = true;
  bool enforce_causal = false;
  bool force = false;

  for (std::size_t i = 0U; i < args.size(); ++i) {
    std::string pe;
    if (MatchFlagValue(args, i, "--spec", spec_arg, pe) ||
        MatchFlagValue(args, i, "--max-diff-segments", max_diff_arg, pe) ||
        MatchFlagValue(args, i, "--max-p99-us", max_p99_arg, pe) ||
        MatchFlagValue(args, i, "--max-p99-regression-pct", max_reg_arg, pe) ||
        MatchFlagValue(args, i, "--out", out_arg, pe) ||
        MatchFlagValue(args, i, "--markdown-out", md_out_arg, pe)) {
      if (!pe.empty()) {
        PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                                {"cli_error", pe, 0U, 0U, 0U});
        return 2;
      }
      continue;
    }
    if (args[i] == "--no-strict-gaps") {
      strict_gaps = false;
    } else if (args[i] == "--enforce-causal-order") {
      enforce_causal = true;
    } else if (args[i] == "--force") {
      force = true;
    } else if (!args[i].empty() && args[i][0] == '-') {
      PrintErrorJsonAndStderr(
          replayfold::Verdict::kMalformedInput,
          {"cli_error", "unknown argument: " + std::string(args[i]), 0U, 0U, 0U});
      return 2;
    } else if (!base_arg.has_value()) {
      base_arg = args[i];
    } else if (!cand_arg.has_value()) {
      cand_arg = args[i];
    } else {
      PrintErrorJsonAndStderr(
          replayfold::Verdict::kMalformedInput,
          {"cli_error", "unexpected positional argument: " + std::string(args[i]), 0U, 0U, 0U});
      return 2;
    }
  }
  if (!base_arg.has_value() || !cand_arg.has_value() || !spec_arg.has_value()) {
    PrintErrorJsonAndStderr(
        replayfold::Verdict::kMalformedInput,
        {"cli_error", "gate requires <baseline> <candidate> --spec <spec.rfspec|json>", 0U, 0U,
         0U});
    return 2;
  }

  replayfold::CiGateOptions opts;
  opts.strict_gaps = strict_gaps;
  opts.enforce_causal_order = enforce_causal;
  opts.baseline_label = PathToUtf8(Utf8ToPath(*base_arg).filename());
  opts.candidate_label = PathToUtf8(Utf8ToPath(*cand_arg).filename());
  if (max_diff_arg.has_value()) {
    const auto v = replayfold::ParseUint64Canonical(*max_diff_arg);
    if (!v.has_value()) {
      PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                              {"cli_error", "invalid --max-diff-segments", 0U, 0U, 0U});
      return 2;
    }
    opts.max_diff_segments = *v;
  }
  if (max_p99_arg.has_value()) {
    const auto v = replayfold::ParseUint64Canonical(*max_p99_arg);
    if (!v.has_value()) {
      PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                              {"cli_error", "invalid --max-p99-us", 0U, 0U, 0U});
      return 2;
    }
    opts.max_p99_us = *v;
  }
  if (max_reg_arg.has_value()) {
    const auto v = replayfold::ParseUint64Canonical(*max_reg_arg);
    if (!v.has_value() || *v > 100000ULL) {
      PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                              {"cli_error", "invalid --max-p99-regression-pct", 0U, 0U, 0U});
      return 2;
    }
    opts.max_p99_regression_pct = static_cast<std::uint32_t>(*v);
  }

  replayfold::Diagnostic err;
  replayfold::MonitorSpec spec;
  replayfold::Verdict v =
      LoadMonitorSpecFile(Utf8ToPath(*spec_arg), replayfold::MonitorLimits{}, spec, err);
  if (v != replayfold::Verdict::kClean) {
    PrintErrorJsonAndStderr(v, err);
    return replayfold::ReplayExitCode(v);
  }
  std::vector<replayfold::CpgEvent> base_evs;
  std::vector<replayfold::CpgEvent> cand_evs;
  std::vector<std::uint8_t> raw_b;
  std::vector<std::uint8_t> raw_c;
  replayfold::RfbdTraceFormat fmt_b = replayfold::RfbdTraceFormat::kRftb;
  replayfold::RfbdTraceFormat fmt_c = replayfold::RfbdTraceFormat::kRftb;
  std::uint64_t tid_b = 0ULL;
  std::uint64_t tid_c = 0ULL;
  v = LoadCpgEventsAutoDetect(Utf8ToPath(*base_arg), replayfold::FoldLimits{}, base_evs, fmt_b,
                              raw_b, tid_b, err);
  if (v == replayfold::Verdict::kClean) {
    v = LoadCpgEventsAutoDetect(Utf8ToPath(*cand_arg), replayfold::FoldLimits{}, cand_evs, fmt_c,
                                raw_c, tid_c, err);
  }
  if (v != replayfold::Verdict::kClean) {
    PrintErrorJsonAndStderr(v, err);
    return replayfold::ReplayExitCode(v);
  }
  opts.trace_id = tid_c;

  replayfold::CiGateReport rep;
  v = replayfold::RunCiGate(base_evs, cand_evs, spec, opts, rep, err);
  if (v != replayfold::Verdict::kClean) {
    PrintErrorJsonAndStderr(v, err);
    return replayfold::ReplayExitCode(v);
  }
  const std::string rep_json = replayfold::SerializeCiGateJson(rep) + "\n";
  if (out_arg.has_value()) {
    v = replayfold::WriteBytesFileSafe(
        Utf8ToPath(*out_arg),
        std::span<const std::uint8_t>(reinterpret_cast<const std::uint8_t*>(rep_json.data()),
                                      rep_json.size()),
        force, err);
    if (v != replayfold::Verdict::kClean) {
      PrintErrorJsonAndStderr(v, err);
      return replayfold::ReplayExitCode(v);
    }
  }
  if (md_out_arg.has_value()) {
    v = replayfold::WriteBytesFileSafe(
        Utf8ToPath(*md_out_arg),
        std::span<const std::uint8_t>(
            reinterpret_cast<const std::uint8_t*>(rep.markdown_summary.data()),
            rep.markdown_summary.size()),
        force, err);
    if (v != replayfold::Verdict::kClean) {
      PrintErrorJsonAndStderr(v, err);
      return replayfold::ReplayExitCode(v);
    }
  }
  std::cout << rep_json;
  if (rep.verdict == "PASS") {
    return 0;
  }
  if (rep.verdict == "INCONCLUSIVE_DUE_TO_GAP") {
    return 3;
  }
  return 1;
}

int RunCli(const std::vector<std::string>& args_owned) {
  std::signal(SIGINT, SignalHandler);

  if (args_owned.size() < 2U) {
    PrintUsage(std::cerr);
    return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
  }

  const std::string_view cmd = args_owned[1];
  if (cmd == "--help" || cmd == "-h") {
    PrintUsage(std::cout);
    return 0;
  }
  if (cmd == "--version" || cmd == "-v") {
    std::cout << "replayfold " << replayfold::kToolVersion << "\n";
    return 0;
  }

  std::vector<std::string_view> rest;
  rest.reserve(args_owned.size() - 2U);
  for (std::size_t i = 2U; i < args_owned.size(); ++i) {
    rest.emplace_back(args_owned[i]);
  }

  if (cmd == "generate") {
    return HandleGenerate(rest);
  }
  if (cmd == "replay") {
    return HandleReplay(rest);
  }
  if (cmd == "reduce") {
    return HandleReduce(rest);
  }
  if (cmd == "compare") {
    return HandleCompare(rest);
  }
  if (cmd == "export-test") {
    return HandleExportTest(rest);
  }
  if (cmd == "report") {
    return HandleReport(rest);
  }
  if (cmd == "verify-cpg") {
    return HandleVerifyCpg(rest);
  }
  if (cmd == "inspect-cpg") {
    return HandleInspectCpg(rest);
  }
  if (cmd == "fold-cpg") {
    return HandleFoldCpg(rest);
  }
  if (cmd == "unfold-cpg") {
    return HandleUnfoldCpg(rest);
  }
  if (cmd == "diff-cpg") {
    return HandleDiffCpg(rest);
  }
  if (cmd == "check-cpg") {
    return HandleCheckCpg(rest);
  }
  if (cmd == "export-tla") {
    return HandleExportTla(rest);
  }
  if (cmd == "export-smt") {
    return HandleExportSmt(rest);
  }
  if (cmd == "bundle-create") {
    return HandleBundleCreate(rest);
  }
  if (cmd == "bundle-verify") {
    return HandleBundleVerify(rest);
  }
  if (cmd == "studio-summary") {
    return replayfold::studio::HandleStudioSummary(rest);
  }
  if (cmd == "studio-blocks") {
    return replayfold::studio::HandleStudioBlocks(rest);
  }
  if (cmd == "studio-range") {
    return replayfold::studio::HandleStudioRange(rest);
  }
  if (cmd == "stitch") {
    return HandleStitch(rest);
  }
  if (cmd == "replay-service") {
    return HandleReplayService(rest);
  }
  if (cmd == "trigger") {
    return HandleTrigger(rest);
  }
  if (cmd == "step") {
    return HandleStep(rest);
  }
  if (cmd == "counterfactual") {
    return HandleCounterfactual(rest);
  }
  if (cmd == "plugin") {
    return HandlePlugin(rest, args_owned[0]);
  }
  if (cmd == "explore") {
    return HandleExplore(rest);
  }
  if (cmd == "parse-spec") {
    return HandleParseSpec(rest);
  }
  if (cmd == "prove") {
    return HandleProve(rest);
  }
  if (cmd == "export-trace") {
    return HandleExportTrace(rest);
  }
  if (cmd == "import-trace") {
    return HandleImportTrace(rest);
  }
  if (cmd == "gate") {
    return HandleGate(rest);
  }

  PrintErrorJsonAndStderr(replayfold::Verdict::kMalformedInput,
                          {"unknown_command", "unknown command: " + std::string(cmd), 0U, 0U, 0U});
  return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
}

#ifdef _WIN32
std::optional<std::string> WideToUtf8(const wchar_t* wide) {
  if (wide == nullptr) {
    return std::string{};
  }
  if (*wide == L'\0') {
    return std::string{};
  }
  const int needed =
      WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide, -1, nullptr, 0, nullptr, nullptr);
  if (needed <= 0) {
    return std::nullopt;
  }
  std::string utf8(static_cast<std::size_t>(needed - 1), '\0');
  const int converted = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide, -1, utf8.data(),
                                            needed, nullptr, nullptr);
  if (converted <= 0) {
    return std::nullopt;
  }
  return utf8;
}
#endif

}  // namespace

#ifdef _WIN32
int wmain(int argc, wchar_t** argv) {
  std::vector<std::string> args;
  args.reserve(static_cast<std::size_t>(argc > 0 ? argc : 0));
  for (int i = 0; i < argc; ++i) {
    auto utf8 = WideToUtf8(argv[i]);
    if (!utf8.has_value()) {
      PrintErrorJsonAndStderr(
          replayfold::Verdict::kMalformedInput,
          {"invalid_cli_utf16", "command-line argument contains invalid UTF-16", 0U, 0U, 0U});
      return replayfold::ReplayExitCode(replayfold::Verdict::kMalformedInput);
    }
    args.push_back(std::move(*utf8));
  }
  return RunCli(args);
}
#else
int main(int argc, char** argv) {
  std::vector<std::string> args;
  args.reserve(static_cast<std::size_t>(argc > 0 ? argc : 0));
  for (int i = 0; i < argc; ++i) {
    args.emplace_back(argv[i] != nullptr ? argv[i] : "");
  }
  return RunCli(args);
}
#endif
