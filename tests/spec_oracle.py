"""Independent black-box specification oracle for ReplayFold Cases A and B.

Derived strictly from the written contract in ReplayFold-Production-Prompt.md
(Sections 6, 7, 8, and 11) before any production C++ code exists.

Zero external dependencies (Python 3.13 standard library only).

Contract ambiguities intentionally kept explicit rather than silently hidden
are documented in CONTRACT_AMBIGUITIES and referenced inline where relevant.
"""

from __future__ import annotations

from dataclasses import dataclass
from enum import Enum
from typing import Iterable, Sequence


class Policy(str, Enum):
    FAULTY = "faulty"
    FIXED = "fixed"


class Verdict(str, Enum):
    CLEAN = "clean"
    TARGET_REPRODUCED = "target_reproduced"
    DIFFERENT_FAILURE = "different_failure"
    INVALID_HISTORY = "invalid_history"


class MalformedTraceError(ValueError):
    """Raised for structural/input errors distinct from semantic invalid histories."""


# Explicit list of contract ambiguities discovered during black-box derivation.
# Shared with cpp-architect, cpp-engineer, algorithm-engineer, and integrator.
CONTRACT_AMBIGUITIES: tuple[str, ...] = (
    "A1: Does SAVE before any STEP or repeated SAVE without intervening STEP overwrite cleanly? "
    "Oracle allows both and tracks checkpoint freshness independently of process last_id.",
    "A2: Does RESTART consume/clear the current checkpoint or keep it reusable across consecutive "
    "RESTARTs without a new SAVE? Oracle keeps it reusable until a newer distinct command arrives.",
    "A3: Are cmd_id <= 0 rejected as malformed_input (parser) or invalid_history (simulator)? "
    "Oracle classifies cmd_id <= 0 as invalid_history. Also assumes a retry STEP matching the "
    "checkpointed command ID is NOT a 'newer distinct command' and does not stale the checkpoint.",
    "A4: Exact canonical failure identity fields for Case A (model, invariant, trigger_event_id, "
    "rover, command_id) are not pinned by string name in the prompt; position must be excluded.",
    "A5: If a faulty RESTART drops last_id and a strictly higher STEP arrives before a retry, "
    "faulty and fixed diverge at RESTART and re-converge at the new STEP with no violation. "
    "Confirm compare reports first_divergence even on clean traces.",
    "A6: Confirms SAVE/RESTART checkpoints are scoped per rover (no global checkpoint barrier).",
    "A7: Stop-on-first-violation vs full-history validity check: if an invalid event appears "
    "after a violation, is the verdict target_reproduced or invalid_history? Oracle defaults to "
    "stop-on-first-violation and exposes validate_full_history=True so both semantics can be tested.",
    "B1: Same rover requesting a bay it already holds (e.g., [REQ A X 11, REQ A X 12]): "
    "the prompt's 16/15/1 faulty and 16/16 fixed subsequence counts require this to be a valid "
    "denial (not invalid_history). Confirm this explicitly in docs/DESIGN.md.",
    "B2: Reservation ID uniqueness scope ('each request uses a new reservation ID'): global vs "
    "per-bay vs per-rover, and whether denied/released IDs remain permanently retired. Oracle "
    "enforces global uniqueness across all delivered REQUESTs (including denied and released) "
    "and classifies res_id <= 0 as invalid_history.",
    "B3: Can one rover simultaneously hold active local claims for multiple distinct bays? "
    "Oracle keys local claims by (rover, bay) to allow multi-bay ownership.",
    "B4: After a faulty stale REDELIVER drops dispatcher ownership while the rover retains its "
    "local claim, a subsequent legal RELEASE A X 12 matches canonical state but not the corrupted "
    "faulty dispatcher. Oracle checks RELEASE legality against independent canonical state so the "
    "bug does not turn a legal history into invalid_history.",
    "B5: Are multiple REDELIVERs of the same earlier valid RELEASE legal (modeling repeated "
    "network duplication), and what actor field belongs on REDELIVER? Oracle permits repeated "
    "REDELIVERs of the same recorded release event.",
    "B6: If faulty REDELIVER clears dispatcher X while A still holds local claim 12 and A then "
    "sends REQUEST A X 13, faulty grants 13 and overwrites A's own local claim. That is a "
    "divergence (and single-rover overwrite) but not a two-distinct-rover conflict.",
    "B7: Exact canonical failure identity fields for Case B (model, invariant, trigger_event_id, "
    "bay, sorted (rover, res_id) pairs) and whether the stale release_event_id belongs in the "
    "failure identity are not pinned in the prompt.",
    "B8: Exact faulty runtime handling for a legal RELEASE executed after a prior faulty "
    "divergence removed the dispatcher record (clear local only vs leave local intact vs clear "
    "dispatcher only if rover matches). Oracle clears local if matching and deletes dispatcher "
    "only if (rover, bay) matches.",
    "B9: Same trailing-invalid-after-violation question as A7, critical for delta debugging "
    "when deleting a setup event for a post-violation RELEASE.",
    "B10: Allowed numeric ranges for delivery_tick (negative?) and event_id (negative or 0?). "
    "Oracle orders strictly by (delivery_tick, event_id) and rejects duplicate event_id as "
    "malformed input; tied delivery_tick uses ascending event_id.",
)


