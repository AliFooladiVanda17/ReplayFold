# Examples

Self-contained examples and reference fixtures demonstrating ReplayFold workflows:

| Path | Description |
| --- | --- |
| [`legacy_integration/`](legacy_integration/) | Mixed pure C99 + C++11 (`-fno-exceptions -fno-rtti` / `/EHs-c- /GR-`) legacy app linking `replayfold_c` and `replayfold_c_static` (`REPLAYFOLD_DISABLE=1`) |
| [`legacy_interposition/`](legacy_interposition/) | Opt-in hook bridges (Windows hook table, POSIX `--wrap`, `-finstrument-functions`) kept isolated from `core/` |
| [`bounded_queue_case/`](bounded_queue_case/) | Declarative `MonitorSpec` v1 JSON rules for the bounded concurrent queue case study |
| [`golden_cross_platform/`](golden_cross_platform/) | Canonical cross-OS SHA-256 / Merkle / `.rfbundle` golden hashes |
| `*.jsonl` | Deterministic synthetic golden and 512-event JSONL v1 trace fixtures |

Future distributed-system and multi-process replay examples will be added under this directory.
