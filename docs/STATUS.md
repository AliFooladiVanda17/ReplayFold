# ReplayFold Project Status

Last updated: 2026-12-19 (Milestone 1 verified & committed)

## Current State

- Branch: `main` (local repository only, no remote configured)
- Latest M1 commit: `e7289df` (`feat(cli): add replay, reduce, compare, export-test, and HTML report`)
- Build status: **Green (0 warnings)** on Windows MSVC `19.44.35229` (Debug & Release) and Clang `21.1.8` (`win-clang-debug`)
- Test status:
  - MSVC Debug CTest: `3/3` executables (`28/28` tests, `910/910` checks) passed
  - MSVC Release CTest: `3/3` executables passed
  - Clang 21 Debug CTest: `3/3` executables (`100%`) passed
  - Python suite (Release CLI): `36/36` passed (`30` blind oracle + `6` E2E CLI)
  - Python CLI suite (Debug CLI): `6/6` passed

## Verified Commit Log (Local)

- `1d6afec` — `chore(repo): establish build conventions and project tracking`
- `e3735fd` — `docs(design): define replay invariants, trace format, and schemas`
- `1758deb` — `test(spec): add independent oracle and subsequence tests`
- `50b8cc7` — `chore(build): add CMake targets, presets, and public C++20 headers`
- `8633532` — `feat(trace): validate versioned JSONL events and strict RFC 8259 JSON`
- `2491a45` — `feat(replay): reproduce Case A retries across checkpoint restarts`
- `c408eda` — `feat(reduce): preserve first failure with ddmin and 1-minimal checks`
- `e7289df` — `feat(cli): add replay, reduce, compare, export-test, and HTML report`

## Milestone Checklist

- [x] **M0. Repo, contracts, build & initial CI** (note: GitHub Actions workflow deferred to M5/CI step to verify real action SHAs): `.gitignore`/conventions, `docs/DESIGN.md`, `docs/TRACE.md`, `docs/PLAN.md`, ADRs, JSON schemas, independent Python spec oracle + 30 tests, CMake + presets + CTest + Makefile.
- [x] **M1. Case A vertical slice**: Strict JSONL v1 parser/validator, Case A model (faulty/fixed/observer), SplitMix64 generator (512-event + golden 4-event), `single_delete` & `ddmin` reducer, CLI (`generate`, `replay`, `reduce`, `compare`, `export-test`, `report`), truthful offline HTML report, C++ & Python tests, `code-reviewer` review with all 11 findings fixed and verified.
- [ ] **M2. Case B, cross-component checks & fault scheduling**: Two-rover loading bay model (faulty/fixed/observer), golden 5-event trace, multi-bay / delayed / reordered / 100-rover synthetic generator, deterministic fault families (restart, delay, dup, reorder, drop/outage, interrupted snapshot write, queue limit), time travel (step/back/seek/checkpoint restore), competing-failure rejection, `code-reviewer` review.
- [ ] **M3. Advanced reducers & checkpoint reuse**: Hierarchical chunk reduction, dependency-aware candidate ordering, verified prefix checkpoint reuse, 1-minimality verification records, evaluation budgets & incomplete results, equivalence tests vs cold replay.
- [ ] **M4. Accessible offline trace viewer**: Pinned TypeScript/React + SVG/Canvas build, self-contained offline `docs/index.html` and per-trace reports, shared faulty/fixed scrubber, schematic warehouse, reducer trial inspector, WCAG 2.2 AA verification, browser screenshot & XSS tests.
- [ ] **M5. Benchmarks, optional AI adapter, CI hardening, docs & packaging**: Release-mode benchmark suite & raw data (`docs/benchmarks/`), 1M-event streaming replay feasibility experiment, disabled-by-default opt-in AI adapter with local mock, hardened CI + containerfile + clean checkout test, complete docs, release-candidate archive + checksums + demo script, final `code-reviewer` review.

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
