# ReplayFold User Guide (`v1.0.0`)

A concise operational guide covering ReplayFold's CLI, 24/7 Flight Recorder, Workbench IDE, MCP Server, and Plugin CLI. Every command below maps to real binaries in `build/win-msvc-release/` (or `bin/` in release archives; omit `.exe` on Linux/macOS).

## 1. Core Trace Workflow (`RFTB` v1 → `RFTF` v1 → `.rfbundle` v1)

```powershell
$cli = ".\build\win-msvc-release\replayfold.exe"

# Verify integrity & causal DAG acyclicity
& $cli verify-cpg trace.rftb --check-dag

# Lossless hierarchical folding (bit-identical round-trip guaranteed)
& $cli fold-cpg trace.rftb --out trace.rftf --mode bit-identical --force

# Sublinear Merkle-accelerated diff (O(k log N))
& $cli diff-cpg baseline.rftf candidate.rftf

# Evaluate declarative .rfspec or MonitorSpec v1 JSON invariants (3-valued: exit 0/1/3)
& $cli parse-spec spec.rfspec
& $cli check-cpg trace.rftf --spec spec.rfspec --enforce-causal-order

# Create & verify tamper-evident .rfbundle v1 proof certificates (domain 0x08 binding)
& $cli bundle-create trace.rftf --spec spec.rfspec --include-tla --include-smt --out proof.rfbundle --force
& $cli bundle-verify proof.rfbundle --require-causal-order
```

Exit codes for `check-cpg` and `gate`: `0` (`PASS`/`SATISFIED`), `1` (`FAIL`/`VIOLATED`), `3` (`INCONCLUSIVE_DUE_TO_GAP`). Never treat exit `3` as passing.

## 2. Distributed Tracing & 24/7 Rolling Flight Recorder

- **Multi-node sidecar agent (`replayfold-agent`):** attaches to lock-free local shared-memory rings created via `rf_shm_create` / `rf_shm_publish` without stalling producer threads.
  ```powershell
  .\build\win-msvc-release\replayfold-agent.exe --flight-recorder `
    --window-events 4096 --window-bytes 4194304 `
    --post-trigger-events 64 --trigger-latency-us 500 `
    --ring svc_a --out-dir .\flight_out
  ```
- **External operator trigger:** `& $cli trigger --ring svc_a`
- **Multi-node stitching:** `& $cli stitch gw.rftb hub.rftb match.rftb risk.rftb --out stitched.rftb --force`
- **Isolated single-service replay:** `& $cli replay-service stitched.rftb --service matching_core --spec risk_spec.json`

When a rolling window wraps and evicts older events, ReplayFold emits an unforgeable `kDiscontinuityGap` (`kWindowWrapped`) prefix so history-dependent rules report `INCONCLUSIVE_DUE_TO_GAP` instead of falsely certifying the suffix.

## 3. Time-Travel, Counterfactual Replay & Chaos Hunting

```powershell
# Bidirectional step & key-level state delta
& $cli step trace.rftb --index 3 --watch size --watch cap

# Counterfactual "What-If" seam patch comparison (writes JSON to stdout; optional --out cf.rftb)
& $cli counterfactual trace.rftb --patches patches.json --spec spec.rfspec --out cf.rftb --force

# Systematic PCT-inspired concurrency & chaos schedule exploration
& $cli explore --workload bounded_queue --seeds 1..40 --reorder-pct 25 --drop-pct 0 --out-dir .\chaos_out --force
# Exit 1 when a violation is found (writes chaos_win.rfbundle + explore_report.json)
```

## 4. Formal Exports, Solvers, OTLP/Perfetto & CI Gate

```powershell
# Export TLA+ structural harness or QF_LIA SMT-LIB2 script
& $cli export-tla trace.rftf --spec spec.rfspec --out-dir .\tla_out --force
& $cli export-smt trace.rftf --spec spec.rfspec --out query.smt2 --force

# Safely invoke locally installed solver (returns SOLVER_UNAVAILABLE honestly if absent)
& $cli prove --bundle proof.rfbundle --solver auto

# Export/import Perfetto / Chrome Trace Event or OpenTelemetry (OTLP) JSON
& $cli export-trace trace.rftf --format otlp --out trace_otlp.json --force
& $cli export-trace trace.rftf --format chrome-trace --out trace_chrome.json --force
& $cli import-trace trace_otlp.json --format otlp --out imported.rftb --force

# Fail-closed CI regression gate with diff & p99 budgets
& $cli gate baseline.rftf candidate.rftf --spec spec.rfspec --max-diff-segments 0 --max-p99-regression-pct 10
```

## 5. Dockable Workbench IDE & Offline Case Viewer

```powershell
python tools\generate_studio_samples.py --cli $cli --out-dir .\rf-samples --large-events 131072
python tools\studio_server.py --root .\rf-samples --cli $cli --port 8787
# Open http://127.0.0.1:8787/
```

- **Presets:** *Fault Debugging*, *Distributed Services*, *Formal Verification*, *Compact*.
- **Shortcuts:** `Ctrl+Shift+P` Command Palette · `?` Shortcuts & Legend · `t` Dark/Light · `[` / `]` / `Space` Time-Travel step/play · `Alt+Shift+W` What-If · `Alt+Shift+C/S/G` Chaos / `.rfspec` / CI Gate.
- **Opt-in features (disabled by default):** `--enable-terminal` (token-authenticated) and `--allow-counterfactual` (CSRF-guarded).
- **Zero-server offline Case A/B viewer:** open [index.html](index.html) directly via `file://`, or regenerate reproducibly with `python tools/report.py --cli $cli --out docs/index.html`.

## 6. MCP Server (`replayfold-mcp`) & Plugins

- **AI agent MCP server (`19` tools):** see [MCP_GUIDE.md](MCP_GUIDE.md) for VS Code, Cursor, Claude Desktop, and Gemini CLI configs. Read-only by default; `--allow-exec` and `--allow-write` are explicit opt-ins.
- **Plugins CLI (`5` official plugins):**
  ```powershell
  & $cli plugin list --json
  & $cli plugin inspect io.replayfold.protocol-decoder
  & $cli plugin validate plugins\official\protocol-decoder
  & $cli plugin run io.replayfold.protocol-decoder decode --arg content_type=application/json --arg text='{"oid":1}'
  ```
