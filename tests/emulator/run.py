# SPDX-License-Identifier: LGPL-3.0-or-later
"""Run only on the ephemeral GitHub-hosted Linux runner. Public API via ctypes."""
import ctypes as C
import functools
import json
import os
from pathlib import Path
import signal
import struct
import subprocess as sp
import sys
import time

PORT = 5560
SERIAL = f"emulator-{PORT}"
APP = "org.modavd.extrasprobe"
OUT = Path(os.environ["RUNNER_TEMP"]) / "extras-e2e"
MUTATE = os.environ.get("MUTATION", "false") == "true"
OK, INVALID, NOT_FOUND, NOT_READY, RESIZED, BUFFER, IO, UNSUPPORTED, NO_REPLY = range(0, -9, -1)
BGRA, BGR, RGBA = 1, 2, 3
BOTTOM_UP = 1
SHM_PATH = Path(f"/dev/shm/videmulator{PORT}")
# Observed maxima in pinned official shared frame generation: 949/0/982. Allow a
# small, explicit margin only on the observed transition column and aprons.
GRADIENT_LIMITS = {(480, 800): 1000, (800, 480): 0, (640, 960): 1024}
SAMPLES = []
REDS = []


class OracleFailure(AssertionError):
    pass


class BootFailure(RuntimeError):
    pass


class EmulatorFailure(RuntimeError):
    pass


def check(condition, message):
    if not condition:
        raise OracleFailure(message)


def command(*args, **kwargs):
    return sp.run(args, check=True, stdout=sp.PIPE, stderr=sp.PIPE, timeout=60, **kwargs).stdout


def adb(*args):
    return command("adb", "-s", SERIAL, *args)


def log(message):
    print(message, flush=True)
    with (OUT / "receipt.txt").open("a") as out:
        print(message, file=out)


def record(label, **details):
    row = dict(scenario=label, **details)
    SAMPLES.append(row)
    log(json.dumps(row, sort_keys=True))
    (OUT / "receipt.json").write_text(json.dumps(SAMPLES, indent=2) + "\n")


def poll(fn, seconds, message):
    until = time.monotonic() + seconds
    while time.monotonic() < until:
        result = fn()
        if result is not None:
            return result
        time.sleep(0.08)
    raise OracleFailure(message)


def mutation_check(label, fn):
    try:
        fn()
    except OracleFailure as exc:
        log(f"MUTANT KILLED {label}: {exc}")
        REDS.append(label)
        return
    raise OracleFailure(f"mutation survived: {label}")


class OpenParams(C.Structure):
    _fields_ = [("size", C.c_uint32), ("adb_address", C.c_char_p),
                ("console_port", C.c_int), ("client_name", C.c_char_p),
                ("flags", C.c_uint32), ("timeout_ms", C.c_int)]


class FrameInfo(C.Structure):
    _fields_ = [("size", C.c_uint32), ("width", C.c_int32), ("height", C.c_int32),
                ("stride", C.c_int32), ("format", C.c_uint32),
                ("frame_number", C.c_uint32), ("timestamp_us", C.c_uint64)]


class Library:
    def __init__(self, path):
        self.lib = C.CDLL(str(path))
        methods = {
            "open": (C.c_int, C.POINTER(OpenParams), C.POINTER(C.c_void_p)),
            "close": (None, C.c_void_p),
            "capture": (C.c_int, C.c_void_p, C.c_int, C.c_uint32, C.c_uint32,
                        C.c_void_p, C.c_size_t, C.POINTER(FrameInfo)),
            "capabilities": (C.c_uint32, C.c_void_p),
            "console_port": (C.c_int, C.c_void_p),
            "touch_down": (C.c_int, C.c_void_p, C.c_int, C.c_int, C.c_int, C.c_int, C.c_int),
            "touch_move": (C.c_int, C.c_void_p, C.c_int, C.c_int, C.c_int, C.c_int, C.c_int),
            "touch_up": (C.c_int, C.c_void_p, C.c_int, C.c_int),
            "touch_release_all": (C.c_int, C.c_void_p),
            "key": (C.c_int, C.c_void_p, C.c_int, C.c_int, C.c_int),
            "input_text": (C.c_int, C.c_void_p, C.c_char_p),
        }
        for name, (result, *args) in methods.items():
            fn = getattr(self.lib, "modavd_" + name)
            fn.restype = result
            fn.argtypes = args
            setattr(self, name + "_", fn)

    def try_open(self):
        opts = OpenParams(C.sizeof(OpenParams), SERIAL.encode(), 0, b"extras CI", 0, 4000)
        h = C.c_void_p()
        rc = self.open_(C.byref(opts), C.byref(h))
        check((rc == OK) == bool(h.value), f"open returned {rc}, handle valid={bool(h.value)}")
        return rc, h

    def open(self):
        rc, h = self.try_open()
        check(rc == OK, f"modavd_open returned {rc}")
        check(self.console_port_(h) == PORT, "wrong console port")
        return h

    def capture(self, h, fmt, flags, w, height, transient=False):
        bpp = 3 if fmt == BGR else 4
        size = w * height * bpp
        info = FrameInfo(C.sizeof(FrameInfo))
        buf = C.create_string_buffer(size)
        rc = self.capture_(h, 0, fmt, flags, buf, size, C.byref(info))
        if transient and rc == NOT_READY:
            return None
        check(rc == OK, f"capture returned {rc} ({w}x{height}, format={fmt}, flags={flags})")
        check((info.width, info.height, info.stride, info.format) == (w, height, w * bpp, fmt),
              f"unexpected frame layout: {info.width}x{info.height} stride={info.stride}, fmt={info.format}")
        check(info.timestamp_us > 0, "frame timestamp absent")
        return info, buf.raw


def corner_weight(x, y, w, h):
    return max(0, min(7, 19-min(x, w-1-x))) * max(0, min(7, 19-min(y, h-1-y)))


def gradient_at(x, y, w, h, boundary=False):
    dx,dy = min(x,w-1-x),min(y,h-1-y)
    # The apron includes its two designed endpoint samples; the 12x12 solid corner does not.
    if dx < 20 and dy < 20:
        return dx >= 12 or dy >= 12
    return 4 <= y < h-4 and x == 2*w//3


