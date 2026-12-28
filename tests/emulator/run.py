# SPDX-License-Identifier: LGPL-3.0-or-later
"""Run only on the ephemeral GitHub-hosted Linux runner. Public API via ctypes."""
import ctypes as C
import functools
import hashlib
import json
import re
import os
from pathlib import Path
import signal
import struct
import subprocess as sp
import sys
import time
import zlib

PORT = 5560
SERIAL = f"emulator-{PORT}"
APP = "org.modavd.extrasprobe"
OUT = Path(os.environ["RUNNER_TEMP"]) / "extras-e2e"
MUTATE = os.environ.get("MUTATION", "false") == "true"
OK, INVALID, NOT_FOUND, NOT_READY, RESIZED, BUFFER, IO, UNSUPPORTED, NO_REPLY = range(0, -9, -1)
BGRA, BGR, RGBA = 1, 2, 3
BOTTOM_UP = 1
SHM_PATH = Path(f"/dev/shm/videmulator{PORT}")
SAMPLES = []
REDS = []


class OracleFailure(AssertionError):
    pass


class EnvironmentNotReady(OracleFailure):
    """Guest boot/focus/visible-window/stability precondition, not a pixel mismatch."""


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
    return 4 <= y < h-4 and 2*w//3 <= x < (w-4 if boundary else w)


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
        raise OracleFailure(label + ": pixel oracle rejected frame")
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


def save_rgba_png(path, pixels, w, h):
    """Archive the exact raw guest image that was actually compared."""
    check(len(pixels) == w*h*4, "cannot archive malformed RGBA frame")

    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))

    stride = w*4
    rows = b"".join(b"\0" + pixels[i:i+stride] for i in range(0, len(pixels), stride))
    path.write_bytes(b"\x89PNG\r\n\x1a\n" +
                     chunk(b"IHDR", struct.pack(">2I5B", w, h, 8, 6, 0, 0, 0)) +
                     chunk(b"IDAT", zlib.compress(rows)) + chunk(b"IEND", b""))


def guest_failure_diagnostics(label):
    """Failure-only snapshot and full focus/window list, on our disposable CI guest."""
    try:
        (OUT / f"{label}-windows.txt").write_bytes(adb("shell", "dumpsys", "window"))
    except (sp.SubprocessError, OSError) as exc:
        log(f"{label}: window diagnostic unavailable: {exc}")
    remote = "/data/local/tmp/extras-probe-diagnostic.png"
    try:
        adb("shell", "screencap", "-p", remote)
        adb("pull", remote, str(OUT / f"{label}-guest.png"))
    except (sp.SubprocessError, OSError) as exc:
        log(f"{label}: PNG diagnostic unavailable: {exc}")
    finally:
        try:
            adb("shell", "rm", "-f", remote)
        except (sp.SubprocessError, OSError) as exc:
            log(f"{label}: diagnostic PNG cleanup unavailable: {exc}")