@dataclass(frozen=True)
class FailureIdentity:
    """Stable, wall-time-independent identity of a first invariant violation."""

    model: str
    invariant: str
    trigger_event_id: int
    rover: str | None = None
    command_id: int | None = None
    bay: str | None = None
    claims: tuple[tuple[str, int], ...] = ()


def order_events(events: Iterable[object]) -> list:
    """Order events strictly by (delivery_tick, event_id) and reject duplicate IDs."""
    items = list(events)
    seen_ids: set[int] = set()
    for ev in items:
        event_id = ev.event_id
        if isinstance(event_id, bool) or not isinstance(event_id, int):
            raise MalformedTraceError(f"event_id must be an int, got {event_id!r}")
        delivery_tick = ev.delivery_tick
        if isinstance(delivery_tick, bool) or not isinstance(delivery_tick, int):
            raise MalformedTraceError(
                f"delivery_tick must be an int for event {event_id}, got {delivery_tick!r}"
            )
        if event_id in seen_ids:
            raise MalformedTraceError(f"duplicate immutable event_id: {event_id}")
        seen_ids.add(event_id)
    items.sort(key=lambda e: (e.delivery_tick, e.event_id))
    return items


# =============================================================================
# Case A: "One command, two moves" (retry across restart)
# =============================================================================


class RetryAction(str, Enum):
    STEP = "STEP"
    SAVE = "SAVE"
    RESTART = "RESTART"


@dataclass(frozen=True)
class RetryEvent:
    event_id: int
    delivery_tick: int
    rover: int
    action: RetryAction
    cmd_id: int | None = None


@dataclass(frozen=True)
class RetryRoverSnapshot:
    pos: int
    last_id: int | None
    checkpoint: tuple[int, int | None] | None


@dataclass(frozen=True)
class RetryStepRecord:
    event_id: int
    delivery_tick: int
    rover: int
    action: RetryAction
    cmd_id: int | None
    pos_after: int
    last_id_after: int | None
    state_snapshot: tuple[tuple[int, RetryRoverSnapshot], ...]
    violation: FailureIdentity | None = None
    invalid_reason: str | None = None


@dataclass(frozen=True)
class RetryResult:
    policy: Policy
    verdict: Verdict
    failure: FailureIdentity | None
    invalid_event_id: int | None
    invalid_reason: str | None
    steps: tuple[RetryStepRecord, ...]
    positions: tuple[int, ...]


@dataclass
class _RetryRoverProcess:
    pos: int = 0
    last_id: int | None = None
    checkpoint: tuple[int, int | None] | None = None

    def snapshot(self) -> RetryRoverSnapshot:
        return RetryRoverSnapshot(
            pos=self.pos,
            last_id=self.last_id,
            checkpoint=self.checkpoint,
        )


