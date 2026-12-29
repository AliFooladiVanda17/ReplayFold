# ReplayFold Design Contract

This document defines the authoritative behavior, invariants, state machines, failure identities, verdict semantics, and reduction contract for ReplayFold's Case A/B discrete-event simulation kernel (`v1.0.x`). All results produced by this kernel are **simulation evidence** from a bounded, synthetic, single-process discrete-event model.

## 1. Core Principles

1. **Deterministic total order**: Events are ordered strictly by numeric `(delivery_tick, immutable_event_id)` where both are `uint64_t` values (`event_id >= 1`). No wall time, memory address, hash iteration order, ambient randomness, or host thread scheduling may influence simulation outcomes.
2. **Persisted fault choices**: All generated delays, duplicates, reorderings, drops, and interrupted snapshot writes are persisted inside the JSON Lines trace. Replaying an exported trace never reruns the generator.
3. **Three-way separation**: Runtime policy (`faulty` / `fixed`), independent observer (checks legality and invariants from canonical input rules, never from mutated faulty state), and generic reducer predicate are separate components.
4. **Stable source identity**: `event_id` is immutable and distinct from display index. Reduction, re-import, and report generation preserve source `event_id` and `causal_ref` values.
5. **Exact 64-bit transport**: All 64-bit integers cross JSON boundaries as canonical decimal strings so JavaScript retains exact precision above `2^53 - 1`.

## 2. Verdict Classification & CLI Exit Codes

| Verdict | Meaning | `replay`/`compare` exit | `reduce` exit |
| --- | --- | ---: | ---: |
| `clean` | Valid history, no invariant violation | `0` | `0` (if empty/no target) |
| `target_reproduced` | Valid history up to violation matching baseline `FailureKey` | `10` | `0` (when verified) |
| `different_failure` | Violation occurred, `FailureKey != baseline_target` | `11` | rejected candidate |
| `invalid_history` | Valid JSON/schema, violates model legality | `3` | rejected candidate |
| `malformed_input` | Invalid CLI usage, JSON/UTF-8, duplicate key, schema/version mismatch, or existing output without `--force` | `2` | `2` |
| `resource_exhaustion` | File/line/nesting/event/actor/bay/queue limit or counter overflow | `4` | `4` (or rejected if simulated queue limit) |
| `budget_exhausted` | Evaluation budget reached before exhaustive 1-minimality check finished | — | `12` |
| `cancelled` | Cooperative cancellation / signal received | `13` | `13` |
| `internal_error` | Unexpected internal failure or I/O write error | `1` | `1` |

When `--expect <verdict>` is supplied to `replay`, exit code is `0` iff the observed verdict matches `<verdict>`.

## 3. Case A: One Command, Two Moves (`model = "retry"`)

Independent per-actor ordered command delivery with checkpoint save/restart.

### State
- **Runtime (per actor)**: `position: uint64 = 0`, `last_cmd_id: optional<int64> = nullopt`, `checkpoint: optional<{position, last_cmd_id}> = nullopt`.
- **Independent observer (per actor)**: `expected_pos: uint64 = 0`, `last_cmd_id: optional<int64> = nullopt`, `has_checkpoint: bool = false`, `checkpoint_fresh: bool = false`.

### Transitions

| Action | Legality (observer) | Faulty policy | Fixed policy | Observer update & check |
| --- | --- | --- | --- | --- |
| `STEP(cmd)` (`cmd <= 0`) | `invalid_history` (`non_positive_command_id`) | — | — | Stop |
| `STEP(cmd)` (`obs.last_cmd_id` set, `cmd < *obs.last_cmd_id`) | `invalid_history` (`lower_command_id`) | — | — | Stop (checked against `obs`, never faulty runtime) |
| `STEP(cmd)` (`cmd == *obs.last_cmd_id`, retry) | Valid | If `rt.last_cmd_id == cmd`: no-op; else `pos += 1` (checked), `rt.last_cmd_id = cmd` | Same (no-op) | `checkpoint_fresh` unchanged. Violation `duplicate_command_moved` iff `rt.pos != pos_before`. |
| `STEP(cmd)` (new higher `cmd`) | Valid | `pos += 1` (checked), `rt.last_cmd_id = cmd` | Same | `obs.last_cmd_id = cmd`, `expected_pos += 1`, `checkpoint_fresh = false`. |
| `SAVE` (no fault) | Valid (including before any `STEP` and duplicate `SAVE`) | `rt.checkpoint = {pos, rt.last_cmd_id}` | Same | `has_checkpoint = true`, `checkpoint_fresh = true`. Does not touch `obs.last_cmd_id` or `expected_pos`. |
| `SAVE` (`fault = "interrupted_write"`) | Valid | Leave prior `rt.checkpoint` intact | Same | Leave prior `has_checkpoint` and `checkpoint_fresh` intact. |
| `RESTART` | `!has_checkpoint` → `invalid_history` (`restart_without_checkpoint`); `!checkpoint_fresh` → `invalid_history` (`stale_checkpoint`) | `pos = ckpt.pos`; **`rt.last_cmd_id = nullopt`** | `pos = ckpt.pos`; `rt.last_cmd_id = ckpt.last_cmd_id` | Keep `obs.last_cmd_id`, `expected_pos`, `has_checkpoint = true`, `checkpoint_fresh = true` (checkpoint remains reusable). |
| `STEP` / `SAVE` / `RESTART` (`fault = "drop"`) | Valid | No runtime transition | Same | No observer transition. |

