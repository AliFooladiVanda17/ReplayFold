# ADR-0001: Versioned JSONL Trace Format and Zero-Dependency Strict JSON Parser

- **Status**: Accepted
- **Date**: 2026-12-19

## Context
ReplayFold traces must round-trip identically across C++20, Python 3, and JavaScript browsers without external servers or hidden precision loss for 64-bit identifiers. Standard third-party JSON parsers often accept duplicate object keys by default or require external dependency fetching.

## Decision
1. Use UTF-8 JSON Lines (`replayfold.trace`, `schema_version = 1`) with an explicit header record on line 1 and one event record per line.
2. Encode all 64-bit integers (`event_id`, `tick`, `emit_tick`, `seed`, `causal_ref`, `command_id`, `reservation_id`) as canonical decimal strings verified with `std::from_chars`.
3. Implement a small, bounded, zero-dependency RFC 8259 parser (`core/src/json_strict.hpp/.cpp`) enforcing UTF-8 validity, duplicate-key rejection after unescaping, nesting/key/string/line limits, and actionable `(line, col)` diagnostics.

## Alternatives Considered
- **Third-party JSON library (`nlohmann/json`)**: Convenient, but requires pinning/fetching and extra wrappers to reject duplicate keys and enforce strict nesting/UTF-8 limits during offline builds.
- **Binary format (CBOR/Protobuf)**: Compact, but harder to inspect, diff, audit, and embed safely in self-contained developer reports.
- **Raw JSON numbers for 64-bit IDs**: Breaks exactness in JavaScript above `2^53 - 1`.

## Trade-offs & Limitations
- Larger byte size than binary formats (mitigated in the streaming 1M-event experiment).
- Custom parser requires dedicated robustness and fuzz-smoke tests to verify zero UB and strict RFC 8259 conformance.
