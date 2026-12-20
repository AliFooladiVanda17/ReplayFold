#include "export_test.hpp"

#include "compare.hpp"
#include "json_strict.hpp"
#include "replayfold/engine.hpp"

#include <string>

namespace replayfold {
namespace {

std::string PathToUtf8(const std::filesystem::path& path) {
  const std::u8string u8 = path.u8string();
  return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
}

std::string BuildManifestJson(const Trace& trace, const ComparisonResult& comp) {
  std::string out;
  out.reserve(512U);
  out += "{\n";
  out += "  \"schema\": \"replayfold.regression_manifest\",\n";
  out += "  \"schema_version\": 1,\n";
  out += "  \"tool_version\": \"";
  out += JsonEscapeString(kToolVersion);
  out += "\",\n";
  out += "  \"model\": \"";
  out += JsonEscapeString(ToString(trace.header.model));
  out += "\",\n";
  out += "  \"trace_file\": \"trace.jsonl\",\n";
  out += "  \"event_count\": ";
  out += Uint64ToDecimal(static_cast<std::uint64_t>(trace.events.size()));
  out += ",\n";
  out += "  \"event_ids\": [";
  for (std::size_t i = 0; i < trace.events.size(); ++i) {
    if (i > 0U) {
      out += ", ";
    }
    out.push_back('"');
    out += Uint64ToDecimal(trace.events[i].event_id);
    out.push_back('"');
  }
  out += "],\n";
  out += "  \"expected\": {\n";
  out += "    \"faulty_verdict\": \"";
  out += JsonEscapeString(ToString(comp.faulty_verdict));
  out += "\",\n";
  out += "    \"faulty_exit_code\": ";
  out += Int64ToDecimal(static_cast<std::int64_t>(ReplayExitCode(comp.faulty_verdict)));
  out += ",\n";
  out += "    \"fixed_verdict\": \"";
  out += JsonEscapeString(ToString(comp.fixed_verdict));
  out += "\",\n";
  out += "    \"fixed_exit_code\": ";
  out += Int64ToDecimal(static_cast<std::int64_t>(ReplayExitCode(comp.fixed_verdict)));
  out += ",\n";
  out += "    \"failure_key\": ";
  out += comp.failure_key.has_value() ? FailureKeyToJson(*comp.failure_key) : "null";
  out += "\n";
  out += "  },\n";
  out += "  \"diagnostic_metadata\": {\n";
  out += "    \"stale_release_event_id\": ";
  out += OptionalEventIdToJson(comp.stale_release_event_id);
  out += ",\n";
  out += "    \"incumbent\": ";
  out += OptionalClaimPairToJson(comp.incumbent);
  out += ",\n";
  out += "    \"challenger\": ";
  out += OptionalClaimPairToJson(comp.challenger);
  out += "\n";
  out += "  },\n";
  out += "  \"reproduce_commands\": [\n";
  out += "    \"replayfold replay trace.jsonl --policy faulty\",\n";
  out += "    \"replayfold replay trace.jsonl --policy fixed\"\n";
  out += "  ]\n";
  out += "}\n";
  return out;
}

constexpr std::string_view kRegressionTestScript =
    R"PY(#!/usr/bin/env python3
"""Portable ReplayFold regression test (stdlib only).

Reads trace.jsonl and manifest.json as pure data and runs the ReplayFold CLI
in a fresh subprocess to assert both:
  1. The faulty policy still reproduces the exact recorded FailureKey.
  2. The fixed policy still finishes cleanly without violation.
"""

from __future__ import annotations

import json
import os
from pathlib import Path
import subprocess
import sys
import unittest

CLI_PATH = os.environ.get("REPLAYFOLD_BIN", "replayfold")


def _extract_cli_arg(argv: list[str]) -> tuple[str, list[str]]:
    cli = CLI_PATH
    remaining: list[str] = [argv[0]]
    idx = 1
    while idx < len(argv):
        if argv[idx] == "--cli" and idx + 1 < len(argv):
            cli = argv[idx + 1]
            idx += 2
        elif argv[idx].startswith("--cli="):
            cli = argv[idx].split("=", 1)[1]
            idx += 1
        else:
            remaining.append(argv[idx])
            idx += 1
    return cli, remaining


class ReplayFoldRegressionTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        base_dir = Path(__file__).resolve().parent
        cls.manifest = json.loads((base_dir / "manifest.json").read_text(encoding="utf-8"))
        cls.trace_path = base_dir / cls.manifest["trace_file"]

    def _run_replay(self, policy: str) -> subprocess.CompletedProcess[str]:
        return subprocess.run(
            [CLI_PATH, "replay", str(self.trace_path), "--policy", policy],
            check=False,
            capture_output=True,
            text=True,
            encoding="utf-8",
        )

    def test_faulty_policy_reproduces_target(self) -> None:
        expected = self.manifest["expected"]
        proc = self._run_replay("faulty")
        self.assertEqual(
            proc.returncode,
            expected["faulty_exit_code"],
            msg=f"unexpected faulty exit code; stdout={proc.stdout!r} stderr={proc.stderr!r}",
        )
        payload = json.loads(proc.stdout)
        self.assertEqual(payload.get("verdict"), expected["faulty_verdict"])
        self.assertEqual(payload.get("failure_key"), expected["failure_key"])

