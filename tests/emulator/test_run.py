# SPDX-License-Identifier: LGPL-3.0-or-later
"""Parts of run.py that need no emulator: the legacy tear classifier, and waiting
for a still picture while adb fails."""
import contextlib
import io
import os
from pathlib import Path
import subprocess as sp
import tempfile
import unittest
from unittest import mock

with tempfile.TemporaryDirectory() as unused:
    # run.py names its output directory when it is imported.
    os.environ.setdefault("RUNNER_TEMP", unused)
    import run


class Tears(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.addCleanup(setattr, run, "OUT", run.OUT)
        run.OUT = Path(folder.name)
        self.patterns = [run.pattern(60, 100, n) for n in (0, 1)]

    def test_whole_frames(self):
        for phase, frame in enumerate(self.patterns):
            self.assertEqual(run.identify_phase(frame, self.patterns, 60, 100), (phase, (0, 0)))

    def test_accepted_and_rejected_shapes(self):
        accepted, rejected = run.check_tear_examples(self.patterns, 60, 100)
        self.assertEqual((len(accepted), len(rejected)), (4, 8))

    def test_a_tear_is_never_a_whole_frame(self):
        a, b = self.patterns
        for tail in (0, 6):
            end = (60*100-tail)*4
            with self.assertRaisesRegex(run.OracleFailure, "not one complete frame"):
                run.identify_phase(a[:12000] + b[12000:end] + a[end:], self.patterns, 60, 100)


class StillPicture(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.clock = 0
        broken = sp.CalledProcessError(1, "adb", b"", b"device offline")
        self.frames = iter([b"x"*16, b"x"*16, broken, b"x"*16, b"x"*16, b"x"*16])

        def command(*args, **kwargs):
            return b"stopped" if "init.svc.bootanim" in args else b"1"

        def sleep(seconds):
            self.clock += seconds

        def frame(w, h):
            value = next(self.frames, broken)
            if isinstance(value, Exception):
                raise value
            return value

        for name, value in (("OUT", Path(folder.name)), ("SAMPLES", []), ("command", command),
                            ("get_guest_frame", frame), ("focused_clear_window", lambda _: (True, "Probe"))):
            patch = mock.patch.object(run, name, value)
            patch.start()
            self.addCleanup(patch.stop)
        patch = mock.patch.object(run, "time", mock.Mock(monotonic=lambda: self.clock, sleep=sleep))
        patch.start()
        self.addCleanup(patch.stop)

    def test_adb_failure_starts_the_count_over(self):
        run.stable_guest_snapshot(2, 2, "test")
        self.assertEqual((run.SAMPLES[-1]["attempts"], run.SAMPLES[-1]["adb_failures"]), (6, 1))

    def test_adb_gone_for_good_is_an_environment_failure(self):
        self.frames = iter(())
        # The real logger still writes its diagnostic receipt, but avoid
        # printing hundreds of simulated failures into the unit-test log.
        with contextlib.redirect_stdout(io.StringIO()), self.assertRaisesRegex(
                run.EnvironmentNotReady, "adb failed in 360 of them"):
            run.stable_guest_snapshot(2, 2, "test")

    def test_adb_keeps_its_stderr_and_still_fails(self):
        def fail(*args, **kwargs):
            raise sp.CalledProcessError(1, args, b"", b"device offline")
        with mock.patch.object(run, "command", fail), self.assertRaises(sp.CalledProcessError):
            run.adb("shell", "input")
        self.assertEqual(run.SAMPLES[-1]["stderr"], "device offline")


if __name__ == "__main__":
    unittest.main()
