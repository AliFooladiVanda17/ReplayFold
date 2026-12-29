/**
 * @file solver_prove.hpp
 * @brief Safe external formal-solver runner (`replayfold prove --bundle <file> --solver
 * auto|z3|cvc5|tlc`).
 *
 * Probes safely for locally installed solvers (`z3`, `cvc5`, `tlc` / `tla2tools.jar`), extracts
 * embedded SMT-LIB2 or TLA+ artifacts from a verified `.rfbundle` v1 into a scoped temp directory,
 * and invokes the solver with `shell=false` equivalent (direct OS process spawn, explicit argv,
 * bounded stdout/stderr, hard timeout + kill). Never fabricates a proof: returns an honest
 * `SOLVER_UNAVAILABLE` status with exact offline commands when no solver is installed locally.
 */
#pragma once

#include "replayfold/types.hpp"

#include <cstdint>
#include <filesystem>
#include <string>

namespace replayfold {

enum class SolverKind : std::uint8_t {
  kAuto = 0U,
  kZ3 = 1U,
  kCvc5 = 2U,
  kTlc = 3U,
};

struct SolverProveOptions {
  SolverKind solver = SolverKind::kAuto;
  std::uint32_t timeout_ms = 15000U;
  std::size_t max_output_bytes = 256U * 1024U;
};

struct SolverProveResult {
  std::string solver_requested;
  std::string solver_used;
  std::string status;  // "PROVED_UNSAT", "COUNTEREXAMPLE_SAT", "SOLVER_UNAVAILABLE", "TIMEOUT",
                       // "ERROR", "NO_EMBEDDED_ARTIFACT"
  bool solver_available = false;
  bool timed_out = false;
  int exit_code = -1;
  std::string bundle_merkle_root_hex;
  std::string bundle_verdict;
  std::string output_excerpt;
  std::string offline_command;
};

struct TlaBundleParts {
  std::string module_name;
  std::string ndjson_trace;
  std::string tla_module;
  std::string tla_cfg;
};

/**
 * @brief Strictly splits a combined `.rfbundle` `kTlaExport` chunk into its 3 sections and
 * validates the declared TLA+ module name (`---- MODULE <Name> ----`) for safe `<Name>.tla`
 * materialization. Rejects leading garbage, missing/duplicate/unexpected section headers, empty
 * module/config sections, and invalid or Windows-reserved module identifiers.
 */
Verdict SplitAndValidateTlaExportChunk(std::string_view tla_text, TlaBundleParts& out_parts,
                                       Diagnostic& error);

Verdict RunBundleSolverProve(const std::filesystem::path& bundle_path,
                             const SolverProveOptions& options, SolverProveResult& out_result,
                             Diagnostic& error);

std::string SerializeSolverProveJson(const SolverProveResult& result);

}  // namespace replayfold
