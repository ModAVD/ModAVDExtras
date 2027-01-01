/*
 * Copyright 2026 qiyinxi
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */
#include <ctype.h>
#include <stdlib.h>
#include <string.h>

#include "mx_internal.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
static void sleep_ms(int ms) { Sleep((DWORD)ms); }
static void yield_cpu(void) { SwitchToThread(); }
static uint64_t now_us(void)
{
    LARGE_INTEGER t, f;
    QueryPerformanceCounter(&t);
    QueryPerformanceFrequency(&f);
    return (uint64_t)(t.QuadPart / f.QuadPart) * 1000000u + (uint64_t)(t.QuadPart % f.QuadPart) * 1000000u /
                                                                (uint64_t)f.QuadPart;
}
#else
#include <sched.h>
#include <time.h>
static void sleep_ms(int ms)
{
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}
static void yield_cpu(void) { sched_yield(); }
static uint64_t now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}
#endif

#if defined(__x86_64__) || defined(__i386__) || defined(_M_X64) || defined(_M_IX86)
#define MX_X86 1
#include <tmmintrin.h>
#if defined(_MSC_VER)
#include <intrin.h>
#else
#include <cpuid.h>
#endif
#elif defined(__aarch64__) || defined(_M_ARM64)
#define MX_NEON 1
#include <arm_neon.h>
#endif

#ifndef MODAVD_EXTRAS_VERSION
#define MODAVD_EXTRAS_VERSION "0.0.0"
#endif

#ifdef _WIN32
/* Thread pool callback: the watched emulator exited. Drops the mapping so the
 * next emulator on this port can create its region at its own size. */
static void CALLBACK emulator_exited(PVOID ctx, BOOLEAN timed_out)
{
    (void)timed_out;
    struct modavd_instance* h = (struct modavd_instance*)ctx;
    AcquireSRWLockExclusive((PSRWLOCK)&h->shm_lock);
    int mapped = h->shm.view != NULL;
    mx_shm_close(&h->shm);
    ReleaseSRWLockExclusive((PSRWLOCK)&h->shm_lock);
    if (mapped) {
        mx_log(MODAVD_LOG_INFO, "port=%d: the emulator exited, released its shared memory", h->console_port);
    }
}

static int watch_emulator(struct modavd_instance* h, unsigned long pid)
{
    HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, (DWORD)pid);
    if (!process) {
        return MODAVD_E_IO;
    }
    HANDLE wait = NULL;
    if (!RegisterWaitForSingleObject(&wait, process, emulator_exited, h, INFINITE, WT_EXECUTEONLYONCE)) {
        CloseHandle(process);
        return MODAVD_E_IO;
    }
    h->emu_process = process;
    h->emu_wait = wait;
    return MODAVD_OK;
}

/* Waits for a running callback to return. Not with shm_lock held while the
 * callback may still want it. */
static void unwatch_emulator(struct modavd_instance* h)
{
    if (h->emu_wait) {
        UnregisterWaitEx((HANDLE)h->emu_wait, INVALID_HANDLE_VALUE);
        h->emu_wait = NULL;
    }
    if (h->emu_process) {
        CloseHandle((HANDLE)h->emu_process);
        h->emu_process = NULL;
    }
}

/* With shm_lock held exclusively and no mapping: maps the region of the
 * emulator now on the port, at most once a second. */
static void reattach(struct modavd_instance* h)
{
    ULONGLONG now = GetTickCount64();
    if (h->reattach_ms && now - h->reattach_ms < 1000) {
        return;
    }
    h->reattach_ms = now;
    /* The old wait has fired (that is what dropped the mapping) and its
     * callback has given the lock back, so waiting for it to return cannot
     * deadlock. It has to be waited for: modavd_close() no longer knows of it,
     * and a caller may free the library right after closing. */
    unwatch_emulator(h);
    unsigned long pid = mx_console_owner_pid(h->console_port);
    if (!pid) {
        return;
    }
    mx_shm shm = { 0 };
    if (mx_shm_open(h->console_port, &shm) != MODAVD_OK) {
        return;
    }
    if (watch_emulator(h, pid) != MODAVD_OK) {
        mx_log(MODAVD_LOG_WARN, "port=%d: cannot watch emulator process %lu", h->console_port, pid);
    }
    h->shm = shm;
    const volatile mx_video_info* vi = (const volatile mx_video_info*)shm.view;
    mx_log(MODAVD_LOG_INFO, "port=%d: mapped the shared memory of the new emulator, %ux%u size=%zu", h->console_port,
           vi->width, vi->height, shm.size);
}
#endif

