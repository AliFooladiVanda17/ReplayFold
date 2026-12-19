#pragma once

#include "replayfold/trace.hpp"
#include "replayfold/types.hpp"

#include <filesystem>

namespace replayfold {

// Exports a portable regression fixture directory containing:
// - trace.jsonl (exact LF trace preserving source event IDs)
// - manifest.json (expected verdicts, exit codes, failure_key, repro commands)
// - test_regression.py (stdlib-only unittest verifying defect + fix via CLI subprocess)
Verdict ExportRegressionBundle(const Trace& trace, const std::filesystem::path& out_dir, bool force,
                               Diagnostic& error);

}  // namespace replayfold
