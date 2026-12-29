# Contributing to ReplayFold

Thank you for contributing to ReplayFold. Every change should keep the deterministic simulation engine, binary causal trace codecs, formal monitors, C99 ABI SDK, and offline/local Studio viewers auditable, reproducible, and free of third-party C++ runtime dependencies.

## Branching & Commit Workflow

- **Never commit directly to `main`.** Branch from `main` using a descriptive branch name (e.g., `feat/<topic>`, `fix/<topic>`, `polish/<topic>`, `docs/<topic>`).
- Use [Conventional Commits 1.0.0](https://www.conventionalcommits.org/en/v1.0.0/):
  `type(scope): imperative summary` (lowercase type, no trailing period, <= 72-character subject).
- Keep commits small, atomic, and independently verified (`git diff --cached --check`).
- Never commit proprietary traces, credentials, `dist/` archives, or agent config modifications under `.agents/`.

## Prerequisites

- C++20 compiler (MSVC 19.44+, Clang 21+, or GCC 12+)
- CMake 3.24+ and Ninja (or Visual Studio 2022 generator on Windows)
- Python 3.11+ (standard library only for tests, oracles, Studio bridge, and reports)
- Node.js 20+ (for `node --check` and `node --test tests/test_studio_core.mjs`)
- `clang-format` (for formatting checks matching `.clang-format`)

## Local Verification Commands

### Windows (PowerShell + VS 2022 BuildTools)

```powershell
# All 4 Windows CMake presets (Debug & Release, MSVC & Clang)
cmd /c 'call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul && cmake --preset win-msvc-debug && cmake --build --preset win-msvc-debug && ctest --preset win-msvc-debug --output-on-failure'
cmd /c 'call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul && cmake --preset win-msvc-release && cmake --build --preset win-msvc-release && ctest --preset win-msvc-release --output-on-failure'
cmd /c 'call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul && cmake --preset win-clang-debug && cmake --build --preset win-clang-debug && ctest --preset win-clang-debug --output-on-failure'
cmd /c 'call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul && cmake --preset win-clang-release && cmake --build --preset win-clang-release && ctest --preset win-clang-release --output-on-failure'

# Local ASan & UBSan build configurations (when configured under build/)
ctest --test-dir build/win-clang-asan-rel --output-on-failure
ctest --test-dir build/win-clang-ubsan-mt --output-on-failure

# Python oracle & integration suite (86 tests)
$env:REPLAYFOLD_BIN = "D:\ReplayFold\build\win-msvc-release\replayfold.exe"
python -m unittest discover -s tests -p "test_*.py" -v

# Workbench JS syntax & unit tests (18 tests)
node --check workbench/studio_core.js
node --check workbench/studio.js
node --test tests/test_studio_core.mjs
```

### Linux (CI-Configured)

```bash
cmake --preset linux-gcc-release && cmake --build --preset linux-gcc-release && ctest --preset linux-gcc-release --output-on-failure
cmake --preset linux-clang-asan && cmake --build --preset linux-clang-asan && ctest --preset linux-clang-asan --output-on-failure
cmake --preset linux-clang-tsan && cmake --build --preset linux-clang-tsan && ctest --preset linux-clang-tsan --output-on-failure
```

## Engineering Expectations

1. **Synthetic data only.** Never commit proprietary logs, employer code, personal data, or credentials.
2. **Determinism.** Do not introduce wall clocks, ambient randomness, platform hash iteration order, or host thread scheduling into simulated outcomes.
3. **Oracle independence & gap honesty.** Keep runtime state separate from observers/monitors. Never certify `satisfied` across a `kDiscontinuityGap` or tainted scope, and never special-case golden seeds or IDs.
4. **C99 ABI discipline.** Keep zero C++ types, STL containers, or exceptions crossing `extern "C"` in `sdk/c/include/replayfold/replayfold_c.h` (`struct_size` + `abi_version` validated on every descriptor).
5. **Offline / loopback UI security.** Keep zero external CDNs, fonts, `innerHTML`, or `'unsafe-inline'` CSP relaxations in `web/` and `workbench/`.
6. **Honest evidence.** Record exact commands run, real measured timings, and explicitly label CI-only or unavailable platforms/tools.

## Pre-PR Checklist

- Zero new compiler warnings across all tested builds (`27/27` CTest each).
- Python oracle/bridge suite (`86/86`) and Node Workbench tests (`18/18`) pass.
- `clang-format --dry-run --Werror` passes on edited C/C++ files.
- `python tools/report.py --check-drift` passes when `web/` or offline viewer output changes.
- Line endings match `.gitattributes` and `.editorconfig` (UTF-8, LF default; CRLF for `.bat`/`.cmd`/`.ps1`).