uint32_t modavd_api_version(void) { return MODAVD_API_VERSION; }

const char* modavd_version_string(void) { return MODAVD_EXTRAS_VERSION; }

const char* modavd_strerror(int err)
{
    switch (err) {
    case MODAVD_OK: return "ok";
    case MODAVD_E_INVALID: return "invalid argument";
    case MODAVD_E_NOT_FOUND: return "no emulator console on that port";
    case MODAVD_E_NOT_READY: return "frame sharing is not ready";
    case MODAVD_E_RESIZED: return "the shared frame changed size, reopen";
    case MODAVD_E_BUFFER: return "buffer too small";
    case MODAVD_E_IO: return "system call failed";
    case MODAVD_E_UNSUPPORTED: return "not supported";
    case MODAVD_E_NO_REPLY: return "connected to the emulator console, but it did not answer";
    default: return "unknown error";
    }
}

/* Parses a decimal port 1..65535 that makes up all of s. */
static int parse_port(const char* s)
{
    if (!s || !*s) {
        return MODAVD_E_INVALID;
    }
    long v = 0;
    for (const char* p = s; *p; ++p) {
        if (!isdigit((unsigned char)*p) || v > 65535) {
            return MODAVD_E_INVALID;
        }
        v = v * 10 + (*p - '0');
    }
    return (v >= 1 && v <= 65535) ? (int)v : MODAVD_E_INVALID;
}

int modavd_parse_console_port(const char* adb_address)
{
    if (!adb_address) {
        return MODAVD_E_INVALID;
    }
    static const char kSerial[] = "emulator-";
    if (strncmp(adb_address, kSerial, sizeof(kSerial) - 1) == 0) {
        return parse_port(adb_address + sizeof(kSerial) - 1);
    }
    const char* colon = strrchr(adb_address, ':');
    if (!colon || colon == adb_address) {
        return MODAVD_E_INVALID;
    }
    int adb_port = parse_port(colon + 1);
    return adb_port > 1 ? adb_port - 1 : MODAVD_E_INVALID;
}

