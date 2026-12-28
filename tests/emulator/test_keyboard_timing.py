# SPDX-License-Identifier: LGPL-3.0-or-later
import unittest

from keyboard_timing import timing_summary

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


if __name__ == "__main__":
    unittest.main()
