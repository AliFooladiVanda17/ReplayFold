# ReplayFold v0.1.0

**ReplayFold `v0.1.0` delivers an end-to-end, zero-dependency deterministic trace recording, equivalence-preserving folding, fault minimization, formal verification, and interactive inspection toolchain in one MIT-licensed package.** It embeds cleanly into both greenfield ISO C++20 services and huge legacy C99/C++11+ codebases via an ABI-stable C99 SDK (`38` `rf_*` exports, zero leaked C++ symbols). Every stage preserves strict determinism and honest discontinuity accounting so dropped events or truncated payloads can never masquerade as a clean proof.

---

## Release Highlights

- **Lock-Free CPG Recorder (`RFTB` v1):** Per-thread cache-line-padded 512 B SPSC ring buffers (zero hot-path heap allocations, zero global recording mutex), Castagnoli CRC32C framing, sparse `VectorClock` and Almeida–Shoker–Baquero `IntervalTreeClock` support, and explicit `kDiscontinuityGap` markers.
- **Equivalence-Preserving Folding & RFC 6962 Merkle Diffing (`RFTF` v1):** Bit-identical hierarchical loop-RLE + bounded Re-Pair folding (`unfold(fold(T)) == T`), SHA-256 RFC 6962 odd-promotion Merkle commitments (`ChunkStore` deduplication), and sublinear `O(k log N)` `diff-cpg`.
- **Deterministic Seam Replay & Causal `ddmin`:** Classic Case A (`retry`) and Case B (`dispatch`) discrete-event simulators with time travel and checkpoint cache, generic reducers (`single_delete`, `ddmin`, `hierarchical`, `dependency`, `probdd`, `wprobdd`), and happens-before-closed causal HDD `ddmin` with `1`-minimality verification.
- **Formal Monitors, Exporters & `.rfbundle` v1:** 10 composable 3-valued monitor rule kinds (`satisfied` / `violated` / `inconclusive_due_to_gap`), TLA+ / TLC structural trace exporter (`trace.ndjson` + `TraceSpec.tla`), QF_LIA SMT-LIB2 exporter, and domain-`0x08` Merkle-bound tamper-evident `.rfbundle` v1 proof certificates.
- **ABI-Stable C99 & Legacy C++11–23 SDK:** Strict `struct_size` / `abi_version` validation, `errno` / `GetLastError()` preservation, zero exceptions/STL crossing `extern "C"`, `REPLAYFOLD_DISABLE=1` compile-out, dormant runtime hot-toggle, `legacy_shims.h`, and optional isolated interposition bridges.
- **Interactive Canvas2D Studio & Offline Viewer:** Hardened `127.0.0.1`-only Studio UI with 1-click sample switcher, color-blind-safe semantic status badges with icons, collapsible Inspector drawer, `?` Shortcuts & Visual Legend dialog, Dark/Light themes, and copy-to-clipboard buttons — plus the standalone `file://` Case A/B viewer (`docs/index.html`).

---

## Quick Install & 60-Second Verification

### 1. Download & Verify SHA-256

Download the archive for your platform alongside `SHA256SUMS.txt`:

```powershell
# Windows (PowerShell)
Get-FileHash replayfold-0.1.0-windows-x64.zip -Algorithm SHA256
# Compare against SHA256SUMS.txt, then extract (creates .\replayfold-0.1.0-windows-x64\):
Expand-Archive replayfold-0.1.0-windows-x64.zip -DestinationPath .
```

```bash
# Ubuntu Linux / macOS (creates ./replayfold-0.1.0-linux-x64/ or ./replayfold-0.1.0-macos-arm64/)
sha256sum -c --ignore-missing SHA256SUMS.txt   # Linux
shasum -a 256 -c --ignore-missing SHA256SUMS.txt # macOS
tar -xzf replayfold-0.1.0-linux-x64.tar.gz     # or: tar -xzf replayfold-0.1.0-macos-arm64.tar.gz
```

### 2. Run CLI & Launch Local Studio

```powershell
cd replayfold-0.1.0-windows-x64
.\bin\replayfold.exe --version
python studio\generate_studio_samples.py --cli .\bin\replayfold.exe --out-dir .\samples --large-events 131072
.\bin\replayfold.exe bundle-verify .\samples\bounded_queue_fail.rfbundle --require-causal-order
python studio\studio_server.py --root .\samples --cli .\bin\replayfold.exe --port 8787
# Open http://127.0.0.1:8787/
```

### 3. Embed via CMake `find_package(ReplayFold CONFIG REQUIRED)`

```cmake
find_package(ReplayFold CONFIG REQUIRED)
target_link_libraries(my_app PRIVATE ReplayFold::c_shared) # or ReplayFold::c_static / ReplayFold::core
```

