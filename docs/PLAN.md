# ReplayFold Execution Plan

This document preserves the full engineering scope across milestones so development can resume cleanly without re-planning.

## Product Goals

Answer four questions for a failed synthetic simulation:

1. What happened?
2. Which events are necessary to reproduce it?
3. Where do the faulty and corrected systems first differ?
4. How can a developer turn the reproducer into a permanent regression test?

Deliverables:
- Standalone portable ISO C++20 core library (`replayfold_core`) and thin CLI (`replayfold`).
- Strict, versioned UTF-8 JSON Lines trace format with immutable 64-bit source event IDs (exact in JavaScript via canonical decimal strings).
- Two independently verified case studies:
  - **Case A (`retry`)**: Single-rover command retry across checkpoint restart (`37 STEP 42`, `168 SAVE`, `341 RESTART`, `496 STEP 42`).
  - **Case B (`bay`)**: Two-rover loading bay stale-release conflict (`1 REQUEST A X 11`, `2 RELEASE A X 11`, `3 REQUEST A X 12`, `4 REDELIVER 2`, `5 REQUEST B X 21`).
- Generic, model-independent trace reduction library (`baseline`, `ddmin`, `hierarchical`, `dependency`, plus verified prefix checkpoint reuse).
- Deterministic fault schedules (restart, delay, duplication, out-of-order delivery, drop/bounded outage, interrupted snapshot write, explicit simulated queue limit).
- Time travel (forward/back step, seek, checkpoint restore with exact prefix invalidation).
- Offline, self-contained HTML viewer (`docs/index.html` and per-trace `report.html`) targeting WCAG 2.2 AA.
- Optional, disabled-by-default AI explanation adapter with local deterministic mock.
- Reproducible release-mode benchmarks (including opt-in streaming replay feasibility up to 1,000,000 events).
- Documentation, CI workflows (Windows MSVC, Linux GCC/Clang, ASan/UBSan, format, static analysis, fuzz smoke, coverage), container build definition, release-candidate packaging with checksums, and demo script/capture.

## Milestones & Ownership

| Milestone | Scope | Primary Agents | Gate |
| --- | --- | --- | --- |
| **M0** | Repo config, contracts, ADRs, independent black-box oracle & tests, CMake/presets/CTest/Makefile, initial CI | integrator, `cpp-architect`, `verification-engineer` | Spec tests pass; design ambiguities resolved; clean CMake build |
| **M1** | Case A vertical slice: JSONL parser/validator, Case A model + observer, generator (512 + golden), `baseline` & `ddmin` reducer, CLI end-to-end, minimal HTML report, C++ & Python tests | `cpp-engineer`, `algorithm-engineer`, `verification-engineer`, `code-reviewer` | Case A 512->4 exact reduction, cold replay, fixed clean, export-test fails on broken fix, review findings closed |
| **M2** | Case B model + observer, deterministic scheduler, fault families, multi-bay / 100-rover generator, competing failure rejection, time travel | `cpp-engineer`, `verification-engineer`, `code-reviewer` | Case B 32-subsequence match, all fault tests pass, competing conflict rejected, review findings closed |
| **M3** | Hierarchical chunk reduction, dependency-aware ordering, verified prefix checkpoint reuse, 1-minimality verification records, budgets | `algorithm-engineer`, `cpp-engineer`, `verification-engineer` | Equivalence vs cold replay, exhaustive final 1-deletion pass verified, deterministic budgets |
| **M4** | Accessible offline trace viewer (`web/`, `tools/view.html`, `tools/report.py`, `docs/index.html`), browser & XSS testing | `frontend-engineer`, integrator | Self-contained offline file URL, WCAG 2.2 AA checks, screenshots reviewed, zero console errors |
| **M5** | Release benchmarks, optional AI adapter, CI hardening, containerfile, full docs, RC package + checksums, demo capture/script, final review | `performance-engineer`, `cpp-engineer`, `technical-writer`, `code-reviewer` | Measured results saved with raw data, clean-checkout build verified, final independent review closed |

## Non-Goals

- General distributed-system correctness proofs or formal certification.
- Arbitrary native multithreaded execution recording or replay.
- Real hardware control, proprietary trace formats, telemetry, or hidden network dependencies.
- Claims of globally shortest minimal traces (only verified 1-minimality after exhaustive final single-deletion pass).