@dataclass
class _RetryRoverObserver:
    """Independent observer state kept strictly outside the simulated rover."""

    max_cmd_id: int | None = None
    has_checkpoint: bool = False
    checkpoint_cmd_id: int | None = None


def _validate_retry_event_shape(ev: RetryEvent) -> None:
    if isinstance(ev.rover, bool) or not isinstance(ev.rover, int):
        raise MalformedTraceError(f"event {ev.event_id}: rover must be an int")
    if not isinstance(ev.action, RetryAction):
        raise MalformedTraceError(f"event {ev.event_id}: unsupported action {ev.action!r}")
    if ev.action is RetryAction.STEP:
        if isinstance(ev.cmd_id, bool) or not isinstance(ev.cmd_id, int):
            raise MalformedTraceError(f"event {ev.event_id}: STEP requires integer cmd_id")
    elif ev.cmd_id is not None:
        raise MalformedTraceError(f"event {ev.event_id}: {ev.action.value} must not set cmd_id")


def _retry_state_snapshot(
    procs: dict[int, _RetryRoverProcess],
) -> tuple[tuple[int, RetryRoverSnapshot], ...]:
    return tuple((r, procs[r].snapshot()) for r in sorted(procs))


def simulate_retry(
    events: Sequence[RetryEvent],
    policy: Policy,
    *,
    validate_full_history: bool = False,
) -> RetryResult:
    """Simulate Case A independently under the specified policy.

    Args:
        events: Input trace events (sorted internally by (delivery_tick, event_id)).
        policy: FAULTY (drops last_id on RESTART) or FIXED (restores both pos and last_id).
        validate_full_history: If True, continue scanning events after a first violation
            so a trailing invalid event still marks the history INVALID_HISTORY
            (see CONTRACT_AMBIGUITIES A7).
    """
    ordered = order_events(events)
    for ev in ordered:
        _validate_retry_event_shape(ev)

    procs: dict[int, _RetryRoverProcess] = {}
    obs_map: dict[int, _RetryRoverObserver] = {}
    steps: list[RetryStepRecord] = []
    positions: list[int] = []
    first_failure: FailureIdentity | None = None
    invalid_event_id: int | None = None
    invalid_reason: str | None = None

    for ev in ordered:
        proc = procs.setdefault(ev.rover, _RetryRoverProcess())
        obs = obs_map.setdefault(ev.rover, _RetryRoverObserver())
        violation: FailureIdentity | None = None
        step_invalid: str | None = None

        if ev.action is RetryAction.STEP:
            assert ev.cmd_id is not None
            cmd_id = ev.cmd_id
            # Ambiguity A3: cmd_id <= 0 rejected as invalid_history.
            if cmd_id <= 0:
                step_invalid = f"non-positive command ID {cmd_id} for rover {ev.rover}"
            elif obs.max_cmd_id is not None and cmd_id < obs.max_cmd_id:
                step_invalid = (
                    f"decreasing command ID {cmd_id} < {obs.max_cmd_id} for rover {ev.rover}"
                )
            else:
                is_retry = obs.max_cmd_id is not None and cmd_id == obs.max_cmd_id
                pos_before = proc.pos

                # Simulated rover execution (relies only on proc state).
                if proc.last_id is None or cmd_id > proc.last_id:
                    proc.pos += 1
                    proc.last_id = cmd_id
                elif cmd_id == proc.last_id:
                    pass  # legal retry, position unchanged
                # (proc.last_id > cmd_id cannot occur under valid monotonic oracle.)

                # Independent oracle invariant check immediately after delivery.
                if is_retry and proc.pos != pos_before:
                    violation = FailureIdentity(
                        model="retry",
                        invariant="idempotent_step_retry",
                        trigger_event_id=ev.event_id,
                        rover=f"rover:{ev.rover}",
                        command_id=cmd_id,
                    )
                obs.max_cmd_id = cmd_id

        elif ev.action is RetryAction.SAVE:
            # Process snapshots its own (pos, last_id) — possibly containing lost last_id
            # after an earlier faulty RESTART.
            proc.checkpoint = (proc.pos, proc.last_id)
            # Independent observer records freshness from oracle's max_cmd_id, NEVER from
            # proc.last_id, so repeated SAVEs after a faulty restore never corrupt the oracle.
            obs.has_checkpoint = True
            obs.checkpoint_cmd_id = obs.max_cmd_id

        elif ev.action is RetryAction.RESTART:
            if not obs.has_checkpoint:
                step_invalid = f"RESTART without checkpoint for rover {ev.rover}"
            elif obs.checkpoint_cmd_id != obs.max_cmd_id:
                step_invalid = (
                    f"stale checkpoint for rover {ev.rover}: saved at cmd "
                    f"{obs.checkpoint_cmd_id}, latest delivered cmd {obs.max_cmd_id}"
                )
            else:
                assert proc.checkpoint is not None
                saved_pos, saved_last_id = proc.checkpoint
                if policy is Policy.FAULTY:
                    proc.pos = saved_pos
                    proc.last_id = None  # injected defect: loses last command ID
                elif policy is Policy.FIXED:
                    proc.pos = saved_pos
                    proc.last_id = saved_last_id
                else:
                    raise ValueError(f"unknown policy: {policy!r}")

        positions.append(proc.pos)
        steps.append(
            RetryStepRecord(
                event_id=ev.event_id,
                delivery_tick=ev.delivery_tick,
                rover=ev.rover,
                action=ev.action,
                cmd_id=ev.cmd_id,
                pos_after=proc.pos,
                last_id_after=proc.last_id,
                state_snapshot=_retry_state_snapshot(procs),
                violation=violation,
                invalid_reason=step_invalid,
            )
        )

        if step_invalid is not None:
            invalid_event_id = ev.event_id
            invalid_reason = step_invalid
            break

        if violation is not None and first_failure is None:
            first_failure = violation
            if not validate_full_history:
                break

    if invalid_event_id is not None:
        verdict = Verdict.INVALID_HISTORY
        reported_failure = None
    elif first_failure is not None:
        verdict = Verdict.TARGET_REPRODUCED
        reported_failure = first_failure
    else:
        verdict = Verdict.CLEAN
        reported_failure = None

    return RetryResult(
        policy=policy,
        verdict=verdict,
        failure=reported_failure,
        invalid_event_id=invalid_event_id,
        invalid_reason=invalid_reason,
        steps=tuple(steps),
        positions=tuple(positions),
    )