### Golden Case (`actor = "0"`)
- Events: `37 STEP 42`, `168 SAVE`, `341 RESTART`, `496 STEP 42`.
- Faulty positions: `1, 1, 1, 2`. Fixed positions: `1, 1, 1, 1`.
- First divergence: `341` (full runtime state differs on `last_cmd_id`).
- First invariant violation: `496` (`duplicate_command_moved`).
- Single deletions in order: `clean`, `invalid_history`, `clean`, `clean`.
- All 16 ordered subsequences (incl. empty): faulty = `4 invalid_history, 11 clean, 1 target_reproduced`; fixed = `4 invalid_history, 12 clean, 0 target_reproduced`.

### Failure Identity (`retry`)
```json
{
  "model": "retry",
  "invariant": "duplicate_command_moved",
  "trigger_event_id": "496",
  "actor": "0",
  "command_id": "42"
}
```
Position, tick, wall time, and display index are intentionally excluded so removing unrelated earlier `STEP` events preserves failure identity.

### Disclosed Easy-Demo Limitation
In the 512-event synthetic fixture with 7 independent noise streams, a naive actor filter (`actor == "0"`) isolates the exact 4 events. Additional tests therefore cover shifted IDs, shifted positions, same-actor noise, repeated `SAVE` after faulty `RESTART`, and competing failures.

## 4. Case B: Two Rovers Believe They Hold the Same Loading Bay (`model = "dispatch"`)

Multi-bay loading-bay arbitration with separate dispatcher ownership and per-rover local claims.

### State
- **Runtime**:
  - `dispatcher: map<bay_id, {actor, res_id}>` (absent = free)
  - `local_claims: map<bay_id, map<actor, res_id>>` (supports multiple simultaneous local claims per bay so conflicts are observable)
  - `delivered_releases: map<event_id, {actor, bay_id, res_id}>` (immutable)
- **Independent observer**:
  - `seen_res_ids: set<int64>` (global uniqueness across all delivered `REQUEST`s, including denials)
  - `ref_dispatcher: map<bay_id, {actor, res_id}>` (canonical valid execution used only for legality checks)
  - `delivered_releases: map<event_id, {actor, bay_id, res_id}>`

### Transitions

| Action | Legality (observer) | Runtime behavior | Post-event check |
| --- | --- | --- | --- |
| `REQUEST(a, b, r)` | `r <= 0` → `invalid_history` (`non_positive_reservation_id`); `r` in `seen_res_ids` → `invalid_history` (`duplicate_reservation_id`). Record `r` even when denied. | If `rt.dispatcher[b]` is free: atomically set `rt.dispatcher[b] = {a, r}` and `rt.local_claims[b][a] = r` (`granted`). Else no-op (`denied`, no queue). Note: if `rt.dispatcher[b]` was cleared by a faulty stale release and `a` requests again, `rt.local_claims[b][a]` is overwritten with `r` (recorded as divergence/diagnostic `self_claim_overwritten`, not a two-rover conflict). Update `obs.ref_dispatcher[b]` independently when free in `obs.ref_dispatcher`. | Violation `conflicting_local_bay_claims` iff `rt.local_claims[b].size() >= 2` (two distinct rovers hold active local claims for `b`). |
| `RELEASE(a, b, r)` (no fault) | `obs.ref_dispatcher[b]` must equal `{a, r}`; else `invalid_history` (`release_without_matching_reservation`). | Record immutable `{a, b, r}` under `event_id`. Clear `rt.local_claims[b][a]` if matching `r`. Clear `rt.dispatcher[b]` if matching: **faulty compares `(a, b)` only; fixed compares `(a, b, r)`**. Clear `obs.ref_dispatcher[b]`. | Same conflict check on `rt.local_claims[b]`. |
| `RELEASE(a, b, r)` (`fault = "drop"`) | Valid (dropped before delivery) | No runtime transition; not added to `delivered_releases`. | No observer update (`obs.ref_dispatcher` unchanged). |
| `REDELIVER(causal_ref = k)` | `k` must exist in `obs.delivered_releases`; else `invalid_history` (`missing_release_reference`, `future_release_reference`, `non_release_reference`, or `dropped_release_reference`). `actor` must match original sender of release `k`. | Deliver recorded `{a, b, r}` to `rt.dispatcher` **only**; never modifies `rt.local_claims`. Free bay or different actor → no-op. Same `(a, b)`: **faulty clears `rt.dispatcher[b]` ignoring `r`**; fixed clears only if `res_id == r`. | Same conflict check on `rt.local_claims[b]`. |

