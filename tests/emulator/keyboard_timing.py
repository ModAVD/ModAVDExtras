# SPDX-License-Identifier: LGPL-3.0-or-later
"""Where the time went around characters the guest did not receive.

Evidence only: nothing here decides whether a run passes. A gap at the loss
alone proves no stall, because the missing characters would have filled it
(16 of them take about 130 ms at 8 ms each). So report the gap with that time
taken off, and how late the guest app got each key after the guest kernel
stamped it. That delay only says the app got the key late. It is neither
evidence that nobody read the kernel's queue nor a reason to accept a loss:
four samples with every character delivered had delays of 217 to 1976 ms
(runs 52218671581 and 52218673876).
"""
import difflib
import statistics


def differences(expected, actual):
    ops = difflib.SequenceMatcher(a=expected, b=actual, autojunk=False).get_opcodes()
    return [{"kind": kind, "expected_at": a, "actual_at": c,
             "expected": expected[a:b], "actual": actual[c:d]}
            for kind, a, b, c, d in ops if kind != "equal"]


def largest(values):
    """The largest value and its index, or None for an empty list."""
    if not values:
        return None
    at = max(range(len(values)), key=values.__getitem__)
    return {"ms": round(values[at], 3), "at": at}


def timing_summary(expected, actual, arrival_us, event_ms):
    """Index "at" of a gap is the received character that ended it."""
    if not len(actual) == len(arrival_us) == len(event_ms):
        raise ValueError("one arrival and one event time per received character")
    arrival = [n/1000 for n in arrival_us]
    delay = [a-e for a, e in zip(arrival, event_ms)]
    arrival_gap = [0.0]*bool(arrival) + [b-a for a, b in zip(arrival, arrival[1:])]
    event_gap = [0]*bool(event_ms) + [b-a for a, b in zip(event_ms, event_ms[1:])]
    spacing = statistics.median(event_gap[1:]) if len(event_gap) > 1 else 0
    result = {"event_spacing_ms_median": spacing,
              "largest_arrival_gap": largest(arrival_gap),
              "largest_event_gap": largest(event_gap),
              "largest_delay": largest(delay), "missing": []}
    for change in differences(expected, actual):
        if change["kind"] != "delete":
            continue
        start, at, count = change["expected_at"], change["actual_at"], len(change["expected"])
        # "/069/070" missing between "068" and "/071" can equally be
        # "069/070/": report every position that leaves the same text,
        # starting from the rightmost.
        while start+count < len(expected) and expected[start] == expected[start+count]:
            start, at = start+1, at+1
        while True:
            row = {"expected_at": start, "count": count, "actual_at": at}
            if 0 < at < len(actual):
                normal = (count+1)*spacing
                row.update(arrival_gap_ms=round(arrival_gap[at], 3), event_gap_ms=event_gap[at],
                           arrival_gap_beyond_missing_ms=round(arrival_gap[at]-normal, 3),
                           event_gap_beyond_missing_ms=round(event_gap[at]-normal, 3),
                           delay_before_ms=round(delay[at-1], 3), delay_after_ms=round(delay[at], 3))
            result["missing"].append(row)
            if at == 0 or start == 0 or expected[start-1] != expected[start+count-1]:
                break
            start, at = start-1, at-1
    return result