int modavd_open(const modavd_open_params* params, modavd_handle* out)
{
    if (!params || params->size < offsetof(modavd_open_params, producer_path) || !out) {
        return MODAVD_E_INVALID;
    }
    *out = NULL;
    int watched = (params->flags & MODAVD_OPEN_WATCH) != 0;
#ifdef _WIN32
    if (watched) {
#else
    /* A v4 caller has no producer path. MaaFramework can pass a profile
     * address. MaaCore passes its actual ADB serial, so the launcher must
     * supply the binding to this process explicitly. Neither path guesses
     * from a caller name, a port or the presence of a local file. */
    modavd_open_params profile = { 0 };
    const char* binding = NULL;
    if (params->adb_address && !strncmp(params->adb_address, MX_NEXT_PROFILE, sizeof(MX_NEXT_PROFILE) - 1)) {
        if (params->flags || params->console_port <= 0) {
            return MODAVD_E_INVALID;
        }
        binding = params->adb_address + sizeof(MX_NEXT_PROFILE) - 1;
    }
    else if (!params->flags && (binding = getenv("MODAVD_NEXT_PROFILE")) != NULL) {
        static const char prefix[] = "emulator-";
        if (!params->adb_address || strncmp(params->adb_address, prefix, sizeof(prefix) - 1)) {
            return MODAVD_E_INVALID;
        }
        const char* serial = params->adb_address + sizeof(prefix) - 1;
        int port = parse_port(serial);
        if (port <= 0 || *serial == '0' || (params->console_port && params->console_port != port)) {
            return MODAVD_E_INVALID;
        }
    }
    else if (watched && (!(params->flags & MODAVD_OPEN_NO_START) || params->size < sizeof(*params) ||
                         !params->producer_path || params->producer_path[0] != '/' ||
                         (params->console_token_path && params->console_token_path[0] != '/'))) {
#endif
        return MODAVD_E_INVALID;
    }
#ifndef _WIN32
    if (binding) {
        if (*binding != '/') {
            return MODAVD_E_INVALID;
        }
        memcpy(&profile, params, offsetof(modavd_open_params, producer_path));
        profile.size = sizeof(profile);
        profile.flags = MODAVD_OPEN_NO_START | MODAVD_OPEN_WATCH;
        params = &profile;
        watched = 1;
    }
#endif
    int port = params->console_port > 0 ? params->console_port : modavd_parse_console_port(params->adb_address);
    if (port <= 0 || port > 65535) {
        return MODAVD_E_INVALID;
    }
    int timeout_ms = params->timeout_ms > 0 ? params->timeout_ms : MX_DEFAULT_TIMEOUT_MS;

#ifndef _WIN32
    /* POSIX names can outlive their producer. Confirm sharing before opening
     * the name, since the new emulator may replace the stale object on start.
     * Repeated starts reuse the active stream. NO_START trusts the mapping. */
    if (!(params->flags & MODAVD_OPEN_NO_START)) {
        int console = mx_console_command(port, "screenrecord webrtc start", 3000);
        if (console != MODAVD_OK) {
            return console;
        }
    }
#endif
    mx_shm shm = { 0 };
    int rc = watched ? MODAVD_OK : mx_shm_open(port, &shm);
    if (rc == MODAVD_E_NOT_READY && !(params->flags & MODAVD_OPEN_NO_START)) {
#ifdef _WIN32
        int console = mx_console_command(port, "screenrecord webrtc start", 3000);
        if (console == MODAVD_E_NOT_FOUND || console == MODAVD_E_NO_REPLY) {
            return console;
        }
#endif
        for (int waited = 0; rc == MODAVD_E_NOT_READY && waited < timeout_ms; waited += 50) {
            sleep_ms(50);
            rc = mx_shm_open(port, &shm);
        }
    }
    if (rc != MODAVD_OK) {
        mx_log(MODAVD_LOG_WARN, "port=%d: shared memory unavailable", port);
        return rc;
    }

#ifdef _WIN32
    /* The emulator whose region this is: the program on the console port. */
    unsigned long pid = mx_console_owner_pid(port);
    if (!pid && !(params->flags & MODAVD_OPEN_NO_START)) {
        /* A region with no emulator behind it is left over from an emulator
         * that exited while another program still held it. Holding it too
         * would keep it alive for the next emulator on this port. */
        mx_log(MODAVD_LOG_WARN, "port=%d: shared memory is there but no emulator listens on the console port",
               port);
        mx_shm_close(&shm);
        return MODAVD_E_NOT_FOUND;
    }
#endif

    struct modavd_instance* inst = (struct modavd_instance*)calloc(1, sizeof(*inst));
    struct mx_input* input = mx_input_create(port);
    if (!inst || !input) {
        free(inst);
        mx_input_destroy(input);
        mx_shm_close(&shm);
        return MODAVD_E_IO;
    }
    inst->input = input;
    inst->console_port = port;
    inst->simd = mx_cpu_simd();
    inst->shm = shm;
#ifndef _WIN32
    if (watched) {
        rc = mx_watch_create(inst, params, binding);
        if (rc != MODAVD_OK) {
            modavd_close(inst);
            return rc;
        }
        mx_input_watch(inst->input, inst->watch);
        shm = inst->shm;
    }
#endif
    const volatile mx_video_info* vi = (const volatile mx_video_info*)shm.view;
    uint32_t fps = vi->fps;
    mx_log(MODAVD_LOG_INFO, "open port=%d %ux%u fps=%u frame=%u size=%zu%s client=%s", port, vi->width, vi->height,
           fps & MX_FPS_MASK, vi->frame_number, shm.size, (fps & MX_FPS_SEQLOCK) ? " seqlock" : "",
           params->client_name ? params->client_name : "-");
#ifdef _WIN32
    InitializeSRWLock((PSRWLOCK)&inst->shm_lock);
    /* NO_START with no console trusts the mapping as it is, unwatched. */
    if (pid && watch_emulator(inst, pid) != MODAVD_OK) {
        mx_log(MODAVD_LOG_WARN, "port=%d: cannot watch emulator process %lu; its shared memory stays mapped", port,
               pid);
    }
#endif
    *out = inst;
    return MODAVD_OK;
}

void modavd_close(modavd_handle h)
{
    if (!h) {
        return;
    }
#ifdef _WIN32
    /* Waits for a running emulator_exited() before the handle goes away. */
    unwatch_emulator(h);
#endif
    /* Lifts the contacts this handle left down. */
    mx_input_destroy(h->input);
#ifndef _WIN32
    mx_watch_destroy(h->watch);
#endif
    mx_shm_close(&h->shm);
    free(h);
}

uint32_t modavd_capabilities(modavd_handle h)
{
    if (!h) {
        return 0;
    }
#ifndef _WIN32
    if (h->watch && !mx_watch_input(h->watch)) {
        return MODAVD_CAP_SCREENCAP;
    }
#endif
    return MODAVD_CAP_SCREENCAP | MODAVD_CAP_TOUCH | MODAVD_CAP_TEXT | mx_input_capabilities(h->input);
}

int modavd_console_port(modavd_handle h) { return h ? h->console_port : MODAVD_E_INVALID; }

static int bytes_per_pixel(uint32_t format)
{
    switch (format) {
    case MODAVD_FMT_BGRA:
    case MODAVD_FMT_RGBA: return 4;
    case MODAVD_FMT_BGR: return 3;
    default: return 0;
    }
}

#if defined(__BYTE_ORDER__) && defined(__ORDER_BIG_ENDIAN__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
#error "the pixel conversion below assumes a little-endian CPU"
#endif

/* BGRA -> BGR, portable: four pixels (16 bytes) in, three little-endian words (12 bytes) out,
 * then one pixel at a time for the last 0-3. */
static void bgr_row_portable(const uint8_t* src, uint8_t* dst, uint32_t width)
{
    uint32_t x = 0;
    for (; x + 4 <= width; x += 4, src += 16, dst += 12) {
        uint32_t p[4], o[3];
        memcpy(p, src, sizeof(p));
        o[0] = (p[0] & 0x00FFFFFFu) | (p[1] << 24);         /* B0 G0 R0 B1 */
        o[1] = ((p[1] >> 8) & 0x0000FFFFu) | (p[2] << 16);  /* G1 R1 B2 G2 */
        o[2] = ((p[2] >> 16) & 0x000000FFu) | (p[3] << 8);  /* R2 B3 G3 R3 */
        memcpy(dst, o, sizeof(o));
    }
    for (; x < width; ++x, src += 4, dst += 3) {
        dst[0] = src[0];
        dst[1] = src[1];
        dst[2] = src[2];
    }
}

#if MX_X86
/* BGRA -> BGR, 16 pixels at a time: pshufb packs each 16-byte load to 12 bytes,
 * then shifts and ORs splice four of those into three 16-byte stores.
 * Returns how many pixels it converted (a multiple of 16). */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((target("ssse3")))
#endif
static uint32_t bgr_row_ssse3(const uint8_t* src, uint8_t* dst, uint32_t width)
{
    const __m128i pack = _mm_setr_epi8(0, 1, 2, 4, 5, 6, 8, 9, 10, 12, 13, 14, -1, -1, -1, -1);
    uint32_t x = 0;
    for (; x + 16 <= width; x += 16, src += 64, dst += 48) {
        __m128i a = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i*)(const void*)src), pack);
        __m128i b = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i*)(const void*)(src + 16)), pack);
        __m128i c = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i*)(const void*)(src + 32)), pack);
        __m128i d = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i*)(const void*)(src + 48)), pack);
        _mm_storeu_si128((__m128i*)(void*)dst, _mm_or_si128(a, _mm_slli_si128(b, 12)));
        _mm_storeu_si128((__m128i*)(void*)(dst + 16), _mm_or_si128(_mm_srli_si128(b, 4), _mm_slli_si128(c, 8)));
        _mm_storeu_si128((__m128i*)(void*)(dst + 32), _mm_or_si128(_mm_srli_si128(c, 8), _mm_slli_si128(d, 4)));
    }
    return x;
}
#elif MX_NEON
/* BGRA -> BGR, 16 pixels at a time: split the channels, store three of them interleaved. */
static uint32_t bgr_row_neon(const uint8_t* src, uint8_t* dst, uint32_t width)
{
    uint32_t x = 0;
    for (; x + 16 <= width; x += 16, src += 64, dst += 48) {
        uint8x16x4_t p = vld4q_u8(src);
        uint8x16x3_t o;
        o.val[0] = p.val[0];
        o.val[1] = p.val[1];
        o.val[2] = p.val[2];
        vst3q_u8(dst, o);
    }
    return x;
}
#endif

