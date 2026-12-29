# ReplayFold Plugins

ReplayFold supports versioned, deny-by-default plugins across two execution models: **native ISO C99 ABI plugins** (single export `rf_plugin_init_v1`) and **crash-isolated out-of-process JSON-RPC 2.0 plugins**. See [docs/PLUGIN_SDK.md](../docs/PLUGIN_SDK.md) for the complete manifest schema, capability permissions, and security model.

## Layout

- [`sdk/`](sdk/README.md) — Versioned C99 plugin ABI header (`rf_plugin_v1.h`), ELF version script (`rf_plugin.map`), and Mach-O export list (`rf_plugin.exp`).
- [`official/`](official/) — Five official first-party plugins shipped with ReplayFold:
  - [`cppcheck`](official/cppcheck/) (`io.replayfold.cppcheck`, `jsonrpc_process`) — Cppcheck XML v2 import & gated execution.
  - [`valgrind`](official/valgrind/) (`io.replayfold.valgrind`, `jsonrpc_process`) — Valgrind Memcheck/Helgrind/DRD XML import & gated execution.
  - [`system-telemetry`](official/system-telemetry/) (`io.replayfold.system-telemetry`, `jsonrpc_process`) — Plugin-process RSS & handle snapshot panel (`scope: "plugin_process"`).
  - [`filesystem-trace`](official/filesystem-trace/) (`io.replayfold.filesystem`, `jsonrpc_process`) — JSONL/CSV I/O latency & `IoSeam` ingest.
  - [`protocol-decoder`](official/protocol-decoder/) (`io.replayfold.protocol-decoder`, `native_c_abi`) — Zero-alloc `wire32`, `exchange_packet_v1`, FIX, and strict JSON decoder.
- [`first_party/`](first_party/README.md) — Reserved legacy note directory pointing to `official/`.

## Quick Commands

```bash
replayfold plugin list --json
replayfold plugin inspect io.replayfold.protocol-decoder
replayfold plugin validate plugins/official/protocol-decoder
```
