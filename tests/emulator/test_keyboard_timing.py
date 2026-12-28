# SPDX-License-Identifier: LGPL-3.0-or-later
import json
from pathlib import Path
import unittest

from keyboard_timing import exact_failure, key_events, known_buffer_loss, timing_summary

TEXT = "".join(f"{n:03d}/" for n in range(32))


def received(missing=range(0), late=None):
    """Characters sent every 8 ms, 2 ms from the kernel to the app. late maps
    a character to the time (ms) before which the app did not read it."""
    kept = [i for i in range(len(TEXT)) if i not in missing]
    late = late or {}
    events = [8*i for i in kept]
    arrivals = [1000*max(8*i+2, late.get(i, 0)) for i in kept]
    return "".join(TEXT[i] for i in kept), arrivals, events


class TimingSummary(unittest.TestCase):
    def test_complete_text(self):
        report = timing_summary(TEXT, *received())
        self.assertEqual(report["missing"], [])
        self.assertEqual(report["event_spacing_ms_median"], 8)
        self.assertEqual(report["largest_arrival_gap"]["ms"], 8)
        self.assertEqual(report["largest_delay"]["ms"], 2)

    def test_loss_without_a_stall_shows_no_time_beyond_the_missing(self):
        report = timing_summary(TEXT, *received(range(40, 56)))
        for row in report["missing"]:
            self.assertEqual(row["count"], 16)
        # Neighbouring positions leave the same text. The real one is wide,
        # but only by the characters that are not there.
        row = next(r for r in report["missing"] if r["expected_at"] == 40)
        self.assertEqual(row["arrival_gap_ms"], 17*8)
        self.assertEqual(row["arrival_gap_beyond_missing_ms"], 0)
        self.assertEqual(row["delay_after_ms"], 2)

    def test_loss_with_a_stall_shows_the_late_reader(self):
        # Characters 40-55 are gone; the app read 56-65 only at 530 ms.
        report = timing_summary(TEXT, *received(range(40, 56), {i: 530 for i in range(56, 66)}))
        row = next(r for r in report["missing"] if r["expected_at"] == 40)
        self.assertEqual(row["arrival_gap_ms"], 530-(8*39+2))
        self.assertEqual(row["arrival_gap_beyond_missing_ms"], 530-(8*39+2)-17*8)
        self.assertEqual(row["event_gap_beyond_missing_ms"], 0)
        self.assertEqual(row["delay_before_ms"], 2)
        self.assertEqual(row["delay_after_ms"], 530-8*56)

    def test_missing_tail_has_no_gap(self):
        report = timing_summary(TEXT, *received(range(101, 128)))
        self.assertEqual(report["missing"], [{"expected_at": 101, "count": 27, "actual_at": 101}])

    def test_nothing_received(self):
        report = timing_summary(TEXT, "", [], [])
        self.assertIsNone(report["largest_arrival_gap"])
        self.assertEqual(report["missing"], [{"expected_at": 0, "count": 128, "actual_at": 0}])

    def test_times_must_match_the_text(self):
        with self.assertRaises(ValueError):
            timing_summary("ab", "ab", [1], [1, 2])


def sample(*missing, stall=0, **changes):
    """A row and its kernel times; missing are ranges cut out of TEXT, and the
    kernel stamps everything after the first of them stall ms later."""
    gone = {i for part in missing for i in part}
    kept = [i for i in range(len(TEXT)) if i not in gone]
    events = [8*i + (stall if missing and i > missing[0][0] else 0) for i in kept]
    row = {"sample": 0, "length": len(TEXT), "loaded": False, "rc": 0, "exact": False,
           "downs": len(kept), "ups": len(kept), "pressed": 0, "anomalies": 0,
           "expected": TEXT, "actual": "".join(TEXT[i] for i in kept)}
    row.update(changes)
    return row, events


class KnownBufferLoss(unittest.TestCase):
    def known(self, row, events, mode="require-exact"):
        return known_buffer_loss(mode, row, events, 8)

    def real(self):
        row = json.loads(Path(__file__).with_name("known_loss.json").read_text(encoding="utf-8"))
        return row, row["event_ms"]

    def test_the_recorded_loss(self):
        found = self.known(*self.real())
        self.assertEqual((found["expected_at"], found["missing"], found["events"]), (68, "017@018Q019@0", 64))
        self.assertEqual((found["kernel_gap_ms"], found["kernel_gap_beyond_missing_ms"]), (114, 2))

    def test_only_at_the_shipping_pace(self):
        for mode in ("old-gap", "measure"):
            self.assertIsNone(self.known(*self.real(), mode=mode))

    def test_events_of_a_us_keyboard(self):
        self.assertEqual(key_events("a1 /'\n\t"), 7*4)
        self.assertEqual(key_events('A@"?_'), 5*8)
        with self.assertRaises(ValueError):
            key_events("\u00e9")

    def test_sixteen_plain_characters(self):
        self.assertEqual(self.known(*sample(range(41, 57)))["events"], 64)

    def test_other_sizes(self):
        # Every key is a multiple of four events, so 60 and 68 are the nearest
        # to 64 that can happen; 128 is two buffers in a row.
        for count in (15, 17, 32):
            self.assertIsNone(self.known(*sample(range(41, 41+count))), count)

    def test_two_holes(self):
        self.assertIsNone(self.known(*sample(range(41, 49), range(80, 88))))

    def test_kernel_times(self):
        self.assertIsNotNone(self.known(*sample(range(41, 57), stall=16)))
        self.assertIsNone(self.known(*sample(range(41, 57), stall=17)))
        self.assertIsNone(self.known(*sample(range(41, 57), stall=-17)))

    def test_ends_have_no_gap_to_check(self):
        self.assertIsNone(self.known(*sample(range(0, 16))))
        self.assertIsNone(self.known(*sample(range(112, 128))))

    def test_other_faults(self):
        good, events = sample(range(41, 57))
        text = good["actual"]
        for changes in ({"rc": -6}, {"pressed": 1}, {"anomalies": 1}, {"ups": good["ups"]-1},
                        {"actual": text[:10] + "x" + text[11:]},
                        {"actual": text[:9] + text[10] + text[9] + text[11:]}):
            self.assertIsNone(self.known({**good, **changes}, events), changes)
        extra = {**good, "actual": TEXT + "0"}
        self.assertIsNone(self.known(extra, [8*i for i in range(len(TEXT)+1)]))

    def test_one_per_job(self):
        row, events = sample(range(41, 57))
        lost = {**row, "known_guest_buffer_loss": self.known(row, events)}
        fine = {**row, "exact": True, "known_guest_buffer_loss": None}
        unknown = {**row, "known_guest_buffer_loss": None}
        self.assertIsNone(exact_failure([fine, fine]))
        self.assertIsNone(exact_failure([fine, lost]))
        self.assertIn("2 known", exact_failure([lost, fine, {**lost, "loaded": True, "length": 100}]))
        self.assertIn("lost or corrupted", exact_failure([fine, unknown]))
        self.assertIn("lost or corrupted", exact_failure([lost, unknown]))


if __name__ == "__main__":
    unittest.main()
