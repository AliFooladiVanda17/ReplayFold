# Changelog

All notable changes to this project will be documented in this file. The project follows Semantic Versioning `0.x.y` while pre-1.0; no public releases or Git tags have been published.

## [Unreleased] — 0.1.0 Release Candidate (Local Only)

### Added
- Strict zero-dependency RFC 8259 / UTF-8 JSON Lines parser and validator (`replayfold.trace`, `schema_version = 1`) with canonical decimal string encoding for 64-bit integers, duplicate-key rejection after unescaping, and documented resource limits.
- Case A (`retry`, "One command, two moves") deterministic simulator, faulty/fixed policies, independent observer, SplitMix64 generator, golden 4-event trace, and 512-event noise fixture.
- Case B (`dispatch`, "Two rovers believe they hold the same loading bay") deterministic simulator, separate dispatcher ownership and multi-claim observer, golden 5-event trace, 100-rover warehouse generator, and competing-failure (`competing`), `clean`, `drop`, `interrupted`, and `overflow` profiles.
- Deterministic simulated queue limit sweep (`CheckSimulatedQueueLimit`) enforcing half-open `[emit_tick, tick)` bounds without exhausting host memory.
- Time-travel session (`TimeTravelSession`) with full runtime/observer/pending-queue checkpoints and verified LRU `PrefixCheckpointCache` (exact full prefix equality).
- Generic, model-independent trace reduction library (`src/reduce.hpp`) supporting `single_delete`, `ddmin`, `hierarchical`, and `dependency` (advisory `DependencyHint` + model-rule CLI provider), bounded monotonicity tracking, evaluation budgets, cancellation, cold-replay verification, and `verification.v1` JSON records.
- CLI (`replayfold`) supporting `generate`, `replay`, `reduce`, `compare`, `export-test`, and `report`, with Windows `wmain` Unicode path support, atomic non-overwriting output, and portable regression export (`test_regression.py`).
- Offline self-contained HTML trace viewer (`web/`, `tools/view.html`, `tools/report.py`, `docs/index.html`) targeting WCAG 2.2 AA.
- Reproducible release-mode benchmark harness (`benchmarks/run_benchmarks.py`, `benchmarks/analyze_benchmarks.py`, `docs/benchmarks/`).
- Independent blind Python specification oracle (`tests/spec_oracle.py`), 6 C++20 CTest suites, and end-to-end Python CLI tests.
- Paper-grounded deterministic `probdd` (`ProbDD`, Wang et al., ESEC/FSE 2021) and `wprobdd` (`WProbDD`, Zhou et al., ICSE 2025) strategies in `src/reduce.hpp`, wired into `replayfold reduce`, `schemas/verification.v1.schema.json`, and head-to-head Release benchmarks (`wprobdd`: `712` evals / `117.56 ms` / `7.66x` vs `ddmin` on dense coupled `dispatch_interdep_512`; `probdd`: `868` evals / `138.22 ms` / `6.52x` vs `ddmin`).
- Literature survey ([docs/RESEARCH.md](docs/RESEARCH.md)) covering `ProbDD` (ESEC/FSE 2021), `WDD` (ICSE 2025), `Pisco` (PVLDB 2026), and FoundationDB DST (SIGMOD 2021).
- Reusable live headless-Chrome animated GIF89a demo recorder ([tools/record_demo.py](tools/record_demo.py)) and embedded demo GIF ([docs/assets/replayfold-demo.gif](docs/assets/replayfold-demo.gif), `680 KiB`, `960x768`, `13` frames, `20s` loop).
- Bounded-memory `--stream` mode (`src/stream.hpp/.cpp`) supporting `generate` and `replay` up to `1,000,000` ordered events / `512 MiB` (verified on 1M-event `retry` and `dispatch` benchmarks).
- Optimized `PrefixCheckpointCache` v2 (hash-bucketed O(1) lookup with exact full-prefix verification and `max_total_events` cap) and sorted-vector `DispatchMachine::future_release_ids_`.
- Deterministic mutation fuzz smoke suite (`tests/test_fuzz_smoke.cpp`, 25k mutated + 5k random inputs), standalone libFuzzer harness (`tests/fuzz_trace.cpp`), automated `tools/report.py` tests (`tests/test_report.py`), and `clang-format` compliance across all first-party C++ files.
- Verified Windows Clang 21 ASan (`7/7`) and UBSan (`7/7`), `win-clang-release` (`7/7`), live headless Chrome CDP audit (`30/30`), automated WCAG 2.2 AA contrast checks (min enabled `4.99:1`), and real viewer PNG screenshots under `docs/assets/`.
- Design documentation, ADRs, v1 JSON Schemas, GitHub Actions CI workflow (not yet executed remotely), and Debian bookworm-slim Linux `Containerfile` (unpinned tag; unverified locally).

### License
- Licensed under the MIT License ([LICENSE](LICENSE)).
