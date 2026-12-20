# Contributing to ReplayFold

Thank you for contributing to ReplayFold. Every change should keep the deterministic simulation engine, independent observer, generic reducer, and offline viewer auditable and reproducible.

## Prerequisites

- C++20 compiler (MSVC 19.44+, Clang 21+, or GCC 12+)
- CMake 3.24+ and Ninja (or Visual Studio 2022 generator on Windows)
- Python 3.11+ (stdlib only for tests, report generation, and benchmarks)
- Node.js 20+ (optional, for `node --check web/viewer.js`)

## Local Verification Commands

### Windows (PowerShell + VS 2022 BuildTools)

```powershell
cmd /c 'call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul && cmake --preset win-msvc-debug && cmake --build --preset win-msvc-debug && ctest --preset win-msvc-debug'
cmd /c 'call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul && cmake --preset win-msvc-release && cmake --build --preset win-msvc-release && ctest --preset win-msvc-release'
python -m unittest discover -s tests -p "test_*.py" -v
```

### Linux

```bash
make test
```

## Engineering Expectations

1. **Synthetic data only.** Never commit proprietary logs, employer code, personal data, or credentials.
2. **Determinism.** Do not introduce wall clocks, ambient randomness, platform hash iteration order, or host thread scheduling into simulation outcomes.
3. **Oracle independence.** Keep runtime state separate from the independent observer. Never weaken assertions or special-case a seed, rover ID, command ID, or golden trace length in the engine, reducer, or viewer.
4. **Strict schemas.** Any change to trace, verification, or report JSON must update `schemas/*.json`, `docs/TRACE.md`, and tests together.
5. **Offline viewer.** Keep `docs/index.html` reproducible via `tools/report.py` with zero external fonts, CDNs, or runtime fetches.
6. **Commit style.** Use Conventional Commits 1.0.0 (`type(scope): imperative summary`, no trailing period, <= 72-character subject) with one coherent, verified change per commit.
7. **Honest evidence.** Record actual commands executed and label unverified platforms or manual checks explicitly.

## Review Checklist

- Debug and Release builds succeed with zero new warnings.
- CTest (`test_json_trace`, `test_case_a`, `test_case_b`, `test_reduce`, `test_faults`, `test_timetravel`) and Python suites pass.
- `python tools/report.py --cli <replayfold> --out docs/index.html --check-drift` passes when viewer or engine output changes.
- Formatting respects `.clang-format` and `.editorconfig` (UTF-8, LF line endings).
