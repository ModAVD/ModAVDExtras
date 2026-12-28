# SPDX-License-Identifier: LGPL-3.0-or-later
"""Characters the guest did not receive: the time around them, and the one
known shape of loss (known_buffer_loss).

timing_summary() is evidence only and decides nothing. A gap at the loss alone
proves no stall, because the missing characters would have filled it (16 of
them take about 130 ms at 8 ms each). So report the gap with that time taken
off, and how late the guest app got each key after the guest kernel
stamped it. That delay only says the app got the key late. It is neither
evidence that nobody read the kernel's queue nor a reason to accept a loss:
four samples with every character delivered had delays of 217 to 1976 ms
(runs 52218671581 and 52218673876).
"""
import difflib
import statistics
import string

# Which printable ASCII a US keyboard types with Shift held.
UNSHIFTED = set(string.ascii_lowercase + string.digits + " `-=[]\\;',./\n\t")
SHIFTED = set(string.ascii_uppercase + '~!@#$%^&*()_+{}|:"<>?')
BUFFER_EVENTS = 64
MAX_KNOWN_LOSSES = 1  # per job, all samples together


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


def key_events(text):
    """Input events that typing text takes: a press and a release with a
    SYN_REPORT after each, and the same again for Shift."""
    unknown = set(text) - UNSHIFTED - SHIFTED
    if unknown:
        raise ValueError(f"not on a US keyboard: {sorted(unknown)}")
    return sum(8 if c in SHIFTED else 4 for c in text)


def known_buffer_loss(mode, row, event_ms, gap_ms):
    """The registered loss, or None if this wrong text is anything else.

    Runs 52200932067 and 52220570581 each lost one piece of text worth exactly
    64 input events. In the second, which has times, the kernel stamped the
    keys on both sides on schedule. Only that shape counts, only at the
    shipping pace (require-exact), and it stays a wrong sample. How late the
    app got the keys is recorded, not required.
    """
    expected, actual = row["expected"], row["actual"]
    count = len(expected)-len(actual)
    if (mode != "require-exact" or row["rc"] != 0 or count <= 0 or len(event_ms) != len(actual)
            or row["pressed"] or row["anomalies"] or row["downs"] != row["ups"]):
        return None
    # A missing 64-event piece must also remove exactly 16 key presses
    # (press + SYN_REPORT + release + SYN_REPORT for every pressed key).
    # In particular, balanced down/up counts alone cannot prove this.
    missing_downs = key_events(expected)//4 - row["downs"]
    if missing_downs != BUFFER_EVENTS//4:
        return None
    # Every position where cutting one piece out of the text gives what came;
    # not at either end, where the kernel time of one side is missing.
    for at in range(1, len(actual)):
        if expected[:at] + expected[at+count:] != actual:
            continue
        missing = expected[at:at+count]
        beyond = event_ms[at]-event_ms[at-1] - (count+1)*gap_ms
        # Much shorter is as wrong as longer: then the keys were never sent.
        if key_events(missing) == BUFFER_EVENTS and abs(beyond) <= 2*gap_ms:
            return {"sample": row["sample"], "length": row["length"], "loaded": row["loaded"],
                    "expected_at": at, "missing": missing, "events": BUFFER_EVENTS,
                    "missing_downs": missing_downs,
                    "kernel_gap_ms": event_ms[at]-event_ms[at-1], "kernel_gap_beyond_missing_ms": beyond}
    return None


def load_environment_failures(rows):
    """Report every sample in the wrong environment, separately from text loss.

    These are real measurements, not discarded or retried samples. The job
    still fails its load gate. Keep the text outcome visible, while only a
    sample that met its load target can establish a valid text-loss result.
    """
    return [{"sample": r["sample"], "length": r["length"], "loaded": r["loaded"],
             "processors": r["processors"], "worker_cores": r["worker_cores"],
             "text_exact": r["text_exact"], "actual_length": r["actual_length"]}
            for r in rows if not r["load_valid"]]


def exact_failure(rows):
    """Why a require-exact job fails, or None. Rows are all its samples."""
    wrong = [r for r in rows if not r["exact"]]
    unknown = [r for r in wrong if not r["known_guest_buffer_loss"]]
    if unknown:
        return f"keyboard pacing lost or corrupted text in {len(unknown)} samples"
    if len(wrong) > MAX_KNOWN_LOSSES:
        return f"{len(wrong)} known guest buffer losses in one job, at most {MAX_KNOWN_LOSSES} accepted"
    return None