@dataclass(frozen=True)
class RetryComparison:
    faulty: RetryResult
    fixed: RetryResult
    first_divergence_event_id: int | None
    first_violation_event_id: int | None


def compare_retry(
    events: Sequence[RetryEvent],
    *,
    validate_full_history: bool = False,
) -> RetryComparison:
    """Compare FAULTY and FIXED policies on Case A aligned by stable event_id."""
    faulty = simulate_retry(
        events, Policy.FAULTY, validate_full_history=validate_full_history
    )
    fixed = simulate_retry(
        events, Policy.FIXED, validate_full_history=validate_full_history
    )
    first_div: int | None = None
    for s_faulty, s_fixed in zip(faulty.steps, fixed.steps):
        if s_faulty.event_id != s_fixed.event_id:
            break
        if s_faulty.state_snapshot != s_fixed.state_snapshot:
            first_div = s_faulty.event_id
            break
    return RetryComparison(
        faulty=faulty,
        fixed=fixed,
        first_divergence_event_id=first_div,
        first_violation_event_id=(
            faulty.failure.trigger_event_id if faulty.failure is not None else None
        ),
    )


# =============================================================================
# Case B: "Two rovers believe they hold the same loading bay"
# =============================================================================


class BayAction(str, Enum):
    REQUEST = "REQUEST"
    RELEASE = "RELEASE"
    REDELIVER = "REDELIVER"


@dataclass(frozen=True)
class BayEvent:
    event_id: int
    delivery_tick: int
    action: BayAction
    rover: str | None = None
    bay: str | None = None
    res_id: int | None = None
    release_event_id: int | None = None


