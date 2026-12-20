# ReplayFold Project Status

Last updated: 2026-12-20 (Milestones 2 & 3 verified & committed)

## Current State

- Branch: `main` (local repository only, no remote configured)
- Latest M2/M3 commit: `f95a951` (`feat(cli): wire dispatch, profiles, dependency hints, and cache flag`)
- Build status: **Green (0 warnings)** on Windows MSVC `19.44.35229` (Debug & Release) and Clang `21.1.8` (`win-clang-debug`)
- Test status:
  - MSVC Debug CTest: `6/6` executables (`100%`) passed
  - MSVC Release CTest: `6/6` executables (`100%`) passed
  - Clang 21 Debug CTest: `6/6` executables (`100%`, 8.53s) passed
  - Python suite (Release CLI): `40/40` passed (`30` blind oracle + `10` E2E CLI, 7.24s)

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

## Milestone Checklist

- [x] **M0. Repo, contracts, build & initial CI** (GitHub Actions workflow queued for M5 with verified action SHAs): `.gitignore`/conventions, `docs/DESIGN.md`, `docs/TRACE.md`, `docs/PLAN.md`, ADRs, JSON schemas, independent Python spec oracle + 30 tests, CMake + presets + CTest + Makefile.
- [x] **M1. Case A vertical slice**: Strict JSONL v1 parser/validator, Case A model (faulty/fixed/observer), SplitMix64 generator (512-event + golden 4-event), `single_delete` & `ddmin` reducer, CLI, truthful minimal HTML report, C++ & Python tests, `code-reviewer` review (11/11 fixed).
- [x] **M2. Case B, cross-component checks & fault scheduling**: Two-rover loading bay model (faulty/fixed/observer), golden 5-event trace, 32-subsequence parity, 100-rover warehouse generator, deterministic fault families & profiles (`standard`, `competing`, `clean`, `drop`, `interrupted`, `overflow`), time travel (`TimeTravelSession`), `code-reviewer` review (all HIGH/LOW findings fixed).
- [x] **M3. Advanced reducers & checkpoint reuse**: `kHierarchical` chunk/pair reduction, `kDependency` advisory ordering with sanitized `DependencyHint` + model-rule `BuildDependencyHint` in CLI, opt-in `--checkpoint-cache` (`PrefixCheckpointCache` with exact full prefix equality), strict `verification.v1` stdout-vs-file parity, adversarial provider & cold-replay equivalence tests.
- [ ] **M4. Accessible offline trace viewer**: Self-contained offline `web/`, `tools/view.html`, `tools/report.py`, generated `docs/index.html`, shared faulty/fixed scrubber, schematic warehouse, reducer trial inspector, WCAG 2.2 AA & browser checks, XSS safety.
- [ ] **M5. Benchmarks, optional AI adapter, CI hardening, docs & packaging**: Release-mode benchmark suite & raw data (`docs/benchmarks/`), streaming replay feasibility, disabled-by-default opt-in AI adapter with local mock, hardened CI + Containerfile + clean checkout test, complete docs, RC package + checksums + demo script, final `code-reviewer` review.

## Environment Snapshot

Observed locally on Windows 11 (`PowerShell 5.1.26100.10248`):

- Git `2.55.0.windows.4`
- CMake `4.0.1` + CTest
- Ninja `1.12.1` (bundled with Visual Studio 2022 BuildTools)
- MSVC `19.44.35229` (VS 2022 BuildTools `14.44.35207`), Windows SDK `10.0.22621.0` and `10.0.26100.0`
- Clang `21.1.8` (`x86_64-pc-windows-msvc`), `clang-format`, `clang-tidy`, `llvm-cov`, `llvm-profdata`, ASan/UBSan/libFuzzer runtimes
- Python `3.13.3` (full path required where WindowsApps stub precedes it in `PATH`)
- Node.js `24.19.0`, npm `11.17.0`
- Unavailable in this session: WSL (`E_ACCESSDENIED`), Docker, Doxygen, GNU Make

## Accepted Decisions

- ISO C++20 baseline with standard extensions disabled (`CMAKE_CXX_EXTENSIONS OFF`).
- Local Git only: no remote, no push, no public release, no tags.
- Custom agent definitions under `.agents/agents/` are preserved untouched and ignored by Git.
- Synthetic data only; simulation evidence only (no claims of general distributed-system correctness or arbitrary native thread replay).
- Windows MSVC presets use embedded debug info (`/Z7`) via `CMAKE_MSVC_DEBUG_INFORMATION_FORMAT=Embedded` to avoid `mspdbsrv.exe` mismatch under parallel builds.

## Agent Invocations

| Agent | Task | Status |
| --- | --- | --- |
| `cpp-architect` | Initial contract, state-machine, trace format, reducer & counterexample review | Completed |
| `verification-engineer` | Independent blind oracle (`spec_oracle.py`, `test_spec_oracle.py`), M1 C++ & CLI test suite + review-fix regressions | Completed |
| `algorithm-engineer` | Generic `src/reduce.hpp` (`single_delete`, `ddmin`, `ReduceSequenceWithBaseline`) | Completed |
| `cpp-engineer` | M1 C++20 build, strict JSONL parser, Case A model, generator, CLI, export/report + all 11 review fixes | Completed |
| `code-reviewer` | M1 read-only review (0 critical, 3 high, 5 medium, 3 low — all addressed) | Completed |

## Known Limitations & Blockers

- WSL and Docker are not accessible here; Linux GCC/Clang builds and container execution will be configured for CI and marked unverified locally unless another environment becomes available.
- No GNU Make on Windows; PowerShell / CMake presets are the primary Windows workflow alongside a thin `Makefile` for Unix.
- GitHub Actions workflow not yet added (requires verified action commit SHAs).

## Next Steps

1. Implement Milestone 2: Case B (`dispatch`), multi-bay / delayed / reordered / 100-rover synthetic generator, deterministic fault families (restart, delay, dup, reorder, drop, interrupted snapshot write, simulated queue limit), and time-travel stepper/seek/checkpoint restore.
2. Add independent Case B C++ tests (all 32 subsequences, competing incumbent rejection, actor-filter failure, all fault families, time-travel equivalence) and Python CLI parity tests.
3. Run M2 `code-reviewer` review, fix findings, and commit incrementally.
