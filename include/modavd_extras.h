/*
 * ModAVDExtras: screen capture and touch input for ModAVD instances,
 * for automation frameworks that want to skip adb.
 *
 * Copyright 2026 qiyinxi
 * SPDX-License-Identifier: LGPL-3.0-or-later
 *
 * Conventions
 * - Every function returns MODAVD_OK (0) or a negative MODAVD_E_* code,
 *   unless its comment says otherwise.
 * - Strings are UTF-8. Structs start with a `size` field: set it to
 *   sizeof(the struct) so that later versions can append fields.
 * - The library never falls back to adb by itself. It tells the caller what
 *   went wrong; the caller decides whether to use another method.
 * - A handle may be used from several threads at once (capture on one,
 *   input on another), but must not be closed while another call on it runs.
 */
#ifndef MODAVD_EXTRAS_H
#define MODAVD_EXTRAS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(MODAVD_EXTRAS_STATIC)
#define MODAVD_API
#elif defined(_WIN32)
#if defined(MODAVD_EXTRAS_BUILD)
#define MODAVD_API __declspec(dllexport)
#else
#define MODAVD_API __declspec(dllimport)
#endif
#else
#define MODAVD_API __attribute__((visibility("default")))
#endif

/* Bumped whenever a function or field is added, or a declared one starts to work.
 * Nothing is ever removed.
 * 1: capture. 2: touch (modavd_touch_*). 3: keys and text (modavd_key, modavd_input_text).
 * 4: MODAVD_E_NO_REPLY, which was part of MODAVD_E_NOT_FOUND before.
 * 5: monitored Next shared memory and isolated console authentication. */
#define MODAVD_API_VERSION 5

typedef struct modavd_instance* modavd_handle;

enum {
    MODAVD_OK = 0,
    MODAVD_E_INVALID = -1,     /* bad argument */
    MODAVD_E_NOT_FOUND = -2,   /* cannot connect to that console port: no emulator listens there */
    MODAVD_E_NOT_READY = -3,   /* frame sharing is off, no frame was composed yet, or (capture) new frames
                                  kept arriving during the copy: try again */
    MODAVD_E_RESIZED = -4,     /* the shared frame no longer fits the mapping: close and reopen */
    MODAVD_E_BUFFER = -5,      /* buffer too small; the frame info says how big it must be */
    MODAVD_E_IO = -6,          /* an OS call failed */
    MODAVD_E_UNSUPPORTED = -7, /* not in this version, on this platform or for this display */
    MODAVD_E_NO_REPLY = -8,    /* API version 4: connected to the console port, but no answer came in time or the
                                  connection was closed: the emulator is stalled, or crashing right now */
};

/* modavd_capabilities() */
enum {
    MODAVD_CAP_SCREENCAP = 1u << 0,
    MODAVD_CAP_TOUCH = 1u << 1, /* API version 2 */
    MODAVD_CAP_KEY = 1u << 2,   /* API version 3: this emulator takes every key of modavd_key() */
    MODAVD_CAP_TEXT = 1u << 3,  /* API version 3 */
};

/* Pixel formats for modavd_capture(). Rows are packed: stride = width * bytes per pixel. */
enum {
    MODAVD_FMT_BGRA = 1, /* what the emulator shares, copied as is */
    MODAVD_FMT_BGR = 2,  /* OpenCV's default */
    MODAVD_FMT_RGBA = 3,
};

/* modavd_open_params.flags */
enum {
    /* Only open the shared mapping, without contacting the console. The caller
     * must ensure it belongs to the current emulator and sharing is active. */
    MODAVD_OPEN_NO_START = 1u << 0,
    /* macOS and Linux Next. Combine with NO_START. Track the writer of
     * /videmulator<port> and reattach after a restart. Requires API v5. */
    MODAVD_OPEN_WATCH = 1u << 1,
};

/* modavd_capture() flags */
enum {
    MODAVD_CAPTURE_BOTTOM_UP = 1u << 0, /* first row of the buffer = bottom row of the screen */
};

/* modavd_set_log() levels */
enum {
    MODAVD_LOG_ERROR = 1,
    MODAVD_LOG_WARN = 2,
    MODAVD_LOG_INFO = 3,
    MODAVD_LOG_DEBUG = 4,
};

