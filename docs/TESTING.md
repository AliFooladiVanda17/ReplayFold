# ReplayFold Testing & Verification

> **Historical baseline note:** Detailed per-executable tables below cover the original `6` Case A/B simulation test binaries. For the complete `v1.0.0` matrix (`27/27` CTest executables across all 6 configs, `86/86` Python, `18/18` Workbench JS, Python/TS SDKs, and packager), see [VERIFICATION_MATRIX.md](VERIFICATION_MATRIX.md) and [STATUS.md](STATUS.md).

ReplayFold separates specification verification (independent Python oracle), C++20 unit/integration suites (CTest), end-to-end CLI checks (Python stdlib `unittest`), and optional AI adapter tests.

See [STATUS.md](STATUS.md) for the recorded verification snapshot and [DESIGN.md](DESIGN.md) for verdict semantics (`clean`, `target_reproduced`, `different_failure`, `invalid_history`, `malformed_input`, `resource_exhaustion`).

## 1. Test Suites

### Independent Black-Box Specification Oracle
- [tests/spec_oracle.py](../tests/spec_oracle.py) and [tests/test_spec_oracle.py](../tests/test_spec_oracle.py) (`30` `unittest` methods).
- Written independently of the C++ simulator directly from the contract (note: `spec_oracle.py` uses earlier internal labels such as `invariant="idempotent_step_retry"` and `rover="rover:0"`, while C++ emits `invariant="duplicate_command_moved"` and `actor="0"`; parity tests in `test_cli.py` compare verdict classifications and event sequences).
- Checks empty traces, golden Case A/B sequences, all `16` Case A ordered subsequences (`4 invalid_history, 11 clean, 1 target_reproduced` faulty; `4/12/0` fixed), all `32` Case B ordered subsequences (`16/15/1` faulty; `16/16/0` fixed), repeated `SAVE` after faulty `RESTART`, invalid IDs, and negative oracle controls.

### C++20 CTest Suites ([tests/CMakeLists.txt](../tests/CMakeLists.txt))
Six executables (`49` `RunTest` registrations total):

| CTest Executable | `RunTest` Count | Key Coverage |
| --- | ---: | --- |
| `test_json_trace` | 12 | Valid golden/dispatch traces, empty trace, UTF-8 BOM/overlong/surrogates, duplicate keys after unescaping, strict RFC 8259, canonical 64-bit decimal strings, line endings/duplicates/`emit_tick`, unknown fields, resource limits, queue-limit bounds, `WriteFileAtomic`, numeric canonical ordering, escaping round-trip |
| `test_case_a` | 8 | Golden positions (`1,1,1,2` vs `1,1,1,1`), all 16 subsequences, repeated `SAVE` / reusable checkpoints, invalid command/checkpoint histories, `interrupted_write` & `drop`, `--validate-full-history`, shifted IDs / competing failure / equal ticks, clean divergence & determinism |
| `test_case_b` | 6 | Golden sequence & diagnostic metadata, all 32 subsequences + empty, invalid/dropped/future/non-release refs & actor mismatch, self-overwrite / multi-bay / large IDs, single-rover filter failure & competing incumbent rejection, 100-rover warehouse reduction & `--validate-full-history` |
| `test_reduce` | 11 | Empty/singleton, 512→4 `ddmin` & `single_delete`, 1-minimal ≠ global shortest, non-monotonicity & `final_verify` restart, rejection/abort statuses, budgets/cancellation/truncation, `hierarchical` & `dependency`, adversarial dependency provider, large-ID `verification.v1` JSON, `ReduceSequenceWithBaseline` |
| `test_faults` | 8 | Restart, delay, duplication, out-of-order & equal-tick numeric ordering, drop & outage, interrupted snapshot write, simulated queue-limit overflow, generator review regressions |
| `test_timetravel` | 4 | Case A & B step/seek/back, `UpdateTrace` checkpoint invalidation, `PrefixCheckpointCache` hits/mismatches/fault-tag/LRU, full `ddmin` cold-vs-cached parity |

### Python E2E CLI Suite ([tests/test_cli.py](../tests/test_cli.py))
`10` `unittest` methods exercising the compiled `replayfold` binary via subprocess (`REPLAYFOLD_BIN`, defaulting to `build/win-msvc-release/replayfold.exe`):

- `--help` and `--version`
- Full Case A workflow (`generate`, `replay`, `reduce`, `compare`, `export-test`, `report`) in paths with spaces
- Case A & Case B report XSS safety (`</script><img src=x onerror=alert(1)>` in `actor` and `bay`)
- Exhaustive parity on all 16 Case A and 32 Case B subsequences against `spec_oracle.py`
- Empty traces, `--expect` flag exit-code parity, malformed input `(line, col)` diagnostics
- Case B 100-rover warehouse workflow and `export-test` negative controls (stub CLIs claiming `clean` for faulty policy or `target_reproduced` for fixed policy must **fail** the exported `test_regression.py`)
- Profiles (`standard`, `competing`, `clean`, `drop`, `interrupted`, `overflow`) and `--checkpoint-cache` CLI parity & stderr counter output
- Milestone 1 review regressions: no-arg exit `2`, `--budget 0` & `--budget 1` (exit `12`, `one_minimal_verified = false`), `--out == --verification-out`, missing parent directory, clean non-empty trace leaving `--out` untouched, and Windows Unicode paths (`café_测试`)

