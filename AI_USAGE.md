# AI Usage Record

This document gives a factual record of AI assistance used to build ReplayFold and the boundary of ReplayFold's optional runtime AI adapter.

## 1. Multi-Agent Development Workflow

Eight custom agent roles are registered under `.agents/agents/` (ignored by Git) and mapped to project phases in [docs/REQUIREMENTS.md](docs/REQUIREMENTS.md) and [docs/STATUS.md](docs/STATUS.md):

| Agent Role | Scope | Recorded Status |
| --- | --- | --- |
| `cpp-architect` | Contracts, state machines, trace format, reducer & counterexample review | Completed in [docs/STATUS.md](docs/STATUS.md) (M0/M1 table) |
| `verification-engineer` | Independent blind Python oracle (`tests/spec_oracle.py`, `tests/test_spec_oracle.py`), C++ & CLI suites | Completed in [docs/STATUS.md](docs/STATUS.md) (M0/M1 table) |
| `algorithm-engineer` | Generic header-only `core/src/reduce.hpp` (`single_delete`, `ddmin`, `hierarchical`, `dependency`, `probdd`, `wprobdd`) | Completed in [docs/STATUS.md](docs/STATUS.md) |
| `cpp-engineer` | C++20 core, strict JSONL parser, Case A/B models, generator, CLI, export/report, review fixes | Completed in [docs/STATUS.md](docs/STATUS.md) (M1 table) |
| `code-reviewer` | Independent read-only reviews (M1: 0 critical, 3 high, 5 medium, 3 low — addressed) | Completed in [docs/STATUS.md](docs/STATUS.md) (M1 table) |
| `frontend-engineer` | Self-contained offline HTML viewer (`web/`, `tools/view.html`, `tools/report.py`, [docs/index.html](docs/index.html)) | Completed (including headless Chrome CDP audit) |
| `performance-engineer` | Release-mode benchmarks (`benchmarks/`, [docs/benchmarks/RESULTS.md](docs/benchmarks/RESULTS.md)) | Completed (`analyze_benchmarks.py --verify` passed) |
| `technical-writer` | [README.md](README.md), written guides under `docs/`, and this file | Completed |

All repository work stayed within synthetic discrete-event data and local Git commits. No private logs, employer code, credentials, or personal data were supplied.

## 2. Optional Runtime AI Adapter ([tools/ai_adapter.py](tools/ai_adapter.py))

ReplayFold's deterministic engine, reducer, CLI, and offline viewer require **no AI, no API keys, and no network access**.

- **Disabled by default**: Running `tools/ai_adapter.py` without `--enable-ai` exits with status `2`.
- **Deterministic local mock only**: Only `MockDeterministicAdapter` (`mode = "mock"`, `real_model = False`) is built in and exercised in [tests/test_ai_adapter.py](tests/test_ai_adapter.py).
- **No external LLM called**: No external LLM API or model endpoint was invoked by `tools/ai_adapter.py`. Selecting `--provider external` fails closed (exit `2`, `"No data was transmitted"`) without `--allow-external` and `REPLAYFOLD_AI_ENDPOINT`, and no HTTP client is bundled in this offline build.
- **Fact vs hypothesis separation**: Outputs separate `measured_facts` (copied from simulator JSON) from `hypotheses` labeled `"hypothesis (unverified)"`, require supporting `event_id` values present in the trace, and validate any candidate trace through the real `replayfold replay` CLI.

## 3. Automated Checks vs Pending Human Decisions

### Automated verification (what has run)
- Local Windows builds & CTest (`27/27` executables) across all 6 local configs (`win-msvc-{debug,release}`, `win-clang-{debug,release}`, `win-clang-asan-rel`, `win-clang-ubsan-mt`), Python oracle/integration suites, Node Workbench tests, and `scripts/package_release.py --verify-package`, as recorded in [docs/STATUS.md](docs/STATUS.md) and [docs/VERIFICATION_MATRIX.md](docs/VERIFICATION_MATRIX.md).
- Reproducible release-mode benchmarks verified from raw JSON in [docs/BENCHMARKS.md](docs/BENCHMARKS.md) and [docs/benchmarks/RESULTS.md](docs/benchmarks/RESULTS.md).

### Pending human review & decisions (not performed by AI agents)
- Independent human code review and final acceptance of all generated code, tests, and documentation.
- Verification on Linux GCC/Clang, ASan/UBSan/TSan, macOS AppleClang, Docker, and remote GitHub Actions (see [docs/LIMITATIONS.md](docs/LIMITATIONS.md)).
- Enabling GitHub Private Vulnerability Reporting in repository settings if not already active ([SECURITY.md](SECURITY.md)).
- Any decision to push new branches/tags, publish GitHub Releases, or capture a narrated demo video ([docs/DEMO_SCRIPT.md](docs/DEMO_SCRIPT.md)).