@dataclass(frozen=True)
class BayStateSnapshot:
    dispatcher: tuple[tuple[str, str, int], ...]  # sorted (bay, rover, res_id)
    local_claims: tuple[tuple[str, str, int], ...]  # sorted (rover, bay, res_id)


@dataclass(frozen=True)
class BayStepRecord:
    event_id: int
    delivery_tick: int
    action: BayAction
    granted: bool | None
    state_snapshot: BayStateSnapshot
    violation: FailureIdentity | None = None
    invalid_reason: str | None = None


@dataclass(frozen=True)
class BayResult:
    policy: Policy
    verdict: Verdict
    failure: FailureIdentity | None
    invalid_event_id: int | None
    invalid_reason: str | None
    steps: tuple[BayStepRecord, ...]


@dataclass
class _BayProcess:
    dispatcher: dict[str, tuple[str, int]]
    local_claims: dict[tuple[str, str], int]
    recorded_releases: dict[int, tuple[str, str, int]]

    def __init__(self) -> None:
        self.dispatcher = {}
        self.local_claims = {}
        self.recorded_releases = {}

    def snapshot(self) -> BayStateSnapshot:
        disp = tuple(
            (bay, rover, res_id) for bay, (rover, res_id) in sorted(self.dispatcher.items())
        )
        local = tuple(
            (rover, bay, res_id)
            for (rover, bay), res_id in sorted(self.local_claims.items())
        )
        return BayStateSnapshot(dispatcher=disp, local_claims=local)


@dataclass
class _BayObserver:
    """Independent canonical tracker kept outside the simulated dispatcher."""

    used_res_ids: set[int]
    canon_dispatcher: dict[str, tuple[str, int]]
    canon_local: dict[tuple[str, str], int]
    delivered_releases: dict[int, tuple[str, str, int]]

    def __init__(self) -> None:
        self.used_res_ids = set()
        self.canon_dispatcher = {}
        self.canon_local = {}
        self.delivered_releases = {}


def _validate_bay_event_shape(ev: BayEvent) -> None:
    if not isinstance(ev.action, BayAction):
        raise MalformedTraceError(f"event {ev.event_id}: unsupported action {ev.action!r}")
    if ev.action in (BayAction.REQUEST, BayAction.RELEASE):
        if not isinstance(ev.rover, str) or not ev.rover:
            raise MalformedTraceError(
                f"event {ev.event_id}: {ev.action.value} requires non-empty rover"
            )
        if not isinstance(ev.bay, str) or not ev.bay:
            raise MalformedTraceError(
                f"event {ev.event_id}: {ev.action.value} requires non-empty bay"
            )
        if isinstance(ev.res_id, bool) or not isinstance(ev.res_id, int):
            raise MalformedTraceError(
                f"event {ev.event_id}: {ev.action.value} requires integer res_id"
            )
        if ev.release_event_id is not None:
            raise MalformedTraceError(
                f"event {ev.event_id}: {ev.action.value} must not set release_event_id"
            )
    elif ev.action is BayAction.REDELIVER:
        if isinstance(ev.release_event_id, bool) or not isinstance(ev.release_event_id, int):
            raise MalformedTraceError(
                f"event {ev.event_id}: REDELIVER requires integer release_event_id"
            )
        if ev.bay is not None or ev.res_id is not None:
            raise MalformedTraceError(
                f"event {ev.event_id}: REDELIVER must not override bay or res_id"
            )


def _check_bay_conflict(proc: _BayProcess, trigger_event_id: int) -> FailureIdentity | None:
    """Check whether two distinct rovers hold active local claims for the same bay."""
    holders_by_bay: dict[str, list[tuple[str, int]]] = {}
    for (rover, bay), res_id in proc.local_claims.items():
        holders_by_bay.setdefault(bay, []).append((rover, res_id))
    for bay in sorted(holders_by_bay):
        holders = sorted(holders_by_bay[bay])
        if len(holders) >= 2:
            return FailureIdentity(
                model="bay_dispatch",
                invariant="exclusive_bay_local_claim",
                trigger_event_id=trigger_event_id,
                bay=bay,
                claims=tuple(holders),
            )
    return None