### Optional AI Adapter Suite ([tests/test_ai_adapter.py](../tests/test_ai_adapter.py))
`3` `unittest` methods covering [tools/ai_adapter.py](../tools/ai_adapter.py):
- Disabled-by-default CLI exit `2`, external provider blocked (`No data was transmitted`), `RuntimeError` when `allow_external=False`
- `MockDeterministicAdapter` validation of `retry` and `dispatch` candidates through the real CLI (`real_model_exercised == False`)
- Rejection of unsupported `event_id` hypotheses (`ValueError`) and malformed candidate traces (`malformed_input`)

Note: `docs/STATUS.md` recorded the `40/40` Python run (`30` oracle + `10` CLI) at commit `f95a951`, before `test_ai_adapter.py` was added in Milestone 5. Do not conflate those `3` tests with the recorded `40/40` total.

## 2. Locally Verified vs CI-Configured / Unverified

Exact counts from [STATUS.md](STATUS.md) (Windows 11, PowerShell `5.1.26100.10248`):

| Check | Status | Evidence / Result |
| --- | --- | --- |
| Windows MSVC `19.44.35229` Debug (`win-msvc-debug`) | **Locally verified** | Built with 0 warnings; CTest `7/7` executables (`100%`, incl. `test_fuzz_smoke`) passed |
| Windows MSVC `19.44.35229` Release (`win-msvc-release`) | **Locally verified** | Built with 0 warnings; CTest `7/7` executables (`100%`) passed |
| Windows Clang `21.1.8` Debug & Release (`win-clang-debug`, `win-clang-release`) | **Locally verified** | Built with 0 warnings; CTest `7/7` executables (`100%`) passed |
| Windows Clang `21.1.8` ASan & UBSan (`win-clang-asan-rel`, `win-clang-ubsan-mt`) | **Locally verified** | CTest `7/7` executables passed (`13.69s` / `41.70s`), 0 bugs/UB |
| Formatting (`clang-format --dry-run --Werror`) | **Locally verified** | Exit `0` across `core/`, `sdk/`, `cli/`, `tests/`, `benchmarks/`, and `examples/` |
| Python `3.13.3` (`test_spec_oracle` + `test_cli` + `test_report` + `test_ai_adapter`) | **Locally verified** | `50/50` passed (`14.968s`: `30` oracle + `10` CLI + `6` `report.py` + `4` AI adapter) |
| VS multi-config (`win-vs-msvc`) | **Not verified locally** | Preset exists in [CMakePresets.json](../CMakePresets.json) |
| Linux GCC Debug & Release (`linux-gcc-debug`, `linux-gcc-release`) | **CI-configured only** | In [.github/workflows/ci.yml](../.github/workflows/ci.yml); WSL unavailable (`E_ACCESSDENIED`) |
| Linux Clang ASan + UBSan (`linux-clang-asan`) | **CI-configured only** | In [.github/workflows/ci.yml](../.github/workflows/ci.yml); not executed locally |
| Docker [packaging/Containerfile](../packaging/Containerfile) (`debian:bookworm-slim`) | **Unverified locally** | Docker unavailable on this host (unpinned base tag) |
| Remote GitHub Actions workflow | **Never executed remotely** | Local Git repository only; no remote configured |
| GNU Make wrapper ([Makefile](../Makefile)) | **Unverified locally** | GNU Make unavailable on Windows |
| Live browser / WCAG 2.2 AA viewer checks & `docs/index.html` drift | **Locally verified (CDP + WCAG)** | `30/30` live headless Chrome CDP checks, `0` console/external errors, automated contrast min `4.99:1`, `3` real PNGs under `docs/assets/`, `report.py --check-drift` pass (`348,539` bytes); manual NVDA/VoiceOver narration pending |

## 3. Running Locally (Windows PowerShell)

```powershell
# Configure, build, and run CTest (MSVC Release; run inside vcvars64.bat environment)
cmake --preset win-msvc-release
cmake --build --preset win-msvc-release
ctest --preset win-msvc-release

# Run Python suites against the built CLI
$env:REPLAYFOLD_BIN = "D:\ReplayFold\build\win-msvc-release\replayfold.exe"
python -m unittest discover -s tests -p "test_*.py" -v
```

On Linux (CI or compatible host): `make test` wraps `linux-gcc-debug` configure/build/CTest and Python discovery.

## 4. Verdict Semantics in Tests

Tests intentionally distinguish outcomes rather than treating all failures as equivalent:
- `clean` (`0`): valid history, no invariant violation.
- `target_reproduced` (`10`): valid history up to violation matching `FailureKey`.
- `different_failure` (`11`): valid violation with a non-matching `FailureKey` (rejected by reducer).
- `invalid_history` (`3`): valid JSON/schema violating model legality (rejected by reducer).
- `malformed_input` (`2`): invalid CLI flags, JSON/UTF-8, schema mismatch, or refused overwrite.
- `resource_exhaustion` (`4`): documented limit or simulated queue limit exceeded.
