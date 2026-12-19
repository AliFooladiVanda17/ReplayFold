# ReplayFold Project Status

Last updated: 2026-12-19 (Milestone 0 bootstrap)

## Current State

- Branch: `main` (local repository initialized, no remote configured, no commits yet)
- Build status: not yet created
- Test status: independent specification tests in progress (`verification-engineer`)
- Architecture review: in progress (`cpp-architect`)

## Milestone Checklist

- [ ] **M0. Repo, contracts, build & initial CI**: `.gitignore`/conventions, `docs/DESIGN.md`, `docs/TRACE.md`, `docs/PLAN.md`, independent Python spec oracle + tests, CMake + presets + CTest + Makefile, GitHub Actions CI skeleton.
- [ ] **M1. Case A vertical slice**: Trace JSONL v1 parser/validator, Case A model (faulty/fixed/observer), deterministic generator (512-event fixture + golden 4-event trace), `ddmin` + baseline reducer, CLI (`generate`, `replay`, `reduce`, `compare`, `export-test`, `report`), truth-only minimal HTML report, C++ & Python tests, `code-reviewer` review.
- [ ] **M2. Case B, cross-component checks & fault scheduling**: Two-rover loading bay model (faulty/fixed/observer), golden 5-event trace, multi-bay / delayed / reordered / 100-rover synthetic generator, deterministic fault families (restart, delay, dup, reorder, drop/outage, interrupted snapshot write, queue limit), time travel (step/back/seek/checkpoint restore), competing-failure rejection, `code-reviewer` review.
- [ ] **M3. Advanced reducers & checkpoint reuse**: Hierarchical chunk reduction, dependency-aware candidate ordering, verified prefix checkpoint reuse, 1-minimality verification records, evaluation budgets & incomplete results, equivalence tests vs cold replay.
- [ ] **M4. Accessible offline trace viewer**: Pinned TypeScript/React + SVG/Canvas build, self-contained offline `docs/index.html` and per-trace reports, shared faulty/fixed scrubber, schematic warehouse, reducer trial inspector, WCAG 2.2 AA verification, browser screenshot & XSS tests.
- [ ] **M5. Benchmarks, optional AI adapter, CI hardening, docs & packaging**: Release-mode benchmark suite & raw data (`docs/benchmarks/`), 1M-event streaming replay feasibility experiment, disabled-by-default opt-in AI adapter with local mock, hardened CI + containerfile + clean checkout test, complete docs, release-candidate archive + checksums + demo script, final `code-reviewer` review.

## Environment Snapshot

Observed locally on Windows 11 (`PowerShell 5.1.26100.10248`):

- Git `2.55.0.windows.4`
- CMake `4.0.1` + CTest
- Ninja (bundled with Visual Studio 2022 BuildTools)
- MSVC `14.44.35207` (VS 2022 BuildTools), Windows SDK `10.0.22621.0` and `10.0.26100.0`
- Clang `21.1.8` (`x86_64-pc-windows-msvc`), `clang-format`, `clang-tidy`, `llvm-cov`, `llvm-profdata`
- Python `3.13.3` (full path required where WindowsApps stub precedes it in `PATH`)
- Node.js `24.19.0`, npm `11.17.0`
- Unavailable in this session: WSL (`E_ACCESSDENIED`), Docker, Doxygen, GNU Make

## Accepted Decisions

- ISO C++20 baseline with standard extensions disabled (`CMAKE_CXX_EXTENSIONS OFF`).
- Local Git only: no remote, no push, no public release, no tags.
- Custom agent definitions under `.agents/agents/` are preserved untouched and ignored by Git.
- Synthetic data only; simulation evidence only (no claims of general distributed-system correctness or arbitrary native thread replay).

## Agent Invocations

| Agent | Task | Status |
| --- | --- | --- |
| `cpp-architect` | Initial contract, state-machine, trace format, reducer & counterexample review | Running |
| `verification-engineer` | Independent black-box spec oracle & exhaustive subsequence tests (`tests/spec_oracle.py`, `tests/test_spec_oracle.py`) | Running |

## Known Limitations & Blockers

- WSL and Docker are not accessible here; Linux GCC/Clang builds and container execution will be configured for CI and marked unverified locally unless another environment becomes available.
- No GNU Make on Windows; PowerShell / CMake presets are the primary Windows workflow alongside a thin `Makefile` for Unix.

## Next Steps

1. Integrate feedback from `cpp-architect` and `verification-engineer`.
2. Resolve any contract ambiguities and document them in `docs/DESIGN.md`, `docs/TRACE.md`, and ADRs.
3. Commit initial repo conventions and design contracts.
4. Set up CMake + CMakePresets + CTest + lightweight test harness + CI workflow, then delegate M1 vertical slice to `cpp-engineer` and `algorithm-engineer`.
