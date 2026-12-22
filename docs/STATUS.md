# ReplayFold Project Status

Last updated: 2026-12-22 (Phase 2: ProbDD/WProbDD, RESEARCH.md, animated demo GIF)

## Current State

- Branch: `main` (pushed to `origin` at `4fa297b`; Phase 2 commits local pending user push)
- Phase 2 additions:
  - Deterministic `probdd` (Wang et al., ESEC/FSE 2021) and `wprobdd` (Zhou et al., ICSE 2025) in `src/reduce.hpp`, `src/main.cpp` (serialized JSONL byte weights), `schemas/verification.v1.schema.json`, `tests/test_reduce.cpp`, and `tests/test_cli.py`
  - Literature survey: `docs/RESEARCH.md` (30/30 relative links verified; verified citations only)
  - Real animated demo GIF: `tools/record_demo.py` + `docs/assets/replayfold-demo.gif` (`680,310` bytes, `960x768`, `13` frames, `20s` infinite loop, decoded & verified animating in live Chrome), embedded in `README.md`
  - Head-to-head 7-variant Release benchmarks (`docs/benchmarks/RESULTS.md` verified byte-for-byte against `raw/results.json`, `34,100` chars): `wprobdd` `7.66x` / `probdd` `6.52x` faster than `ddmin` on dense coupled `dispatch_interdep_512`; fixed `p_init=0.1` trails `ddmin`/`hierarchical`/`dependency` on sparse `N=2048`
- Latest implementation commit: `a98ff3b` (`docs(release): add screenshots, 1M stream metrics, and sanitizer status`)
- Build status: **Green (`0` warnings)** across:
  - Windows MSVC `19.44.35229` Debug, Release, and clean-checkout Release (`git archive HEAD`)
  - Windows Clang `21.1.8` Debug (`win-clang-debug`) and Release (`win-clang-release`)
  - Windows Clang `21.1.8` ASan (`win-clang-asan-rel`) and UBSan (`win-clang-ubsan-mt`)
- Test & static-check status:
  - Clean-checkout MSVC Release CTest: `7/7` suites (`100%`, `9.67s`, incl. `test_fuzz_smoke` 25k mutated + 5k random)
  - Clang 21 Debug / Release CTest: `7/7` suites (`11.58s` / `14.40s`)
  - Clang 21 ASan / UBSan CTest: `7/7` suites (`13.69s` / `41.70s`, `0` memory bugs, `0` UB)
  - Clean-checkout Python suite: `50/50` passed (`13.081s`: `30` blind oracle + `10` E2E CLI + `6` `test_report.py` + `4` `test_ai_adapter.py`)
  - `clang-format --dry-run --Werror`: exit `0` across all `33` `.hpp`/`.cpp` files under `include/`, `src/`, `tests/`
  - `clang-tidy` core library sweep: `0` `clang-analyzer-*` / `cert-*` issues (minor config & widening items fixed)
  - Viewer offline audit: `30/30` live headless Chrome CDP checks passed (`0` console/external errors), automated WCAG 2.2 AA contrast min **`4.99:1`**, `3` real PNGs in `docs/assets/`, `tools/report.py --check-drift` passed (`348,539` bytes, LF-only)
  - Benchmarks: `benchmarks/analyze_benchmarks.py --verify` passed byte-for-byte (`27,770` chars) including real `1,000,000`-event `--stream` generate/replay and `PrefixCheckpointCache` v2 measurements
  - Local RC archive (gitignored): `dist/replayfold-0.1.0-rc-windows-x64.zip` (`1,054,578` bytes; SHA-256 `f20f40b79d892f320dd52a5d4d971986b337fce5f5393ee836a3c5a0625a066f`) extracted and smoke-tested (`--version`, golden `retry`/`dispatch`/`fixed`, `10k --stream` generate+replay, `--check-drift` OK)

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
- `d24519a` — `docs(status): finalize 0.1.0-rc release candidate status`
- `4ed6f01` — `style(cpp): apply clang-format and fix clang-tidy enum config`
- `a085a04` — `feat(stream): add bounded-memory 1M-event streaming mode`
- `7f89c71` — `perf(cache): hash-index checkpoint cache and vectorize release lookup`
- `c41fe11` — `test(quality): add fuzz smoke, libFuzzer harness, and report.py tests`
- `333b582` — `fix(viewer): align redeliver outcome labels and overflow notices`
- `a70c3c7` — `perf(benchmarks): record 1M streaming and optimized cache results`
- `0883540` — `ci(checks): run clang-format, all Python suites, and Linux drift check`
- `a98ff3b` — `docs(release): add screenshots, 1M stream metrics, and sanitizer status`

