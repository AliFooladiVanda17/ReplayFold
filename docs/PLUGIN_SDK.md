# ReplayFold Plugin SDK Guide

Extend ReplayFold's static/dynamic analysis, OS telemetry, protocol decoders, and Workbench `Plugins` menus without modifying core code.

## 1. Two Execution Models

| Runtime | Use Case | Isolation & Export Contract |
| --- | --- | --- |
| `jsonrpc_process` | Analyzers, XML/log importers, OS collectors (any language) | Crash-isolated child process over newline-delimited JSON-RPC 2.0 stdin/stdout (`argv`-only, `shell=False`, scrubbed env, bounded stdout/stderr, hard deadline + kill) |
| `native_c_abi` | High-speed payload decoders (`plugins/sdk/rf_plugin_v1.h`) | In-process ISO C99 shared library exporting **only** `rf_plugin_init_v1` (PE / ELF `.map` / Mach-O `.exp`), caller-owned buffers, zero C++/STL/exceptions |

## 2. Manifest (`plugin.json`)

Every plugin lives in its own directory containing `plugin.json`:

```json
{
  "id": "io.example.hello",
  "name": "Hello Plugin",
  "version": "1.0.0",
  "api_version": 1,
  "runtime": "jsonrpc_process",
  "entrypoint": "hello_plugin.py",
  "checksum_sha256": "<optional 64-hex SHA-256>",
  "capabilities": ["read_trace", "ui_contribute"],
  "ui": {
    "commands": [
      {
        "id": "say_hi",
        "title": "Run Hello Check",
        "capability": "read_trace",
        "params_schema": {"type": "object"}
      }
    ],
    "menus": [
      {
        "path": "Plugins/Examples/Hello",
        "command": "say_hi",
        "context": "global"
      }
    ],
    "panels": [
      {
        "id": "hello_panel",
        "title": "Hello Findings",
        "default_region": "bottom",
        "view_type": "diagnostics"
      }
    ]
  }
}
```

### Security Rules (Deny-by-Default)

- **Capabilities:** `read_trace`, `write_annotations`, `ingest_events`, `decode_payload`, `run_external_tool`, `ui_contribute`. Any undeclared or disabled capability fails closed.
- **Entrypoint confinement:** strictly relative POSIX path inside the plugin directory; rejects `..`, `\`, `:`, `%`, leading `/` or `~`, Windows reserved names, symlinks, and NTFS reparse points/junctions.
- **Integrity:** optional `checksum_sha256` / `checksums_sha256.{windows,linux,macos}` verified both at discovery and immediately before execution.
- **Execution gating:** commands requiring `run_external_tool` fail closed unless the caller passes `--allow-exec` (both CLI and `replayfold-mcp`).
- **Declarative UI only:** `view_type` is restricted to `table`, `timeseries`, `diagnostics`, or `kv_inspector` (zero raw untrusted HTML).

## 3. Build a JSON-RPC Plugin (5 Minutes)

Read one JSON line from `stdin`, check `granted_capabilities`, and write one JSON-RPC 2.0 response line to `stdout`:

```python
import json, sys

req = json.loads(sys.stdin.readline())
params = req.get("params") or {}
if "read_trace" not in (params.get("granted_capabilities") or []):
    resp = {"jsonrpc": "2.0", "id": req.get("id"), "error": {"code": -32001, "message": "denied"}}
else:
    resp = {"jsonrpc": "2.0", "id": req.get("id"), "result": {"ok": True}}
sys.stdout.write(json.dumps(resp) + "\n")
sys.stdout.flush()
```

Validate and run:

```sh
replayfold plugin validate ./my-plugin --json
replayfold plugin list --plugin-dir ./plugins_root --json
replayfold plugin run io.example.hello say_hi --plugin-dir ./plugins_root --json
```

## 4. Build a Native C99 ABI Plugin

Include `plugins/sdk/rf_plugin_v1.h`, define `RF_PLUGIN_EXPORTS=1`, link with `plugins/sdk/rf_plugin.map` (Linux ELF) or `plugins/sdk/rf_plugin.exp` (macOS Mach-O), and export only `rf_plugin_init_v1`. Verify single-symbol export hygiene with `llvm-readobj --coff-exports` (Windows) or `nm -D` / `nm -gU` (POSIX).

Native plugins run **in-process** and are checked against `granted_capabilities` (cannot self-escalate beyond manifest/policy). Because v1.0 descriptors carry no per-instance context pointer, the ReplayFold host serializes calls to native v1.0 modules. On Windows, entrypoint pinning holds a `FILE_SHARE_READ` handle across verification and load/spawn; on POSIX, checksum-pinned single-file entrypoints are staged into a private `0700` temp directory (`O_CLOEXEC`, `fchmod(0500)`) requiring an `exec`-mounted `/tmp` (multi-file plugins using sibling imports or `$ORIGIN` rpaths should keep checksum pinning disabled or ship as a self-contained single binary/script). For untrusted or crashing analyzers, use `jsonrpc_process` (executed with an explicit minimal environment allowlist, `-E -s -u` for Python plugins, tree-killing Job Objects / process groups, bounded stdout/stderr pipes, and `--timeout-ms` in `[50, 60000]`).

## 5. Official First-Party Plugins (`plugins/official/`)

| Plugin ID | Runtime | Commands | External Tool Note |
| --- | --- | --- | --- |
| `io.replayfold.cppcheck` | `jsonrpc_process` | `cppcheck.import_xml`, `run_cppcheck` | Runs `cppcheck` when installed on `PATH`; otherwise reports `available: false` |
| `io.replayfold.valgrind` | `jsonrpc_process` | `valgrind.import_xml`, `run_valgrind` | Imports Memcheck/Helgrind/DRD XML; runs `valgrind` on POSIX when installed |
| `io.replayfold.system-telemetry` | `jsonrpc_process` | `capture_snapshot` | Real OS metrics (`scope: "plugin_process"`, Win32 `psapi`/`kernel32` or Linux `/proc`; `available: false` when `/proc` is absent) |
| `io.replayfold.filesystem` | `jsonrpc_process` | `ingest_io_log` | JSONL/CSV I/O logs -> `IoSeam` records + p50/p95/max latency |
| `io.replayfold.protocol-decoder` | `native_c_abi` | `decode`, `describe` | Zero-alloc C99 decoder (wire32, M12 72B exchange packet, FIX SOH/`|`, strict JSON) |

## 6. MCP Server Integration

Start `replayfold-mcp` with explicit `--plugin-dir <dir>` (when omitted, MCP exposes zero plugins and fails closed on execution; ReplayFold CLI never scans bare CWD-relative `plugins/official`):
- `replayfold_list_plugins` (read-only) returns all plugins and declarative UI contributions.
- `replayfold_run_plugin` is strictly gated behind `--allow-exec` + explicit `--plugin-dir`, rejects nested objects/arrays in `args`, validates reverse-DNS `plugin_id`/command IDs, forwards `--allow-exec` to the CLI only for `run_external_tool` commands, passes arguments via `--args-file`, and confines all path-like arguments (`*_path`, `*_file`, `*_dir`, `path`, `file`, `dir`, `target`, `binary`, `report`, `log`, `input`, `output`) inside allowlisted `--root` directories.
