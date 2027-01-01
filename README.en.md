# ModAVDExtras: the screen capture and input library for ModAVD

[简体中文](README.md) | **English**

<!-- README.md and README.en.md correspond section by section: if you change one, change the other in the same pull request. -->

- [What this is](#what-this-is)
- [Status](#status)
- [API](#api)
- [Compatibility shell external_renderer_ipc.dll](#compatibility-shell-external_renderer_ipcdll)
- [Build and test](#build-and-test)
- [License](#license)

## What this is

A C library that takes frames straight from a [ModAVD](https://github.com/ModAVD/ModAVD) instance and clicks, presses keys and types on the host side, without starting an adb program. It is meant for automation frameworks; MAA (from v6.23.0) and MaaFramework already use it. If you use MAA, set it up as in [Connect MAA to ModAVD](https://modavd.github.io/en/guide/maa).

- Frames come from the emulator's own shared memory. The ModAVD manager starts instances with the launch option `-share-vid`, and the emulator writes every frame into a shared memory region named after its console port.
  - The region is `SHM_videmulator<port>` on Windows and `/videmulator<port>` on Linux and macOS.
  - It holds a 24-byte header (width, height, fps, frame number, timestamp) followed by BGRA pixels.
- The library:
  - finds the instance's console port from an adb address;
  - turns shared memory on with the console command `screenrecord webrtc start` when it is off (ModAVD's new engine does not have this command and relies on the launch option);
  - copies out a frame and converts it to the format the caller asks for;
  - copies again if a new frame was being written during the copy;
  - tells the caller whether capture is usable right now.
- Clicks go through the emulator console's `event send` as standard multi-touch events (slot, tracking id, position, pressure) to the emulator's own virtual touch screen. Android sees fingers on the screen, as with a click in the emulator window; these are not events injected by an app, and nothing has to be installed in the guest. Up to 10 contacts.
- Keys and text go through the console too (API version 3):
  - Keys (`modavd_key`, Android KEYCODE): when the console has the command `event key` (`MODAVD_CAP_KEY`), this presses a key of the emulator's keyboard, BACK, HOME and APP_SWITCH included. ModAVD's new engine does not have this command; only the keys that type a character work there.
  - Text (`modavd_input_text`, UTF-8): when the console has the command `ime`, a text field has focus and ModAVD's host input method is active, the text is handed to the field as is, in any language; otherwise ASCII is typed on the keyboard. When neither is possible it returns `MODAVD_E_UNSUPPORTED` and types nothing. ModAVD's new engine does not have the `ime` command, so the library connects to the host input method in the instance directly (ModAVDHostIME 1.2.0 and later): it reaches that socket through ModAVD's own adb server, whose port it reads from `mas-avd.json` in the ModAVD folder the library is in, so use the copy in `extras\`. It checks who is at the other end before it sends anything, and `MODAVD_OK` means that the input method handed all of the text to the field.
- The library **never falls back to adb by itself** (it does not run `adb shell input`): on failure it returns an error code and the caller switches to another method by its own rules.
- Console problems come as two codes (API version 4): `MODAVD_E_NOT_FOUND` means the port cannot be connected to, so the emulator is not running; `MODAVD_E_NO_REPLY` means it connected but got no answer, so the emulator is stalled or crashing right now. Both used to be `MODAVD_E_NOT_FOUND`. The reason also goes to the `modavd_set_log()` log.
- It depends only on system libraries: `KERNEL32` and `WS2_32` on Windows, with the C runtime linked statically; `shm_open`, `mmap` and sockets on POSIX.

## Status

- Capture (API version 1), touch (API version 2, `MODAVD_CAP_TOUCH`), keys and text (API version 3, `MODAVD_CAP_KEY`, `MODAVD_CAP_TEXT`).
- The libraries for each platform are in the [releases](https://github.com/ModAVD/ModAVDExtras/releases):

| Platform | Files | State |
|---|---|---|
| Windows x64 | `modavd_extras.dll`, the compatibility shell `external_renderer_ipc.dll` | Included in the ModAVD package; MAA and MaaFramework use it directly |
| macOS arm64 | `libmodavd_extras.dylib` | Required for releases. Next requires a build with shared video. |
| Linux x64 | `libmodavd_extras.so` | Built and unit-tested in CI; end-to-end tested with the official Android Emulator |

## API

The full description is in [include/modavd_extras.h](include/modavd_extras.h). Roughly:

```c
#include "modavd_extras.h"

modavd_open_params p = { sizeof(p) };
p.adb_address = "127.0.0.1:20011";   /* or "emulator-20010"; adb port = console port + 1 */
p.client_name = "my-tool 1.0";
modavd_handle h;
if (modavd_open(&p, &h) == MODAVD_OK) {
    modavd_frame_info info = { sizeof(info) };
    modavd_capture(h, 0, MODAVD_FMT_BGR, 0, NULL, 0, &info);          /* ask for the size first */
    void* buf = malloc((size_t)info.stride * info.height);
    int rc = modavd_capture(h, 0, MODAVD_FMT_BGR, 0, buf, (size_t)info.stride * info.height, &info);
    /* rc: MODAVD_OK; MODAVD_E_NOT_READY means no frame yet (also right after the stream starts, before the
     *     first frame arrives; call again later); MODAVD_E_RESIZED means open again */
    free(buf);
    modavd_close(h);
}
```

- Every function returns `MODAVD_OK` (0) or a negative `MODAVD_E_*`.
- On Linux and macOS, `modavd_open` starts the stream through the console by default (`screenrecord webrtc start`), so the console must be reachable and authentication must pass. After the emulator exits, an old shared memory region may remain, and without starting the stream you would get the previous frame. If you know the mapping belongs to the current instance and the stream is already on, pass `MODAVD_OPEN_NO_START` to skip the console. ModAVD's new engine does not have this command, so pass the flag there.
- For Next on macOS or Linux, check `modavd_api_version() >= 5` before using `MODAVD_OPEN_NO_START | MODAVD_OPEN_WATCH`. Set `producer_path` to the absolute QEMU path in the trusted SDK. For input, set `console_token_path` to the absolute path of the private file in the isolated home (on macOS, `runtime/next/home/.emulator_console_auth_token`). Leave it null for capture only. Both paths are copied. Each read checks the writer. After exit the next read drops old pixels and returns `NOT_FOUND` until a replacement is ready, retrying at most four times per second. Each authentication checks the accepted socket and rereads the private file. A connection loss never replays an uncertain write.
- Callers restricted to the v4 fields can supply the address `modavd-next:/absolute/path/to/next.conf` and a console port. If the caller only passes `emulator-<port>`, its launcher can set `MODAVD_NEXT_PROFILE` to the absolute binding path for that child alone. Both forms use zero flags. The library verifies the port and instance, attaches to the existing stream and monitors its producer. Keep this variable out of the global environment.
- Use a private regular file owned by the current user with mode `0600`. Write six LF-terminated UTF-8 lines in order. Start with `modavd-next-v1`, followed by the decimal console port, instance index, instance directory identity as decimal `st_dev:st_ino`, canonical workspace path and canonical QEMU executable path. Both paths must be absolute. Use instance data from a verified Manager and export a fresh binding after recreating an instance. Keep console tokens out of the file.
- Structs begin with `size`, so fields can be added later without breaking old callers.
- `modavd_api_version()` goes up by one with every function or error code added, and functions are never removed. `modavd_capabilities()` tells what this instance can do.
- `modavd_frame_info` carries the frame number and timestamp: callers can skip duplicate frames and tell "the picture did not change" from "the emulator is stuck".

## Compatibility shell external_renderer_ipc.dll

For MAA before v6.23.0 and other tools that only know MuMu's screenshot interface. These tools load `shell\sdk\external_renderer_ipc.dll` from the MuMu install directory and look up four functions by name: `nemu_connect`, `nemu_disconnect`, `nemu_get_display_id` and `nemu_capture_display`.

- The same-named DLL built from this repository exports those four functions and uses the same capture code inside (linked statically, no dependency on `modavd_extras.dll`).
- It exports no input functions. Clicks use the tool's own way; MAA uses MaaTouch.
- The ModAVD package has it in `<ModAVD root>\mumu-shim\shell\sdk\`. In the tool, set the MuMu install path to `<ModAVD root>\mumu-shim` and enter the console port as the instance number.
- The instance number can also be ModAVD's own number (0-9). The shell works out the console port from `portBase` in the root's `mas-avd.json` (20000 if absent) as `portBase + 10 x number`.
- For MAA step by step, see [Older MAA: set it up as MuMu](https://modavd.github.io/en/guide/maa#mumu).

It works on Windows only.

## Build and test

**Windows** (Visual Studio 2022 or Build Tools, plus CMake and Ninja):

```powershell
pwsh -NoProfile -File .\build.ps1          # the output and SHA-256 are under out\
```

`-CMake` and `-Ninja` set the paths of those two programs. MSVC builds with `/Brepro`, so the same source and the same tools give byte-identical DLLs.

**Linux and macOS**:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
```

The unit tests need no emulator: they use a fake shared memory built in the same format, and test format conversion, error semantics and address parsing. On Windows the compatibility shell is tested too: it is loaded the way MaaCore loads it, the functions are looked up by name, and a frame is captured.

Measuring capture latency on a ModAVD instance is done by the maintainer on a local machine, and the result is written in the pull request.

PR CI checks the full suite under Linux ASan/UBSan, Linux TSan, and MSVC ASan. Linux ARM64 runs a byte-for-byte reference for vector conversions, tails and unaligned buffers. Instrumentation is confined to separate CI build directories. The suite also checks bounded frames, UTF-8 round trips, concurrent capture/touch/key users, producer replacement and handle lifetimes. `tests/fuzz/` holds fuzz targets (any frame header, text and console reply): three minutes each on every PR, forty every week. Native artifacts are compared with the latest stable release; on Linux a client built with its header opens a shared frame and checks its pixels against the candidate library.

`tests/emulator/` boots the official Android Emulator in CI and uses a small app of its own to check captures, touches, keys and text, and that everything still works after the emulator exits, restarts or changes resolution. Pull requests use a fixed emulator and system image; a weekly run uses the latest ones. Captures are compared pixel by pixel with what the app drew: only red and green in the gradient and around the corners may differ by 1, and while the picture is moving at most 2 frames per run may be a top and a bottom from different pictures, which are recorded and not counted as whole frames. The official emulator has no ModAVD frame sequence number, `event key` or host input method, and these tests run only on Linux, so none of that is covered. Ticking `mutation` on a manual CI run feeds in 11 wrong results and confirms that each one is caught.

## Independent releases

Contributors with Write access can release by pushing a new `vX.Y.Z` tag on a merged commit of the organization repository's `main`. No version-bump PR is needed. Make sure all user-visible changes have bilingual `changelog.d/` fragments. Bump minor for an addition (`feat`) or removal (`remove`), patch for fixes (`fix`) or changes (`change`) only, and major only at the maintainer's direction.

Replace `vX.Y.Z` with the new version and run from the intended `main` commit, with `origin` pointing to the organization repository:

```sh
git tag vX.Y.Z && git push origin vX.Y.Z
```

Do not create a draft Release in the web UI to make the tag. CI accepts only tags on `main` history, uses the existing tag, and generates the notes added since the previous tag and `SHA256SUMS.txt`.

`gh release create` first creates a draft while uploading assets. If an upload fails and leaves that draft behind, delete only the draft Release (keep the existing tag), then retry the workflow.

CMake uses a development version by default. Release CI passes the numeric tag as `MODAVD_EXTRAS_VERSION`. Windows, Linux and macOS must all pass. Retry a failed build from Release on `main` using the existing unpublished tag. To reproduce a version locally use `./build.ps1 -Version X.Y.Z` without the leading `v`.

## License

- The library is licensed under the GNU Lesser General Public License, version 3 or (at your option) any later version (LGPL-3.0-or-later).
  - [LICENSE](LICENSE) is the text of LGPL-3.0;
  - [COPYING](COPYING) is the text of the GPL-3.0 that it supplements.
- Programs that load the library are not bound by the LGPL; if you change the library itself, the changed library must be open-sourced under the LGPL.
- The library only takes code we wrote ourselves. Code from GPL or AGPL projects (such as MaaCore) does not go into this repository; see [CONTRIBUTING.en.md](CONTRIBUTING.en.md).
- The repository check scripts under `scripts/` have their own license; see [NOTICE](NOTICE).
