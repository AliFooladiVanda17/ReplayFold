# ReplayFold Demo Script (45–60 Seconds)

> **Capture status:** **Video recording has not been captured in this environment.** The interactive offline viewer ([index.html](index.html)) is built and verified locally; this document is a timed recording script ready for manual video capture.

All commands use synthetic data and write into a temporary directory (`$tmp`). Commands match the CLI flags implemented in [main.cpp](../cli/main.cpp) on Windows PowerShell.

## Setup (Off-Camera)

```powershell
$cli = "D:\ReplayFold\build\win-msvc-release\replayfold.exe"
$tmp = Join-Path ([IO.Path]::GetTempPath()) "replayfold-demo"
New-Item -ItemType Directory -Force -Path $tmp | Out-Null
```

## Timed Walkthrough (55 Seconds Total)

| Time | Segment | On-Screen Action | Narration (Short, Factual) |
| --- | --- | --- | --- |
| **0:00–0:08** | **Case A: Double move** | Show Case A failure title or run `replay` on the 512-event trace. | "One rover receives command 42 twice across a restart — and moves twice. Here is a 512-event synthetic simulation reproducing it." |
| **0:08–0:20** | **Reduce 512 → 4** | Run `reduce --strategy ddmin` (and mention `--strategy dependency`). Highlight the 4 retained event IDs: `37, 168, 341, 496`. | "Delta debugging shrinks 512 events to the exact 4-event core while preserving source IDs and verifying 1-minimality and cold replay from disk." |
| **0:20–0:36** | **Case B: Stale release & dual local claims** | Generate and replay golden Case B (`dispatch`). Point out event `4` (`REDELIVER` of release `2`) and event `5` (`REQUEST B X 21`). | "A harder bug crosses two rovers. Rover A holds reservation 12 on bay X; a stale release for 11 clears the dispatcher, letting B claim bay X while A still believes it holds 12." |
| **0:36–0:46** | **Faulty vs Fixed comparison** | Run `compare` (and `replay --policy fixed`) and show `first_divergence` vs `first_violation` and the minimal HTML report. | "Lockstep comparison pinpoints the first state divergence before the violation. Under the fixed policy, both traces finish clean." |
| **0:46–0:55** | **Regression export** | Run `export-test` and execute the generated `test_regression.py`. | "One command exports the minimal trace, manifest, and standalone Python regression test — failing on broken behavior and passing on the fix." |

## Commands Used in Recording

```powershell
# 0:00 - Generate Case A 512-event trace and reproduce failure (exit 10)
& $cli generate --case retry --seed 17 --events 512 --out "$tmp\retry512.jsonl" --force
& $cli replay "$tmp\retry512.jsonl" --policy faulty

# 0:08 - Reduce 512 -> 4 with cold replay and 1-minimality verification (exit 0)
& $cli reduce "$tmp\retry512.jsonl" --strategy ddmin --out "$tmp\retry4.jsonl" --verification-out "$tmp\retry4_verif.json" --force

# 0:20 - Generate and replay Case B golden stale-release conflict (exit 10)
& $cli generate --case dispatch --golden --out "$tmp\bay5.jsonl" --force
& $cli replay "$tmp\bay5.jsonl" --policy faulty

# 0:36 - Compare faulty vs fixed and generate standalone minimal HTML report
& $cli compare "$tmp\bay5.jsonl" --out "$tmp\bay5_compare.json" --force
& $cli replay "$tmp\bay5.jsonl" --policy fixed
& $cli report "$tmp\bay5.jsonl" --out "$tmp\bay5_report.html" --force

# 0:46 - Export and run standalone regression bundle
& $cli export-test "$tmp\retry4.jsonl" --out "$tmp\reg_retry4" --force
$env:REPLAYFOLD_BIN = $cli
python "$tmp\reg_retry4\test_regression.py"
```

## Disclaimers to Keep Visible

- All data is synthetic discrete-event **simulation evidence** (not real robot telemetry).
- Reduction guarantees **1-minimality**, not global shortest length.
- In Case A's standard 512-event fixture, naive actor filtering also finds the 4 events; show `retry_same_actor_512` or Case B when demonstrating why general reduction matters (see [LIMITATIONS.md](LIMITATIONS.md)).
- When recording ends, remove `$tmp` (`Remove-Item -Recurse -Force $tmp`).

**Reminder:** No video file exists in the repository; capture has not been performed in this environment.