Configure with `-DCMAKE_PREFIX_PATH=/path/to/replayfold-0.1.0-<os>-<arch>`. See [docs/LEGACY_INTEGRATION_GUIDE.md](https://github.com/AliFooladiVanda17/ReplayFold/blob/v0.1.0/docs/LEGACY_INTEGRATION_GUIDE.md) and [docs/C_SDK.md](https://github.com/AliFooladiVanda17/ReplayFold/blob/v0.1.0/docs/C_SDK.md) for C99, C++11–23 no-exc/no-RTTI, `REPLAYFOLD_DISABLE=1`, and shim examples.

---

## Verified Performance Snapshot

Verbatim from [docs/BENCHMARKS.md](https://github.com/AliFooladiVanda17/ReplayFold/blob/v0.1.0/docs/BENCHMARKS.md) (raw artifacts: [m8_raw_msvc.json](https://github.com/AliFooladiVanda17/ReplayFold/blob/v0.1.0/docs/benchmarks/m8_raw_msvc.json), [m8_raw_clang.json](https://github.com/AliFooladiVanda17/ReplayFold/blob/v0.1.0/docs/benchmarks/m8_raw_clang.json)). Measured on Windows 11 `x64`, 13th Gen Intel(R) Core(TM) i7-13650HX (`20` logical CPUs), Git SHA `ff17d55` (`dirty=false`).

| Metric | MSVC Release (`m8-msvc-rel`) | Clang Release (`m8-clang-rel`) |
| --- | ---: | ---: |
| Hot-path native baseline (p50 `ns/op`) | `0.557` | `0.164` |
| Hot-path runtime-disabled hot-toggle (p50 `ns/op`) | `1.088` | `0.164` |
| Hot-path active C99 `rf_recorder_record_op` (p50 `ns/op`, `300,000` deliv / `0` drop) | `515.075` | `393.750` |
| Hot-path active C++ `Recorder::RecordOp` (p50 `ns/op`, `300,000` deliv / `0` drop) | `503.560` | `406.850` |
| `16`-thread `NullSink` recording (p50 `ev/s`, `4,000,000` deliv / `0` drop) | `5,374,595.898` | `7,386,724.579` |
| `1M` `tight_loop` fold (`70,078,268 B` → `67,530 B`) | `1037.735x` (`2848.507 ms`) | `1037.735x` (`2714.222 ms`) |
| `1M` `rpc_messaging` fold (`79,765,768 B` → `1,414,718 B`) | `56.383x` (`2511.575 ms`) | `56.383x` (`2478.209 ms`) |
| `1M` `concurrent_sm` fold (`89,936,964 B` → `51,560,874 B`) | `1.744x` (`4705.944 ms`) | `1.744x` (`4725.274 ms`) |
| Sublinear Merkle `Diff` on `1M` (`1` mutated event, `47` comps / `24` pruned) | `9.236–10.706 ms` p50 | `8.522–10.143 ms` p50 |
| Causal reduction (`1,024 → 6`, `7` evals, `causal_one_minimal=true`) | `0.216 ms` p50 | `0.214 ms` p50 |
| Monitor throughput (`100k` bounded-queue events, p50 `ev/s`) | `524,717.059` | `586,405.364` |
| `.rfbundle` v1 verify (`1k` ev, `recheck=true`, p50 `ms`) | `7.931` | `7.439` |
| Cold CLI `studio-summary` (`131,072` ev / `1,000,000` ev, p50 `ms`) | `161.207` / `1821.464` | `158.017` / `1793.291` |

---

## Package Contents & Platform Support Matrix

Each release archive extracts to `replayfold-<version>-<os>-<arch>/` containing `bin/`, `include/replayfold/`, `lib/` (`cmake/ReplayFold/`, `pkgconfig/`), `studio/` (Canvas2D UI, `studio_server.py`, `generate_studio_samples.py`, and `support/`), `examples/legacy_integration/`, `README.md`, `CHANGELOG.md`, `LICENSE`, and `SECURITY.md`.

| Artifact | Platform & Toolchain | Verification Status |
| --- | --- | --- |
| `replayfold-0.1.0-windows-x64.zip` | Windows `x64` (MSVC `19.44`) | **Verified locally** (`scripts/package_release.py --verify-package`, `23/23` CTest, `62/62` Python, `7/7` JS) |
| `replayfold-0.1.0-linux-x64.tar.gz` | Ubuntu `x64` (GCC / Clang, `TSan` in CI) | **Automated in `.github/workflows/release.yml`** (CI-configured; WSL2 unavailable locally) |
| `replayfold-0.1.0-macos-arm64.tar.gz` | macOS `arm64` (AppleClang, `macos-14`) | **Automated in `.github/workflows/release.yml`** (CI-configured; macOS unavailable locally) |

*Note: External formal solvers (`z3`, `cvc5`, `tlc` / `tla2tools.jar`) are optional user-installed tools; exporters are verified against an independent Python reference oracle (`tests/test_formal_oracle.py`).*

---

## Known Limitations & Roadmap

- Replay is bounded to explicit seams (clock, entropy, schedule, I/O, env) — ReplayFold does not perform arbitrary native OS thread/kernel-level deterministic replay.
- Windows MSVC `14.44` STL enforces a C++14 floor for `replayfold.hpp` (`-std=c++11` is CI-configured on Linux/macOS).
- Custom `rf_allocator_t` covers the 4 SDK-owned handle objects; internal C++20 core containers outside the steady-state hot path use standard `operator new`.
- `vcpkg` (`REF`/`SHA512` placeholders) and `Conan 2` manifests are starter templates; remote execution of Linux `TSan`, macOS AppleClang, and Docker `Containerfile` runs on GitHub Actions upon tagging.
- **Planned post-`0.1.0`:** published `vcpkg`/Conan registry entries, multi-consumer recorder throughput scaling, automated external `z3`/`tlc` CI validation job, and narrated demo video.

See [CHANGELOG.md](https://github.com/AliFooladiVanda17/ReplayFold/blob/v0.1.0/CHANGELOG.md), [VERIFICATION_MATRIX.md](https://github.com/AliFooladiVanda17/ReplayFold/blob/v0.1.0/docs/VERIFICATION_MATRIX.md), and [LIMITATIONS.md](https://github.com/AliFooladiVanda17/ReplayFold/blob/v0.1.0/docs/LIMITATIONS.md) for complete details.
