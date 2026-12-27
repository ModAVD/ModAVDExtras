# SPDX-License-Identifier: LGPL-3.0-or-later
"""Measure the real public keyboard fallback against independent Android receipts.

Only run on GitHub Actions' disposable KVM guest. No per-character host
pacing or retries: the library under measurement sends each complete string.
"""
import argparse
import difflib
import json
import os
from pathlib import Path
import statistics
import sys
import time

# -I deliberately isolates the interpreter; import our checked-in harness.
sys.path.insert(0, str(Path(__file__).resolve().parent))
from run import APP, OUT, OK, Emulator, Library, adb, check, log, poll

ACTION = APP + ".KEYBOARD_MEASURE"
RECEIPTS = []


class KeyboardGuest:
    def __init__(self, loaded):
        self.token = f"pacing-{time.monotonic_ns()}"
        self.request_id = 0
        self.loaded = loaded
        adb("shell", "am", "start", "-S", "-W", "-n", APP + "/.KeyboardProbe",
            "--es", "token", self.token, "--ez", "load", str(loaded).lower())
        poll(lambda: True if self.token + " READY" in self.lines() else None,
             20, "keyboard measurement Activity never focused")
        # Warm the two independent CPU workers before the first measured send.
        # This is not a gap between console text chunks.
        if loaded:
            time.sleep(1)

    @staticmethod
    def lines():
        return adb("logcat", "-d", "-s", "ExtrasKeyboard:I", "-v", "raw").decode().splitlines()

    def receipt(self, operation, sample):
        self.request_id += 1
        request = str(self.request_id)
        adb("shell", "am", "broadcast", "-a", ACTION, "-p", APP, "--es", "token", self.token,
            "--es", "request", request, "--es", "operation", operation, "--ei", "sample", str(sample))
        prefix = f"{self.token} {request} "

        def read():
            for line in reversed(self.lines()):
                if line.startswith(prefix):
                    row = json.loads(line[len(prefix):])
                    check(row["sample"] == sample and row["loaded"] == self.loaded,
                          "wrong guest measurement receipt")
                    return row
            return None

        return poll(read, 8, "missing keyboard guest receipt")


def payload(sample, length):
    # Alternate the exact previously failing unshifted sequence and a
    # shifted sequence with more EV_KEY events. Each block is recognizable.
    text = "".join(f"{n:03d}" + ("/" if sample % 2 == 0 else ("Q" if n % 2 == 0 else "@"))
                   for n in range(128))
    check(length <= len(text), "measurement length exceeds the payload")
    return text[:length]


def differences(expected, actual):
    ops = difflib.SequenceMatcher(a=expected, b=actual, autojunk=False).get_opcodes()
    return [{"kind": kind, "expected_at": a, "actual_at": c,
             "expected": expected[a:b], "actual": actual[c:d]}
            for kind, a, b, c, d in ops if kind != "equal"]


def measure_one(lib, handle, guest, sample, length):
    expected = payload(sample, length)
    start_receipt = guest.receipt("reset", sample)
    check(start_receipt["text"] == "" and start_receipt["pressed"] == 0,
          "guest did not reset its receipt")
    start = time.monotonic()
    rc = lib.input_text_(handle, expected.encode("ascii"))
    api_ms = (time.monotonic() - start)*1000
    # Wait only for already-sent key events to reach the guest. Keep the
    # complete actual receipt after 2 seconds if bytes are absent; never
    # transmit a missing character again or add a delay inside a send.
    deadline = time.monotonic() + 2.0
    while True:
        row = guest.receipt("snapshot", sample)
        exact = row["text"] == expected and row["pressed"] == 0 and row["anomalies"] == 0
        if exact or time.monotonic() >= deadline:
            break
        time.sleep(0.08)
    arrival_ms = (time.monotonic()-start)*1000
    if exact:
        # Check for extra late events without extending the measured send.
        time.sleep(0.2)
        row = guest.receipt("snapshot", sample)
        exact = row["text"] == expected and row["pressed"] == 0 and row["anomalies"] == 0
    actual = row["text"]
    cpu = [ns/max(1,row["wall_ns"]) for ns in row["worker_cpu_ns"]]
    load_valid = (row["processors"] == 2 and
                  (min(cpu) >= 0.25 and sum(cpu) >= 1.2 if guest.loaded else sum(cpu) == 0))
    result = {
        "sample":sample, "length":length, "shifted":bool(sample%2), "loaded":guest.loaded, "rc":rc,
        "exact":exact and rc == OK, "text_exact":actual == expected, "actual_length":len(actual), "downs":row["downs"], "ups":row["ups"],
        "pressed":row["pressed"], "anomalies":row["anomalies"], "api_ms":round(api_ms,3),
        "arrival_ms":round(arrival_ms,3), "guest_last_key_ms":round(row["last_key_ns"]/1e6,3),
        "worker_cores":[round(n,3) for n in cpu], "processors":row["processors"], "load_valid":load_valid,
    }
    if not result["exact"]:
        result.update(expected=expected, actual=actual, differences=differences(expected, actual))
    RECEIPTS.append(result)
    log(json.dumps(result, sort_keys=True))
    (OUT / "pacing-receipts.json").write_text(json.dumps(RECEIPTS, indent=2)+"\n")
    return result


