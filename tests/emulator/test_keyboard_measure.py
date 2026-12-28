# SPDX-License-Identifier: LGPL-3.0-or-later
"""The keyboard load precondition can be tested without booting a guest."""
import json
import os
from pathlib import Path
import tempfile
import unittest
from unittest import mock

with tempfile.TemporaryDirectory() as unused:
    os.environ.setdefault("RUNNER_TEMP", unused)
    import keyboard_measure as measure
    from run import OracleFailure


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


class MainWiring(unittest.TestCase):
    """Drive the real main() orchestration with fake devices, never an emulator."""

    def run_main(self, *, mode="require-exact", stop_at=None, wrong_idle=False, invalid_loaded=False):
        events, rows = [], []
        lib = mock.Mock()
        lib.open.side_effect = lambda: (events.append(("open",)), object())[1]
        lib.close_.side_effect = lambda handle: events.append(("close",))
        emu = mock.Mock()
        completion = mock.Mock()

        class Guest:
            def __init__(self, loaded, warmup_attempts):
                self.loaded = loaded
                events.append(("guest", loaded))
                if loaded and stop_at == "warmup":
                    raise measure.EnvironmentNotReady("environment-not-ready-load: warmup: unsettled")

            def wait_for_load(self, stage):
                events.append(("recheck", self.loaded, stage))
                if stop_at == "before-first-send":
                    raise measure.EnvironmentNotReady("environment-not-ready-load: before-first-send: unsettled")

        def measured(library, handle, guest, stream, sample, length, mode, gap_ms):
            self.assertIs(library, lib)
            self.assertIs(stream, completion)
            events.append(("sample", guest.loaded, sample, length))
            expected = measure.payload(sample, length)
            wrong = wrong_idle and not guest.loaded and sample == 0 and length == 512
            valid = not (invalid_loaded and guest.loaded and sample == 0 and length == 512)
            actual = expected[:40] + expected[56:] if wrong else expected
            row = {
                "sample": sample, "length": length, "loaded": guest.loaded,
                "rc": measure.OK, "exact": not wrong, "text_exact": not wrong,
                "expected": expected, "actual": actual, "actual_length": len(actual),
                "known_guest_buffer_loss": None, "load_valid": valid, "processors": 2,
                "worker_cores": [0.65, 0.65] if guest.loaded and valid else [0.55, 0.55] if guest.loaded else [0, 0],
                "api_ms": 820 if length == 100 else 4200,
                "arrival_ms": 900 if length == 100 else 4400,
                "done_observed_ms": None if wrong else (830 if length == 100 else 4300),
            }
            # Match the real measurement's append-only receipt contract.
            rows.append(row)
            return row

        with tempfile.TemporaryDirectory() as folder:
            out = Path(folder)
            emu.stop.side_effect = lambda: self.assertTrue((out / "pacing-summary.json").is_file())
            args = ["keyboard_measure.py", "fake.so", "--chunk", "4" if mode == "old-gap" else "1",
                    "--gap", "4" if mode == "old-gap" else "8", "--mode", mode]
            env = {"GITHUB_ACTIONS": "true", "RUNNER_OS": "Linux",
                   "GITHUB_STEP_SUMMARY": str(out / "step-summary.md")}
            with mock.patch.dict(os.environ, env), mock.patch.object(measure.sys, "argv", args), \
                    mock.patch.multiple(measure, OUT=out, RECEIPTS=rows, Library=mock.Mock(return_value=lib),
                                        Emulator=mock.Mock(return_value=emu), CompletionLog=mock.Mock(return_value=completion),
                                        KeyboardGuest=Guest, measure_one=measured, adb=mock.Mock(return_value=b""),
                                        log=mock.Mock()):
                error = None
                try:
                    measure.main()
                except (OracleFailure, SystemExit) as exc:
                    error = exc
                summary = json.loads((out / "pacing-summary.json").read_text(encoding="utf-8"))
                report = out / "step-summary.md"
                if summary["environment_load_error"]:
                    report_text = report.read_text(encoding="utf-8")
                    self.assertIn(summary["environment_load_error"], report_text)
                    if summary["valid_text_failure"]:
                        self.assertIn(summary["valid_text_failure"], report_text)
                    if summary["old_gap_reproduced"]:
                        self.assertIn("old-gap reproduction recorded", report_text)
            # Even a failed precondition must close the original CI objects
            # and preserve the guest log before reporting the combined result.
            emu.stop.assert_called_once()
            emu.cleanup.assert_called_once()
            completion.close.assert_called_once()
            self.assertTrue((out / "keyboard-guest.log").is_file())
            self.assertEqual(lib.open.call_count, lib.close_.call_count)
        return error, events, rows, summary

    def test_main_checks_load_again_before_first_real_loaded_send(self):
        error, events, rows, summary = self.run_main()
        self.assertIsNone(error)
        first = events.index(("sample", True, 0, 512))
        self.assertEqual(events[first-3:first],
                         [("guest", True), ("open",), ("recheck", True, "before-first-send")])
        self.assertEqual(events.count(("recheck", True, "before-first-send")), 1)
        self.assertEqual(len(rows), 46)
        self.assertEqual([(g["loaded"], g["length"], g["samples"]) for g in summary["groups"]],
                         [(False, 512, 20), (False, 100, 3), (True, 512, 20), (True, 100, 3)])

    def test_main_reports_idle_text_error_with_either_load_precondition_failure(self):
        for stage in ("warmup", "before-first-send"):
            with self.subTest(stage=stage):
                error, events, rows, summary = self.run_main(stop_at=stage, wrong_idle=True)
                self.assertIsInstance(error, OracleFailure)
                self.assertIn(f"environment-not-ready-load: {stage}", str(error))
                self.assertIn("keyboard pacing lost or corrupted text in 1 samples", str(error))
                self.assertIn(stage, summary["load_precondition_error"])
                self.assertEqual(summary["valid_text_failure"], "keyboard pacing lost or corrupted text in 1 samples")
                self.assertEqual([(g["loaded"], g["length"], g["samples"]) for g in summary["groups"]],
                                 [(False, 512, 20), (False, 100, 3)])
                self.assertEqual(len(rows), 23)
                self.assertFalse(rows[0]["text_exact"])
                self.assertFalse(any(event[:2] == ("sample", True) for event in events))

    def test_main_reports_environment_only_without_an_idle_value_failure(self):
        error, _, rows, summary = self.run_main(stop_at="warmup")
        self.assertIsInstance(error, measure.EnvironmentNotReady)
        self.assertIn("environment-not-ready-load: warmup", str(error))
        self.assertIsNone(summary["valid_text_failure"])
        self.assertEqual(len(rows), 23)

    def test_main_reports_both_completed_sample_load_and_text_failures(self):
        error, _, rows, summary = self.run_main(wrong_idle=True, invalid_loaded=True)
        self.assertIsInstance(error, OracleFailure)
        self.assertIn("environment-not-ready-load: 1 samples", str(error))
        self.assertIn("keyboard pacing lost or corrupted text in 1 samples", str(error))
        self.assertEqual(len(rows), 46)
        self.assertEqual(len(summary["environment_load_failures"]), 1)
        self.assertTrue(summary["environment_load_failures"][0]["loaded"])
        self.assertEqual(summary["environment_load_failures"][0]["sample"], 0)

    def test_main_keeps_a_reproduced_old_gap_alongside_load_failure(self):
        for stage in ("warmup", "before-first-send"):
            with self.subTest(stage=stage):
                error, _, rows, summary = self.run_main(mode="old-gap", stop_at=stage, wrong_idle=True)
                self.assertIsInstance(error, SystemExit)
                self.assertIn("EXPECTED NEGATIVE: old 4 ms pacing", str(error))
                self.assertIn(f"environment-not-ready-load: {stage}", str(error))
                self.assertTrue(summary["old_gap_reproduced"])
                self.assertEqual(len(rows), 20)

    def test_main_does_not_count_load_failure_as_an_old_gap_reproduction(self):
        error, _, _, summary = self.run_main(mode="old-gap", stop_at="before-first-send")
        self.assertIsInstance(error, measure.EnvironmentNotReady)
        self.assertIn("no valid sample reproduced loss", str(error))
        self.assertFalse(summary["old_gap_reproduced"])


if __name__ == "__main__":
    unittest.main()
