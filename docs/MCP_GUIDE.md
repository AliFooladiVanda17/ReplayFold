# ReplayFold MCP Server Guide (`replayfold-mcp`)

`replayfold-mcp` is a zero-external-dependency Model Context Protocol (MCP) server (Python 3.12+/3.13+, `stdio` JSON-RPC 2.0 + optional `127.0.0.1` Streamable HTTP) backed directly by the C++ `replayfold` CLI binary via bounded `argv` subprocesses (`shell=False`).

It is **read-only by default**, enforces explicit `--root` allowlists, and never lets an LLM certify correctness: verdicts come strictly from ReplayFold's monitor engine, Merkle roots, and `.rfbundle` v1 verifier, and missing evidence is always surfaced as `INCONCLUSIVE_DUE_TO_GAP` / `gap_obscured` / `truncated`.

## 1. Running `replayfold-mcp`

### `stdio` (Recommended for Local Agents)

```powershell
# Windows
python D:\ReplayFold\mcp\replayfold_mcp.py `
  --root D:\path\to\artifacts `
  --cli D:\ReplayFold\build\win-msvc-release\replayfold.exe
```

```sh
# Ubuntu / macOS
python3 /path/to/ReplayFold/mcp/replayfold-mcp \
  --root /path/to/artifacts \
  --cli /path/to/ReplayFold/build/linux-gcc-release/replayfold
```

All diagnostics and startup logs go strictly to `stderr`; `stdout` emits only newline-delimited JSON-RPC 2.0 frames.

### Optional Streamable HTTP (`--http`)

```sh
python3 /path/to/ReplayFold/mcp/replayfold-mcp \
  --root /path/to/artifacts \
  --cli /path/to/ReplayFold/build/linux-gcc-release/replayfold \
  --http --port 8788
```

Security invariants enforced by `--http`:
- Binds strictly to literal `127.0.0.1` (rejects `0.0.0.0`, `::`, `localhost`, and DNS names).
- Requires `Authorization: Bearer <token>` verified with `hmac.compare_digest` (auto-generated per session via `secrets.token_urlsafe(32)` and printed to `stderr`, or supplied via `REPLAYFOLD_MCP_TOKEN` >= 32 printable non-whitespace ASCII chars).
- Enforces single `Host: 127.0.0.1:<port>` and optional single `Origin: http://127.0.0.1:<port>` (rejects DNS-rebinding and cross-origin calls with `403`).
- Rejects chunked `Transfer-Encoding`, missing/duplicate/oversized `Content-Length` (> 1 MiB), non-`application/json` `Content-Type`, and concurrent bursts above 8 requests.

### Opt-In Execution & Write Gates

- Default mode is strictly **read-only**.
- `--allow-exec`: enables `replayfold_minimize_fault`, `replayfold_replay`, `replayfold_run_plugin`, and `replayfold_counterfactual`. Without it, calls return JSON-RPC error `-32001` (`permission denied`).
- `--allow-write`: enables writing `out_path` artifacts inside an allowlisted `--root` on `replayfold_export_formal` (`format="tla"` expects a directory path; `format="smt"` expects a `.smt2` file path), `replayfold_export_otel`, `replayfold_stitch_summary`, and `replayfold_minimize_fault`. Existing targets are never overwritten unless `force: true`.

## 2. Drop-In Client Configurations

Replace `<REPO>`, `<ARTIFACTS_DIR>`, and `<CLI_BIN>` with absolute paths on your machine.

### VS Code (`.vscode/mcp.json`)

```json
{
  "servers": {
    "replayfold": {
      "type": "stdio",
      "command": "python3",
      "args": [
        "<REPO>/mcp/replayfold_mcp.py",
        "--root", "<ARTIFACTS_DIR>",
        "--cli", "<CLI_BIN>"
      ]
    }
  }
}
```

*(On Windows, use `"command": "python"` and point `<CLI_BIN>` to `replayfold.exe`.)*

### Cursor (`.cursor/mcp.json`)

```json
{
  "mcpServers": {
    "replayfold": {
      "command": "python3",
      "args": [
        "<REPO>/mcp/replayfold_mcp.py",
        "--root", "<ARTIFACTS_DIR>",
        "--cli", "<CLI_BIN>"
      ]
    }
  }
}
```

### Claude Desktop (`claude_desktop_config.json`)

```json
{
  "mcpServers": {
    "replayfold": {
      "command": "python3",
      "args": [
        "<REPO>/mcp/replayfold_mcp.py",
        "--root", "<ARTIFACTS_DIR>",
        "--cli", "<CLI_BIN>"
      ]
    }
  }
}
```

### Gemini CLI (`.gemini/settings.json`)

```json
{
  "mcpServers": {
    "replayfold": {
      "command": "python3",
      "args": [
        "<REPO>/mcp/replayfold_mcp.py",
        "--root", "<ARTIFACTS_DIR>",
        "--cli", "<CLI_BIN>"
      ]
    }
  }
}
```