    def test_fixed_policy_is_clean(self) -> None:
        expected = self.manifest["expected"]
        proc = self._run_replay("fixed")
        self.assertEqual(
            proc.returncode,
            expected["fixed_exit_code"],
            msg=f"unexpected fixed exit code; stdout={proc.stdout!r} stderr={proc.stderr!r}",
        )
        payload = json.loads(proc.stdout)
        self.assertEqual(payload.get("verdict"), expected["fixed_verdict"])
        self.assertIsNone(payload.get("failure_key"))


if __name__ == "__main__":
    CLI_PATH, rest = _extract_cli_arg(sys.argv)
    unittest.main(argv=rest)
)PY";

}  // namespace

Verdict ExportRegressionBundle(const Trace& trace, const std::filesystem::path& out_dir, bool force,
                               Diagnostic& error) {
  if (out_dir.empty()) {
    error = Diagnostic{"empty_output_dir", "output directory must not be empty", 0U, 0U, 0U};
    return Verdict::kMalformedInput;
  }

  Trace canonical = trace;
  CanonicalizeOrder(canonical.events);

  const ComparisonResult comp = CompareTrace(canonical, /*record_frames=*/false, false);
  if (comp.faulty_verdict == Verdict::kInternalError ||
      comp.fixed_verdict == Verdict::kInternalError) {
    error = comp.diagnostic;
    return Verdict::kInternalError;
  }
  if (comp.faulty_verdict == Verdict::kResourceExhaustion ||
      comp.fixed_verdict == Verdict::kResourceExhaustion) {
    error = comp.diagnostic;
    return Verdict::kResourceExhaustion;
  }
  if (comp.faulty_verdict != Verdict::kTargetReproduced || !comp.failure_key.has_value()) {
    error = Diagnostic{"no_target_failure",
                       "export-test requires a trace that reproduces a failure under faulty policy "
                       "(observed verdict: " +
                           std::string(ToString(comp.faulty_verdict)) + ")",
                       0U, 0U, 0U};
    return Verdict::kMalformedInput;
  }
  if (comp.fixed_verdict != Verdict::kClean) {
    error = Diagnostic{"fixed_policy_not_clean",
                       "export-test requires the fixed policy to finish cleanly "
                       "(observed verdict: " +
                           std::string(ToString(comp.fixed_verdict)) + ")",
                       0U, 0U, 0U};
    return Verdict::kMalformedInput;
  }

  std::error_code ec;
  if (std::filesystem::exists(out_dir, ec) && !std::filesystem::is_directory(out_dir, ec)) {
    error = Diagnostic{"output_not_directory",
                       "output path exists and is not a directory: " + PathToUtf8(out_dir), 0U,
                       0U, 0U};
    return Verdict::kMalformedInput;
  }

  const std::filesystem::path trace_path = out_dir / "trace.jsonl";
  const std::filesystem::path manifest_path = out_dir / "manifest.json";
  const std::filesystem::path test_path = out_dir / "test_regression.py";

  if (!force) {
    for (const auto& candidate : {trace_path, manifest_path, test_path}) {
      const auto sym_status = std::filesystem::symlink_status(candidate, ec);
      if (!ec && std::filesystem::exists(sym_status)) {
        error = Diagnostic{"output_exists",
                           "output file already exists (use --force to overwrite): " +
                               PathToUtf8(candidate),
                           0U, 0U, 0U};
        return Verdict::kMalformedInput;
      }
    }
  }

  std::filesystem::create_directories(out_dir, ec);
  if (ec) {
    error = Diagnostic{"mkdir_failed",
                       "failed to create output directory '" + PathToUtf8(out_dir) +
                           "': " + ec.message(),
                       0U, 0U, 0U};
    return Verdict::kInternalError;
  }

  const std::string trace_content = SerializeTraceJsonl(canonical);
  const std::string manifest_content = BuildManifestJson(canonical, comp);

  auto cleanup_written = [&force](const std::filesystem::path& p1,
                                  const std::filesystem::path& p2) {
    if (!force) {
      std::error_code rm_ec;
      if (!p1.empty()) {
        std::filesystem::remove(p1, rm_ec);
      }
      if (!p2.empty()) {
        std::filesystem::remove(p2, rm_ec);
      }
    }
  };

  Verdict v = WriteFileAtomic(trace_path, trace_content, force, error);
  if (v != Verdict::kClean) {
    return v;
  }
  v = WriteFileAtomic(manifest_path, manifest_content, force, error);
  if (v != Verdict::kClean) {
    cleanup_written(trace_path, {});
    return v;
  }
  v = WriteFileAtomic(test_path, kRegressionTestScript, force, error);
  if (v != Verdict::kClean) {
    cleanup_written(trace_path, manifest_path);
    return v;
  }

  return Verdict::kClean;
}

}  // namespace replayfold