int mx_cpu_simd(void)
{
#if MX_X86
#if defined(__SSSE3__) || defined(__AVX__)
    return 1;
#elif defined(_MSC_VER)
    int r[4];
    __cpuid(r, 1);
    return (r[2] >> 9) & 1; /* CPUID.1:ECX.SSSE3 */
#else
    unsigned a, b, c, d;
    return __get_cpuid(1, &a, &b, &c, &d) && ((c >> 9) & 1);
#endif
#elif MX_NEON
    return 1; /* part of every ARM64 CPU */
#else
    return 0;
#endif
}

void mx_convert_row(const uint8_t* src, uint8_t* dst, uint32_t width, uint32_t format, int simd)
{
    switch (format) {
    case MODAVD_FMT_BGRA:
        memcpy(dst, src, (size_t)width * 4);
        break;
    case MODAVD_FMT_RGBA:
        /* One 32-bit word per pixel (little-endian: B,G,R,A bytes = 0xAARRGGBB): swap R and B.
         * memcpy keeps it safe for an unaligned caller buffer; compilers turn it into plain loads. */
        for (uint32_t x = 0; x < width; ++x) {
            uint32_t p;
            memcpy(&p, src + (size_t)x * 4, 4);
            p = (p & 0xFF00FF00u) | ((p & 0xFFu) << 16) | ((p >> 16) & 0xFFu);
            memcpy(dst + (size_t)x * 4, &p, 4);
        }
        break;
    case MODAVD_FMT_BGR: {
        uint32_t done = 0;
#if MX_X86
        if (simd) {
            done = bgr_row_ssse3(src, dst, width);
        }
#elif MX_NEON
        if (simd) {
            done = bgr_row_neon(src, dst, width);
        }
#else
        (void)simd;
#endif
        bgr_row_portable(src + (size_t)done * 4, dst + (size_t)done * 3, width - done);
        break;
    }
    default:
        break;
    }
}

