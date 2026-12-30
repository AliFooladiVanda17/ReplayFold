# Engineering Process & Independent Verification

> **Historical note (Milestones 0–9 snapshot):** Counts below reflect Milestone 9 (`38` exports, `7/7` Studio JS tests). For current `v1.0.0` verification totals (`27/27` CTest, `53` `rf_*` exports, `86/86` Python, `18/18` Workbench JS), see [VERIFICATION_MATRIX.md](VERIFICATION_MATRIX.md) and [STATUS.md](STATUS.md).

ReplayFold was built incrementally across Milestones 0–9 using a multi-agent engineering workflow anchored on explicit correctness contracts, atomic local Git commits, independent oracles, and strict read-only post-fix audits.

---

## 1. Multi-Agent Roles Exercised

Eight specialized custom agent roles under `.agents/agents/` were coordinated sequentially and in parallel with non-overlapping file ownership:

| Role | Primary Responsibilities |
| --- | --- |
| `cpp-architect` | Contract review, state-machine invariants, `RFTB`/`RFTF` wire formats, counterexample analysis |
| `cpp-engineer` | Core C++20 engine, CLI, `RFTB`/`RFTF` codecs, SPSC recorder, C99 SDK, PAL |
| `algorithm-engineer` | Generic `reduce.hpp` (`ddmin`, `hierarchical`, `dependency`, `probdd`, `wprobdd`), clocks, Merkle & causal reducer |
| `verification-engineer` | Independent blind oracles, regression suites, and **strict read-only post-fix audits** at every milestone gate |
| `frontend-engineer` | Offline trace viewer (`docs/index.html`) and interactive Canvas2D Studio (`workbench/`) |
| `performance-engineer` | Controlled Release benchmarks (`docs/benchmarks/RESULTS.md`, `docs/BENCHMARKS.md`) |
| `technical-writer` | Developer documentation, ADRs, integration guide, and formal model docs |
| `code-reviewer` | Independent read-only code review gates for Milestones 1–5 and Causal Core |

Every milestone remained open until a fresh read-only `verification-engineer` audit returned **`Verdict: GO`** (`0` Critical, `0` High, `0` Medium). All audit findings, remediations, and retained non-blocking Low notes are recorded transparently in [STATUS.md](STATUS.md).

## 2. Independent Verification Layers

1. **Pure-Python Reference Oracles (Zero Shared C++ Code):**
   - `tests/spec_oracle.py` & `test_spec_oracle.py` — exhaustive 16-subsequence (Case A) and 32-subsequence (Case B) contracts.
   - `tests/test_cpg_oracle.py` — independent `struct.pack('<...')` + Castagnoli CRC32C oracle for `RFTB` v1.
   - `tests/test_merkle_oracle.py` — independent `hashlib.sha256` RFC 6962 odd-promotion oracle (`0..1003` leaf counts).
   - `tests/test_formal_oracle.py` — independent monitor evaluator, S-expression SMT-LIB2 parser, TLA+ JSON validator, and `.rfbundle` tamper CLI tests.
   - `tests/test_cross_platform_golden.py` — byte-for-byte canonical equivalence across MSVC/Clang Debug/Release builds.
2. **Adversarial Fuzzing & Regression Corpus:**
   - 5 `LLVMFuzzerTestOneInput` targets (`cpg`, `rftf`, `rfbundle`, `monitor`, `c_sdk`) executed via both standalone ASan/UBSan mutation campaigns (`400,000` mutations, `detect_container_overflow=1` on ASan) and real Clang `21.1.8` `-fsanitize=fuzzer,address,undefined` (`100,000` runs, `detect_container_overflow=0` for LLVM prebuilt STL ABI mismatch).
   - Minimized/coverage-expanding `558`-input regression corpus under `tests/fuzz_corpus/` replayed on every CTest run across all 6 local build configurations (`4` Windows presets + `win-clang-asan-rel` / `win-clang-ubsan-mt`).
3. **Concurrency Chaos & Determinism Sweep:**
   - Rapid thread churn, tiny ring saturation (`ring_capacity=8`), concurrent hot-toggle flipping, `kBlock + Stop()` shutdown races, full `VerifyRftbStreamConservation` checks, and `1,600` randomized determinism seeds (`500` Case A + `500` Case B + `600` bounded-queue monitor seeds including `bug + gap` precedence).
4. **Live Browser & Security Verification:**
   - Offline viewer (`docs/index.html`): `30/30` live Chrome CDP checks, WCAG 2.2 AA contrast min `4.99:1`.
   - Interactive Studio (`workbench/`): loopback-only `127.0.0.1` bridge tests (Host/Origin, traversal, `%`/control-char, symlink/reparse, streaming stdout cap, timeout, tampered `.rfbundle`), `7/7` Node unit tests, and live headless Chrome CDP (`console_errors: []`, `131,072`-event `257` DOM nodes with switcher/drawer chrome).
5. **Out-of-Tree Packaging & ABI Verification:**
   - `cmake --install` to clean staging prefix, zero build-tree path leaks in `.cmake`/`.pc`, standalone `find_package(ReplayFold)` C99 + C++11 no-exc/no-RTTI + C++20 core consumers, `FetchContent` subproject smoke test, and `llvm-readobj --coff-exports` (`38/38` `rf_*` exports).
6. **Controlled Benchmarks:**
   - Separate Release builds (`m8-msvc-rel`, `m8-clang-rel`), anti-DCE barriers, explicit warmups where disclosed, multi-trial `p50/p95/p99/IQR/min/max`, raw JSON artifacts committed alongside generated Markdown (`558/558` table fields verified verbatim).

## 3. Honest Disclosure: Local vs. CI-Only Environments

No unavailable platform or tool run is ever fabricated. All local runs executed on **Windows 11 x64** (`MSVC 19.44.35229`, `Clang 21.1.8`, `Python 3.13.3`, `Node.js`, `Google Chrome`). The following targets are **configured in CI / starter manifests only** and remain unverified locally:
- Ubuntu/Linux (`linux-gcc-debug`, `linux-gcc-release`, `linux-clang-asan`, **`linux-clang-tsan`**) — WSL2 has no installed distributions.
- macOS (`macos-clang-debug`, `macos-clang-release`, `macos-clang-asan`, Mach-O `nm -gU` export check).
- POSIX interposition / shim compilation (`posix_wrap_bridge.c`, Linux `finstrument_bridge.c`).
- External formal solvers (`z3`, `cvc5`, `tlc` / `tla2tools.jar`).
- `pkg-config` CLI resolution, `vcpkg` port execution, `Conan 2` build, Docker `Containerfile`, 32-bit/ARM64 targets, `Makefile`, standalone `win-vs-msvc`, and remote GitHub Actions runs.

See [AI_USAGE.md](../AI_USAGE.md) for transparent AI-assistance disclosure.
