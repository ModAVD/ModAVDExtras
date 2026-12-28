# SPDX-License-Identifier: LGPL-3.0-or-later
"""The legacy tear classifier on made-up frames, without an emulator."""
import os
from pathlib import Path
import tempfile
import unittest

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


if __name__ == "__main__":
    unittest.main()
