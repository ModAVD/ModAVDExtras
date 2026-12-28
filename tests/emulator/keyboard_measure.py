# SPDX-License-Identifier: LGPL-3.0-or-later
"""Measure the real public keyboard fallback against independent Android receipts.

Only run on GitHub Actions' disposable KVM guest. No per-character host
pacing or retries: the library under measurement sends each complete string.
"""
import argparse
import json
import os
from pathlib import Path
import statistics
import subprocess as sp
import sys
import threading
import time

# -I deliberately isolates the interpreter; import our checked-in harness.
sys.path.insert(0, str(Path(__file__).resolve().parent))
from keyboard_timing import differences, exact_failure, known_buffer_loss, load_environment_failures, timing_summary
from run import APP, OUT, OK, SERIAL, Emulator, EnvironmentNotReady, Library, adb, check, log, poll

ACTION = APP + ".KEYBOARD_MEASURE"
RECEIPTS = []
TIMINGS = []


class CompletionLog:
    """Host monotonic timestamp of a real guest completion marker.

    The continuous logcat stream is already running before input starts.
    No extra polling process/ADB command latency is added to the 100-character
    latency assertion. The final guest snapshot remains the text oracle.
    """
    def __init__(self):
        self.events = {}
        self.lock = threading.Lock()
        self.stderr = (OUT / "keyboard-completion-stream.log").open("wb")
        self.proc = sp.Popen(["adb", "-s", SERIAL, "logcat", "-T", "1",
                              "-s", "ExtrasKeyboard:I", "-v", "raw"],
                             stdout=sp.PIPE, stderr=self.stderr, text=True,
                             encoding="utf-8", bufsize=1)
        self.thread = threading.Thread(target=self.read, daemon=True)
        self.thread.start()

    def read(self):
        for line in self.proc.stdout:
            at = time.monotonic()
            fields = line.strip().split()
            if len(fields) == 3 and fields[1] == "DONE":
                key = (fields[0], fields[2])
                with self.lock:
                    self.events.setdefault(key, at)

    def done(self, token, sample):
        with self.lock:
            return self.events.get((token, str(sample)))

    def close(self):
        if self.proc.poll() is None:
            self.proc.terminate()
            self.proc.wait(timeout=10)
        self.thread.join(timeout=10)
        self.proc.stdout.close()
        self.stderr.close()


def load_status(row, loaded):
    cpu = [ns/max(1,row["wall_ns"]) for ns in row["worker_cpu_ns"]]
    valid = (row["processors"] == 2 and
             (min(cpu) >= 0.25 and sum(cpu) >= 1.2 if loaded else sum(cpu) == 0))
    return cpu, valid


class KeyboardGuest:
    def __init__(self, loaded, warmup_attempts=20):
        self.token = f"pacing-{time.monotonic_ns()}"
        self.request_id = 0
        self.loaded = loaded
        self.warmup_attempts = warmup_attempts
        adb("shell", "am", "start", "-S", "-W", "-n", APP + "/.KeyboardProbe",
            "--es", "token", self.token, "--ez", "load", str(loaded).lower())
        poll(lambda: True if self.token + " READY" in self.lines() else None,
             20, "keyboard measurement Activity never focused")
        if loaded:
            self.wait_for_load("warmup")

    def wait_for_load(self, stage):
        # Before the first real send, re-establish two consecutive valid
        # intervals after the library handle is open, as warmup alone can go
        # stale. These are sample -1 preconditions, not retries of payloads.
        # A low interval resets the consecutive count; never lower the gate.
        consecutive = 0
        cpu = []
        for attempt in range(self.warmup_attempts):
            self.receipt("reset", -1)
            time.sleep(1)
            row = self.receipt("snapshot", -1)
            cpu, valid = load_status(row, True)
            log(f"load {stage} {attempt}: worker_cores={cpu}, valid={valid}")
            consecutive = consecutive + 1 if valid else 0
            if consecutive == 2:
                return
        raise EnvironmentNotReady(
            f"environment-not-ready-load: {stage}: two busy workers did not reach stable measured load; "
            f"last worker_cores={cpu}, required each >=0.25 and total >=1.2")

    @staticmethod
    def lines():
        return adb("logcat", "-d", "-s", "ExtrasKeyboard:I", "-v", "raw").decode().splitlines()

    def receipt(self, operation, sample, length=0, start=0):
        self.request_id += 1
        request = str(self.request_id)
        adb("shell", "am", "broadcast", "-a", ACTION, "-p", APP, "--es", "token", self.token,
            "--es", "request", request, "--es", "operation", operation, "--ei", "sample", str(sample),
            "--ei", "length", str(length), "--ei", "from", str(start))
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

    def timing(self, sample, length):
        """Guest arrival and kernel event time of each received character."""
        arrival_us, event_ms = [], []
        while len(arrival_us) < length:
            row = self.receipt("timing", sample, start=len(arrival_us))
            check(row["arrival_us"] and len(row["arrival_us"]) == len(row["event_ms"]),
                  f"guest timed {row['total']} of {length} characters")
            for values, deltas in ((arrival_us, row["arrival_us"]), (event_ms, row["event_ms"])):
                at = 0
                for delta in deltas:
                    at += delta
                    values.append(at)
        return arrival_us[:length], event_ms[:length]


