"""Independent unittest specification suite for ReplayFold Cases A and B.

Verifies tests/spec_oracle.py directly against the written contract in
ReplayFold-Production-Prompt.md (Sections 6, 7, 8, and 11).

Run with:
    C:\\Users\\Lenovo\\AppData\\Local\\Programs\\Python\\Python313\\python.exe \\
        -m unittest discover -s tests -p "test_spec_*.py" -v
"""

from __future__ import annotations

import sys
import unittest
from collections import Counter
from pathlib import Path

TESTS_DIR = Path(__file__).resolve().parent
if str(TESTS_DIR) not in sys.path:
    sys.path.insert(0, str(TESTS_DIR))

from spec_oracle import (  # noqa: E402
    CONTRACT_AMBIGUITIES,
    BayAction,
    BayEvent,
    FailureIdentity,
    MalformedTraceError,
    Policy,
    RetryAction,
    RetryEvent,
    Verdict,
    classify_against_target,
    compare_bay,
    compare_retry,
    simulate_bay,
    simulate_retry,
)


def golden_case_a() -> list[RetryEvent]:
    """Return the exact 4-event Case A golden sequence for rover 0."""
    return [
        RetryEvent(event_id=37, delivery_tick=37, rover=0, action=RetryAction.STEP, cmd_id=42),
        RetryEvent(event_id=168, delivery_tick=168, rover=0, action=RetryAction.SAVE),
        RetryEvent(event_id=341, delivery_tick=341, rover=0, action=RetryAction.RESTART),
        RetryEvent(event_id=496, delivery_tick=496, rover=0, action=RetryAction.STEP, cmd_id=42),
    ]


def golden_case_b() -> list[BayEvent]:
    """Return the exact 5-event Case B golden sequence on bay X."""
    return [
        BayEvent(event_id=1, delivery_tick=10, action=BayAction.REQUEST, rover="A", bay="X", res_id=11),
        BayEvent(event_id=2, delivery_tick=20, action=BayAction.RELEASE, rover="A", bay="X", res_id=11),
        BayEvent(event_id=3, delivery_tick=30, action=BayAction.REQUEST, rover="A", bay="X", res_id=12),
        BayEvent(event_id=4, delivery_tick=40, action=BayAction.REDELIVER, rover="A", release_event_id=2),
        BayEvent(event_id=5, delivery_tick=50, action=BayAction.REQUEST, rover="B", bay="X", res_id=21),
    ]