## Milestone Checklist

- [x] **M0. Repo, contracts & build**
- [x] **M1. Case A vertical slice** (`code-reviewer` gate closed: 11/11)
- [x] **M2. Case B, cross-component checks & fault scheduling** (`code-reviewer` gate closed)
- [x] **M3. Advanced reducers & checkpoint reuse** (`PrefixCheckpointCache` v2 + sorted-vector `future_release_ids_`)
- [x] **M4. Accessible offline trace viewer** (`30/30` live Chrome CDP, WCAG 2.2 AA contrast min `4.99:1`, `3` real PNGs in `docs/assets/`)
- [x] **M5. Benchmarks, 1M streaming, fuzz/sanitizers, AI adapter, CI, docs & packaging** (final `code-reviewer` gate closed: 0 critical, 0 high, 2 medium + 5 low addressed)

## Agent Invocations (All 8 Registered Roles Exercised)

| Agent | Contributions |
| --- | --- |
| `cpp-architect` | Initial contract, state-machine, trace format, reducer & counterexample review |
| `verification-engineer` | Independent blind oracle, M1–M3 C++20 suites, `test_fuzz_smoke.cpp`, `fuzz_trace.cpp`, `test_report.py`, expanded `test_ai_adapter.py` |
| `algorithm-engineer` | Generic header-only `src/reduce.hpp` (`single_delete`, `ddmin`, `hierarchical`, `dependency`) |
| `cpp-engineer` | C++20 core, strict JSONL parser, Case A/B models, fault scheduler, time travel, `PrefixCheckpointCache` v2, 1M `--stream` mode, CLI, review fixes |
| `frontend-engineer` | Offline viewer (`web/`, `tools/view.html`, `tools/report.py`, `docs/index.html`), live Chrome CDP audits, WCAG 2.2 AA contrast check, `docs/assets/*.png` |
| `performance-engineer` | Release benchmarks including 1M `--stream` & cache v2 comparisons (`benchmarks/`, `docs/benchmarks/`) |
| `technical-writer` | `README.md`, `ARCHITECTURE.md`, `ALGORITHMS.md`, `TESTING.md`, `LIMITATIONS.md`, `DEMO_SCRIPT.md`, `AI_USAGE.md` |
| `code-reviewer` | 4 independent read-only gates (M1, M2/M3, M4/M5, and streaming/cache/fuzz final review) |

## Remaining External / Owner Items Before Public Release

- **Owner decisions required:** designate a public security contact (`SECURITY.md`), push `main` to `origin` when ready, and create a release tag if desired. (MIT `LICENSE` added.)
- **Unverified environments (unavailable locally):** Linux GCC/Clang builds, Linux ASan+UBSan, `Makefile`, Docker `Containerfile` (unpinned `debian:bookworm-slim` base tag), remote GitHub Actions execution, `win-vs-msvc` preset, and optional standalone `libFuzzer` compilation.
- **Optional manual items:** NVDA/VoiceOver screen-reader narration, demo video recording (`docs/DEMO_SCRIPT.md`), and keeping `--checkpoint-cache` opt-in unless future hash-free delta snapshots make it beat `ddmin` at `N <= 2048`.