def payload(sample, length):
    # Alternate the exact previously failing unshifted sequence and a
    # shifted sequence with more EV_KEY events. Each block is recognizable.
    text = "".join(f"{n:03d}" + ("/" if sample % 2 == 0 else ("Q" if n % 2 == 0 else "@"))
                   for n in range(128))
    check(length <= len(text), "measurement length exceeds the payload")
    return text[:length]


def measure_one(lib, handle, guest, completion, sample, length, mode, gap_ms):
    expected = payload(sample, length)
    start_receipt = guest.receipt("reset", sample, length)
    check(start_receipt["text"] == "" and start_receipt["pressed"] == 0,
          "guest did not reset its receipt")
    start = time.monotonic()
    rc = lib.input_text_(handle, expected.encode("ascii"))
    api_ms = (time.monotonic() - start)*1000
    # Wait only for already-sent key events after the API returns, never
    # resend or alter library pacing. Use the same 12-second observation
    # budget as text_check for the long payload: one CI receipt reached
    # 460 correct characters at the old 2s limit and emitted DONE before
    # the next reset, but we did not obtain its final text. Keep the short
    # observation budget and the independent 100-character 1s limit.
    budget = 12.0 if length == 512 else 2.0
    deadline = time.monotonic() + budget
    snapshots = []
    first_wrong = None
    previous_text = ""

    def snapshot():
        nonlocal first_wrong, previous_text
        row = guest.receipt("snapshot", sample)
        now = round((time.monotonic()-start)*1000, 3)
        snapshots.append({"observed_ms": now, "length": len(row["text"]),
                          "last_key_ms": round(row["last_key_ns"]/1e6, 3),
                          "downs": row["downs"], "ups": row["ups"],
                          "pressed": row["pressed"], "anomalies": row["anomalies"]})
        if first_wrong is None and (not expected.startswith(row["text"])
                                    or not row["text"].startswith(previous_text)
                                    or row["anomalies"]):
            # Latch a value failure immediately; subsequent draining to
            # avoid contaminating the next sample can never make it pass.
            first_wrong = {"observed_ms": now, "text": row["text"],
                           "anomalies": row["anomalies"], "pressed": row["pressed"],
                           "previous_text": previous_text}
        previous_text = row["text"]
        return row

    while True:
        row = snapshot()
        complete = len(row["text"]) >= length and row["pressed"] == 0
        observation_expired = not complete and time.monotonic() >= deadline
        if complete or observation_expired:
            break
        time.sleep(0.08)
    arrival_ms = (time.monotonic()-start)*1000
    if complete:
        # Check for extra late events without extending the measured send.
        time.sleep(0.2)
        row = snapshot()
    actual = row["text"]
    exact = (first_wrong is None and actual == expected and row["pressed"] == 0
             and row["anomalies"] == 0)
    cpu, load_valid = load_status(row, guest.loaded)
    observed = completion.done(guest.token, sample)
    if length == 100 and exact:
        # Only wait for the already-emitted marker; its host-monotonic
        # timestamp was recorded by the reader thread at arrival.
        observed = poll(lambda: completion.done(guest.token, sample), 3,
                        "missing continuous-logcat completion marker")
    done_ms = round((observed-start)*1000,3) if observed is not None else None
    result = {
        "sample":sample, "length":length, "shifted":bool(sample%2), "loaded":guest.loaded, "rc":rc,
        "exact":exact and rc == OK, "text_exact":actual == expected, "actual_length":len(actual), "downs":row["downs"], "ups":row["ups"],
        "pressed":row["pressed"], "anomalies":row["anomalies"], "api_ms":round(api_ms,3),
        "done_observed_ms":done_ms,
        "arrival_ms":round(arrival_ms,3), "guest_last_key_ms":round(row["last_key_ns"]/1e6,3),
        "worker_cores":cpu, "processors":row["processors"], "load_valid":load_valid,
        "worker_cpu_ns":row["worker_cpu_ns"], "load_wall_ns":row["wall_ns"],
        "observation_budget_ms":int(budget*1000), "observation_expired":observation_expired,
        "final_observation_ms":snapshots[-1]["observed_ms"], "snapshots":snapshots,
        "first_wrong_receipt":first_wrong, "expected":expected, "actual":actual,
    }
    if not result["exact"]:
        result["differences"] = differences(expected, actual)
    RECEIPTS.append(result)
    # Save the text first, in case the guest cannot give its times.
    (OUT / "pacing-receipts.json").write_text(json.dumps(RECEIPTS, indent=2)+"\n")
    arrival_us, event_ms = guest.timing(sample, len(actual))
    TIMINGS.append({"sample":sample, "length":length, "loaded":guest.loaded,
                    "arrival_us":arrival_us, "event_ms":event_ms})
    (OUT / "pacing-timing.json").write_text(json.dumps(TIMINGS)+"\n")
    result["timing"] = timing_summary(expected, actual, arrival_us, event_ms)
    # An underloaded sample remains in the receipts, including any wrong
    # text, but does not establish a registered loss in the required load.
    known = None if result["exact"] or not load_valid else known_buffer_loss(mode, result, event_ms, gap_ms)
    result["known_guest_buffer_loss"] = known
    if known:
        line = "known-guest-buffer-loss " + json.dumps(known, sort_keys=True)
        log(line)
        with open(os.environ["GITHUB_STEP_SUMMARY"], "a", encoding="utf-8") as summary:
            summary.write(f"- `{line}`\n")
    log(json.dumps(result, sort_keys=True))
    (OUT / "pacing-receipts.json").write_text(json.dumps(RECEIPTS, indent=2)+"\n")
    return result