class TestCaseARetryOracle(unittest.TestCase):
    def test_empty_history_clean(self) -> None:
        self.assertEqual(simulate_retry([], Policy.FAULTY).verdict, Verdict.CLEAN)
        self.assertEqual(simulate_retry([], Policy.FIXED).verdict, Verdict.CLEAN)
        cmp_res = compare_retry([])
        self.assertIsNone(cmp_res.first_divergence_event_id)
        self.assertIsNone(cmp_res.first_violation_event_id)

    def test_golden_sequence_faulty_vs_fixed(self) -> None:
        cmp_res = compare_retry(golden_case_a())

        self.assertEqual(cmp_res.faulty.positions, (1, 1, 1, 2))
        self.assertEqual(cmp_res.fixed.positions, (1, 1, 1, 1))
        self.assertEqual(cmp_res.first_divergence_event_id, 341)
        self.assertEqual(cmp_res.first_violation_event_id, 496)

        self.assertEqual(cmp_res.faulty.verdict, Verdict.TARGET_REPRODUCED)
        self.assertEqual(cmp_res.fixed.verdict, Verdict.CLEAN)
        expected_id = FailureIdentity(
            model="retry",
            invariant="idempotent_step_retry",
            trigger_event_id=496,
            rover="rover:0",
            command_id=42,
        )
        self.assertEqual(cmp_res.faulty.failure, expected_id)
        self.assertIsNone(cmp_res.fixed.failure)

        # Input order must not change result when delivery_tick orders events.
        reversed_input = list(reversed(golden_case_a()))
        self.assertEqual(compare_retry(reversed_input).faulty.positions, (1, 1, 1, 2))
        self.assertEqual(compare_retry(reversed_input).first_divergence_event_id, 341)

    def test_single_deletions_in_order(self) -> None:
        golden = golden_case_a()
        faulty_verdicts = []
        fixed_verdicts = []
        for idx in range(len(golden)):
            candidate = golden[:idx] + golden[idx + 1 :]
            faulty_verdicts.append(simulate_retry(candidate, Policy.FAULTY).verdict)
            fixed_verdicts.append(simulate_retry(candidate, Policy.FIXED).verdict)

        expected = [
            Verdict.CLEAN,
            Verdict.INVALID_HISTORY,
            Verdict.CLEAN,
            Verdict.CLEAN,
        ]
        self.assertEqual(faulty_verdicts, expected)
        self.assertEqual(fixed_verdicts, expected)

    def test_all_16_ordered_subsequences(self) -> None:
        golden = golden_case_a()
        faulty_counts: Counter[Verdict] = Counter()
        fixed_counts: Counter[Verdict] = Counter()
        faulty_violations: list[tuple[int, ...]] = []
        fixed_violations: list[tuple[int, ...]] = []

        for mask in range(1 << len(golden)):
            sub = [golden[i] for i in range(len(golden)) if (mask >> i) & 1]
            ids = tuple(ev.event_id for ev in sub)
            f_res = simulate_retry(sub, Policy.FAULTY)
            x_res = simulate_retry(sub, Policy.FIXED)
            faulty_counts[f_res.verdict] += 1
            fixed_counts[x_res.verdict] += 1
            if f_res.verdict is Verdict.TARGET_REPRODUCED:
                faulty_violations.append(ids)
            if x_res.verdict is Verdict.TARGET_REPRODUCED:
                fixed_violations.append(ids)

        self.assertEqual(sum(faulty_counts.values()), 16)
        self.assertEqual(sum(fixed_counts.values()), 16)
        self.assertEqual(faulty_violations, [(37, 168, 341, 496)])
        self.assertEqual(fixed_violations, [])
        self.assertEqual(
            faulty_counts,
            Counter(
                {
                    Verdict.INVALID_HISTORY: 4,
                    Verdict.CLEAN: 11,
                    Verdict.TARGET_REPRODUCED: 1,
                }
            ),
        )
        self.assertEqual(
            fixed_counts,
            Counter(
                {
                    Verdict.INVALID_HISTORY: 4,
                    Verdict.CLEAN: 12,
                }
            ),
        )

    def test_repeated_save_after_faulty_restore_does_not_corrupt_oracle(self) -> None:
        # After faulty RESTART drops proc.last_id to None, two SAVEs snapshot (1, None).
        # A second RESTART must remain valid (oracle freshness is 42 == 42), and the
        # retry STEP 42 must still be detected as TARGET_REPRODUCED, not INVALID_HISTORY.
        events = [
            RetryEvent(1, 10, 0, RetryAction.STEP, cmd_id=42),
            RetryEvent(2, 20, 0, RetryAction.SAVE),
            RetryEvent(3, 30, 0, RetryAction.RESTART),
            RetryEvent(4, 40, 0, RetryAction.SAVE),
            RetryEvent(5, 50, 0, RetryAction.SAVE),
            RetryEvent(6, 60, 0, RetryAction.RESTART),
            RetryEvent(7, 70, 0, RetryAction.STEP, cmd_id=42),
        ]
        f_res = simulate_retry(events, Policy.FAULTY)
        x_res = simulate_retry(events, Policy.FIXED)
        self.assertEqual(f_res.verdict, Verdict.TARGET_REPRODUCED)
        self.assertEqual(f_res.failure.trigger_event_id, 7)
        self.assertEqual(f_res.positions, (1, 1, 1, 1, 1, 1, 2))
        self.assertEqual(x_res.verdict, Verdict.CLEAN)
        self.assertEqual(x_res.positions, (1, 1, 1, 1, 1, 1, 1))

        # Negative control: a naive oracle that reads proc.checkpoint.last_id instead
        # of independent max_cmd_id falsely rejects event 6 as a stale checkpoint.
        proc_last_id = 42
        proc_ckpt_last_id = 42
        obs_max = 42
        proc_last_id = None  # faulty RESTART at 3
        proc_ckpt_last_id = proc_last_id  # faulty SAVE at 4
        self.assertNotEqual(proc_ckpt_last_id, obs_max)

    def test_repeated_save_after_violation_under_full_validation(self) -> None:
        events = golden_case_a() + [
            RetryEvent(500, 500, 0, RetryAction.SAVE),
            RetryEvent(510, 510, 0, RetryAction.RESTART),
            RetryEvent(520, 520, 0, RetryAction.STEP, cmd_id=42),
        ]
        f_res = simulate_retry(events, Policy.FAULTY, validate_full_history=True)
        self.assertEqual(f_res.verdict, Verdict.TARGET_REPRODUCED)
        self.assertEqual(f_res.failure.trigger_event_id, 496)

    def test_lower_and_non_positive_command_ids_invalid(self) -> None:
        lower = [
            RetryEvent(1, 10, 0, RetryAction.STEP, cmd_id=10),
            RetryEvent(2, 20, 0, RetryAction.STEP, cmd_id=9),
        ]
        self.assertEqual(simulate_retry(lower, Policy.FAULTY).verdict, Verdict.INVALID_HISTORY)
        self.assertEqual(simulate_retry(lower, Policy.FIXED).verdict, Verdict.INVALID_HISTORY)

        # Lower ID after faulty RESTART cleared proc.last_id must STILL be invalid.
        lower_after_restart = [
            RetryEvent(1, 10, 0, RetryAction.STEP, cmd_id=42),
            RetryEvent(2, 20, 0, RetryAction.SAVE),
            RetryEvent(3, 30, 0, RetryAction.RESTART),
            RetryEvent(4, 40, 0, RetryAction.STEP, cmd_id=41),
        ]
        res = simulate_retry(lower_after_restart, Policy.FAULTY)
        self.assertEqual(res.verdict, Verdict.INVALID_HISTORY)
        self.assertEqual(res.invalid_event_id, 4)

        for bad_id in (0, -5):
            ev = [RetryEvent(1, 10, 0, RetryAction.STEP, cmd_id=bad_id)]
            self.assertEqual(simulate_retry(ev, Policy.FAULTY).verdict, Verdict.INVALID_HISTORY)

    def test_restart_without_checkpoint_and_stale_checkpoint_invalid(self) -> None:
        no_ckpt = [RetryEvent(1, 10, 0, RetryAction.RESTART)]
        self.assertEqual(simulate_retry(no_ckpt, Policy.FAULTY).verdict, Verdict.INVALID_HISTORY)

        stale = [
            RetryEvent(1, 10, 0, RetryAction.STEP, cmd_id=10),
            RetryEvent(2, 20, 0, RetryAction.SAVE),
            RetryEvent(3, 30, 0, RetryAction.STEP, cmd_id=11),
            RetryEvent(4, 40, 0, RetryAction.RESTART),
        ]
        self.assertEqual(simulate_retry(stale, Policy.FAULTY).verdict, Verdict.INVALID_HISTORY)
        self.assertEqual(simulate_retry(stale, Policy.FIXED).verdict, Verdict.INVALID_HISTORY)

        stale_from_empty_save = [
            RetryEvent(1, 10, 0, RetryAction.SAVE),
            RetryEvent(2, 20, 0, RetryAction.STEP, cmd_id=1),
            RetryEvent(3, 30, 0, RetryAction.RESTART),
        ]
        self.assertEqual(
            simulate_retry(stale_from_empty_save, Policy.FAULTY).verdict,
            Verdict.INVALID_HISTORY,
        )

    def test_retry_after_save_keeps_checkpoint_fresh_and_duplicate_save(self) -> None:
        events = [
            RetryEvent(1, 10, 0, RetryAction.SAVE),
            RetryEvent(2, 20, 0, RetryAction.SAVE),
            RetryEvent(3, 30, 0, RetryAction.STEP, cmd_id=42),
            RetryEvent(4, 40, 0, RetryAction.SAVE),
            RetryEvent(5, 50, 0, RetryAction.SAVE),
            RetryEvent(6, 60, 0, RetryAction.STEP, cmd_id=42),
            RetryEvent(7, 70, 0, RetryAction.RESTART),
            RetryEvent(8, 80, 0, RetryAction.RESTART),  # Ambiguity A2: reusable ckpt
            RetryEvent(9, 90, 0, RetryAction.STEP, cmd_id=42),
        ]
        f_res = simulate_retry(events, Policy.FAULTY)
        x_res = simulate_retry(events, Policy.FIXED)
        self.assertEqual(f_res.verdict, Verdict.TARGET_REPRODUCED)
        self.assertEqual(f_res.failure.trigger_event_id, 9)
        self.assertEqual(x_res.verdict, Verdict.CLEAN)

    def test_divergence_without_violation_when_higher_cmd_follows_restart(self) -> None:
        # Ambiguity A5: faulty drops last_id at 341, then higher cmd 43 re-syncs both.
        events = golden_case_a()[:3] + [
            RetryEvent(400, 400, 0, RetryAction.STEP, cmd_id=43),
        ]
        cmp_res = compare_retry(events)
        self.assertEqual(cmp_res.faulty.verdict, Verdict.CLEAN)
        self.assertEqual(cmp_res.fixed.verdict, Verdict.CLEAN)
        self.assertEqual(cmp_res.first_divergence_event_id, 341)
        self.assertIsNone(cmp_res.first_violation_event_id)
        self.assertEqual(cmp_res.faulty.positions, (1, 1, 1, 2))
        self.assertEqual(cmp_res.fixed.positions, (1, 1, 1, 2))

    def test_multi_rover_interleaving_and_competing_failure_identity(self) -> None:
        events = [
            RetryEvent(10, 10, 1, RetryAction.STEP, cmd_id=100),
            RetryEvent(37, 37, 0, RetryAction.STEP, cmd_id=42),
            RetryEvent(50, 50, 1, RetryAction.SAVE),
            RetryEvent(100, 100, 2, RetryAction.STEP, cmd_id=7),
            RetryEvent(168, 168, 0, RetryAction.SAVE),
            RetryEvent(200, 200, 1, RetryAction.STEP, cmd_id=101),
            RetryEvent(341, 341, 0, RetryAction.RESTART),
            RetryEvent(400, 400, 2, RetryAction.STEP, cmd_id=7),
            RetryEvent(496, 496, 0, RetryAction.STEP, cmd_id=42),
        ]
        cmp_res = compare_retry(events)
        self.assertEqual(cmp_res.first_divergence_event_id, 341)
        self.assertEqual(cmp_res.first_violation_event_id, 496)
        self.assertEqual(cmp_res.faulty.failure.rover, "rover:0")
        self.assertEqual(cmp_res.faulty.failure.command_id, 42)
        self.assertEqual(cmp_res.fixed.verdict, Verdict.CLEAN)

        # Competing failure on rover 1 (at 300) must be DIFFERENT_FAILURE from rover 0 at 496.
        target = cmp_res.faulty.failure
        competing = [
            RetryEvent(1, 1, 1, RetryAction.STEP, cmd_id=10),
            RetryEvent(2, 2, 1, RetryAction.SAVE),
            RetryEvent(3, 3, 1, RetryAction.RESTART),
            RetryEvent(4, 4, 1, RetryAction.STEP, cmd_id=10),
        ] + golden_case_a()
        self.assertEqual(
            classify_against_target(simulate_retry(competing, Policy.FAULTY), target),
            Verdict.DIFFERENT_FAILURE,
        )

    def test_tied_virtual_tick_ordered_by_event_id(self) -> None:
        # All at delivery_tick=100; ascending event_id gives valid 37 -> 168 -> 341 -> 496.
        tied_valid = [
            RetryEvent(event_id=ev.event_id, delivery_tick=100, rover=0, action=ev.action, cmd_id=ev.cmd_id)
            for ev in reversed(golden_case_a())
        ]
        cmp_res = compare_retry(tied_valid)
        self.assertEqual(cmp_res.faulty.verdict, Verdict.TARGET_REPRODUCED)
        self.assertEqual(cmp_res.first_divergence_event_id, 341)
        self.assertEqual(cmp_res.first_violation_event_id, 496)

        # Give RESTART a smaller event_id at the same tick -> runs before SAVE -> invalid.
        tied_invalid = [
            RetryEvent(10, 100, 0, RetryAction.STEP, cmd_id=42),
            RetryEvent(20, 100, 0, RetryAction.RESTART),
            RetryEvent(30, 100, 0, RetryAction.SAVE),
        ]
        self.assertEqual(
            simulate_retry(tied_invalid, Policy.FAULTY).verdict,
            Verdict.INVALID_HISTORY,
        )

    def test_trailing_invalid_ambiguity_a7(self) -> None:
        events = golden_case_a() + [RetryEvent(600, 600, 0, RetryAction.STEP, cmd_id=1)]
        stop_res = simulate_retry(events, Policy.FAULTY, validate_full_history=False)
        full_res = simulate_retry(events, Policy.FAULTY, validate_full_history=True)
        self.assertEqual(stop_res.verdict, Verdict.TARGET_REPRODUCED)
        self.assertEqual(full_res.verdict, Verdict.INVALID_HISTORY)
        self.assertEqual(full_res.invalid_event_id, 600)

    def test_duplicate_event_id_is_malformed(self) -> None:
        dup = [
            RetryEvent(1, 10, 0, RetryAction.STEP, cmd_id=1),
            RetryEvent(1, 20, 0, RetryAction.SAVE),
        ]
        with self.assertRaises(MalformedTraceError):
            simulate_retry(dup, Policy.FAULTY)


