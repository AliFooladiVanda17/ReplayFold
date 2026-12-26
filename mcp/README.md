# MCP Server

Reserved for the upcoming ReplayFold Model Context Protocol (MCP) server exposing read-only, bounded trace queries, Merkle diffs, monitor checks, and `.rfbundle` verification to local developer tools and AI coding agents.

Security baseline (aligned with [`docs/REQUIREMENTS.md`](../docs/REQUIREMENTS.md) and `tools/studio_server.py`):

- Strictly local-only transport by default (no outbound network calls or telemetry).
- Allowlisted workspace roots with symlink/reparse rejection via `safe_io`.
- Bounded payload sizes, explicit timeouts, and honest propagation of `INCONCLUSIVE_DUE_TO_GAP` / lossy-trace flags.
- Simulator and monitor remain authoritative; LLMs never certify correctness.

> **Status:** Architectural placeholder (not yet implemented).