def simulate_bay(
    events: Sequence[BayEvent],
    policy: Policy,
    *,
    validate_full_history: bool = False,
) -> BayResult:
    """Simulate Case B independently under the specified policy.

    Args:
        events: Input trace events (sorted internally by (delivery_tick, event_id)).
        policy: FAULTY (matches release on (rover, bay) only) or FIXED (requires res_id).
        validate_full_history: If True, continue scanning events after a first violation
            so a trailing invalid event still marks the history INVALID_HISTORY
            (see CONTRACT_AMBIGUITIES B9).
    """
    ordered = order_events(events)
    for ev in ordered:
        _validate_bay_event_shape(ev)

    proc = _BayProcess()
    obs = _BayObserver()
    steps: list[BayStepRecord] = []
    first_failure: FailureIdentity | None = None
    invalid_event_id: int | None = None
    invalid_reason: str | None = None

    for ev in ordered:
        granted: bool | None = None
        violation: FailureIdentity | None = None
        step_invalid: str | None = None

        if ev.action is BayAction.REQUEST:
            assert ev.rover is not None and ev.bay is not None and ev.res_id is not None
            # Ambiguity B2: global reservation ID uniqueness, res_id > 0.
            if ev.res_id <= 0:
                step_invalid = f"non-positive reservation ID {ev.res_id}"
            elif ev.res_id in obs.used_res_ids:
                step_invalid = f"reused reservation ID {ev.res_id}"
            else:
                obs.used_res_ids.add(ev.res_id)
                # Canonical observer update (Ambiguity B1: occupied bay is valid denial,
                # even when requested by the same rover already holding it).
                if ev.bay not in obs.canon_dispatcher:
                    obs.canon_dispatcher[ev.bay] = (ev.rover, ev.res_id)
                    obs.canon_local[(ev.rover, ev.bay)] = ev.res_id

                # Simulated runtime update.
                if ev.bay not in proc.dispatcher:
                    proc.dispatcher[ev.bay] = (ev.rover, ev.res_id)
                    proc.local_claims[(ev.rover, ev.bay)] = ev.res_id
                    granted = True
                else:
                    granted = False

        elif ev.action is BayAction.RELEASE:
            assert ev.rover is not None and ev.bay is not None and ev.res_id is not None
            # Ambiguity B4: validate RELEASE against independent canonical state so a
            # prior faulty stale REDELIVER does not turn a legal history invalid.
            if ev.res_id <= 0:
                step_invalid = f"non-positive reservation ID {ev.res_id}"
            elif obs.canon_local.get((ev.rover, ev.bay)) != ev.res_id:
                step_invalid = (
                    f"RELEASE mismatch for local claim ({ev.rover}, {ev.bay}, {ev.res_id})"
                )
            elif obs.canon_dispatcher.get(ev.bay) != (ev.rover, ev.res_id):
                step_invalid = (
                    f"RELEASE mismatch for dispatcher ({ev.rover}, {ev.bay}, {ev.res_id})"
                )
            else:
                del obs.canon_local[(ev.rover, ev.bay)]
                del obs.canon_dispatcher[ev.bay]
                obs.delivered_releases[ev.event_id] = (ev.rover, ev.bay, ev.res_id)

                proc.recorded_releases[ev.event_id] = (ev.rover, ev.bay, ev.res_id)
                # Ambiguity B8: if faulty dispatcher was previously corrupted, clear local
                # claim if matching and clear dispatcher only if (rover, bay) matches.
                if proc.local_claims.get((ev.rover, ev.bay)) == ev.res_id:
                    del proc.local_claims[(ev.rover, ev.bay)]
                disp_entry = proc.dispatcher.get(ev.bay)
                if disp_entry is not None:
                    disp_rover, disp_res_id = disp_entry
                    if policy is Policy.FAULTY:
                        if disp_rover == ev.rover:
                            del proc.dispatcher[ev.bay]
                    elif policy is Policy.FIXED:
                        if disp_rover == ev.rover and disp_res_id == ev.res_id:
                            del proc.dispatcher[ev.bay]
                    else:
                        raise ValueError(f"unknown policy: {policy!r}")

        elif ev.action is BayAction.REDELIVER:
            assert ev.release_event_id is not None
            if ev.release_event_id not in obs.delivered_releases:
                step_invalid = (
                    f"REDELIVER references missing, future, or non-release event "
                    f"{ev.release_event_id}"
                )
            else:
                msg_rover, msg_bay, msg_res_id = proc.recorded_releases[ev.release_event_id]
                # Delivers ONLY the recorded release message to the dispatcher;
                # NEVER modifies any rover's local claim.
                disp_entry = proc.dispatcher.get(msg_bay)
                if disp_entry is not None:
                    disp_rover, disp_res_id = disp_entry
                    if policy is Policy.FAULTY:
                        if disp_rover == msg_rover:
                            del proc.dispatcher[msg_bay]
                    elif policy is Policy.FIXED:
                        if disp_rover == msg_rover and disp_res_id == msg_res_id:
                            del proc.dispatcher[msg_bay]
                    else:
                        raise ValueError(f"unknown policy: {policy!r}")

        if step_invalid is None:
            violation = _check_bay_conflict(proc, ev.event_id)

        steps.append(
            BayStepRecord(
                event_id=ev.event_id,
                delivery_tick=ev.delivery_tick,
                action=ev.action,
                granted=granted,
                state_snapshot=proc.snapshot(),
                violation=violation,
                invalid_reason=step_invalid,
            )
        )

        if step_invalid is not None:
            invalid_event_id = ev.event_id
            invalid_reason = step_invalid
            break

        if violation is not None and first_failure is None:
            first_failure = violation
            if not validate_full_history:
                break

    if invalid_event_id is not None:
        verdict = Verdict.INVALID_HISTORY
        reported_failure = None
    elif first_failure is not None:
        verdict = Verdict.TARGET_REPRODUCED
        reported_failure = first_failure
    else:
        verdict = Verdict.CLEAN
        reported_failure = None

    return BayResult(
        policy=policy,
        verdict=verdict,
        failure=reported_failure,
        invalid_event_id=invalid_event_id,
        invalid_reason=invalid_reason,
        steps=tuple(steps),
    )