class TestCaseBBayDispatchOracle(unittest.TestCase):
    def test_empty_history_clean(self) -> None:
        self.assertEqual(simulate_bay([], Policy.FAULTY).verdict, Verdict.CLEAN)
        self.assertEqual(simulate_bay([], Policy.FIXED).verdict, Verdict.CLEAN)

    def test_golden_sequence_faulty_vs_fixed(self) -> None:
        cmp_res = compare_bay(golden_case_b())
        self.assertEqual(cmp_res.first_divergence_event_id, 4)
        self.assertEqual(cmp_res.first_violation_event_id, 5)
        self.assertEqual(cmp_res.faulty.verdict, Verdict.TARGET_REPRODUCED)
        self.assertEqual(cmp_res.fixed.verdict, Verdict.CLEAN)

        expected_id = FailureIdentity(
            model="bay_dispatch",
            invariant="exclusive_bay_local_claim",
            trigger_event_id=5,
            bay="X",
            claims=(("A", 12), ("B", 21)),
        )
        self.assertEqual(cmp_res.faulty.failure, expected_id)
        self.assertIsNone(cmp_res.fixed.failure)

        # At event 4, faulty dispatcher is empty while A still locally claims (X, 12).
        step4_f = cmp_res.faulty.steps[3]
        step4_x = cmp_res.fixed.steps[3]
        self.assertEqual(step4_f.state_snapshot.dispatcher, ())
        self.assertEqual(step4_f.state_snapshot.local_claims, (("A", "X", 12),))
        self.assertEqual(step4_x.state_snapshot.dispatcher, (("X", "A", 12),))
        self.assertEqual(step4_x.state_snapshot.local_claims, (("A", "X", 12),))

        # At event 5, fixed denies B; faulty grants B while A still locally claims X.
        step5_f = cmp_res.faulty.steps[4]
        step5_x = cmp_res.fixed.steps[4]
        self.assertTrue(step5_f.granted)
        self.assertEqual(step5_f.state_snapshot.dispatcher, (("X", "B", 21),))
        self.assertEqual(
            step5_f.state_snapshot.local_claims,
            (("A", "X", 12), ("B", "X", 21)),
        )
        self.assertFalse(step5_x.granted)

        # Negative control: a dispatcher-only check sees only 1 holder (B, 21) at event 5
        # and therefore misses the simultaneous-claim conflict.
        self.assertEqual(len(step5_f.state_snapshot.dispatcher), 1)
        self.assertEqual(len(step5_f.state_snapshot.local_claims), 2)

    def test_single_deletions_in_order(self) -> None:
        golden = golden_case_b()
        faulty_verdicts = []
        fixed_verdicts = []
        for idx in range(len(golden)):
            candidate = golden[:idx] + golden[idx + 1 :]
            faulty_verdicts.append(simulate_bay(candidate, Policy.FAULTY).verdict)
            fixed_verdicts.append(simulate_bay(candidate, Policy.FIXED).verdict)

        expected = [
            Verdict.INVALID_HISTORY,
            Verdict.INVALID_HISTORY,
            Verdict.CLEAN,
            Verdict.CLEAN,
            Verdict.CLEAN,
        ]
        self.assertEqual(faulty_verdicts, expected)
        self.assertEqual(fixed_verdicts, expected)

    def test_all_32_ordered_subsequences(self) -> None:
        golden = golden_case_b()
        faulty_counts: Counter[Verdict] = Counter()
        fixed_counts: Counter[Verdict] = Counter()
        faulty_conflicts: list[tuple[int, ...]] = []

        for mask in range(1 << len(golden)):
            sub = [golden[i] for i in range(len(golden)) if (mask >> i) & 1]
            ids = tuple(ev.event_id for ev in sub)
            f_res = simulate_bay(sub, Policy.FAULTY)
            x_res = simulate_bay(sub, Policy.FIXED)
            faulty_counts[f_res.verdict] += 1
            fixed_counts[x_res.verdict] += 1
            if f_res.verdict is Verdict.TARGET_REPRODUCED:
                faulty_conflicts.append(ids)

        self.assertEqual(sum(faulty_counts.values()), 32)
        self.assertEqual(sum(fixed_counts.values()), 32)
        self.assertEqual(faulty_conflicts, [(1, 2, 3, 4, 5)])
        self.assertEqual(
            faulty_counts,
            Counter(
                {
                    Verdict.INVALID_HISTORY: 16,
                    Verdict.CLEAN: 15,
                    Verdict.TARGET_REPRODUCED: 1,
                }
            ),
        )
        self.assertEqual(
            fixed_counts,
            Counter(
                {
                    Verdict.INVALID_HISTORY: 16,
                    Verdict.CLEAN: 16,
                }
            ),
        )

    def test_missing_future_and_non_release_references_invalid(self) -> None:
        cases = {
            "missing": [
                BayEvent(1, 10, BayAction.REDELIVER, rover="A", release_event_id=99),
            ],
            "self_ref": [
                BayEvent(1, 10, BayAction.REDELIVER, rover="A", release_event_id=1),
            ],
            "future_same_tick_higher_id": [
                BayEvent(1, 10, BayAction.REQUEST, rover="A", bay="X", res_id=11),
                BayEvent(2, 20, BayAction.REDELIVER, rover="A", release_event_id=3),
                BayEvent(3, 20, BayAction.RELEASE, rover="A", bay="X", res_id=11),
            ],
            "future_later_tick_lower_id": [
                BayEvent(1, 10, BayAction.REQUEST, rover="A", bay="X", res_id=11),
                BayEvent(2, 30, BayAction.RELEASE, rover="A", bay="X", res_id=11),
                BayEvent(4, 20, BayAction.REDELIVER, rover="A", release_event_id=2),
            ],
            "points_to_request": [
                BayEvent(1, 10, BayAction.REQUEST, rover="A", bay="X", res_id=11),
                BayEvent(2, 20, BayAction.REDELIVER, rover="A", release_event_id=1),
            ],
            "points_to_redeliver": [
                BayEvent(1, 10, BayAction.REQUEST, rover="A", bay="X", res_id=11),
                BayEvent(2, 20, BayAction.RELEASE, rover="A", bay="X", res_id=11),
                BayEvent(3, 30, BayAction.REDELIVER, rover="A", release_event_id=2),
                BayEvent(4, 40, BayAction.REDELIVER, rover="A", release_event_id=3),
            ],
        }
        for name, events in cases.items():
            with self.subTest(case=name):
                self.assertEqual(
                    simulate_bay(events, Policy.FAULTY).verdict,
                    Verdict.INVALID_HISTORY,
                )
                self.assertEqual(
                    simulate_bay(events, Policy.FIXED).verdict,
                    Verdict.INVALID_HISTORY,
                )

    def test_tied_virtual_tick_valid_when_release_has_smaller_event_id(self) -> None:
        events = [
            BayEvent(event_id=ev.event_id, delivery_tick=100, action=ev.action, rover=ev.rover, bay=ev.bay, res_id=ev.res_id, release_event_id=ev.release_event_id)
            for ev in reversed(golden_case_b())
        ]
        cmp_res = compare_bay(events)
        self.assertEqual(cmp_res.faulty.verdict, Verdict.TARGET_REPRODUCED)
        self.assertEqual(cmp_res.first_divergence_event_id, 4)
        self.assertEqual(cmp_res.first_violation_event_id, 5)
        self.assertEqual(cmp_res.fixed.verdict, Verdict.CLEAN)

    def test_release_without_matching_reservation_and_reused_res_ids_invalid(self) -> None:
        invalid_cases = {
            "release_empty": [BayEvent(1, 10, BayAction.RELEASE, rover="A", bay="X", res_id=11)],
            "wrong_rover": [
                BayEvent(1, 10, BayAction.REQUEST, rover="A", bay="X", res_id=11),
                BayEvent(2, 20, BayAction.RELEASE, rover="B", bay="X", res_id=11),
            ],
            "wrong_bay": [
                BayEvent(1, 10, BayAction.REQUEST, rover="A", bay="X", res_id=11),
                BayEvent(2, 20, BayAction.RELEASE, rover="A", bay="Y", res_id=11),
            ],
            "wrong_res_id": [
                BayEvent(1, 10, BayAction.REQUEST, rover="A", bay="X", res_id=11),
                BayEvent(2, 20, BayAction.RELEASE, rover="A", bay="X", res_id=12),
            ],
            "double_release": [
                BayEvent(1, 10, BayAction.REQUEST, rover="A", bay="X", res_id=11),
                BayEvent(2, 20, BayAction.RELEASE, rover="A", bay="X", res_id=11),
                BayEvent(3, 30, BayAction.RELEASE, rover="A", bay="X", res_id=11),
            ],
            "reused_res_id_after_release": [
                BayEvent(1, 10, BayAction.REQUEST, rover="A", bay="X", res_id=11),
                BayEvent(2, 20, BayAction.RELEASE, rover="A", bay="X", res_id=11),
                BayEvent(3, 30, BayAction.REQUEST, rover="B", bay="X", res_id=11),
            ],
            "reused_res_id_after_denial": [
                BayEvent(1, 10, BayAction.REQUEST, rover="A", bay="X", res_id=11),
                BayEvent(2, 20, BayAction.REQUEST, rover="B", bay="X", res_id=12),
                BayEvent(3, 30, BayAction.REQUEST, rover="B", bay="Y", res_id=12),
            ],
            "non_positive_res_id": [
                BayEvent(1, 10, BayAction.REQUEST, rover="A", bay="X", res_id=0),
            ],
        }
        for name, events in invalid_cases.items():
            with self.subTest(case=name):
                self.assertEqual(
                    simulate_bay(events, Policy.FAULTY).verdict,
                    Verdict.INVALID_HISTORY,
                )

    def test_redelivery_noop_cases_and_repeated_redeliver(self) -> None:
        free_bay = [
            BayEvent(1, 10, BayAction.REQUEST, rover="A", bay="X", res_id=11),
            BayEvent(2, 20, BayAction.RELEASE, rover="A", bay="X", res_id=11),
            BayEvent(3, 30, BayAction.REDELIVER, rover="A", release_event_id=2),
            BayEvent(4, 40, BayAction.REDELIVER, rover="A", release_event_id=2),
        ]
        self.assertEqual(simulate_bay(free_bay, Policy.FAULTY).verdict, Verdict.CLEAN)
        self.assertEqual(simulate_bay(free_bay, Policy.FIXED).verdict, Verdict.CLEAN)

        different_rover = [
            BayEvent(1, 10, BayAction.REQUEST, rover="A", bay="X", res_id=11),
            BayEvent(2, 20, BayAction.RELEASE, rover="A", bay="X", res_id=11),
            BayEvent(3, 30, BayAction.REQUEST, rover="B", bay="X", res_id=21),
            BayEvent(4, 40, BayAction.REDELIVER, rover="A", release_event_id=2),
        ]
        cmp_res = compare_bay(different_rover)
        self.assertEqual(cmp_res.faulty.verdict, Verdict.CLEAN)
        self.assertEqual(cmp_res.fixed.verdict, Verdict.CLEAN)
        self.assertIsNone(cmp_res.first_divergence_event_id)

    def test_legal_release_after_faulty_redeliver_stays_legal_ambiguity_b4(self) -> None:
        events = golden_case_b()[:4] + [
            BayEvent(5, 50, BayAction.RELEASE, rover="A", bay="X", res_id=12),
        ]
        cmp_res = compare_bay(events)
        self.assertEqual(cmp_res.faulty.verdict, Verdict.CLEAN)
        self.assertEqual(cmp_res.fixed.verdict, Verdict.CLEAN)
        self.assertEqual(cmp_res.first_divergence_event_id, 4)

    def test_same_rover_re_request_ambiguity_b1_and_b6(self) -> None:
        # B1: requesting a bay already held is a valid denial (matches 16/15/1 counts).
        b1 = [
            BayEvent(1, 10, BayAction.REQUEST, rover="A", bay="X", res_id=11),
            BayEvent(2, 20, BayAction.REQUEST, rover="A", bay="X", res_id=12),
        ]
        res = simulate_bay(b1, Policy.FIXED)
        self.assertEqual(res.verdict, Verdict.CLEAN)
        self.assertFalse(res.steps[1].granted)

        # B6: after faulty stale REDELIVER clears dispatcher, same rover A requesting X
        # again diverges (self-overwrite 12 -> 13) without creating a two-rover conflict.
        b6 = golden_case_b()[:4] + [
            BayEvent(5, 50, BayAction.REQUEST, rover="A", bay="X", res_id=13),
        ]
        cmp_res = compare_bay(b6)
        self.assertEqual(cmp_res.faulty.verdict, Verdict.CLEAN)
        self.assertEqual(cmp_res.first_divergence_event_id, 4)
        self.assertEqual(cmp_res.faulty.steps[4].state_snapshot.local_claims, (("A", "X", 13),))
        self.assertEqual(cmp_res.fixed.steps[4].state_snapshot.local_claims, (("A", "X", 12),))

    def test_competing_conflict_pairs_distinguished(self) -> None:
        target = simulate_bay(golden_case_b(), Policy.FAULTY).failure
        assert target is not None

        # Deleting event 5 (B/21) exposes a DIFFERENT conflict (A/12 vs C/31) at event 6.
        extended = golden_case_b() + [
            BayEvent(6, 60, BayAction.REQUEST, rover="C", bay="X", res_id=31),
        ]
        self.assertEqual(
            classify_against_target(simulate_bay(extended, Policy.FAULTY), target),
            Verdict.TARGET_REPRODUCED,
        )
        without_b = [ev for ev in extended if ev.event_id != 5]
        res_c = simulate_bay(without_b, Policy.FAULTY)
        self.assertEqual(classify_against_target(res_c, target), Verdict.DIFFERENT_FAILURE)
        self.assertEqual(res_c.failure.trigger_event_id, 6)
        self.assertEqual(res_c.failure.claims, (("A", 12), ("C", 31)))

        # Conflict on a different bay Y is also DIFFERENT_FAILURE.
        bay_y = [
            BayEvent(10, 10, BayAction.REQUEST, rover="C", bay="Y", res_id=41),
            BayEvent(20, 20, BayAction.RELEASE, rover="C", bay="Y", res_id=41),
            BayEvent(30, 30, BayAction.REQUEST, rover="C", bay="Y", res_id=42),
            BayEvent(40, 40, BayAction.REDELIVER, rover="C", release_event_id=20),
            BayEvent(50, 50, BayAction.REQUEST, rover="D", bay="Y", res_id=51),
        ]
        self.assertEqual(
            classify_against_target(simulate_bay(bay_y, Policy.FAULTY), target),
            Verdict.DIFFERENT_FAILURE,
        )

    def test_single_rover_filter_loses_conflict(self) -> None:
        golden = golden_case_b()
        only_a = [ev for ev in golden if ev.rover == "A"]
        only_b = [ev for ev in golden if ev.rover == "B"]
        cmp_a = compare_bay(only_a)
        cmp_b = compare_bay(only_b)
        self.assertEqual(cmp_a.faulty.verdict, Verdict.CLEAN)
        self.assertEqual(cmp_a.first_divergence_event_id, 4)
        self.assertEqual(cmp_b.faulty.verdict, Verdict.CLEAN)
        self.assertIsNone(cmp_b.first_divergence_event_id)

    def test_additional_bays_and_irrelevant_traffic_preserve_target(self) -> None:
        target = simulate_bay(golden_case_b(), Policy.FAULTY).failure
        assert target is not None

        traffic = [
            BayEvent(100, 5, BayAction.REQUEST, rover="A", bay="Y", res_id=101),
            BayEvent(101, 15, BayAction.REQUEST, rover="B", bay="Z", res_id=102),
            BayEvent(102, 25, BayAction.REQUEST, rover="C", bay="W", res_id=103),
            BayEvent(103, 35, BayAction.RELEASE, rover="A", bay="Y", res_id=101),
            BayEvent(104, 45, BayAction.RELEASE, rover="C", bay="W", res_id=103),
            BayEvent(105, 48, BayAction.REQUEST, rover="C", bay="Y", res_id=104),
        ]
        combined = traffic + golden_case_b()
        res_f = simulate_bay(combined, Policy.FAULTY)
        res_x = simulate_bay(combined, Policy.FIXED)
        self.assertEqual(classify_against_target(res_f, target), Verdict.TARGET_REPRODUCED)
        self.assertEqual(res_x.verdict, Verdict.CLEAN)

    def test_trailing_invalid_ambiguity_b9(self) -> None:
        events = golden_case_b() + [
            BayEvent(6, 60, BayAction.REDELIVER, rover="A", release_event_id=999),
        ]
        stop_res = simulate_bay(events, Policy.FAULTY, validate_full_history=False)
        full_res = simulate_bay(events, Policy.FAULTY, validate_full_history=True)
        self.assertEqual(stop_res.verdict, Verdict.TARGET_REPRODUCED)
        self.assertEqual(full_res.verdict, Verdict.INVALID_HISTORY)
        self.assertEqual(full_res.invalid_event_id, 6)

    def test_duplicate_event_id_is_malformed(self) -> None:
        dup = [
            BayEvent(1, 10, BayAction.REQUEST, rover="A", bay="X", res_id=11),
            BayEvent(1, 20, BayAction.REQUEST, rover="B", bay="Y", res_id=12),
        ]
        with self.assertRaises(MalformedTraceError):
            simulate_bay(dup, Policy.FAULTY)

    def test_contract_ambiguities_documented(self) -> None:
        prefixes = {entry.split(":", 1)[0] for entry in CONTRACT_AMBIGUITIES}
        for required in ("A1", "A2", "A3", "A7", "B1", "B2", "B3", "B4", "B5", "B6", "B8", "B9", "B10"):
            self.assertIn(required, prefixes)


if __name__ == "__main__":
    unittest.main()