### Golden Case (`bay = "X"`)
- `1 REQUEST A X 11`
- `2 RELEASE A X 11`
- `3 REQUEST A X 12`
- `4 REDELIVER A causal_ref=2`
- `5 REQUEST B X 21`
- First divergence: `4` (faulty dispatcher free, fixed retains `A/12`; `A` still holds local `12`).
- First invariant violation: `5` (faulty grants `B/21` while `A` holds local `12`; fixed denies `B`).
- Single deletions in order: `invalid_history`, `invalid_history`, `clean`, `clean`, `clean`.
- All 32 ordered subsequences (incl. empty): faulty = `16 invalid_history, 15 clean, 1 target_reproduced`; fixed = `16 invalid_history, 16 clean, 0 target_reproduced`.

### Failure Identity (`dispatch`)
```json
{
  "model": "dispatch",
  "invariant": "conflicting_local_bay_claims",
  "trigger_event_id": "5",
  "bay": "X",
  "claims": [
    { "actor": "A", "reservation_id": "12" },
    { "actor": "B", "reservation_id": "21" }
  ]
}
```
`claims` is sorted canonically by `(actor, reservation_id)` and includes **both** conflicting pairs so substituting a different incumbent (even with identical trigger ID, bay, and challenger) yields `different_failure` and is rejected. `stale_release_event_id`, `incumbent`, and `challenger` are emitted as diagnostic metadata, excluded from equality so redundant duplicate redeliveries reduce cleanly.

## 5. Resolved Contract Decisions

- **Checkpoints (A1/A2/A6)**: Per-actor; `SAVE` before any `STEP` and duplicate `SAVE` are legal; `RESTART` does not consume the checkpoint; retry `STEP` does not stale the checkpoint.
- **ID domain (A3/B2)**: `command_id <= 0` and `reservation_id <= 0` classify as `invalid_history`. `reservation_id` uniqueness is global across all delivered `REQUEST`s including denials.
- **Stop-on-first-violation (A7/B9)**: Default replay halts at the first invariant violation (`validate_full_history = false`). `--validate-full-history` validates remaining events without mutating the first-violation identity.
- **Divergence on clean traces (A5)**: `compare` reports `first_divergence` even if the trace finishes `clean` (e.g., higher `STEP` re-syncs after faulty `RESTART`).
- **Same-actor re-request (B1/B3/B6)**: Requesting an already-held bay is a valid denial in the reference model (required to match the 16/15/1 32-subsequence count). One actor may hold multiple distinct bays. Post-stale-release self-request overwrites local claim as divergence, not a two-rover conflict.
- **Release legality tension (B4/B8)**: Direct `RELEASE` checks `obs.ref_dispatcher` (invalid if unmatched). `REDELIVER` mismatches or redelivery to a free bay are legal no-ops under the fixed policy.
- **Duplicate faults**: Persisted explicitly as separate event records with distinct `event_id` values.

## 6. Generic Reduction & Time-Travel Contract

- `core/src/reduce.hpp` is header-only and completely independent of rover or bay types.
- Strategies: `single_delete` (baseline), `ddmin` (ordered complement-based delta debugging), `hierarchical` (chunk-level coarse-to-fine reduction), and `dependency` (advisory causal/model-rule candidate ordering; replay still confirms every acceptance).
- Acceptance gate: `status == target_reproduced && failure_key == baseline_target`. All other verdicts are rejected.
- `one_minimal_verified = true` **only** after an uninterrupted final exhaustive single-deletion pass over every item in the exact retained sequence confirms zero deletions preserve `baseline_target`, followed by a cold re-import replay check. Global shortest length is never claimed.
- Prefix checkpoint cache (outside `core/src/reduce.hpp`) keys entries by exact `(model, policy, fault_config, initial_state, exact_prefix_events)` — never a bare hash without full equality check — and is cross-checked against cold replay.
- Time travel stores full runtime + independent observer + pending-delivery queue state at checkpoints and invalidates caches on any trace edit.
