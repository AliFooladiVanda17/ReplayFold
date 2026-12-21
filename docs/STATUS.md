# ReplayFold Project Status

Last updated: 2026-12-21 (`0.1.0-rc` local release candidate complete)

## Current State

- Branch: `main` (local repository only; no remote configured, no push, no tags, no public release)
- Latest implementation commit: `a2a4a8d` (`docs(guide): add README, technical guides, and governance files`)
- Build status: **Green (`0` warnings)** on Windows MSVC `19.44.35229` (Debug, Release, and clean-checkout `git archive HEAD` Release) and Clang `21.1.8` (`win-clang-debug`)
- Test status:
  - Clean-checkout MSVC Release CTest (`git archive HEAD`): `6/6` executables (`100%`, `10.73s`) passed
  - MSVC Debug CTest: `6/6` executables (`100%`) passed
  - MSVC Release CTest: `6/6` executables (`100%`) passed
  - Clang 21 Debug CTest: `6/6` executables (`100%`, `8.53s`) passed
  - Python suite (Release CLI): `43/43` passed (`30` blind oracle + `10` E2E CLI + `3` optional AI adapter mock, `10.376s`)
  - `node --check web/viewer.js`, `py_compile` (all 8 Python scripts), `schemas/*.json` parse, `tools/report.py --check-drift` (`346,221` bytes LF-only), `benchmarks/analyze_benchmarks.py --verify` (`25,773` chars byte-for-byte): **all passed**
  - Local RC archive: `dist/replayfold-0.1.0-rc-windows-x64.zip` (`426,642` bytes, gitignored; SHA-256 `f91b162ccae87e65605c341f4b3d1737b23c80a01d1dc059ba87d38189c5640b`) extracted and smoke-tested (`--version`, Case A/B faulty & fixed, `--check-drift` OK)

## Verified Commit Log (Local)

- `1d6afec` — `chore(repo): establish build conventions and project tracking`
- `e3735fd` — `docs(design): define replay invariants, trace format, and schemas`
- `1758deb` — `test(spec): add independent oracle and subsequence tests`
- `50b8cc7` — `chore(build): add CMake targets, presets, and public C++20 headers`
- `8633532` — `feat(trace): validate versioned JSONL events and strict RFC 8259 JSON`
- `2491a45` — `feat(replay): reproduce Case A retries across checkpoint restarts`
- `c408eda` — `feat(reduce): preserve first failure with ddmin and 1-minimal checks`
- `e7289df` — `feat(cli): add replay, reduce, compare, export-test, and HTML report`
- `9be92d2` — `docs(status): record verified Milestone 1 vertical slice`
- `fe286de` — `feat(dispatch): reproduce stale releases across two reservations`
- `29e5ddd` — `feat(faults): schedule deterministic outages, delays, and queue limits`
- `a12b792` — `feat(replay): add time travel and verified prefix checkpoint cache`
- `2a51b63` — `feat(reduce): add hierarchical and dependency-guided strategies`
- `f95a951` — `feat(cli): wire dispatch, profiles, dependency hints, and cache flag`
- `f8ef670` — `docs(status): record verified Milestones 2 and 3`
- `3d3185e` — `feat(viewer): build offline accessible comparison and reducer viewer`
- `a801ef6` — `feat(examples): add golden and 512-event synthetic trace fixtures`
- `61f12a9` — `perf(benchmarks): publish release-mode reduction and replay results`
- `fe7b605` — `feat(ai): add disabled-by-default explanation adapter with local mock`
- `0064885` — `ci(build): add pinned multi-OS workflow and Linux Containerfile`
- `a2a4a8d` — `docs(guide): add README, technical guides, and governance files`

## Milestone Checklist

