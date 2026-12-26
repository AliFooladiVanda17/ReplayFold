# Plugins

This directory reserves the modular extension boundary for ReplayFold.

## Planned Layout

- [`sdk/`](sdk/README.md) — Versioned plugin ABI/contracts (monitors, exporters, trace decoders, and fault injectors).
- [`first_party/`](first_party/README.md) — Official ReplayFold-maintained plugins shipped independently of the core engine.

> **Status:** Architectural placeholder for upcoming milestones. No plugins are built or loaded yet; the core engine (`core/`) and C99 SDK (`sdk/`) remain zero-dependency.
