/*
 * Internal interfaces shared by the library, the MuMu-shaped shim and the tests.
 *
 * Copyright 2026 qiyinxi
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */
#ifndef MX_INTERNAL_H
#define MX_INTERNAL_H

#include <stddef.h>
#include <stdint.h>

#include "modavd_extras.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Layout of the emulator's shared frame (AOSP VideoFrameSharer.h, VideoInfo):
 * this header, then width * height BGRA pixels, rows top-down, written in
 * place without a lock.
 *
 * Two ways the emulator publishes frames (ModAVD#431):
 * - Old emulators: frame_number is a plain counter, raised by one after the
 *   pixels and ts_us are written. An odd number means nothing. A copy that
 *   starts while the next frame is being written and ends before it is
 *   published sees the same number before and after, so a torn frame can
 *   pass; there is no way to tell from here.
 * - Emulators that set MX_FPS_SEQLOCK in fps: frame_number is a sequence
 *   number. It goes up by one (odd: being written) before the pixels are
 *   written and by one again (even: complete) after the pixels and ts_us.
 *   It moves by two per frame and may wrap. */
typedef struct mx_video_info {
    uint32_t width;
    uint32_t height;
    uint32_t fps; /* frames per second; the top bit is MX_FPS_SEQLOCK, not part of it */
    uint32_t frame_number;
    uint64_t ts_us;
} mx_video_info;

#define MX_FPS_SEQLOCK 0x80000000u /* fps bit: frame_number is a sequence number, see above */
#define MX_FPS_MASK 0x7FFFFFFFu    /* the frames per second in fps */

#define MX_HEADER_SIZE 24
#define MX_MAX_COPY_ATTEMPTS 3
#define MX_DEFAULT_TIMEOUT_MS 2000
/* Sequence mode: how long one mx_copy_frame() waits in all for an odd
 * sequence number (a frame being written) to turn even. Writing a frame takes
 * a few milliseconds; a number that stays odd this long belongs to an
 * emulator that stopped mid-frame (paused, crashed), and the copy fails. */
#define MX_SEQ_WAIT_MS 50

/* mx_copy_frame() when no copy is known to be whole: the emulator published
 * a new frame during every one of the MX_MAX_COPY_ATTEMPTS copies, or (in
 * sequence mode) a frame stayed half-written past MX_SEQ_WAIT_MS. The buffer
 * may mix two frames. Internal only (positive, never a MODAVD_* code):
 * modavd_capture() reports MODAVD_E_NOT_READY; the MuMu-shaped shim tries a
 * few more times and then fails the capture, never handing such a buffer over. */
#define MX_TORN 1

/* mx_copy_frame() flag, internal only (modavd_capture() clears it): copy the
 * frame even if the emulator has not published one yet (timestamp 0). The
 * region then holds the size and a black frame. The MuMu-shaped shim uses
 * it, as the DLL it replaces did: a failed capture makes MaaCore give up on
 * this path or rerun its screencap speed test. */
#define MX_CAPTURE_UNPUBLISHED (1u << 31)

/* ---- log.c ---- */
void mx_log(int level, const char* fmt, ...)
#if defined(__GNUC__)
    __attribute__((format(printf, 2, 3)))
#endif
    ;

/* ---- shm.c ---- */
typedef struct mx_shm {
    void* handle; /* Windows: HANDLE of the mapping; POSIX: unused */
    const uint8_t* view;
    size_t size;
} mx_shm;

/* Platform name of the shared frame of a console port:
 * "SHM_videmulator<port>" on Windows, "/videmulator<port>" elsewhere. */
void mx_shm_name(int port, char* buf, size_t cap);
/* MODAVD_OK, MODAVD_E_NOT_READY (no such region) or MODAVD_E_IO. */
int mx_shm_open(int port, mx_shm* out);
void mx_shm_close(mx_shm* shm);

struct mx_watch;
#ifndef _WIN32
#define MX_NEXT_PROFILE "modavd-next:"
int mx_shm_open_next(int port, mx_shm* out);
int mx_watch_create(modavd_handle h, const modavd_open_params* params, const char* binding);
void mx_watch_destroy(struct mx_watch* w);
int mx_watch_lock(struct mx_watch* w);
void mx_watch_unlock(struct mx_watch* w);
int mx_watch_auth(struct mx_watch* w, int sock, char* token, size_t cap);
int mx_watch_input(struct mx_watch* w);
int mx_watch_epoch(struct mx_watch* w, uint64_t* epoch);
#endif

/* ---- console.c ---- */
/* Sends one command to the emulator console on 127.0.0.1:port, after the
 * auth command when ~/.emulator_console_auth_token is not empty.
 * MODAVD_OK: the console answered OK. MODAVD_E_NOT_FOUND: could not connect.
 * MODAVD_E_NO_REPLY: connected, but no greeting or no answer to auth, so the
 * command was not sent. MODAVD_E_IO: auth failed, or the command answered KO or
 * not in time (it may still take effect). */
int mx_console_command(int port, const char* command, int timeout_ms);

/* A console session kept open across commands. sock is the platform socket,
 * -1 (INVALID_SOCKET) when closed. */
typedef struct mx_console {
    intptr_t sock;
    int port; /* for the log */
} mx_console;

/* Connects and authenticates. MODAVD_OK, MODAVD_E_NOT_FOUND (could not
 * connect), MODAVD_E_NO_REPLY (connected, but no answer) or MODAVD_E_IO (auth
 * failed). timeout_ms bounds each reply. */
int mx_console_open(int port, int timeout_ms, mx_console* c, struct mx_watch* watch);
/* MODAVD_OK, MODAVD_E_IO (the console answered KO) or MODAVD_E_NO_REPLY
 * (the session broke; it is closed and may be opened again). */
int mx_console_send(mx_console* c, const char* command);
/* mx_console_send() that also copies what the console answered (the lines up
 * to and including OK / KO, truncated to cap) into reply. */
int mx_console_query(mx_console* c, const char* command, char* reply, size_t cap);
/* Says quit and closes; nothing happens when already closed. */
void mx_console_close(mx_console* c);

/* The longest command line a session sends, without the line end. */
#define MX_CONSOLE_LINE_MAX 768

/* ---- input.c ---- */
#define MX_MAX_CONTACTS 10
#define MX_ABS_MAX 32767        /* the virtio touch screen's axis range (INPUT_EVENT_ABS_MAX) */
#define MX_TOUCH_PRESSURE 0x400 /* what "event mouse" presses with (MTS_PRESSURE_RANGE_MAX) */
#define MX_TOUCH_SIZE 0x500     /* ABS_MT_TOUCH_MAJOR / MINOR of "event mouse" */

enum { MX_TOUCH_DOWN = 0, MX_TOUCH_MOVE = 1, MX_TOUCH_UP = 2 };

/* A display pixel coordinate (0 .. size-1, clamped) on the touch screen's
 * 0 .. MX_ABS_MAX axis, scaled as the emulator scales "event mouse". */
int mx_touch_axis(int v, int size);
/* Writes the console command for one touch action on contact (slot) with
 * axis coordinates ax, ay. Returns the length, or -1 if it does not fit. */
int mx_touch_command(char* buf, size_t cap, int action, int contact, int ax, int ay, int pressure);

/* ---- input.c: keys and text ---- */
/* The isolated CI measurement library can compile the same input path with
 * explicit test parameters. Shipping targets never define this switch. */
#ifdef MX_KEYBOARD_MEASUREMENT
#define MX_KEYBOARD_CHUNK MX_MEASURE_KEYBOARD_CHUNK
#define MX_KEYBOARD_GAP_MS MX_MEASURE_KEYBOARD_GAP_MS
#else
#define MX_KEYBOARD_CHUNK 1  /* characters per "event text" */
/* An ordinary character is four input events in the guest (press and release,
 * a SYN_REPORT after each), one typed with Shift is eight. Seen in CI on the
 * official emulator with these values: two recorded losses, each one piece of
 * exactly 64 events. One of them has times: the guest kernel received the keys
 * around the loss on schedule, and the app got them late.
 * Inferred, not proven: the guest's reader fell behind, and a full 64-event
 * buffer between the kernel and that reader was thrown away. At 8 ms per
 * character that is about 128 ms without reading, less with Shift, so a longer
 * stall can still lose keys. The delay is not a delivery ACK. */
#define MX_KEYBOARD_GAP_MS 8
#endif
#define MX_COMMIT_CHUNK 480  /* bytes of text per "ime commit" */

/* The Linux input code (KEY_*) of an Android key code (KEYCODE_*), 0 if the
 * emulator's keyboard has no such key. */
int mx_key_linux_code(int android_keycode);
/* The character an Android key code types unshifted ('a', '1', '\n', ...), 0 if none. */
int mx_key_char(int android_keycode);
/* 1 when the keyboard can type all of text: printable ASCII, '\n' and '\t'. */
int mx_text_is_keyboard(const char* utf8);
/* Writes "event text ..." for the next characters of *text (at most
 * MX_KEYBOARD_CHUNK) and advances *text. Returns the length, 0 at the end of
 * the text, -1 if it does not fit. */
int mx_text_keyboard_command(char* buf, size_t cap, const char** text);
/* Writes "ime commit ..." for the next bytes of *text, up to a line end or
 * MX_COMMIT_CHUNK bytes (whole UTF-8 sequences), and advances *text; a line
 * end is taken with it and *newline set to 1. Returns the length (0 when only
 * a line end was taken, or at the end of the text), -1 if it does not fit. */
int mx_text_commit_command(char* buf, size_t cap, const char** text, int* newline);

/* How many bytes of text to take at once: up to a line end, at most max, and
 * whole UTF-8 sequences. 0 only in front of a line end or at the end. */
size_t mx_text_piece(const char* text, size_t max);

struct mx_input; /* lock, console session and pressed contacts of one handle */
/* MODAVD_CAP_KEY when the console has "event key", else 0. Asks the console once per session. */
uint32_t mx_input_capabilities(struct mx_input* in);
struct mx_input* mx_input_create(int console_port);
void mx_input_watch(struct mx_input* in, struct mx_watch* watch);
/* Lifts the contacts still down, closes the session and frees. */
void mx_input_destroy(struct mx_input* in);

/* ---- ime.c ---- */
#define MX_ADB_PORT_DEFAULT 20050 /* ModAVD's adb server when mas-avd.json names no other */
/* The port of ModAVD's adb server in the text of a mas-avd.json. */
int mx_adb_port_of(const char* metadata);
/* The same for the ModAVD folder this library is in, 0 when it is in none. */
int mx_ime_adb_port(void);
/* Types into the focused text field of an instance of the new engine through
 * ModAVD's host input method. wait_focus: give a tap just before a moment to
 * move the focus. MODAVD_OK: the field has all of it. MODAVD_E_UNSUPPORTED: no
 * way there or no text field, nothing was typed. MODAVD_E_IO, MODAVD_E_NO_REPLY:
 * a part may be missing, so do not type it again. */
int mx_ime_type(int adb_port, int console_port, const char* utf8, int wait_focus);
/* Tests only: when not 0, what mx_ime_adb_port() returns. */
extern int mx_test_ime_adb_port;
/* How long mx_ime_type() may take in all before it sends the text. The input
 * method gives a handshake 5 s; tests lower it. */
extern int mx_ime_ready_ms;

/* ---- core.c ---- */
struct modavd_instance {
    int console_port;
    int simd; /* mx_cpu_simd() at open */
    mx_shm shm;
    struct mx_input* input;
#ifdef _WIN32
    /* The emulator owns the name of the shared frame, but a mapping stays
     * alive while anyone holds it. If this handle kept the old mapping after
     * the emulator exited, the next emulator on the same port would get the
     * old, possibly smaller region back and could not share frames (ModAVD#210).
     * So the handle watches the emulator process (the one listening on the
     * console port) and drops the mapping when it exits; the next capture maps
     * the new emulator's region. shm_lock (an SRWLOCK) guards shm: shared
     * while copying, exclusive while mapping or unmapping. */
    void* shm_lock;
    void* emu_process; /* HANDLE of the watched emulator, NULL when none */
    void* emu_wait;    /* its RegisterWaitForSingleObject wait, NULL when none */
    uint64_t reattach_ms; /* GetTickCount64() of the last attempt to map again */
#else
    struct mx_watch* watch;
#endif
};

/* Copies one frame of the handle, as mx_copy_frame() does on its mapping.
 * Windows: when the emulator exited the mapping is gone; this maps the region
 * of the emulator now on the port (at most once a second) and otherwise
 * returns MODAVD_E_NOT_FOUND. */
int mx_capture_frame(struct modavd_instance* h, uint32_t format, uint32_t flags, void* buf, size_t buf_size,
                     modavd_frame_info* info);

/* Copies the header of the handle's region and returns the region's size, or
 * zeroes *out and returns 0 when nothing is mapped (Windows: the emulator
 * exited). Outside core.c read the header only through this: on Windows the
 * mapping can go away while another thread uses the handle. */
size_t mx_read_header(struct modavd_instance* h, mx_video_info* out);

#ifdef MX_HEADER_READ_TEST_HOOK
/* Only test_input on Windows defines this. Stop just before reading the
 * mapping so the test can check lock order and simulate unmapping. */
extern void (*mx_test_before_header_lock)(void);
#endif

/* Windows: process id of the program listening on 127.0.0.1:port (or any
 * address) over TCP, 0 when none. */
unsigned long mx_console_owner_pid(int port);

/* 1 when this CPU runs the vector row conversion (SSSE3 on x86, NEON on
 * ARM64), else 0. */
int mx_cpu_simd(void);

/* Converts one row of width BGRA pixels into format (MODAVD_FMT_*), writing
 * exactly width * bytes-per-pixel bytes. src and dst need no alignment.
 * simd: the value of mx_cpu_simd(), or 0 for the portable code only. */
void mx_convert_row(const uint8_t* src, uint8_t* dst, uint32_t width, uint32_t format, int simd);

/* Copies one frame; the work behind modavd_capture(). MODAVD_OK, a MODAVD_E_*
 * code, or MX_TORN. */
int mx_copy_frame(const mx_shm* shm, uint32_t format, uint32_t flags, int simd, void* buf, size_t buf_size,
                  modavd_frame_info* info);

/* Tests only: when set, mx_copy_frame() calls it after each copy, before it
 * reads the frame number again, so a test can publish a frame mid-copy. NULL
 * everywhere else. */
extern void (*mx_test_after_copy)(void* user);
extern void* mx_test_after_copy_user;
/* Tests only: the wait limit for an odd sequence number, MX_SEQ_WAIT_MS
 * unless a test lowers it so a stuck writer does not keep it waiting. */
extern int mx_test_seq_wait_ms;

/* Memory ordering for the sequence protocol on the shared frame (the header
 * is volatile, the pixels are not). mx_acquire_fence(): loads before it are
 * done before any load or store after it. mx_release_fence(): loads and
 * stores before it are done before any store after it (for the writer in the
 * tests). x86 keeps loads in order and stores in order, so only the compiler
 * must not move accesses across; ARM64 needs a real barrier. */
#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
#if defined(_M_ARM64) || defined(_M_ARM64EC)
#define mx_acquire_fence() __dmb(_ARM64_BARRIER_ISHLD)
#define mx_release_fence() __dmb(_ARM64_BARRIER_ISH)
#else
#define mx_acquire_fence() _ReadWriteBarrier()
#define mx_release_fence() _ReadWriteBarrier()
#endif
#elif defined(__GNUC__) || defined(__clang__)
#define mx_acquire_fence() __atomic_thread_fence(__ATOMIC_ACQUIRE)
#define mx_release_fence() __atomic_thread_fence(__ATOMIC_RELEASE)
#else
#error "no memory barrier for this compiler"
#endif

#ifdef __cplusplus
}
#endif

#endif /* MX_INTERNAL_H */