void (*mx_test_after_copy)(void* user) = NULL;
void* mx_test_after_copy_user = NULL;
int mx_test_seq_wait_ms = MX_SEQ_WAIT_MS;

/* Sequence mode: yield the CPU this long while a frame is being written before
 * sleeping a millisecond at a time (a sleep may take a whole timer tick). */
#define MX_SEQ_SPIN_US 2000

/* Sequence mode: reads the sequence number until it is even (no frame being
 * written) and returns 1 with it in *seq. Returns 0 once MX_SEQ_WAIT_MS have
 * passed since the first odd number of this capture (*odd_since, 0 = none yet). */
static int seq_wait_even(const volatile mx_video_info* vi, uint64_t* odd_since, uint32_t* seq)
{
    for (;;) {
        uint32_t s = vi->frame_number;
        if (!(s & 1u)) {
            *seq = s;
            return 1;
        }
        uint64_t now = now_us() + 1; /* never 0 */
        if (!*odd_since) {
            *odd_since = now;
        }
        uint64_t waited = now - *odd_since;
        if (waited >= (uint64_t)mx_test_seq_wait_ms * 1000u) {
            return 0;
        }
        if (waited < MX_SEQ_SPIN_US) {
            yield_cpu();
        } else {
            sleep_ms(1);
        }
    }
}