def focused_clear_window(windows):
    """Look at the Android window manager independently of the expected test image.

    The window list is in top-to-bottom Z order. Reject a shown window above
    our focused Activity on the same display, including non-focusable overlays.
    A retained but hidden surface is not an overlay. Keep the entire dump on
    failure instead of guessing that a status/dialog/launch window was absent.
    """
    focus = re.search(r"(?m)^[ \t]*mCurrentFocus=Window\{([^}\r\n]+)\}", windows)
    if focus is None:
        return False, "no focused window"
    fields = focus.group(1).split()
    if not any(item in (APP + "/.Probe", APP + "/" + APP + ".Probe") for item in fields):
        return False, "focus is not the Probe: " + focus.group(1)
    records = list(re.finditer(r"(?m)^[ \t]*Window #\d+ Window\{([^}\r\n]+)\}:", windows))
    for index, window in enumerate(records):
        if window.group(1).split()[0] == fields[0]:
            return True, focus.group(1)
        end = records[index+1].start() if index+1 < len(records) else len(windows)
        block = windows[window.end():end]
        display = re.search(r"\bmDisplayId=(\d+)", block)
        if display and display.group(1) != "0":
            continue
        visibility = re.search(r"\bmViewVisibility=(0x[0-9a-fA-F]+)", block)
        if visibility and visibility.group(1) != "0x0":
            continue
        shown = re.findall(r"(?:\bmSurfaceShown=|\bSurface:\s*shown=)(true|false)", block)
        visible = ("true" in shown or
                   (not shown and "mHasSurface=true" in block and "isReadyForDisplay()=true" in block))
        if visible:
            # Android 35 can retain a shown Surface under the insets-animation
            # leash even though its status/navigation bar window AND its exact
            # provided inset are hidden. The first CI diagnostic captured
            # isVisible=false, isReadyForDisplay()=false, source visible=false
            # and an unobscured bitmap for both StatusBar and Taskbar.
            # Do not exempt visible/transient bars or any other window.
            inset = None
            if re.search(r"\bmAttrs=\{[^\n]*\bty=STATUS_BAR\b", block):
                inset = "statusBars"
            elif re.search(r"\bmAttrs=\{[^\n]*\bty=NAVIGATION_BAR\b", block):
                inset = "navigationBars"
            if inset and "isVisible=false" in block and "isReadyForDisplay()=false" in block:
                provider = re.search(r"InsetsFrameProvider: \{id=#([0-9a-fA-F]+),[^\n]*\btype=" +
                                     inset + r"\b", block)
                if provider:
                    flags = re.findall(r"\bInsetsSource id=" + re.escape(provider.group(1)) +
                                       r" type=" + inset + r"\b[^\r\n]*\bvisible=(true|false)", windows)
                    if flags and all(flag == "false" for flag in flags):
                        continue
            return False, "shown window above Probe: " + window.group(1)
    return False, "focused Probe absent from the display window list"


def stable_guest_snapshot(w, h, label):
    """Independent environment gate: boot animation over, no covering window,
    and three consecutive *identical* Android screenshots. Do NOT compare the
    expected test image while waiting; a stable wrong image is a real failure.
    Invalid raw screenshot headers/lengths also fail immediately.
    """
    deadline = time.monotonic() + 90
    previous = None
    stable = 0
    attempts = 0
    last_windows = ""
    last_frame = None
    reason = "boot/focus precondition has not been checked"
    while time.monotonic() < deadline:
        attempts += 1
        boot = adb("shell", "getprop", "sys.boot_completed").strip()
        animation = adb("shell", "getprop", "init.svc.bootanim").strip()
        animation_exit = adb("shell", "getprop", "service.bootanim.exit").strip()
        last_windows = adb("shell", "dumpsys", "window").decode(errors="replace")
        clear, focus = focused_clear_window(last_windows)
        if boot != b"1" or not (animation == b"stopped" or (not animation and animation_exit == b"1")):
            reason = f"boot/animation not ready: boot={boot!r}, animation={animation!r}, exit={animation_exit!r}"
            stable, previous = 0, None
        elif not clear:
            reason = focus
            stable, previous = 0, None
        else:
            last_frame = get_guest_frame(w, h)
            stable = stable+1 if previous == last_frame else 1
            previous = last_frame
            reason = f"consecutive identical frames={stable}/3"
            if stable == 3:
                # The exact final screenshot must still be surrounded by the
                # same focused unoccluded Activity, not a window transition.
                last_windows = adb("shell", "dumpsys", "window").decode(errors="replace")
                clear, focus = focused_clear_window(last_windows)
                if clear:
                    record("guest-frame-stable", capture_label=label, width=w, height=h,
                           focus=focus, boot_animation=animation.decode(),
                           identical_frames=3, attempts=attempts,
                           guest_rgba_sha256=hashlib.sha256(last_frame).hexdigest())
                    return last_frame, last_windows
                reason = focus
                stable, previous = 0, None
        if attempts == 1 or attempts % 5 == 0:
            log(f"{label}: environment precondition: {reason}")
        time.sleep(0.25)
    (OUT / f"{label}-unstable-windows.txt").write_text(last_windows)
    if last_frame is not None:
        save_rgba_png(OUT / f"{label}-unstable-last.png", last_frame, w, h)
    raise EnvironmentNotReady(f"environment not ready: {label}: {reason}; attempts={attempts}")


