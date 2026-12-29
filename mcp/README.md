# ReplayFold MCP Server (`replayfold-mcp`)

Zero-dependency Python 3.12+/3.13+ Model Context Protocol (MCP) server exposing ReplayFold traces, folded `.rftf` LOD blocks, MonitorSpec v1 verdicts, backward causal cones, RFC 6962 Merkle diffs, `.rfbundle` v1 verification, distributed stitching, formal exports, and opt-in fault minimization/replay to AI coding agents.

## Quick Start

### 1. `stdio` Transport (Default — Read-Only)

```powershell
python mcp/replayfold_mcp.py --root D:\path\to\traces --cli build\win-msvc-release\replayfold.exe
```

POSIX:

```sh
python3 mcp/replayfold-mcp --root /path/to/traces --cli build/linux-gcc-release/replayfold
```

Or install cleanly with zero third-party packages:

```sh
pip install ./mcp
replayfold-mcp --root /path/to/traces --cli /path/to/replayfold
```

### 2. Optional Localhost Streamable HTTP Transport (`127.0.0.1` Only)

```sh
python3 mcp/replayfold_mcp.py --root /path/to/traces --cli /path/to/replayfold --http --port 8788
```

A per-session cryptographic bearer token (`REPLAYFOLD_MCP_TOKEN=...`) is printed to `stderr` (never `stdout`). Clients must pass `Authorization: Bearer <token>`, single `Host: 127.0.0.1:<port>`, and matching `Origin` if sent.

## Security Flags

| Flag | Default | Effect |
| --- | --- | --- |
| `--root <dir>` | *(required, repeatable)* | Explicit workspace allowlist. Symlinks, NTFS reparse points/junctions, `..`, UNC/device paths, `%` tricks, and non-regular files are rejected. |
| `--allow-exec` | `false` | Enables `replayfold_minimize_fault`, `replayfold_replay`, `replayfold_run_plugin`, and `replayfold_counterfactual`. Without it, calls return JSON-RPC error `-32001`. |
| `--allow-write` | `false` | Enables writing files via `out_path` on `replayfold_export_formal` (directory for `tla`, `.smt2` file for `smt`), `replayfold_export_otel`, `replayfold_stitch_summary`, and `replayfold_minimize_fault`. |
| `--timeout <sec>` | `30` | Hard subprocess deadline (with `proc.kill()` on timeout or stdout cap overflow). |

## Client Configurations

See [docs/MCP_GUIDE.md](../docs/MCP_GUIDE.md) for copy-paste configs for **VS Code**, **Cursor**, **Claude Desktop**, and **Gemini CLI**, plus the full tool/resource/prompt reference.
