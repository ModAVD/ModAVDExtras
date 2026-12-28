# SPDX-License-Identifier: LGPL-3.0-or-later
"""The keyboard load precondition can be tested without booting a guest."""
import os
import tempfile
import unittest
from unittest import mock

with tempfile.TemporaryDirectory() as unused:
    os.environ.setdefault("RUNNER_TEMP", unused)
    import keyboard_measure as measure


def receipt(first, second, processors=2):
    return {"wall_ns": 1_000_000_000, "processors": processors,
            "worker_cpu_ns": [first, second]}


class LoadGate(unittest.TestCase):
    def guest(self, rows, attempts):
        guest = object.__new__(measure.KeyboardGuest)
        guest.loaded = True
        guest.warmup_attempts = attempts
        samples = iter(rows)
        guest.receipt = mock.Mock(side_effect=lambda op, sample: next(samples) if op == "snapshot" else {})
        return guest

    def test_exact_load_threshold_and_unbalanced_workers(self):
        for row, expected in ((receipt(600_000_000, 600_000_000), True),
                              (receipt(599_000_000, 600_000_000), False),
                              (receipt(240_000_000, 1_000_000_000), False),
                              (receipt(700_000_000, 700_000_000, 1), False)):
            self.assertEqual(measure.load_status(row, True)[1], expected)

    def test_pre_send_confirmation_restarts_after_a_dip(self):
        good = receipt(650_000_000, 650_000_000)
        low = receipt(550_000_000, 550_000_000)
        guest = self.guest([good, good, good, low, good, good], 6)
        with mock.patch.object(measure.time, "sleep"), mock.patch.object(measure, "log") as log:
            guest.wait_for_load("warmup")
            guest.wait_for_load("before-first-send")
        # Warmup passed at 2; the first pre-send pair did not. Require
        # two fresh valid intervals, without sending or resetting a real sample.
        self.assertEqual(guest.receipt.call_args_list,
                         [mock.call(op, -1) for _ in range(6) for op in ("reset", "snapshot")])
        self.assertTrue(any("before-first-send 1" in call.args[0] and "valid=False" in call.args[0]
                            for call in log.call_args_list))

    def test_no_stable_load_is_an_environment_error(self):
        good = receipt(650_000_000, 650_000_000)
        low = receipt(550_000_000, 550_000_000)
        guest = self.guest([good, low, good], 3)
        with mock.patch.object(measure.time, "sleep"), mock.patch.object(measure, "log"):
            with self.assertRaisesRegex(measure.EnvironmentNotReady, "environment-not-ready-load: before-first-send"):
                guest.wait_for_load("before-first-send")
        self.assertEqual(guest.receipt.call_args_list,
                         [mock.call(op, -1) for _ in range(3) for op in ("reset", "snapshot")])


if __name__ == "__main__":
    unittest.main()