int mx_copy_frame(const mx_shm* shm, uint32_t format, uint32_t flags, int simd, void* buf, size_t buf_size,
                  modavd_frame_info* info)
{
    int bpp = bytes_per_pixel(format);
    if (!bpp || !info || info->size < sizeof(modavd_frame_info)) {
        return MODAVD_E_INVALID;
    }
    if (shm->size < MX_HEADER_SIZE) {
        return MODAVD_E_RESIZED;
    }
    const volatile mx_video_info* vi = (const volatile mx_video_info*)shm->view;
    /* An emulator that writes the sequence number says so in fps; one that
     * does not keeps the old check below (an odd number means nothing there). */
    int seqlock = (vi->fps & MX_FPS_SEQLOCK) != 0;
    uint32_t w = vi->width;
    uint32_t h = vi->height;
    if (h > INT32_MAX || w > (uint32_t)INT32_MAX / (uint32_t)bpp) {
        return MODAVD_E_RESIZED; /* no emulator has such a display, and info could not say it */
    }
    info->width = (int32_t)w;
    info->height = (int32_t)h;
    info->stride = (int32_t)(w * (uint32_t)bpp);
    info->format = format;
    /* Callers see one more per frame either way. */
    info->frame_number = seqlock ? vi->frame_number >> 1 : vi->frame_number;
    info->timestamp_us = vi->ts_us;
    /* Dimensions are set before the first frame is published. The counter
     * can wrap to zero, and a published static frame need not advance. */
    if (w == 0 || h == 0 || (info->timestamp_us == 0 && !(flags & MX_CAPTURE_UNPUBLISHED))) {
        return MODAVD_E_NOT_READY;
    }
    /* Divide: width * height * 4 can overflow 64 bits. info holds the new size. */
    if (w > (shm->size - MX_HEADER_SIZE) / 4u / h) {
        return MODAVD_E_RESIZED;
    }
    if (!buf || buf_size == 0) {
        return MODAVD_OK;
    }
    if (buf_size < (size_t)info->stride * h) {
        return MODAVD_E_BUFFER;
    }

    const uint8_t* src = shm->view + MX_HEADER_SIZE;
    uint8_t* dst = (uint8_t*)buf;
    size_t src_stride = (size_t)w * 4;
    /* No lock on the writer's side: copy again if a frame was written meanwhile. */
    uint64_t odd_since = 0;
    for (int attempt = 0; attempt < MX_MAX_COPY_ATTEMPTS; ++attempt) {
        uint32_t before;
        if (seqlock) {
            /* Odd: the emulator is writing a frame right now; copy once it is done. */
            if (!seq_wait_even(vi, &odd_since, &before)) {
                return MX_TORN;
            }
            mx_acquire_fence(); /* the pixels are read after the sequence number */
        } else {
            before = vi->frame_number;
        }
        for (uint32_t y = 0; y < h; ++y) {
            uint32_t sy = (flags & MODAVD_CAPTURE_BOTTOM_UP) ? h - 1 - y : y;
            mx_convert_row(src + (size_t)sy * src_stride, dst + (size_t)y * (size_t)info->stride, w, format, simd);
        }
        if (mx_test_after_copy) {
            mx_test_after_copy(mx_test_after_copy_user);
        }
        if (seqlock) {
            uint64_t ts = vi->ts_us;
            mx_acquire_fence(); /* the pixels and ts_us are read before the sequence number again */
            if (vi->frame_number == before) {
                /* Unchanged and even: no frame was written during the copy. */
                info->frame_number = before >> 1;
                info->timestamp_us = ts;
                return MODAVD_OK;
            }
        } else {
            uint32_t after = vi->frame_number;
            info->frame_number = after;
            info->timestamp_us = vi->ts_us;
            if (after == before) {
                return MODAVD_OK;
            }
        }
    }
    return MX_TORN;
}

