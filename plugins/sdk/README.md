# Plugin SDK

Versioned ReplayFold Plugin SDK headers and linker export hygiene maps for native C99 plugins:

- [`rf_plugin_v1.h`](rf_plugin_v1.h) — strict ISO C99 v1.0 ABI (`struct_size`, `abi_version`, `RF_PLUGIN_CALL`, 6 deny-by-default capability bits, single export `rf_plugin_init_v1`).
- [`rf_plugin.map`](rf_plugin.map) — Linux ELF linker version script.
- [`rf_plugin.exp`](rf_plugin.exp) — macOS Mach-O exported symbols list.

See [`docs/PLUGIN_SDK.md`](../../docs/PLUGIN_SDK.md) for the authoritative contract and manifest schema, and [`plugins/official/`](../official/) for all five official first-party plugins.