typedef struct modavd_open_params {
    uint32_t size;           /* sizeof(modavd_open_params) */
    const char* adb_address; /* "emulator-20010" or "127.0.0.1:20011"; may be NULL if console_port is set */
    int console_port;        /* the emulator console port; 0 = derive it from adb_address */
    const char* client_name; /* e.g. "MaaCore v6.21.2", only for logs; may be NULL */
    uint32_t flags;          /* MODAVD_OPEN_* */
    int timeout_ms;          /* how long to wait for frame sharing after starting it; 0 = 2000 */
    /* v5, used only with WATCH. Both names are copied during open. Supply
     * absolute paths from the trusted installation. NULL token = capture only.
     * The token is read afresh for each connection, never taken from HOME. */
    const char* producer_path;      /* executable holding the writable frame */
    const char* console_token_path; /* private .emulator_console_auth_token */
} modavd_open_params;

typedef struct modavd_frame_info {
    uint32_t size;         /* sizeof(modavd_frame_info), set by the caller */
    int32_t width;
    int32_t height;
    int32_t stride;        /* bytes per row in the caller's buffer */
    uint32_t format;       /* MODAVD_FMT_* */
    uint32_t frame_number; /* increments when the emulator writes a new frame */
    uint64_t timestamp_us; /* when the emulator wrote it, emulator clock */
} modavd_frame_info;

/* ---- version and errors ---- */

/* Returns MODAVD_API_VERSION of the loaded library. */
MODAVD_API uint32_t modavd_api_version(void);
/* Returns the library version, e.g. "0.1.0". */
MODAVD_API const char* modavd_version_string(void);
/* Returns a short English description of a MODAVD_* code. Never NULL. */
MODAVD_API const char* modavd_strerror(int err);

/* Log sink for the whole library; NULL turns logging off (the default).
 * The callback may be called from any thread; msg has no trailing newline.
 * It must return promptly and must not wait for a thread that is calling this
 * library. It must not call this library: it may run while a handle is locked. */
typedef void (*modavd_log_fn)(int level, const char* msg, void* user);
MODAVD_API void modavd_set_log(modavd_log_fn fn, void* user);

/* ---- instances ---- */

/* Console port for an adb address: "emulator-<port>" is the console port;
 * "<host>:<port>" is the adb port, which the emulator always puts at console + 1.
 * Returns the port (> 0) or MODAVD_E_INVALID. */
MODAVD_API int modavd_parse_console_port(const char* adb_address);

/* Connects to an instance. On success *out is a handle for modavd_close().
 * On POSIX, unless NO_START is set, confirms sharing through the console before
 * opening the mapping: named regions can survive an emulator restart. Console
 * auth/command failures return MODAVD_E_IO, even if an old mapping exists.
 * The first frame may not have arrived yet; capture then returns NOT_READY.
 * With WATCH, each read checks the producer. While it is absent, capture
 * returns NOT_FOUND. A later read maps the new producer's frame automatically.
 * POSIX callers limited to v4 fields can request NO_START | WATCH by
 * supplying adb_address "modavd-next:/absolute/path/to/next.conf", a positive
 * console_port and zero flags. For clients which only pass the serial, the
 * launcher can set MODAVD_NEXT_PROFILE for that child alone. This path only
 * accepts emulator-<port> matching the private binding and zero flags.
 * See the README for the private binding format.
 * On Windows the handle holds the mapping only while the emulator listening on
 * the console port runs: when it exits the mapping is released, so the next
 * emulator on the port can share frames at its own size (ModAVD/ModAVD#210).
 * MODAVD_E_NOT_FOUND: frame sharing is off and nothing listens on the console
 *                     port; on Windows also a region with no emulator on the
 *                     port (left over, held by another program; unless
 *                     MODAVD_OPEN_NO_START is set).
 * MODAVD_E_NO_REPLY: the console port took the connection, but the greeting or
 *                     the answer to auth did not come.
 * MODAVD_E_NOT_READY: the console answered (or MODAVD_OPEN_NO_START is set) but
 *                     frame sharing did not come up in time. */
MODAVD_API int modavd_open(const modavd_open_params* params, modavd_handle* out);
MODAVD_API void modavd_close(modavd_handle h);

MODAVD_API uint32_t modavd_capabilities(modavd_handle h); /* MODAVD_CAP_*; 0 for a NULL handle */
MODAVD_API int modavd_console_port(modavd_handle h);      /* > 0, or MODAVD_E_INVALID */

/* ---- screen capture ---- */

/* Copies the latest frame of `display` (only 0 for now) into buf.
 * With buf == NULL or buf_size == 0 it only fills info (a size probe).
 * MODAVD_E_NOT_READY: no frame yet, or the emulator published a new frame
 *                     during each of the copies, so buf may mix two frames;
 *                     call again. MODAVD_E_RESIZED: reopen the handle.
 * MODAVD_E_NOT_FOUND (Windows): the emulator exited and no new one shares
 *                     frames on the port yet; call again later, the handle
 *                     maps the next emulator's region by itself.
 * MODAVD_E_BUFFER: buf_size < info->stride * info->height. */