int mx_capture_frame(struct modavd_instance* h, uint32_t format, uint32_t flags, void* buf, size_t buf_size,
                     modavd_frame_info* info)
{
#ifdef _WIN32
    PSRWLOCK lock = (PSRWLOCK)&h->shm_lock;
    AcquireSRWLockShared(lock);
    if (!h->shm.view) {
        ReleaseSRWLockShared(lock);
        AcquireSRWLockExclusive(lock);
        if (!h->shm.view) {
            reattach(h);
        }
        ReleaseSRWLockExclusive(lock);
        AcquireSRWLockShared(lock);
        if (!h->shm.view) {
            ReleaseSRWLockShared(lock);
            return MODAVD_E_NOT_FOUND;
        }
    }
    int rc = mx_copy_frame(&h->shm, format, flags, h->simd, buf, buf_size, info);
    ReleaseSRWLockShared(lock);
    return rc;
#else
    int rc = mx_watch_lock(h->watch);
    if (rc == MODAVD_OK) {
        rc = mx_copy_frame(&h->shm, format, flags, h->simd, buf, buf_size, info);
        mx_watch_unlock(h->watch);
    }
    return rc;
#endif
}

#ifdef MX_HEADER_READ_TEST_HOOK
void (*mx_test_before_header_lock)(void) = NULL;
#endif

size_t mx_read_header(struct modavd_instance* h, mx_video_info* out)
{
    size_t size = 0;
    memset(out, 0, sizeof(*out));
#ifdef _WIN32
    /* emulator_exited() may unmap the region at any time. */
#ifdef MX_HEADER_READ_TEST_HOOK
    if (mx_test_before_header_lock) {
        mx_test_before_header_lock();
    }
#endif
    AcquireSRWLockShared((PSRWLOCK)&h->shm_lock);
#else
    if (mx_watch_lock(h->watch) != MODAVD_OK) {
        return 0;
    }
#endif
    if (h->shm.view && h->shm.size >= MX_HEADER_SIZE) {
        const volatile mx_video_info* vi = (const volatile mx_video_info*)h->shm.view;
        out->width = vi->width;
        out->height = vi->height;
        out->fps = vi->fps;
        out->frame_number = vi->frame_number;
        out->ts_us = vi->ts_us;
        size = h->shm.size;
    }
#ifdef _WIN32
    ReleaseSRWLockShared((PSRWLOCK)&h->shm_lock);
#else
    mx_watch_unlock(h->watch);
#endif
    return size;
}

int modavd_capture(modavd_handle h, int display, uint32_t format, uint32_t flags, void* buf, size_t buf_size,
                   modavd_frame_info* info)
{
    if (!h) {
        return MODAVD_E_INVALID;
    }
    if (display != 0) {
        return MODAVD_E_UNSUPPORTED;
    }
    int rc = mx_capture_frame(h, format, flags & ~MX_CAPTURE_UNPUBLISHED, buf, buf_size, info);
    if (rc == MX_TORN) {
        mx_log(MODAVD_LOG_WARN,
               "port=%d: no whole frame: a new frame arrived during each of %d copies, or one stayed half-written",
               h->console_port, MX_MAX_COPY_ATTEMPTS);
        return MODAVD_E_NOT_READY;
    }
    return rc;
}