def require_guest_pattern(w, h, expected, label):
    actual, windows = stable_guest_snapshot(w, h, label)
    if actual != expected:
        # Keep the *actual compared* image, not just another screenshot later.
        save_rgba_png(OUT / f"{label}-stable-actual.png", actual, w, h)
        save_rgba_png(OUT / f"{label}-expected.png", expected, w, h)
        (OUT / f"{label}-stable-windows.txt").write_text(windows)
        raise OracleFailure(f"{label}: stable guest bitmap differs from intended pattern")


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
                name = f"direct-failure-{w}x{h}-{frame}-{fmt}-{flag}"
                (OUT / f"{name}-producer.bgra").write_bytes(bgra)
                (OUT / f"{name}-actual.bin").write_bytes(actual)
                raise OracleFailure(f"direct producer conversion mismatch fmt={fmt} flags={flag} "
                                    f"frame={frame} byte={first}")
            return info, actual, rgba

        info, actual, rgba = poll(aligned, 15, "could not align direct producer and capture publication")
    return info, actual, rgba, attempts


def static_capture(lib, guest, phase=0, landscape=False, geometry=None):
    w, h = geometry or guest.show(phase=phase, landscape=landscape)
    rgba = pattern(w, h, phase)
    # Only the environment gate may wait; judge the stable guest image once.
    require_guest_pattern(w, h, rgba, f"static-{guest.token}")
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
        frames = []
        pixel_errors = []
        direct_attempts = []
        shared = None
        source_error = None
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
                    save_rgba_png(OUT / f"static-{guest.token}-producer-mismatch.png", logical_producer, w, h)
                    raise OracleFailure("shared frame generation differed from guest pattern beyond strictly bounded gradient error")
                if shared is None:
                    shared, source_error = producer, error
                pixel_errors.append(error)
                frames.append(info.frame_number)
        record("static-six-formats", width=w, height=h, phase=phase, landscape=landscape,
               comparisons=6, pixels_each=w*h, gradient_channel_errors=pixel_errors, frames=frames,
               shared_geometry=[fw,fh], logical_to_natural_rotation=rotation, android_rotation=guest.rotation,
               direct_shared_compares=6, direct_alignment_attempts=direct_attempts,
               exact_conversion_failures=[], shared_reference_error=source_error)
        check(source_error is not None and all(e is not None for e in pixel_errors),
              "shared readback differed from guest pattern beyond strictly bounded gradient error")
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
    """Retain the original hard-edge chart as an independent stock-renderer diagnostic.

    Do not mark the original exact pixel comparison as passed if it failed.
    Unexpected locations/magnitudes, alpha errors and solid-corner corruption
    still fail CI. The strict chart separately checks every pixel and conversion.
    """
    w, h = guest.show(phase=phase, boundary=True)
    reference = pattern(w, h, phase, True)
    require_guest_pattern(w, h, reference, f"boundary-{guest.token}")
    handle = lib.open()
    try:
        capture_layout(lib, handle, w, h)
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
               guest_exact=True, shared_exact=actual == reference, direct_alignment_attempts=direct_attempts,
               strict_gradient_oracle_pass=pixel_error(actual, reference, RGBA, False, w, h, boundary=True) is not None,
               different_channels=counts, max_channel_difference=largest, columns=columns,
               unexpected=unexpected)
        check(not unexpected, "stock boundary diagnostic has different errors than the observed one-LSB transition interpolation")
    finally:
        lib.close_(handle)