MODAVD_API int modavd_capture(modavd_handle h, int display, uint32_t format, uint32_t flags, void* buf,
                              size_t buf_size, modavd_frame_info* info);

/* ---- touch (API version 2, MODAVD_CAP_TOUCH) ---- */

/* Touches on the emulator's own touch screen, sent through its console: Android
 * sees them as a finger on the screen, not as injected events. Needs nothing in
 * the guest. The console session opens on the first call and reopens once if it
 * broke (the emulator restarted).
 *
 * Coordinates are display pixels of the shared frame (clamped to it); contact is
 * 0-based, at most 10 at once; pressure 0 = the default (what a mouse click on
 * the emulator window uses). Only display 0.
 * - touch_down on a contact that is already down moves it.
 * - touch_move on a contact that is not down: MODAVD_E_INVALID.
 * - touch_up on a contact that is not down sends nothing and returns MODAVD_OK.
 * MODAVD_E_NOT_READY: no frame was published yet, so the display size is unknown.
 * MODAVD_E_NOT_FOUND: cannot connect to the console: the emulator is not running.
 * MODAVD_E_NO_REPLY: connected, but the console did not answer, also after
 * reconnecting once; the touch may or may not have arrived. MODAVD_E_IO: auth
 * failed or the console refused the command. Keys and text return the same. */
MODAVD_API int modavd_touch_down(modavd_handle h, int display, int contact, int x, int y, int pressure);
MODAVD_API int modavd_touch_move(modavd_handle h, int display, int contact, int x, int y, int pressure);
MODAVD_API int modavd_touch_up(modavd_handle h, int display, int contact);
/* Lifts every contact this handle pressed. modavd_close() does the same. */
MODAVD_API int modavd_touch_release_all(modavd_handle h);

/* ---- keys and text (API version 3) ---- */

/* Presses (down = 1) or releases (down = 0) a key of the emulator's keyboard,
 * given as an Android key code (KEYCODE_*): Android sees a hardware key, not an
 * injected event. Only display 0.
 *
 * With MODAVD_CAP_KEY (ModAVD emulators newer than 0.40) every key of that
 * keyboard works: letters, digits, punctuation, ENTER, TAB, SPACE, DEL, the
 * arrows, SHIFT / CTRL / ALT, and BACK, HOME, APP_SWITCH, MENU, SEARCH, POWER,
 * the volume and media keys. ESCAPE is its Esc key, which Android reads as BACK.
 * Without it, and for keys the keyboard lacks, only these work, and the press
 * sends both press and release:
 * - keys that type a character (letters, digits, ENTER, TAB, SPACE, punctuation);
 * - the editing keys (DEL, FORWARD_DEL, the arrows, MOVE_HOME, MOVE_END) while
 *   a text field has the focus and ModAVD's host input method is the current one.
 * MODAVD_E_UNSUPPORTED: this emulator cannot send that key now; use another way. */
MODAVD_API int modavd_key(modavd_handle h, int display, int android_keycode, int down);

/* Types UTF-8 text into what has the focus. '\n' is ENTER; other control
 * characters except '\t' are MODAVD_E_INVALID.
 * - While a text field has the focus and ModAVD's host input method
 *   (org.modavd.ime, installed by ModAVD) is the current one, the text goes
 *   to the field as it is, in any language. On ModAVD's new engine this needs
 *   version 1.2.0 of it and the copy of this library in ModAVD's own folder;
 *   MODAVD_OK then means that the field was given all of the text.
 * - Otherwise printable ASCII is typed on the emulator's keyboard (a US layout),
 *   paced one character at a time to reduce guest queue overflow, about 8-16 ms
 *   per character (Windows' timer granularity is about 15.6 ms, so 100
 *   characters may take around 1.6 s). Other input on the same handle waits
 *   until this call finishes. The console can acknowledge acceptance without
 *   confirming delivery: MODAVD_OK does not guarantee every character reached
 *   a stalled or overloaded guest.
 * MODAVD_E_UNSUPPORTED: text beyond ASCII and no such text field; nothing was typed.
 * MODAVD_E_IO, MODAVD_E_NO_REPLY: a part may have arrived; do not send it again blindly. */
MODAVD_API int modavd_input_text(modavd_handle h, const char* utf8);

#ifdef __cplusplus
}
#endif

#endif /* MODAVD_EXTRAS_H */