- [x] **M0. Repo, contracts & build**: `.gitignore`/conventions, `docs/DESIGN.md`, `docs/TRACE.md`, `docs/PLAN.md`, ADRs, JSON schemas, independent Python spec oracle + 30 tests, CMake + presets + CTest + Makefile.
- [x] **M1. Case A vertical slice**: Strict JSONL v1 parser/validator, Case A model (faulty/fixed/observer), SplitMix64 generator, `single_delete` & `ddmin` reducer, CLI, export-test, offline HTML report, C++ & Python tests, `code-reviewer` review (11/11 findings addressed).
- [x] **M2. Case B, cross-component checks & fault scheduling**: Two-rover loading bay model, golden 5-event trace, 32-subsequence parity, 100-rover warehouse generator, deterministic fault families & profiles, `TimeTravelSession`, `code-reviewer` review (all HIGH/LOW findings addressed).
- [x] **M3. Advanced reducers & checkpoint reuse**: `kHierarchical` chunk/pair reduction, `kDependency` advisory ordering + model-rule `BuildDependencyHint`, opt-in `--checkpoint-cache` (`PrefixCheckpointCache` with exact full prefix equality), strict `verification.v1` stdout-vs-file parity.
- [x] **M4. Accessible offline trace viewer**: Self-contained offline `web/`, `tools/view.html`, `tools/report.py`, generated `docs/index.html` (`346,221` bytes, LF-only, `--check-drift` pass), headless Chrome CDP audit (pre-review-patch) + final review fixes (`hasOwn`, state fidelity, `self_claim_overwritten` banner, focus restoration, hero Reduced count, overflow notice).
- [x] **M5. Benchmarks, optional AI adapter, CI, docs & packaging**: Release-mode benchmarks (`docs/benchmarks/RESULTS.md` + `raw/results.json`), disabled-by-default AI adapter (`tools/ai_adapter.py`, local mock only), pinned GitHub Actions workflow + `Containerfile`, complete docs (`README.md`, `ARCHITECTURE.md`, `ALGORITHMS.md`, `TESTING.md`, `LIMITATIONS.md`, `DEMO_SCRIPT.md`, `AI_USAGE.md`, `CONTRIBUTING.md`, `SECURITY.md`, `CHANGELOG.md`), clean-checkout build, local RC archive + SHA-256 checksums, final `code-reviewer` review (0 critical, 0 XSS, 1 high + 9 medium addressed).

## Agent Invocations (All 8 Registered Roles Exercised)

| Agent | Task | Status |
| --- | --- | --- |
| `cpp-architect` | Initial contract, state-machine, trace format, reducer & counterexample review | Completed |
| `verification-engineer` | Independent blind oracle, M1 & M2/M3 C++20 CTest suites, CLI parity & review regressions | Completed |
| `algorithm-engineer` | Generic `src/reduce.hpp` (`single_delete`, `ddmin`, `hierarchical`, `dependency`) | Completed |
| `cpp-engineer` | C++20 core, strict JSONL parser, Case A/B models, fault scheduler, time travel, CLI, review fixes | Completed |
| `frontend-engineer` | Self-contained offline viewer (`web/`, `tools/view.html`, `tools/report.py`, `docs/index.html`) + CDP audit | Completed |
| `performance-engineer` | Release benchmarks (`benchmarks/`, `docs/benchmarks/RESULTS.md`, `raw/results.json`) | Completed |
| `technical-writer` | `README.md`, `ARCHITECTURE.md`, `ALGORITHMS.md`, `TESTING.md`, `LIMITATIONS.md`, `DEMO_SCRIPT.md`, `AI_USAGE.md` | Completed |
| `code-reviewer` | M1, M2/M3, and M4/M5 final read-only release-gate reviews | Completed |

## Unverified / Pending Owner Decisions

- **Unverified environments:** Linux GCC/Clang builds, Linux Clang ASan+UBSan, `Makefile`, Docker `Containerfile` (unpinned `debian:bookworm-slim` base tag), remote GitHub Actions execution, `win-clang-release`, and `win-vs-msvc` presets.
- **Manual / deferred checks:** Manual NVDA/VoiceOver screen-reader narration, automated WCAG luminance ratio sweep, re-running headless Chrome CDP screenshots specifically after the final M4/M5 review patch, `clang-format` header comment alignment warnings, and demo video capture (`docs/DEMO_SCRIPT.md`).
- **Pending product features:** Streaming `1,000,000`-event CLI mode (currently `100,000`-event in-memory default); optional `PrefixCheckpointCache` hash-indexing optimization (currently kept opt-in because slower at `N <= 2048`).
- **Owner decisions required before any public release:** Open-source license selection, public security contact email (`SECURITY.md`), remote repository creation, pushing, and release tagging.