def summarize(rows, loaded, length):
    exact = [r for r in rows if r["exact"]]
    result = {
        "loaded":loaded, "length":length, "samples":len(rows), "exact_samples":len(exact),
        "loss_samples":sum(r["rc"] == OK and not r["text_exact"] for r in rows),
        "known_guest_buffer_loss":[r["known_guest_buffer_loss"] for r in rows if r["known_guest_buffer_loss"]],
        "valid_load_loss_samples":sum(r["rc"] == OK and r["load_valid"] and not r["text_exact"] for r in rows),
        "missing_characters":sum(max(0,length-r["actual_length"]) for r in rows),
        "api_ms_median":statistics.median(r["api_ms"] for r in rows),
        "api_ms_max":max(r["api_ms"] for r in rows),
        "arrival_ms_median":statistics.median(r["arrival_ms"] for r in rows),
        "arrival_ms_max":max(r["arrival_ms"] for r in rows),
        "done_observed_ms_max":max((r["done_observed_ms"] for r in rows if r["done_observed_ms"] is not None), default=None),
        "valid_load_samples":sum(r["load_valid"] for r in rows),
        "environment_load_failures":load_environment_failures(rows),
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
    if args.mode == "require-exact":
        args.verify_100 = True  # strict regression must include both latency groups
    check(os.environ.get("GITHUB_ACTIONS") == "true" and os.environ.get("RUNNER_OS") == "Linux",
          "keyboard measurement requires GitHub-hosted CI; never run it locally")
    lib = Library(Path(args.library).resolve())
    log(f"PACING POINT chunk={args.chunk} gap_ms={args.gap} mode={args.mode}")
    emu = Emulator("extras-small", "keyboard-pacing")
    summaries = []
    load_precondition_error = None
    completion = None
    try:
        emu.boot()
        completion = CompletionLog()
        # Use the same idle-first boot order as the original matrix even for
        # the negative: starting busy workers immediately after cold boot
        # failed the declared utilization prerequisite before sending text.
        # Keep every idle sample, followed by every loaded sample; allow the
        # negative a longer bounded warmup for actual CPU availability.
        for loaded in (False, True):
            # Keep completed idle receipts if the loaded environment cannot
            # be established. Only defer these pre-send environment errors;
            # failures of the actual measured values still go through their
            # ordinary result checks. No loaded payload is sent on failure.
            try:
                guest = KeyboardGuest(loaded, warmup_attempts=80 if args.mode == "old-gap" else 20)
            except EnvironmentNotReady as exc:
                load_precondition_error = str(exc)
                break
            handle = lib.open()
            try:
                if loaded:
                    try:
                        guest.wait_for_load("before-first-send")
                    except EnvironmentNotReady as exc:
                        load_precondition_error = str(exc)
                        break
                rows = [measure_one(lib, handle, guest, completion, sample, 512, args.mode, args.gap)
                        for sample in range(20)]
                summaries.append(summarize(rows, loaded, 512))
                if args.verify_100:
                    short = [measure_one(lib, handle, guest, completion, sample+20, 100, args.mode, args.gap)
                             for sample in range(3)]
                    summaries.append(summarize(short, loaded, 100))
            finally:
                lib.close_(handle)
        # Persist the measured verdict before collecting shutdown diagnostics, so
        # a later cleanup problem cannot erase already observed text evidence.
        invalid_load = load_environment_failures(RECEIPTS)
        load_errors = []
        if load_precondition_error:
            load_errors.append(load_precondition_error)
        if invalid_load:
            load_errors.append(f"environment-not-ready-load: {len(invalid_load)} samples did not meet the requested CPU load")
        load_error = "; ".join(load_errors) if load_errors else None
        # Incomplete groups can contain genuine text failures from the already
        # completed idle work. Decide from all actual, valid-load receipts before
        # the complete-group assertion, so a failed load precondition cannot
        # hide either an unregistered error or the old-pacing negative result.
        valid_rows = [r for r in RECEIPTS if r["load_valid"]]
        failure = exact_failure(valid_rows) if args.mode == "require-exact" else None
        reproduced = any(r["rc"] == OK and not r["text_exact"] for r in valid_rows) if args.mode == "old-gap" else None
        summary = {"chunk":args.chunk, "gap_ms":args.gap, "mode":args.mode, "groups":summaries,
                   "environment_load_error":load_error, "load_precondition_error":load_precondition_error,
                   "environment_load_failures":invalid_load, "valid_text_failure":failure,
                   "old_gap_reproduced":reproduced}
        (OUT / "pacing-summary.json").write_text(json.dumps(summary, indent=2)+"\n")
        report_lines = []
        if load_error:
            report_lines.append(load_error + (" " + json.dumps(invalid_load, sort_keys=True) if invalid_load else ""))
        if failure:
            report_lines.append("text-value-failure: " + failure)
        if reproduced:
            report_lines.append("old-gap reproduction recorded in a valid sample")
        for line in report_lines:
            log(line)
            with open(os.environ["GITHUB_STEP_SUMMARY"], "a", encoding="utf-8") as step_summary:
                step_summary.write(f"- `{line}`\n")
        (OUT / "keyboard-guest.log").write_bytes(adb("logcat", "-d", "-s", "ExtrasKeyboard:I", "-v", "raw"))
        completion.close()
        completion = None
        emu.stop()
    finally:
        if completion is not None:
            completion.close()
        emu.cleanup()
    if args.mode == "old-gap":
        # One genuine wrong guest receipt with a valid idle OR loaded sample
        # disproves the old pacing. A later load failure must not hide this;
        # a load failure alone still cannot count as the expected negative.
        if not reproduced and load_error:
            raise EnvironmentNotReady(load_error + "; no valid sample reproduced loss")
        check(reproduced, "old-gap negative control did not reproduce loss in a valid sample")
        message = "EXPECTED NEGATIVE: old 4 ms pacing returned OK with wrong guest text in a valid sample"
        raise SystemExit(message + ("; " + load_error if load_error else ""))
    if args.mode == "require-exact":
        # Both sets of samples are retained and checked: invalid load is
        # its own blocking error; value failures in valid load are reported
        # independently. Never allow the environment error to mask a real
        # text failure in another sample.
        if load_error and failure is None:
            raise EnvironmentNotReady(load_error)
        check(load_error is None and failure is None,
              "; ".join(e for e in (load_error, failure) if e))
        check({(g["loaded"], g["length"], g["samples"]) for g in summaries} ==
              {(False, 512, 20), (True, 512, 20), (False, 100, 3), (True, 100, 3)},
              "strict regression missing required 512- or 100-character group")
        # The old polling-arrival metric includes the cost of a new ADB
        # request. Use both actual API wall time and the independent streaming
        # receipt of the final guest key-up (a conservative host-time bound).
        # A sample with the known loss never reaches its last key-up marker.
        check(all(r["api_ms"] <= 1000 and (not r["exact"] or 0 <= r["done_observed_ms"] <= 1000)
                  for r in RECEIPTS if r["length"] == 100),
              "100-character API or guest key-up exceeded one second")
    else:
        if load_error:
            raise EnvironmentNotReady(load_error)
        log("MEASUREMENT COMPLETE (not an assertion that text was delivered); see exact/loss receipts")


if __name__ == "__main__":
    main()