def summarize(rows, loaded, length):
    exact = [r for r in rows if r["exact"]]
    result = {
        "loaded":loaded, "length":length, "samples":len(rows), "exact_samples":len(exact),
        "loss_samples":sum(r["rc"] == OK and not r["text_exact"] for r in rows),
        "missing_characters":sum(max(0,length-r["actual_length"]) for r in rows),
        "api_ms_median":statistics.median(r["api_ms"] for r in rows),
        "api_ms_max":max(r["api_ms"] for r in rows),
        "arrival_ms_median":statistics.median(r["arrival_ms"] for r in rows),
        "arrival_ms_max":max(r["arrival_ms"] for r in rows),
        "valid_load_samples":sum(r["load_valid"] for r in rows),
        "min_worker_cores":min(sum(r["worker_cores"]) for r in rows),
    }
    log("PACING SUMMARY " + json.dumps(result, sort_keys=True))
    return result


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("library")
    parser.add_argument("--chunk", type=int, required=True)
    parser.add_argument("--gap", type=int, required=True)
    parser.add_argument("--mode", choices=("measure","require-exact","old-gap"), default="measure")
    parser.add_argument("--verify-100", action="store_true")
    args = parser.parse_args()
    check(os.environ.get("GITHUB_ACTIONS") == "true" and os.environ.get("RUNNER_OS") == "Linux",
          "keyboard measurement requires GitHub-hosted CI; never run it locally")
    lib = Library(Path(args.library).resolve())
    log(f"PACING POINT chunk={args.chunk} gap_ms={args.gap} mode={args.mode}")
    emu = Emulator("extras-small", "keyboard-pacing")
    summaries = []
    try:
        emu.boot()
        for loaded in ((True,) if args.mode == "old-gap" else (False, True)):
            guest = KeyboardGuest(loaded)
            handle = lib.open()
            try:
                rows = [measure_one(lib, handle, guest, sample, 512) for sample in range(20)]
                summaries.append(summarize(rows, loaded, 512))
                if args.verify_100:
                    short = [measure_one(lib, handle, guest, sample+20, 100) for sample in range(3)]
                    summaries.append(summarize(short, loaded, 100))
            finally:
                lib.close_(handle)
        (OUT / "keyboard-guest.log").write_bytes(adb("logcat", "-d", "-s", "ExtrasKeyboard:I", "-v", "raw"))
        emu.stop()
    finally:
        emu.cleanup()
    summary = {"chunk":args.chunk, "gap_ms":args.gap, "mode":args.mode, "groups":summaries}
    (OUT / "pacing-summary.json").write_text(json.dumps(summary, indent=2)+"\n")
    check(all(group["samples"] == group["valid_load_samples"] for group in summaries),
          "measurement did not establish the requested idle or two-CPU loaded condition")
    if args.mode == "old-gap":
        check(summaries[0]["loss_samples"] > 0, "old-gap negative control did not reproduce the loss")
        raise SystemExit("EXPECTED NEGATIVE: old 4 ms pacing returned OK with wrong guest text under load")
    if args.mode == "require-exact":
        check(all(g["samples"] == g["exact_samples"] for g in summaries), "keyboard pacing lost or corrupted text")
        check(all(g["arrival_ms_max"] <= 1000 for g in summaries if g["length"] == 100),
              "100-character receipt exceeded one second")
    else:
        log("MEASUREMENT COMPLETE (not an assertion that text was delivered); see exact/loss receipts")


if __name__ == "__main__":
    main()