def dynamic_capture(lib, guest):
    w, h = guest.show(moving=True)
    patterns = [pattern(w, h, n) for n in (0, 1)]
    handle = lib.open()
    numbers, phases, not_ready = [], [], 0
    errors = []
    try:
        wait_frame(lib, handle, w, h, patterns)
        until = time.monotonic() + 8
        while time.monotonic() < until:
            result = lib.capture(handle, RGBA, 0, w, h, transient=True)
            if result is None:
                not_ready += 1
            else:
                info, pixels = result
                matches = [(index, pixel_error(pixels, p, RGBA, False, w, h)) for index, p in enumerate(patterns)]
                matches = [(index, diff) for index, diff in matches if diff is not None]
                check(len(matches) == 1, "dynamic capture is not exactly one whole known frame: corrupted, or torn. "
                      "The stock emulator's plain frame counter cannot show every torn frame (mx_internal.h)")
                phase, error = matches[0]
                errors.append(error)
                if numbers:
                    delta = (info.frame_number - numbers[-1]) & 0xffffffff
                    check(delta < 0x80000000, "frame number regressed")
                    check(delta != 0 or phase == phases[-1], "different complete frames shared a frame number")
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

    def boot(self):
        log("BOOT START " + self.name)
        def booted():
            if self.proc.poll() is not None:
                raise RuntimeError(f"BOOT FAILURE: emulator exited {self.proc.returncode}")
            try:
                return True if adb("shell", "getprop", "sys.boot_completed").strip() == b"1" else None
            except sp.CalledProcessError:
                return None
        poll(booted, 420, "BOOT FAILURE: Android boot timeout")
        adb("shell", "settings", "put", "secure", "immersive_mode_confirmations", "confirmed")
        adb("shell", "wm", "dismiss-keyguard")
        adb("shell", "input", "keyevent", "82")
        adb("install", "-r", str(OUT / "probe.apk"))
        log("BOOT COMPLETE " + self.name)

    def stop(self, killed=False):
        if self.proc.poll() is not None:
            raise RuntimeError("emulator died before requested shutdown")
        if killed:
            os.killpg(self.proc.pid, signal.SIGKILL)
        else:
            adb("emu", "kill")
        self.proc.wait(timeout=45)
        self.output.close()
        if killed:
            check(self.proc.returncode == -signal.SIGKILL, f"unexpected hard-kill exit {self.proc.returncode}")
        else:
            check(self.proc.returncode == 0, f"unexpected normal exit {self.proc.returncode}")
        # Confirm console listener has actually gone away in the lifecycle test via the public open API.
        log(f"STOP COMPLETE {self.name} killed={killed} rc={self.proc.returncode}")

    def cleanup(self):
        if self.proc.poll() is None:
            try:
                adb("emu", "kill")
                self.proc.wait(timeout=30)
            except (sp.SubprocessError, OSError):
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

    def case(name, fn):
        try:
            return fn()
        except OracleFailure as exc:
            failure = ("environment-not-ready-" if isinstance(exc, EnvironmentNotReady) else "failed-") + name
            failures.append(failure)
            record(failure, error=str(exc))
            if emu is not None and emu.proc.poll() is None:
                guest_failure_diagnostics(failure)
            return None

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
        (OUT / "guest-resized.log").write_bytes(adb("logcat", "-d", "-s", "ExtrasProbe:I", "-v", "raw"))
        emu.stop(killed=True)
        case("hard-kill-exit", lambda: after_exit(lib, True))
        emu = Emulator("extras-large", "restarted")
        emu.boot()
        nw, nh = guest.show(phase=0)
        case("restart-size", lambda: check((nw,nh)==(rw,rh), "restart size changed"))
        case("reopened-after-hard-kill", lambda: capture_geometry(lib, nw, nh, "reopened-after-hard-kill"))
        case("restarted-pixels", lambda: static_capture(lib, guest, phase=0, geometry=(nw,nh)))
        case("restarted-boundary-diagnostic", lambda: boundary_probe(lib, guest, 0))
        (OUT / "guest-restarted.log").write_bytes(adb("logcat", "-d", "-s", "ExtrasProbe:I", "-v", "raw"))
        emu.stop()
        check(not failures, f"failed scenarios: {failures}")
        if MUTATE:
            check(set(REDS) == {"pixels-row", "pixels-channel", "pixels-solid", "pixels-alpha",
                                "pixels-gradient", "input", "lifecycle"}, f"missing mutant receipts: {REDS}")
            raise SystemExit("Deliberately failing CI after all seven wrong-result mutations were detected")
        check(sum(row["scenario"] != "guest-frame-stable" for row in SAMPLES) >= 8,
              "missing scenario receipts")
        log("ALL E2E CHECKS PASSED (stock emulator, legacy frame counter)")
    finally:
        if emu:
            if emu.proc.poll() is None:
                try:
                    (OUT / "guest-last.log").write_bytes(adb("logcat", "-d", "-s", "ExtrasProbe:I", "-v", "raw"))
                except sp.SubprocessError as exc:
                    log(f"diagnostic log unavailable: {exc}")
            emu.cleanup()


if __name__ == "__main__":
    main()
