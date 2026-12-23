#pragma once

#include "replayfold/cpg_format.hpp"
#include "replayfold/merkle.hpp"
#include "replayfold/monitor.hpp"
#include "replayfold/types.hpp"

#include <filesystem>
#include <optional>
#include <span>
#include <string>

namespace replayfold {

struct TlaExportArtifacts {
  std::string ndjson_trace;
  std::string tla_module;
  std::string tla_cfg;
  Digest256 trace_merkle_root{};
  std::optional<Digest256> spec_hash;
};

struct SmtExportArtifact {
  std::string smt2_script;
  Digest256 trace_merkle_root{};
  Digest256 spec_hash{};
  std::size_t event_count = 0U;
  std::size_t causal_edge_count = 0U;
  std::size_t gap_count = 0U;
};

// Emits deterministic NDJSON action trace + self-contained TLA+ trace-validation harness.
Verdict ExportTlaTrace(std::span<const CpgEvent> events, const MonitorSpec* optional_spec,
                       std::string_view module_name, TlaExportArtifacts& out, Diagnostic& error);

Verdict WriteTlaExportDirectory(const TlaExportArtifacts& artifacts,
                                const std::filesystem::path& out_dir, bool force_overwrite,
                                Diagnostic& error);

// Emits deterministic SMT-LIB2 (QF_LIA) script encoding causal order, snapshots, gaps,
// and negated invariant violation queries for independent checking (e.g. Z3 / cvc5).
Verdict ExportSmtLib2(std::span<const CpgEvent> events, const MonitorSpec& spec,
                      SmtExportArtifact& out, Diagnostic& error);

}  // namespace replayfold