> Add `"--allow-exec"` only when you intentionally want the agent to execute `replayfold_replay`, `replayfold_minimize_fault`, `replayfold_run_plugin`, or `replayfold_counterfactual`.

## 3. MCP Surface Reference

### Tools

| Tool | Gate | Purpose |
| --- | --- | --- |
| `replayfold_list_artifacts` | Read-only | List `.rftf`, `.rftb`, `.cpg`, `.jsonl`, `.json`, `.rfspec`, `.rfbundle` files inside `--root` |
| `replayfold_trace_summary` | Read-only | Event count, actors, fold metadata, RFC 6962 Merkle root, gap/truncation/lossy flags, optional monitor/bundle summary |
| `replayfold_query_blocks` | Read-only | Bounded LOD block summaries (`limit` 1–256) over `.rftf`/`.rftb` |
| `replayfold_expand_range` | Read-only | Bounded event slice (`count` 1–128) and crossing causal edges |
| `replayfold_check_invariants` | Read-only | Evaluate `MonitorSpec` v1 or `.rfspec` (`SATISFIED`, `VIOLATED`, `INCONCLUSIVE_DUE_TO_GAP`, or `CONFLICT` on bundle disagreement) |
| `replayfold_causal_cone` | Read-only | Earliest violating event and bounded backward causal cone (`truncated`, `gap_obscured`) |
| `replayfold_diff_traces` | Read-only | Merkle-accelerated diff with first-divergence before/after snapshots |
| `replayfold_verify_bundle` | Read-only | Verify `.rfbundle` v1 Merkle root, domain-`0x08` binding, `require_causal_order`, and expected hashes |
| `replayfold_stitch_summary` | Read-only (write if `out_path`) | Stitch per-service `.rftb` traces (or inspect stitched trace) and report links, duplicates, orphans, and gaps |
| `replayfold_export_formal` | Read-only preview (write if `out_path`) | Generate bounded TLA+ or SMT-LIB2 verification snippets (`out_path` is a directory for `tla` and `.smt2` file for `smt`) |
| `replayfold_minimize_fault` | `--allow-exec` (+ `--allow-write` for `out_path`) | Run generic reducer (`single_delete`, `ddmin`, `hierarchical`, `dependency`, `probdd`, `wprobdd`) on `.jsonl` |
| `replayfold_replay` | `--allow-exec` | Replay `.jsonl` (`faulty`/`fixed`) or isolated `.rftb` service trace (`replay-service`) |
| `replayfold_list_plugins` | Read-only | List discovered plugins, capability grants, and declared UI commands/panels |
| `replayfold_run_plugin` | `--allow-exec` | Run an allowlisted plugin command (`run_external_tool` plugins remain capability-gated) |
| `replayfold_time_travel_step` | Read-only | Return bidirectional state snapshot, key-level delta, and optional watch keys at step `i` |
| `replayfold_counterfactual` | `--allow-exec` | Apply deterministic seam patch list and return RFC 6962 Merkle + monitor verdict delta |
| `replayfold_parse_spec` | Read-only | Parse and validate `.rfspec` DSL or JSON monitor spec with `line:col` diagnostics |
| `replayfold_gate_report` | Read-only | Evaluate baseline vs candidate CI regression gate (fail-closed) and emit JSON/PR Markdown |
| `replayfold_export_otel` | Read-only preview (write if `out_path`) | Export `.rftb`/`.rftf` trace to Perfetto/Chrome Trace Event JSON or OTLP JSON |

### Resources

- `replayfold://workspace/artifacts` — allowlisted workspace artifact index
- `replayfold://artifact/<encoded-rel-path>/summary` — bounded JSON summary (template: `replayfold://artifact/{path}/summary`; multi-root URIs use `@root<index>/<rel-path>`)

### Prompts

- `diagnose-fault` (`trace`, optional `spec`)
- `compare-regression` (`baseline_trace`, `candidate_trace`)
- `audit-proof-bundle` (`bundle`, optional `expected_spec_hash`, optional `expected_root`)
- `trace-distributed-incident` (`traces` CSV, optional `spec`)

## 4. Security Defenses

- **Allowlisted roots only**: server refuses to start without `--root <dir>`.
- **Path hardening**: rejects `..`, leading `/` or `~`, `\`, `:`, NUL/control bytes, `%` (including double-encoded `%252e`), Windows reserved device names (`CON`, `PRN`, `AUX`, `NUL`, `CONIN$`, `CONOUT$`, `CLOCK$`, `COM0–9`, `LPT0–9`), trailing dots/spaces, symlinks, NTFS reparse points/junctions, and non-regular files.
- **Strict JSON-RPC 2.0**: rejects invalid UTF-8, duplicate object keys, `NaN`/`Infinity`, oversized frames (> 1 MiB), empty or oversized batches (> 16), and unknown tool/prompt arguments.
- **Bounded subprocess I/O**: `subprocess.Popen(..., shell=False, stdin=DEVNULL)` with capped stdout (4 MiB) / stderr (64 KiB) drain threads, hard deadline, `proc.kill()` on timeout/overflow, and `REPLAYFOLD_MCP_TOKEN` stripped from child env.