@functools.lru_cache(maxsize=24)
def pattern(w, h, phase, boundary=False):
    # Independent host oracle for the guest's opaque bitmap.
    result = bytearray()
    for y in range(h):
        for x in range(w):
            if y < 4 or y >= h-4:
                rgb = 0x72a13c
            elif x < 4 or (boundary and x >= w-4):
                rgb = 0x912de4
            elif x < w//3:
                rgb = 0xdc4068
            elif x < 2*w//3:
                rgb = 0x257aac
            else:
                gx = x if boundary else min(x,w-5)
                rgb = (gx*255//(w-1) << 16) | (y*255//(h-1) << 8) | 0x53
            weight = corner_weight(x, y, w, h)
            if weight:
                corner = ((0xea213e if x < w//2 else 0x37bb12) if y < h//2
                          else (0x2813e1 if x < w//2 else 0xc48119))
                rgb = sum((((corner >> shift & 255)*weight + (rgb >> shift & 255)*(49-weight)+24)//49)
                          << shift for shift in (0,8,16))
            if not boundary:
                rgb = rgb & 0xffff00 | 0x53
            if phase:
                rgb ^= 0xffffff
            result.extend(((rgb >> 16) & 255, (rgb >> 8) & 255, rgb & 255, 255))
    return bytes(result)


def formatted(rgba, fmt, bottom, w, h):
    if bottom:
        row = w * 4
        rgba = b"".join(rgba[y * row:(y + 1) * row] for y in range(h - 1, -1, -1))
    if fmt == RGBA:
        return rgba
    n = 3 if fmt == BGR else 4
    dst = bytearray(len(rgba) // 4 * n)
    dst[0::n], dst[1::n], dst[2::n] = rgba[2::4], rgba[1::4], rgba[0::4]
    if n == 4:
        dst[3::4] = rgba[3::4]
    return bytes(dst)



def pixel_error(actual, expected, fmt, bottom, w, h, boundary=False):
    """Only R/G of deliberately graded pixels may differ by one unit.

    Pure corner interiors, solid swatches and borders, B and alpha are exact.
    Guest raw screencap is independently required to match the bitmap exactly.
    """
    if len(actual) != len(expected):
        return None
    if actual == expected:
        return 0, 0
    bpp = 3 if fmt == BGR else 4
    row_size = w*bpp
    channels = (0, 1) if fmt == RGBA else (2, 1)
    changed = 0
    for row in range(h):
        y = h-1-row if bottom else row
        offset = row*row_size
        got, want = actual[offset:offset+row_size], expected[offset:offset+row_size]
        if got == want:
            continue
        for i, (a, b) in enumerate(zip(got, want)):
            if a != b:
                if i % bpp not in channels or abs(a-b) > 1 or not gradient_at(i//bpp,y,w,h,boundary):
                    return None
                changed += 1
    if changed > GRADIENT_LIMITS.get((w, h), 0):
        return None
    return changed, int(changed != 0)


def assert_pixels(actual, expected, fmt, bottom, w, h, label):
    error = pixel_error(actual, expected, fmt, bottom, w, h)
    if error is None:
        check(len(actual) == len(expected), f"{label}: lengths {len(actual)}/{len(expected)}")
        bpp = 3 if fmt == BGR else 4
        channels = (0, 1) if fmt == RGBA else (2, 1)
        for i, (a, b) in enumerate(zip(actual, expected)):
            if a == b:
                continue
            x, row, channel = i//bpp % w, i//bpp // w, i % bpp
            y = h-1-row if bottom else row
            graded = gradient_at(x,y,w,h)
            if channel not in channels or abs(a-b) > 1 or not graded:
                raise OracleFailure(f"{label}: rejected pixel ({x},{y}) channel={channel}; "
                                    f"actual={a}, expected={b}, in_gradient={graded}")
        raise OracleFailure(f"{label}: gradient difference count exceeds {GRADIENT_LIMITS.get((w,h), 0)}")
    return error


def get_guest_frame(w, h):
    # Android screencap.cpp writes width, height, pixel format and color space, then packed rows.
    # Use the ADB sync file-transfer protocol rather than streamed exec-out.
    # A previous CI sample returned success but truncated a 640x960 raw frame.
    # One capture, one pull, one exact length/content check; never retry a short file.
    remote = "/data/local/tmp/extras-probe-frame.rgba"
    local = OUT / "guest-frame.rgba"
    local.unlink(missing_ok=True)
    try:
        adb("shell", "screencap", remote)
        adb("pull", remote, str(local))
        raw = local.read_bytes()
    finally:
        adb("shell", "rm", "-f", remote)
        local.unlink(missing_ok=True)
    check(len(raw) >= 16, "guest screencap header too short")
    width, height, fmt, color = struct.unpack_from("<4I", raw)
    check((width, height) == (w, h) and fmt == 1 and len(raw) == 16 + w * h * 4,
          f"guest screencap mismatch: {width}x{height}, fmt={fmt}, color={color}, bytes={len(raw)}, expected={16+w*h*4}")
    return raw[16:]


class Guest:
    def __init__(self):
        self.token = 0
        self.rotation = 0

    def events(self, kind):
        data = adb("logcat", "-d", "-s", "ExtrasProbe:I", "-v", "raw").decode(errors="strict")
        prefix = f"{self.token} {kind} "
        return [line[len(prefix):] for line in data.splitlines() if line.startswith(prefix)]

    def show(self, phase=0, moving=False, landscape=False, boundary=False):
        self.token += 1
        adb("shell", "am", "start", "-S", "-W", "-n", APP + "/.Probe",
            "--es", "token", str(self.token), "--ei", "phase", str(phase),
            "--ez", "moving", str(moving).lower(), "--ez", "landscape", str(landscape).lower(),
            "--ez", "boundary", str(boundary).lower())

        def ready():
            lines = self.events("READY")
            if lines:
                w, h, rotation = map(int, lines[-1].split())
                if (w > h) == landscape and w > 24 and h > 24:
                    self.rotation = rotation
                    return w, h
            return None

        w, h = poll(ready, 30, "test activity did not draw expected orientation")
        log(f"guest ready token={self.token} geometry={w}x{h} rotation={self.rotation} phase={phase} moving={moving}")
        return w, h


def pixel_diagnostics(actual, expected, w, h, boundary=False):
    # Report the magnitude and channel distribution rather than making mismatches pass.
    candidates = {
        "identity": expected,
        "vertical": formatted(expected, RGBA, True, w, h),
        "red-blue swap": formatted(expected, BGRA, False, w, h),
        "vertical + red-blue": formatted(expected, BGRA, True, w, h),
    }
    for name, reference in candidates.items():
        stats = []
        for c in range(4):
            changes = [abs(a-b) for a,b in zip(actual[c::4], reference[c::4])]
            stats.append({"different": sum(d != 0 for d in changes),
                          "max": max(changes), "mean": sum(changes)/len(changes)})
        log(f"pixel diagnostic {name}: {stats}")
    positions = []
    outside_gradient = 0
    xs, ys = {}, {}
    for i, (a, b) in enumerate(zip(actual, expected)):
        if a == b:
            continue
        x, y = (i//4) % w, (i//4)//w
        in_gradient = gradient_at(x,y,w,h,boundary)
        outside_gradient += not in_gradient
        xs[x] = xs.get(x, 0)+1
        ys[y] = ys.get(y, 0)+1
        if len(positions) < 24:
            positions.append((x, y, i%4, a, b, in_gradient))
    log(f"mismatched channels outside gradient={outside_gradient}; highest x counts={sorted(xs.items(), key=lambda p:-p[1])[:12]}; highest y counts={sorted(ys.items(),key=lambda p:-p[1])[:12]}")
    log(f"first differing (x,y,channel,actual,expected,in-gradient): {positions}")
    for x, y in ((0,0), (w-1,0), (0,h-1), (w-1,h-1), (w//6,h//2),
                 (w//2,h//2), (5*w//6,h//2)):
        i = 4*(y*w+x)
        log(f"pixel ({x},{y}) actual={list(actual[i:i+4])} expected={list(expected[i:i+4])}")


def sync_markers(actual, expected, w, h):
    # Readiness is distinct from pixel acceptance: the app has appeared and
    # all four marker interiors identify its phase. Every pixel is checked
    # immediately afterwards, not just these anchors.
    for x, y in ((6, 6), (w-7, 6), (6, h-7), (w-7, h-7)):
        i = 4*(y*w+x)
        if actual[i:i+4] != expected[i:i+4]:
            return False
    return True


def capture_layout(lib, handle, w=None, h=None):
    def ready():
        info = FrameInfo(C.sizeof(FrameInfo))
        rc = lib.capture_(handle, 0, RGBA, 0, None, 0, C.byref(info))
        if rc == NOT_READY:
            return None
        check(rc == OK, f"capture layout returned {rc}")
        check(info.width > 0 and info.height > 0 and info.stride == info.width*4 and info.format == RGBA,
              f"invalid capture layout {info.width}x{info.height} stride={info.stride}")
        if w is not None:
            check((info.width,info.height) == (w,h), f"capture layout {info.width}x{info.height} expected {w}x{h}")
        check(info.timestamp_us > 0, "capture layout timestamp absent")
        return info
    return poll(ready, 20, "shared capture layout unavailable")


def capture_geometry(lib, w, h, label):
    handle = lib.open()
    try:
        info = capture_layout(lib, handle, w, h)
        record(label, width=w, height=h, frame=info.frame_number, timestamp_nonzero=True)
    finally:
        lib.close_(handle)


def wait_frame(lib, handle, w, h, valid):
    # This is synchronization with the freshly switched guest display, not a retry of an assertion.
    # After the first matching frame, all successful captures are asserted immediately.
    counts = [0, 0]
    last = [None]
    def ready():
        result = lib.capture(handle, RGBA, 0, w, h, transient=True)
        if result is None:
            counts[0] += 1
        elif any(sync_markers(result[1], candidate, w, h) for candidate in valid):
            return result
        else:
            counts[1] += 1
            last[0] = result
        return None
    try:
        result = poll(ready, 20, "shared capture never reached the fresh known pattern")
    except OracleFailure:
        log(f"frame synchronization failed: NOT_READY={counts[0]}, mismatched={counts[1]}")
        if last[0] is not None:
            info, pixels = last[0]
            log(f"latest mismatched shared frame number={info.frame_number} timestamp={info.timestamp_us}")
            pixel_diagnostics(pixels, valid[0], w, h)
        raise
    log(f"frame synchronization: NOT_READY={counts[0]}, previous-pattern/other={counts[1]}")
    return result


def to_natural(logical, w, h, rotation):
    """Surface.ROTATION_90/270 from Android's logical display to natural framebuffer."""
    check(rotation in (1, 3), f"unexpected landscape rotation {rotation}")
    out = bytearray()
    for py in range(w):
        for px in range(h):
            lx, ly = (py, h-1-px) if rotation == 1 else (w-1-py, px)
            i = 4*(ly*w+lx)
            out.extend(logical[i:i+4])
    return bytes(out)


def from_natural(physical, w, h, rotation):
    check(rotation in (1, 3), f"unexpected landscape rotation {rotation}")
    out = bytearray()
    for ly in range(h):
        for lx in range(w):
            px, py = (h-1-ly, lx) if rotation == 1 else (ly, w-1-lx)
            i = 4*(py*h+px)
            out.extend(physical[i:i+4])
    return bytes(out)


def direct_capture(lib, handle, fmt, flag, w, h):
    """Compare the public ABI against the stock producer's packed BGRA bytes.

    Match frame number AND timestamp before/after each read. A changed
    publication is synchronization, not a retry of a bad value; once aligned,
    a value mismatch fails immediately. The legacy counter cannot detect
    every mid-write tear, so this is deliberately on a static chart.
    """
    attempts = 0
    size = w*h*4
    with SHM_PATH.open("rb", buffering=0) as mapping:
        fd = mapping.fileno()
        check(os.fstat(fd).st_size >= 24+size, "producer mapping too short")

        def aligned():
            nonlocal attempts
            attempts += 1
            header = os.pread(fd, 24, 0)
            check(len(header) == 24, "producer header too short")
            fw, fh, fps, frame, stamp = struct.unpack("<IIIIQ", header)
            check((fw, fh) == (w, h) and stamp > 0 and not fps & 0x80000000,
                  f"unexpected producer header {fw}x{fh} fps={fps} frame={frame} ts={stamp}")
            bgra = os.pread(fd, size, 24)
            check(len(bgra) == size, "producer pixels too short")
            if os.pread(fd, 24, 0) != header:
                return None
            result = lib.capture(handle, fmt, flag, w, h, transient=True)
            if result is None:
                return None
            info, actual = result
            if (info.frame_number, info.timestamp_us) != (frame, stamp):
                return None
            if os.pread(fd, 24, 0) != header:
                return None
            # This independent reorder starts from POSIX producer BGRA, not
            # from an output previously returned by the library.
            rgba = formatted(bgra, BGRA, False, w, h)
            wanted = formatted(rgba, fmt, bool(flag), w, h)
            if actual != wanted:
                first = next((i for i, (a, b) in enumerate(zip(actual, wanted)) if a != b), None)
                raise OracleFailure(f"direct producer conversion mismatch fmt={fmt} flags={flag} "
                                    f"frame={frame} byte={first}")
            return info, actual, rgba

        info, actual, rgba = poll(aligned, 15, "could not align direct producer and capture publication")
    return info, actual, rgba, attempts


def static_capture(lib, guest, phase=0, landscape=False, geometry=None):
    w, h = geometry or guest.show(phase=phase, landscape=landscape)
    rgba = pattern(w, h, phase)
    # Independent guest API validates the app actually displayed the intended pixels.
    # Wait for the first freshly drawn frame, then compare exactly; no guessed color tolerance.
    poll(lambda: True if get_guest_frame(w, h) == rgba else None, 15, "guest bitmap differs from intended pattern")
    handle = lib.open()
    try:
        layout = capture_layout(lib, handle)
        fw, fh = layout.width, layout.height
        rotation = 0
        if (fw, fh) == (w,h):
            physical_ref = rgba
        elif landscape and (fw,fh) == (h,w) and guest.rotation in (1,3):
            # Stock -share-vid can retain the natural framebuffer dimensions
            # even after Android rotates its logical display.
            rotation = guest.rotation
            physical_ref = to_natural(rgba, w, h, rotation)
        else:
            raise OracleFailure(f"unexpected shared geometry {fw}x{fh} for guest {w}x{h} rotation={guest.rotation}")
        _, shared = wait_frame(lib, handle, fw, fh, (physical_ref,))
        normalized = from_natural(shared,w,h,rotation) if rotation else shared
        frames = []
        pixel_errors = []
        direct_attempts = []
        source_error = pixel_error(normalized, rgba, RGBA, False, w, h)
        if source_error is None:
            pixel_diagnostics(normalized, rgba, w, h)
        for fmt in (BGRA, BGR, RGBA):
            for flag in (0, BOTTOM_UP):
                probe = FrameInfo(C.sizeof(FrameInfo))
                rc = lib.capture_(handle, 0, fmt, flag, None, 0, C.byref(probe))
                bpp = 3 if fmt == BGR else 4
                check(rc == OK and (probe.width, probe.height, probe.stride, probe.format) == (fw, fh, fw*bpp, fmt),
                      f"size probe failed rc={rc}")
                info, actual, producer, attempts = direct_capture(lib, handle, fmt, flag, fw, fh)
                direct_attempts.append(attempts)
                logical_producer = from_natural(producer,w,h,rotation) if rotation else producer
                error = pixel_error(logical_producer, rgba, RGBA, False, w, h)
                if error is None:
                    pixel_diagnostics(logical_producer, rgba, w, h)
                pixel_errors.append(error)
                frames.append(info.frame_number)
        record("static-six-formats", width=w, height=h, phase=phase, landscape=landscape,
               comparisons=6, pixels_each=w*h, gradient_channel_errors=pixel_errors, frames=frames,
               shared_geometry=[fw,fh], logical_to_natural_rotation=rotation, android_rotation=guest.rotation,
               direct_shared_compares=6, direct_alignment_attempts=direct_attempts,
               exact_conversion_failures=[], shared_reference_error=source_error)
        check(source_error is not None and all(e is not None for e in pixel_errors),
              "shared frame generation differed from guest pattern beyond strictly bounded gradient error")
        if MUTATE and not REDS:
            # The first scenario is portrait. Exercise the very same acceptance
            # oracle with real API row/channel mistakes and single-byte corruptions.
            mutation_check("pixels-row", lambda: assert_pixels(
                lib.capture(handle, RGBA, BOTTOM_UP, fw, fh)[1], physical_ref, RGBA, False, fw, fh, "wrong row orientation"))
            mutation_check("pixels-channel", lambda: assert_pixels(
                lib.capture(handle, BGRA, 0, fw, fh)[1], physical_ref, RGBA, False, fw, fh, "wrong channel order"))
            solid = 4*((fh//2)*fw + fw//6)
            grad = 4*((fh//2)*fw + 5*fw//6)
            for label, offset, delta in (("pixels-solid", solid, 1),
                                         ("pixels-alpha", solid+3, -1),
                                         ("pixels-gradient", grad, -2)):
                corrupted = bytearray(shared)
                expected = physical_ref[offset]
                corrupted[offset] = expected + delta if 0 <= expected+delta <= 255 else expected-delta
                mutation_check(label, lambda: assert_pixels(
                    bytes(corrupted), physical_ref, RGBA, False, fw, fh, label))
    finally:
        lib.close_(handle)
    return w, h


def boundary_probe(lib, guest, phase):
    """Retain the original hard-edge chart as an independent stock shared-frame diagnostic.

    Do not mark the original exact pixel comparison as passed if it failed.
    Unexpected locations/magnitudes, alpha errors and solid-corner corruption
    still fail CI. The strict chart separately checks every pixel and conversion.
    """
    w, h = guest.show(phase=phase, boundary=True)
    reference = pattern(w, h, phase, True)
    poll(lambda: True if get_guest_frame(w, h) == reference else None, 15,
         "boundary chart guest bitmap differs from intended pattern")
    handle = lib.open()
    try:
        capture_layout(lib, handle, w, h)
        wait_frame(lib, handle, w, h, (reference,))
        info, actual, _, direct_attempts = direct_capture(lib, handle, RGBA, 0, w, h)
        counts, largest = [0]*4, [0]*4
        columns = {}
        unexpected = []
        for i, (a, b) in enumerate(zip(actual, reference)):
            if a == b:
                continue
            x, y, c = i//4 % w, i//4 // w, i % 4
            delta = abs(a-b)
            counts[c] += 1
            largest[c] = max(largest[c], delta)
            columns[x] = columns.get(x, 0)+1
            if (c == 3 or delta > 1 or x not in (4, 2*w//3, w-4)
                    or corner_weight(x,y,w,h) == 49):
                if len(unexpected) < 24:
                    unexpected.append((x,y,c,a,b))
        if actual != reference:
            pixel_diagnostics(actual, reference, w, h, boundary=True)
        record("stock-boundary-diagnostic", width=w, height=h, phase=phase, frame=info.frame_number,
               guest_exact=True, shared_exact=actual == reference, direct_shared_exact=True,
               direct_alignment_attempts=direct_attempts,
               strict_gradient_oracle_pass=pixel_error(actual, reference, RGBA, False, w, h, boundary=True) is not None,
               different_channels=counts, max_channel_difference=largest, columns=columns,
               unexpected=unexpected)
        check(not unexpected, "stock boundary diagnostic differs from observed one-unit shared generation errors")
        check(sum(counts) <= 3200, "stock boundary diagnostic difference count exceeds 3200")
    finally:
        lib.close_(handle)


def identify_phase(pixels, patterns, w, h):
    matches = [(index, pixel_error(pixels, p, RGBA, False, w, h)) for index, p in enumerate(patterns)]
    matches = [(index, diff) for index, diff in matches if diff is not None]
    check(len(matches) == 1, "dynamic capture is not exactly one whole known frame: corrupted, or torn. "
          "The stock emulator's plain frame counter cannot show every torn frame (mx_internal.h)")
    return matches[0]


def check_frame_number(previous, current, previous_phase, current_phase):
    delta = (current - previous) & 0xffffffff
    check(delta < 0x80000000, f"frame number regressed {previous} -> {current}")
    check(delta != 0 or current_phase == previous_phase, "different complete frames shared a frame number")


def dynamic_failure(info, pixels, patterns, w, h):
    # The strict chart's blue byte is constant within a phase and opposite
    # between phases. Keep the actual failing ABI output, plus phase votes
    # and detailed differences; do not retry it or infer a cause from red CI.
    blues = (patterns[0][2], patterns[1][2])
    votes = [0, 0, 0]
    transitions = []
    previous = None
    for y in range(h):
        # Blue is byte 2, not byte 0 (R).
        row = pixels[4*w*y+2:4*w*(y+1):4]
        counts = [row.count(blues[0]), row.count(blues[1])]
        counts.append(len(row)-sum(counts))
        for i, count in enumerate(counts):
            votes[i] += count
        category = tuple(bool(n) for n in counts)
        if category != previous:
            transitions.append([y, counts])
            previous = category
    (OUT / "dynamic-failure.rgba").write_bytes(pixels)
    record("dynamic-value-failure", frame=info.frame_number, timestamp=info.timestamp_us,
           width=w, height=h, blue_phase_values=blues, votes=votes, row_transitions=transitions[:40],
           mixed_blue_phases=votes[0] > 0 and votes[1] > 0)
    # Print the closest complete phase's differences, including positions and
    # magnitudes. Other-phase blue values are enough to identify a mixed
    # phase, while single-phase errors need the location/count evidence.
    closest = 0 if votes[0] >= votes[1] else 1
    pixel_diagnostics(pixels, patterns[closest], w, h)


def dynamic_capture(lib, guest):
    w, h = guest.show(moving=True)
    patterns = [pattern(w, h, n) for n in (0, 1)]
    handle = lib.open()
    numbers, phases, not_ready = [], [], 0
    errors = []
    try:
        initial, initial_pixels = wait_frame(lib, handle, w, h, patterns)
        try:
            phase, _ = identify_phase(initial_pixels, patterns, w, h)
        except OracleFailure:
            dynamic_failure(initial, initial_pixels, patterns, w, h)
            raise
        if MUTATE:
            # Exercise the same predicates independently of later live frame
            # acceptance, so an ordinary failure cannot suppress evidence
            # about these deliberately incorrect values.
            split = (h//2)*w*4
            torn = patterns[0][:split] + patterns[1][split:]
            mutation_check("torn-frame", lambda: identify_phase(torn, patterns, w, h))
            mutation_check("frame-number", lambda: check_frame_number(
                initial.frame_number, (initial.frame_number-1) & 0xffffffff, phase, phase))
        until = time.monotonic() + 8
        while time.monotonic() < until:
            result = lib.capture(handle, RGBA, 0, w, h, transient=True)
            if result is None:
                not_ready += 1
            else:
                info, pixels = result
                try:
                    phase, error = identify_phase(pixels, patterns, w, h)
                except OracleFailure:
                    dynamic_failure(info, pixels, patterns, w, h)
                    raise
                errors.append(error)
                if numbers:
                    check_frame_number(numbers[-1], info.frame_number, phases[-1], phase)
                numbers.append(info.frame_number)
                phases.append(phase)
            time.sleep(0.025)
        check(len(set(numbers)) >= 8 and len(phases) >= 40, "not enough successful distinct frames")
        changes = sum(a != b for a, b in zip(phases, phases[1:]))
        check(changes >= 6, "not enough actual pattern changes")
        record("moving-whole-frames", successful=len(phases), distinct_numbers=len(set(numbers)),
               pattern_changes=changes, not_ready=not_ready, torn=0,
               max_gradient_error=max(e[1] for e in errors), max_changed_channels=max(e[0] for e in errors))
    finally:
        lib.close_(handle)


def parse_touch(line):
    action, index, *parts = line.split()
    points = {}
    order = []
    for part in parts:
        i, x, y, p = part.split(":")
        i = int(i)
        check(i not in points, "duplicate Android pointer ID")
        points[i] = (float(x), float(y), float(p))
        order.append(i)
    return int(action), order[int(index)] if order else None, points


def next_event(guest, kind, cursor, predicate, label):
    # Input events are asynchronous; wait only until the expected event TYPE arrives.
    # The value checks follow immediately and do not search past incorrect values.
    def find():
        entries = guest.events(kind)
        check(len(entries) >= cursor[0], "guest event log truncated")
        for i in range(cursor[0], len(entries)):
            event = parse_touch(entries[i]) if kind == "T" else tuple(map(int, entries[i].split()))
            if predicate(event):
                cursor[0] = i + 1
                return event
        return None
    return poll(find, 5, "guest never received " + label)


def input_check(lib, guest):
    w, h = guest.show()
    handle = lib.open()
    touch_cursor, key_cursor = [0], [0]
    slots = {}
    positions = {}
    try:
        capture_layout(lib, handle, w, h)
        caps = lib.capabilities_(handle)
        check(caps == 1 | 2 | 8, f"stock emulator capabilities={caps:#x}, expected screen/touch/text without event key")
        check(lib.key_(handle, 0, 3, 1) == UNSUPPORTED, "stock HOME must be unsupported")
        check(lib.input_text_(handle, "你好".encode()) == UNSUPPORTED, "stock non-ASCII text must be unsupported")
        time.sleep(0.3)
        check(not guest.events("K"), "unsupported input produced guest keys")

        def coordinates(actual, expected):
            for pointer, (x, y, p) in expected.items():
                check(pointer in actual, f"missing pointer {pointer}")
                ax, ay, ap = actual[pointer]
                # The axis has 32767 steps, so rounding costs well under 0.1 pixel here.
                if not (abs(ax-x) <= 0.25 and abs(ay-y) <= 0.25 and abs(ap-p) <= 0.03):
                    # Do not search for a different event or retry an input.
                    # V contains view origin, local x/y, raw display x/y.
                    log(f"viewport evidence (origin, local, raw): {guest.events('V')[-3:]}")
                    raise OracleFailure(f"pointer {pointer} actual={(ax, ay, ap)} expected={(x, y, p)}")

        # A standalone tap and a one-finger swipe, before the ten-contact sequence.
        x0, y0 = w//4, h//4
        for swipe in (False, True):
            check(lib.touch_down_(handle, 0, 0, x0, y0, 0) == OK, "tap/swipe down failed")
            down = next_event(guest, "T", touch_cursor, lambda e: e[0] in (0, 1, 3, 5, 6), "tap/swipe down")
            check(down[0] == 0 and len(down[2]) == 1, "tap/swipe did not begin with one down")
            pointer = down[1]
            coordinates(down[2], {pointer: (x0, y0, 1.0)})
            if swipe:
                x1, y1 = x0+45, y0+75
                check(lib.touch_move_(handle, 0, 0, x1, y1, 512) == OK, "swipe move failed")
                move = next_event(guest, "T", touch_cursor, lambda e: e[0] in (0, 1, 2, 3, 5, 6), "swipe move")
                check(move[0] == 2 and len(move[2]) == 1, "wrong swipe event")
                coordinates(move[2], {pointer: (x1, y1, 0.5)})
            check(lib.touch_up_(handle, 0, 0) == OK, "tap/swipe up failed")
            up = next_event(guest, "T", touch_cursor, lambda e: e[0] in (0, 1, 3, 5, 6), "tap/swipe up")
            check(up[0] == 1 and up[1] == pointer and len(up[2]) == 1, "wrong tap/swipe release")

        # Every contact has separate positions; Android assigns IDs independent of console slots.
        for slot in range(10):
            x = w * (slot % 5 + 1) // 7
            y = h * (slot // 5 + 1) // 4
            pressure = 512 if slot % 2 == 0 else 0
            check(lib.touch_down_(handle, 0, slot, x, y, pressure) == OK, f"down slot {slot} failed")
            expected_action = 0 if slot == 0 else 5
            event = next_event(guest, "T", touch_cursor, lambda e: e[0] in (0, 1, 3, 5, 6), "pointer down")
            action, pointer, actual = event
            check(action == expected_action and pointer not in positions and len(actual) == slot + 1,
                  f"down order/count/ID wrong: {event}")
            slots[slot] = pointer
            positions[pointer] = (x, y, 0.5 if pressure else 1.0)
            coordinates(actual, positions)
        for slot in (0, 9):
            old = positions[slots[slot]]
            x, y = int(old[0]) + 17, int(old[1]) + 23
            check(lib.touch_move_(handle, 0, slot, x, y, 768) == OK, "move failed")
            event = next_event(guest, "T", touch_cursor, lambda e: e[0] in (0, 1, 2, 3, 5, 6), "pointer move")
            positions[slots[slot]] = (x, y, 0.75)
            check(event[0] == 2 and len(event[2]) == 10, "move lost contacts")
            coordinates(event[2], positions)
        # One explicit up, then library's release-all must lift the remaining slots in order.
        check(lib.touch_up_(handle, 0, 4) == OK, "explicit up failed")
        event = next_event(guest, "T", touch_cursor, lambda e: e[0] in (1, 3, 5, 6), "explicit up")
        check(event[0] == 6 and event[1] == slots[4] and len(event[2]) == 10, "explicit up wrong contact")
        del positions[slots[4]]
        check(lib.touch_release_all_(handle) == OK, "release-all failed")
        for slot in (0, 1, 2, 3, 5, 6, 7, 8, 9):
            event = next_event(guest, "T", touch_cursor, lambda e: e[0] in (1, 3, 5, 6), "release-all up")
            check(event[0] == (1 if len(positions) == 1 else 6) and event[1] == slots[slot]
                  and len(event[2]) == len(positions), f"release-all order/count wrong: {event}")
            del positions[slots[slot]]
        check(not positions, "contacts still down")
        # No host-input-method substitution: use the stock keyboard fallback.
        check(lib.key_(handle, 0, 29, 1) == OK and lib.key_(handle, 0, 29, 0) == OK, "letter key fallback failed")
        down = next_event(guest, "K", key_cursor, lambda e: e[0] == 0, "letter down")
        up = next_event(guest, "K", key_cursor, lambda e: e[0] == 1, "letter up")
        check(down == (0, 29, 97) and up[:2] == (1, 29), f"letter events wrong: {down}, {up}")
        phrase = "bZ 42x"
        check(lib.input_text_(handle, phrase.encode()) == OK, "ASCII fallback failed")
        typed = []
        while len(typed) < len(phrase):
            action, code, char = next_event(guest, "K", key_cursor, lambda e: e[0] == 0 and e[2] != 0, "ASCII character")
            typed.append(chr(char))
        check("".join(typed) == phrase, f"typed content wrong: {typed}")
        time.sleep(0.3)
        check(not any(int(e.split()[0]) == 0 and int(e.split()[2]) != 0
                      for e in guest.events("K")[key_cursor[0]:]), "unexpected extra typed characters")
        record("input", capabilities=caps, standalone_tap=True, standalone_swipe=True, contacts=10, moves=2,
               coordinate_space="Android MotionEvent raw display coordinates",
               viewport_origins=sorted({tuple(map(int, e.split()[:2])) for e in guest.events("V")}),
               all_released=True, ascii=phrase,
               key_down_and_up=True, unsupported_home_and_non_ascii=True, coordinate_tolerance_pixels=0.25,
               pressure_tolerance=0.03)
        if MUTATE:
            x, y = w//3, h//3
            check(lib.touch_down_(handle, 0, 0, x+1, y, 512) == OK, "mutant touch failed to send")
            event = next_event(guest, "T", touch_cursor, lambda e: e[0] == 0, "mutant touch")
            mutation_check("input", lambda: coordinates(event[2], {event[1]: (x, y, 0.5)}))
            check(lib.touch_release_all_(handle) == OK, "mutant contact cleanup failed")
    finally:
        lib.close_(handle)


def edge_check(lib, guest, index):
    # Independent points so a system-gesture failure cannot mask the rest.
    w, h = guest.show()
    margin = 8
    points = ((margin, margin), (w-1-margin, margin),
              (margin, h-1-margin), (w-1-margin, h-1-margin),
              (w//2, margin), (w//2, h-1-margin),
              (margin, h//2), (w-1-margin, h//2))
    x, y = points[index]
    handle = lib.open()
    cursor = [0]
    try:
        capture_layout(lib, handle, w, h)
        check(lib.touch_down_(handle, 0, 0, x, y, 512) == OK, f"edge down {x},{y}")
        down = next_event(guest, "T", cursor, lambda e: e[0] in (0, 1, 3, 5, 6), "edge down")
        check(down[0] == 0 and len(down[2]) == 1, f"wrong edge event {down}")
        pointer = down[1]
        ax, ay, pressure = down[2][pointer]
        check(abs(ax-x) <= 0.25 and abs(ay-y) <= 0.25 and abs(pressure-0.5) <= 0.03,
              f"edge {index}: received {(ax,ay,pressure)}, expected {(x,y,0.5)}")
        check(lib.touch_up_(handle, 0, 0) == OK, f"edge up {x},{y}")
        up = next_event(guest, "T", cursor, lambda e: e[0] in (0, 1, 3, 5, 6), "edge up")
        check(up[0] == 1 and up[1] == pointer and len(up[2]) == 1, f"wrong edge up {up}")
        record("edge-point", index=index, expected=[x,y,0.5], received=[ax,ay,pressure], all_released=True)
    finally:
        lib.close_(handle)


def text_check(lib, guest, which):
    guest.show()
    handle = lib.open()
    cursor = 0

    def receive(label, expected, send):
        nonlocal cursor
        check(len(guest.events("K")) == cursor, f"{label}: extra keys before send")
        rc = send()
        check(rc == OK, f"{label}: text/key API returned {rc}")
        actual = ""
        released = False

        def inspect():
            nonlocal actual, released
            rows = guest.events("K")
            check(len(rows) >= cursor, "guest key log truncated")
            pressed = set()
            typed = []
            for line in rows[cursor:]:
                action, code, char = map(int, line.split())
                if action == 0:
                    check(code not in pressed, f"{label}: duplicate key down {code}")
                    pressed.add(code)
                    if code in (61, 66):
                        control = 9 if code == 61 else 10
                        check(char in (0, control), f"{label}: wrong TAB/ENTER value {char}")
                        typed.append(chr(control))
                    elif char:
                        typed.append(chr(char))
                    else:
                        check(code in (59, 60), f"{label}: unexpected non-character key {code}")
                elif action == 1:
                    check(code in pressed, f"{label}: key up without down {code}")
                    pressed.remove(code)
                else:
                    raise OracleFailure(f"{label}: unexpected key action {action}")
            actual = "".join(typed)
            released = not pressed
            check(expected.startswith(actual), f"{label}: dropped, extra or out-of-order character")
            return len(rows) if actual == expected and released else None

        try:
            end = poll(inspect, 12, f"{label}: dropped characters or unreleased keys")
            # No extra typing, no retry: only wait for the already sent events
            # to finish reaching Android before checking the final receipt.
            time.sleep(0.3)
            end_after = inspect()
            check(end_after == end, f"{label}: unexpected extra key events")
        except OracleFailure:
            mismatch = next((i for i, (got, want) in enumerate(zip(actual, expected)) if got != want),
                            min(len(actual), len(expected)))
            record("text-mismatch", text_case=label, expected_length=len(expected), actual_length=len(actual),
                   first_difference=mismatch, expected=expected, actual=actual, all_released=released)
            raise
        cursor = end
        record("text-exact", text_case=label, characters=len(actual), all_released=True, exact=True)

    try:
        # Send each payload in ONE public API call; no harness chunking,
        # additional pacing, resending, or filtering of missing characters.
        alphabet = "".join(chr(n) for n in range(32, 127)) + "\n\t"
        long_text = "".join(f"{n:03d}/" for n in range(128))
        if which == "alphabet":
            receive("all-printable-ASCII-plus-controls", alphabet, lambda: lib.input_text_(handle, alphabet.encode("ascii")))
        elif which == "long":
            receive("long-ASCII-512", long_text, lambda: lib.input_text_(handle, long_text.encode("ascii")))
        else:
            for key, text in ((66, "\n"), (61, "\t")):
                def key_pair():
                    down = lib.key_(handle, 0, key, 1)
                    return lib.key_(handle, 0, key, 0) if down == OK else down
                receive(f"key-{key}-down-up", text, key_pair)
    finally:
        lib.close_(handle)


class HeldHandle:
    """Across hard kill and same-size restart on POSIX, not a fresh handle."""
    def __init__(self, lib, guest, w, h):
        self.lib, self.w, self.h = lib, w, h
        check(guest.show(phase=1) == (w,h), "held test geometry changed")
        self.handle = lib.open()
        self.mapping = None
        self.dead = None
        try:
            self.mapping = SHM_PATH.open("rb", buffering=0)
            self.identity = self.mapping_identity(self.mapping)
            self.tap(guest, "held-before-exit")
            capture_layout(lib, self.handle, w, h)
            wait_frame(lib, self.handle, w, h, (pattern(w, h, 1),))
        except BaseException:
            self.close()
            raise

    @staticmethod
    def mapping_identity(file):
        stat = os.fstat(file.fileno())
        return (stat.st_dev, stat.st_ino)

    def tap(self, guest, label):
        x, y = self.w//2, self.h//2
        cursor = [len(guest.events("T"))]
        check(self.lib.touch_down_(self.handle, 0, 0, x, y, 512) == OK, f"{label}: down failed")
        down = next_event(guest, "T", cursor, lambda e: e[0] in (0, 1, 3, 5, 6), label)
        check(down[0] == 0 and len(down[2]) == 1, f"{label}: wrong down")
        ax, ay, pressure = down[2][down[1]]
        check(abs(ax-x) <= 0.25 and abs(ay-y) <= 0.25 and abs(pressure-0.5) <= 0.03,
              f"{label}: received {(ax,ay,pressure)}, expected {(x,y,0.5)}")
        check(self.lib.touch_up_(self.handle, 0, 0) == OK, f"{label}: up failed")
        up = next_event(guest, "T", cursor, lambda e: e[0] in (0, 1, 3, 5, 6), label + " up")
        check(up[0] == 1 and up[1] == down[1], f"{label}: wrong up")
        record(label, received=[ax,ay,pressure], expected=[x,y,0.5], all_released=True)

    def while_dead(self):
        rc = self.lib.touch_down_(self.handle, 0, 0, self.w//2, self.h//2, 512)
        check(rc == NOT_FOUND, f"held touch after exit returned {rc}, expected NOT_FOUND")
        # POSIX keeps the original read-only mapping; Windows releases and
        # automatically reattaches as documented in modavd_capture().
        info, pixels = self.lib.capture(self.handle, RGBA, 0, self.w, self.h)
        check(pixel_error(pixels, pattern(self.w,self.h,1), RGBA, False, self.w,self.h) is not None,
              "POSIX held mapping after hard kill has unexpected old contents")
        confirm, confirm_pixels = self.lib.capture(self.handle, RGBA, 0, self.w, self.h)
        check((confirm.frame_number, confirm.timestamp_us, confirm_pixels) ==
              (info.frame_number, info.timestamp_us, pixels), "dead POSIX frame was not frozen")
        self.dead = (info.frame_number, info.timestamp_us, pixels)
        record("held-after-exit", touch_result=rc, capture_result=OK, stale_frame=True,
               frame=info.frame_number, platform="POSIX")

    def restarted(self, guest):
        check(self.dead is not None, "held-handle shutdown evidence missing")
        self.tap(guest, "held-after-restart")
        # The named producer may reuse the same POSIX inode or replace it.
        # Only the latter makes the original mmap stale; don't claim Windows
        # reattachment semantics for this Linux test.
        with SHM_PATH.open("rb", buffering=0) as current:
            reused = self.mapping_identity(current) == self.identity
        if reused:
            wait_frame(self.lib, self.handle, self.w, self.h, (pattern(self.w,self.h,0),))
            info, pixels, _, _ = direct_capture(self.lib, self.handle, RGBA, 0, self.w,self.h)
            check(pixel_error(pixels, pattern(self.w,self.h,0), RGBA, False, self.w,self.h) is not None,
                  "reused POSIX mapping has wrong new frame")
        else:
            info, pixels = self.lib.capture(self.handle, RGBA, 0, self.w, self.h)
            check((info.frame_number,info.timestamp_us,pixels) == self.dead,
                  "replaced POSIX mapping did not retain the old frozen frame")
        record("held-capture-after-restart", capture_result=OK, producer_inode_reused=reused,
               stale_frame=not reused, frame=info.frame_number, platform="POSIX")

    def close(self):
        if self.mapping is not None:
            self.mapping.close()
        self.lib.close_(self.handle)


class Emulator:
    def __init__(self, avd, name):
        self.path = OUT / (name + "-emulator.log")
        # The hosted runner can reset the KVM device ACL when an emulator
        # exits. Re-grant only this CI runner UID and verify before each boot.
        command("sudo", "setfacl", "-m", f"u:{os.getuid()}:rw", "/dev/kvm")
        log(command("emulator", "-accel-check").decode().strip())
        self.output = self.path.open("wb")
        self.proc = sp.Popen(["emulator", "@" + avd, "-port", str(PORT), "-no-window",
                             "-no-snapshot", "-no-boot-anim", "-no-audio", "-gpu", "swiftshader_indirect",
                             "-accel", "on", "-cores", "2", "-memory", "2048", "-share-vid", "-no-metrics"],
                            stdout=self.output, stderr=sp.STDOUT, start_new_session=True)
        self.name = name
        self.expected_stopped = False

    def assert_running(self, context):
        rc = self.proc.poll()
        if not self.expected_stopped and rc is not None:
            raise EmulatorFailure(f"EMULATOR SELF-EXIT {self.name}: rc={rc} during {context}")

    def boot(self):
        log("BOOT START " + self.name)
        def booted():
            if self.proc.poll() is not None:
                raise BootFailure(f"emulator exited {self.proc.returncode} before Android boot")
            try:
                return True if adb("shell", "getprop", "sys.boot_completed").strip() == b"1" else None
            except sp.CalledProcessError:
                # The device can be absent while the official emulator starts.
                return None
        try:
            poll(booted, 420, "Android boot timeout")
            adb("shell", "settings", "put", "secure", "immersive_mode_confirmations", "confirmed")
            adb("shell", "wm", "dismiss-keyguard")
            adb("shell", "input", "keyevent", "82")
            adb("install", "-r", str(OUT / "probe.apk"))
        except (OracleFailure, sp.SubprocessError, OSError) as exc:
            # Includes an adb TimeoutExpired at ANY stage of boot. This is a
            # boot/setup failure, not a capture or input oracle failure.
            raise BootFailure(f"BOOT FAILURE {self.name}: {exc}") from exc
        log("BOOT COMPLETE " + self.name)

    def stop(self, killed=False):
        self.assert_running("before requested shutdown")
        try:
            if killed:
                os.killpg(self.proc.pid, signal.SIGKILL)
            else:
                adb("emu", "kill")
            self.proc.wait(timeout=45)
        except (sp.SubprocessError, OSError) as exc:
            raise EmulatorFailure(f"EMULATOR SHUTDOWN FAILURE {self.name}: {exc}") from exc
        self.output.close()
        expected = -signal.SIGKILL if killed else 0
        if self.proc.returncode != expected:
            raise EmulatorFailure(f"EMULATOR SHUTDOWN FAILURE {self.name}: rc={self.proc.returncode}, expected {expected}")
        self.expected_stopped = True
        log(f"STOP COMPLETE {self.name} killed={killed} rc={self.proc.returncode}")

    def cleanup(self):
        if self.proc.poll() is None:
            try:
                adb("emu", "kill")
                self.proc.wait(timeout=30)
            except (sp.SubprocessError, OSError):
                if self.proc.poll() is None:
                    os.killpg(self.proc.pid, signal.SIGKILL)
                    self.proc.wait(timeout=20)
        self.output.close()


def after_exit(lib, killed):
    rc, handle = lib.try_open()
    if handle:
        lib.close_(handle)
    def assert_disconnected(result):
        check(result == NOT_FOUND, f"open after exit returned {result}, expected NOT_FOUND")
    assert_disconnected(rc)
    record("exit", hard_kill=killed, open_result=rc)
    if MUTATE and not killed:
        mutation_check("lifecycle", lambda: assert_disconnected(OK if rc == NOT_FOUND else rc))


def main():
    check(os.environ.get("GITHUB_ACTIONS") == "true" and os.environ.get("RUNNER_OS") == "Linux",
          "this E2E is for GitHub-hosted Linux CI only")
    lib = Library(Path(sys.argv[1]).resolve())
    guest = Guest()
    failures = []
    emu = None
    held = None

    def case(name, fn):
        if emu:
            emu.assert_running(name)
        try:
            result = fn()
            if emu:
                emu.assert_running(name)
            return result
        except OracleFailure as exc:
            if emu:
                emu.assert_running(name)
            failures.append(name)
            record("failed-" + name, error=str(exc))
            return None
        except (sp.SubprocessError, OSError):
            if emu:
                emu.assert_running(name)
            raise

    try:
        emu = Emulator("extras-small", "portrait")
        emu.boot()
        w, h = guest.show()
        case("portrait-pixels", lambda: static_capture(lib, guest, geometry=(w,h)))
        case("dynamic-pixels", lambda: dynamic_capture(lib, guest))
        lw, lh = guest.show(phase=1, landscape=True)
        case("landscape-size", lambda: check((lw,lh) == (h,w), "landscape did not swap dimensions"))
        case("landscape-pixels", lambda: static_capture(lib, guest, phase=1, landscape=True, geometry=(lw,lh)))
        case("input", lambda: input_check(lib, guest))
        for index in range(8):
            case(f"edge-{index}", lambda: edge_check(lib, guest, index))
        case("text-all-ascii", lambda: text_check(lib, guest, "alphabet"))
        case("text-long-ascii", lambda: text_check(lib, guest, "long"))
        case("key-controls", lambda: text_check(lib, guest, "controls"))
        (OUT / "guest-portrait.log").write_bytes(adb("logcat", "-d", "-s", "ExtrasProbe:I", "-v", "raw"))
        emu.stop()
        case("normal-exit", lambda: after_exit(lib, False))
        emu = Emulator("extras-large", "resized")
        emu.boot()
        rw, rh = guest.show(phase=1)
        case("increased-size", lambda: check(rw>w and rh>h, "physical resolution did not increase"))
        case("reopened-after-resize", lambda: capture_geometry(lib, rw, rh, "reopened-after-resize"))
        case("resized-pixels", lambda: static_capture(lib, guest, phase=1, geometry=(rw,rh)))
        case("resized-boundary-diagnostic", lambda: boundary_probe(lib, guest, 1))
        held = case("held-before-exit", lambda: HeldHandle(lib, guest, rw, rh))
        (OUT / "guest-resized.log").write_bytes(adb("logcat", "-d", "-s", "ExtrasProbe:I", "-v", "raw"))
        emu.stop(killed=True)
        case("hard-kill-exit", lambda: after_exit(lib, True))
        if held is not None:
            case("held-while-dead", held.while_dead)
        emu = Emulator("extras-large", "restarted")
        emu.boot()
        nw, nh = guest.show(phase=0)
        case("restart-size", lambda: check((nw,nh)==(rw,rh), "restart size changed"))
        case("reopened-after-hard-kill", lambda: capture_geometry(lib, nw, nh, "reopened-after-hard-kill"))
        case("restarted-pixels", lambda: static_capture(lib, guest, phase=0, geometry=(nw,nh)))
        if held is not None:
            case("held-restarted", lambda: held.restarted(guest))
            held.close()
            held = None
        case("restarted-boundary-diagnostic", lambda: boundary_probe(lib, guest, 0))
        (OUT / "guest-restarted.log").write_bytes(adb("logcat", "-d", "-s", "ExtrasProbe:I", "-v", "raw"))
        emu.stop()
        check(not failures, f"failed scenarios: {failures}")
        if MUTATE:
            check(set(REDS) == {"pixels-row", "pixels-channel", "pixels-solid", "pixels-alpha",
                                "pixels-gradient", "input", "lifecycle", "torn-frame",
                                "frame-number"}, f"missing mutant receipts: {REDS}")
            raise SystemExit("Deliberately failing CI after all nine wrong-result mutations were detected")
        check(len(SAMPLES) >= 8, "missing scenario receipts")
        log("ALL E2E CHECKS PASSED (stock emulator, legacy frame counter)")
    except BootFailure as exc:
        record("boot-failure", error=str(exc))
        raise
    except EmulatorFailure as exc:
        record("emulator-failure", error=str(exc))
        raise
    except Exception as exc:
        if emu and not emu.expected_stopped and emu.proc.poll() is not None:
            failure = EmulatorFailure(f"EMULATOR SELF-EXIT {emu.name}: rc={emu.proc.returncode}, during {exc}")
            record("emulator-failure", error=str(failure))
            raise failure from exc
        raise
    finally:
        if held is not None:
            held.close()
        if emu:
            if emu.proc.poll() is None:
                try:
                    (OUT / "guest-last.log").write_bytes(adb("logcat", "-d", "-s", "ExtrasProbe:I", "-v", "raw"))
                except sp.SubprocessError as exc:
                    log(f"diagnostic log unavailable: {exc}")
            emu.cleanup()


if __name__ == "__main__":
    main()