@dataclass(frozen=True)
class BayComparison:
    faulty: BayResult
    fixed: BayResult
    first_divergence_event_id: int | None
    first_violation_event_id: int | None


def compare_bay(
    events: Sequence[BayEvent],
    *,
    validate_full_history: bool = False,
) -> BayComparison:
    """Compare FAULTY and FIXED policies on Case B aligned by stable event_id."""
    faulty = simulate_bay(
        events, Policy.FAULTY, validate_full_history=validate_full_history
    )
    fixed = simulate_bay(
        events, Policy.FIXED, validate_full_history=validate_full_history
    )
    first_div: int | None = None
    for s_faulty, s_fixed in zip(faulty.steps, fixed.steps):
        if s_faulty.event_id != s_fixed.event_id:
            break
        if s_faulty.state_snapshot != s_fixed.state_snapshot:
            first_div = s_faulty.event_id
            break
    return BayComparison(
        faulty=faulty,
        fixed=fixed,
        first_divergence_event_id=first_div,
        first_violation_event_id=(
            faulty.failure.trigger_event_id if faulty.failure is not None else None
        ),
    )


# =============================================================================
# Reducer target classifier (shared across both cases)
# =============================================================================


def classify_against_target(
    result: RetryResult | BayResult,
    target: FailureIdentity,
) -> Verdict:
    """Distinguish clean, invalid, exact target failure, and competing failures."""
    if result.verdict is Verdict.INVALID_HISTORY:
        return Verdict.INVALID_HISTORY
    if result.verdict is Verdict.CLEAN:
        return Verdict.CLEAN
    if result.failure == target:
        return Verdict.TARGET_REPRODUCED
    return Verdict.DIFFERENT_FAILURE
