# SPDX-License-Identifier: LGPL-3.0-or-later
"""Parts of run.py that need no emulator: the legacy tear classifier, and waiting
for a still picture while adb fails."""
import contextlib
import io
import json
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


class ProbeAlone(unittest.TestCase):
    PROBE = "org.modavd.extrasprobe/org.modavd.extrasprobe.Probe#%d"

    def show(self, *screens):
        """Each screen is what SurfaceFlinger reports for one start of the Probe."""
        guest = run.Guest()
        starts = []

        def start(**options):
            starts.append(options)
            guest.token += 1
            return 480, 800

        def adb(*args):
            self.assertEqual(args, ("shell", "dumpsys", "SurfaceFlinger"))
            names = screens[len(starts)-1]
            return ("  Output Layers\n" + "".join(
                f"  - Output Layer 0x7ba1bdaff25{i}({name})\n        Region visibleRegion (this=0x7ba1, count=1)\n"
                for i, name in enumerate(names)) + " StatusBar#87\n").encode()

        clock = [0]
        fake_time = mock.Mock(monotonic=lambda: clock[0], sleep=lambda s: clock.__setitem__(0, clock[0]+s))
        with mock.patch.multiple(run, adb=adb, record=mock.Mock(), time=fake_time), \
                mock.patch.object(guest, "start", start):
            self.record = run.record
            return guest.show(phase=1), starts

    def test_alone_at_once(self):
        size, starts = self.show([self.PROBE % 108])
        self.assertEqual((size, starts), ((480, 800), [{"phase": 1}]))
        self.record.assert_not_called()

    def test_bars_or_black_screen_start_it_again(self):
        bars = [self.PROBE % 179, "StatusBar#116", "Taskbar#84"]
        _, starts = self.show(bars, [], [self.PROBE % 181])
        self.assertEqual(starts, [{"phase": 1}]*3)
        self.assertEqual([call.kwargs["layers"] for call in self.record.call_args_list],
                         [[self.PROBE[:-3], "StatusBar", "Taskbar"], []])

    def test_something_else_alone_is_not_the_probe(self):
        with self.assertRaisesRegex(run.EnvironmentNotReady, "not alone on the screen: .*Launcher"):
            self.show(*[["com.google.android.apps.nexuslauncher/Launcher#118"]]*3)


class EdgeInputDiagnostics(unittest.TestCase):
    def run_edge(self, up_action):
        with tempfile.TemporaryDirectory() as folder:
            out = Path(folder)
            guest = mock.Mock(token=10)
            guest.show.return_value = (480, 800)
            lib = mock.Mock()
            lib.touch_down_.return_value = run.OK
            lib.touch_up_.return_value = run.OK
            down = (0, 0, {0: (239.98535, 790.9668, 0.5)})
            up = (up_action, 0, {0: (239.98535, 790.9668, 0.5)})
            diagnostic = mock.Mock()
            with mock.patch.multiple(run, OUT=out, SAMPLES=[], settle_for_touch=mock.Mock(),
                                     capture_layout=mock.Mock(), next_event=mock.Mock(side_effect=[down, up]),
                                     edge_failure_input_diagnostics=diagnostic, log=mock.Mock()):
                if up_action == 3:
                    with self.assertRaisesRegex(run.OracleFailure, "wrong edge up"):
                        run.edge_check(lib, guest, 5)
                    diagnostic.assert_called_once_with("failed-edge-5")
                else:
                    run.edge_check(lib, guest, 5)
                    diagnostic.assert_not_called()
                trace = json.loads((out / "edge-api-5.json").read_text(encoding="utf-8"))
            # These are the original coordinates and pressure. Diagnostics
            # never resend, and a CANCEL must still fail like any wrong UP.
            handle = lib.open.return_value
            lib.touch_down_.assert_called_once_with(handle, 0, 0, 240, 791, 512)
            lib.touch_up_.assert_called_once_with(handle, 0, 0)
            lib.close_.assert_called_once_with(handle)
            self.assertEqual(trace["point"], [240, 791])
            self.assertEqual(trace["guest_up"][0], up_action)
            self.assertEqual([call["api"] for call in trace["calls"]], ["down", "up"])
            self.assertEqual([call["rc"] for call in trace["calls"]], [run.OK, run.OK])
            first, second = trace["calls"]
            self.assertLessEqual(first["host_start_ns"], first["host_end_ns"])
            self.assertLessEqual(first["host_end_ns"], second["host_start_ns"])
            self.assertLessEqual(second["host_start_ns"], second["host_end_ns"])
            # Nothing waits for Android while the contact is down (ModAVD/ModAVD#1138).
            self.assertLessEqual(second["host_end_ns"], trace["host_down_observed_ns"])
            self.assertLessEqual(trace["host_down_observed_ns"], trace["host_up_observed_ns"])

    def test_exact_up_unchanged(self):
        self.run_edge(1)

    def test_cancel_still_fails_with_one_up_call_and_diagnostics(self):
        self.run_edge(3)

    def test_failure_logs_are_read_only(self):
        with tempfile.TemporaryDirectory() as folder:
            out = Path(folder)
            with mock.patch.multiple(run, OUT=out, adb=mock.Mock(return_value=b"null\n"), log=mock.Mock()):
                run.edge_failure_input_diagnostics("failed-edge-5")
                calls = run.adb.call_args_list
            self.assertIn(mock.call("shell", "dumpsys", "input"), calls)
            self.assertIn(mock.call("logcat", "-d", "-v", "threadtime", "-b", "main",
                                    "-b", "system", "-b", "events", "-t", "2000"), calls)
            self.assertTrue(all(call.args[:3] != ("shell", "settings", "put") for call in calls))
            self.assertTrue((out / "failed-edge-5-input.txt").is_file())
            self.assertTrue((out / "failed-edge-5-input-logcat.log").is_file())
            self.assertEqual(json.loads((out / "failed-edge-5-input-settings.json").read_text())["navigation_mode"], "null")

    def test_read_only_kernel_trace_stops_on_oracle_failure(self):
        with tempfile.TemporaryDirectory() as folder:
            out = Path(folder)
            proc = mock.Mock()
            proc.poll.return_value = None
            with mock.patch.multiple(run, OUT=out, adb=mock.Mock(return_value=b"device\n"), log=mock.Mock()), \
                    mock.patch.object(run.sp, "Popen", return_value=proc) as popen:
                with self.assertRaisesRegex(run.OracleFailure, "wrong edge up"):
                    with run.trace_edge_kernel_input():
                        raise run.OracleFailure("wrong edge up")
            proc.terminate.assert_called_once()
            proc.wait.assert_called_once_with(timeout=10)
            self.assertEqual(popen.call_args.args[0], ["adb", "-s", run.SERIAL, "shell", "getevent", "-lt"])
            self.assertTrue((out / "edge-kernel-input.log").is_file())


if __name__ == "__main__":
    unittest.main()
