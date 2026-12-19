# ADR-0002: Independent Observer Separation and Failure Identity Keys

- **Status**: Accepted
- **Date**: 2026-12-19

## Context
In both ReplayFold cases, a naive oracle that reads mutated faulty runtime state misclassifies bugs or turns valid histories into `invalid_history` (e.g., repeated `SAVE` after faulty `RESTART` in Case A, or legal `RELEASE` after faulty stale `REDELIVER` in Case B). Similarly, a loose failure key that omits one conflicting party allows reduction to substitute a completely different bug that shares the same triggering event ID, bay, and challenger.

## Decision
1. Separate runtime policy state (`faulty`/`fixed`) from an independent reference observer that derives legality exclusively from input events and model rules.
2. Classify `invalid_history`, `different_failure`, `malformed_input`, `resource_exhaustion`, `clean`, and `target_reproduced` separately. Only `target_reproduced` with an exact `FailureKey` match counts as a valid reduction step.
3. Exclude incidental values (`position`, `tick`, wall time, display index, `stale_release_event_id`) from equality keys while retaining all semantically decisive fields:
   - Case A: `(model, invariant, trigger_event_id, actor, command_id)`.
   - Case B: `(model, invariant, trigger_event_id, bay, sorted [(actor, reservation_id), ...])`.

## Alternatives Considered
- **Dispatcher-only check for Case B**: Misses conflicting local claims when stale release clears dispatcher ownership while the incumbent rover still believes it owns the bay.
- **Trigger-event-ID-only failure key**: Vulnerable to incumbent-pair substitution when deleting an earlier release causes a different rover to collide on the same trigger event.

## Trade-offs & Limitations
- Maintaining an independent reference observer duplicates small model bookkeeping inside the simulator, which is acceptable for clarity and soundness.
- Default stop-on-first-violation ignores events strictly after the first violation unless `--validate-full-history` is enabled.
