/*
 * Library tests that need no emulator: address parsing, error codes, and
 * capture from a fake shared frame in every format.
 *
 * Copyright 2026 qiyinxi
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fake_frame.h"
#include "modavd_extras.h"

#ifndef _WIN32
#include <pthread.h>
#include <stdatomic.h>
#include <time.h>
#endif

static int g_failures;

#define CHECK(cond)                                                                                                   \
    do {                                                                                                              \
        if (!(cond)) {                                                                                                \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond);                                  \
            ++g_failures;                                                                                             \
        }                                                                                                             \
    } while (0)

#define CHECK_EQ(a, b)                                                                                                \
    do {                                                                                                              \
        long long va_ = (long long)(a), vb_ = (long long)(b);                                                         \
        if (va_ != vb_) {                                                                                             \
            fprintf(stderr, "%s:%d: CHECK_EQ failed: %s = %lld, %s = %lld\n", __FILE__, __LINE__, #a, va_, #b, vb_);  \
            ++g_failures;                                                                                             \
        }                                                                                                             \
    } while (0)

static void test_parse_console_port(void)
{
    CHECK_EQ(modavd_parse_console_port("emulator-20010"), 20010);
    CHECK_EQ(modavd_parse_console_port("emulator-5554"), 5554);
    CHECK_EQ(modavd_parse_console_port("127.0.0.1:20011"), 20010);
    CHECK_EQ(modavd_parse_console_port("localhost:5555"), 5554);
    CHECK_EQ(modavd_parse_console_port("[::1]:5555"), 5554);
    CHECK_EQ(modavd_parse_console_port(NULL), MODAVD_E_INVALID);
    CHECK_EQ(modavd_parse_console_port(""), MODAVD_E_INVALID);
    CHECK_EQ(modavd_parse_console_port("emulator-"), MODAVD_E_INVALID);
    CHECK_EQ(modavd_parse_console_port("emulator-70000"), MODAVD_E_INVALID);
    CHECK_EQ(modavd_parse_console_port("emulator-12ab"), MODAVD_E_INVALID);
    CHECK_EQ(modavd_parse_console_port("127.0.0.1:"), MODAVD_E_INVALID);
    CHECK_EQ(modavd_parse_console_port("127.0.0.1:1"), MODAVD_E_INVALID);
    CHECK_EQ(modavd_parse_console_port(":5555"), MODAVD_E_INVALID);
    CHECK_EQ(modavd_parse_console_port("R5CT20ABCDE"), MODAVD_E_INVALID);
}

static void test_version_and_errors(void)
{
    CHECK_EQ(modavd_api_version(), MODAVD_API_VERSION);
    CHECK(strlen(modavd_version_string()) > 0);
    CHECK(strcmp(modavd_strerror(MODAVD_OK), "ok") == 0);
    CHECK(modavd_strerror(-1234) != NULL);
    CHECK(strcmp(modavd_strerror(MODAVD_E_NO_REPLY), modavd_strerror(MODAVD_E_NOT_FOUND)) != 0);
    CHECK(strcmp(modavd_strerror(MODAVD_E_NO_REPLY), modavd_strerror(-1234)) != 0);
    CHECK_EQ(modavd_capabilities(NULL), 0);
    CHECK_EQ(modavd_console_port(NULL), MODAVD_E_INVALID);
}

static void test_open_errors(void)
{
    modavd_handle h = (modavd_handle)(uintptr_t)1; /* must be reset to NULL on failure */
    CHECK_EQ(modavd_open(NULL, &h), MODAVD_E_INVALID);

    modavd_open_params p;
    memset(&p, 0, sizeof(p));
    p.size = sizeof(p);
    CHECK_EQ(modavd_open(&p, &h), MODAVD_E_INVALID); /* neither address nor port */
    CHECK(h == NULL);
    p.adb_address = "R5CT20ABCDE"; /* a phone's serial: no console port in it */
    CHECK_EQ(modavd_open(&p, &h), MODAVD_E_INVALID);
    p.adb_address = NULL;

    p.size = 4; /* a caller from a future version would never send less */
    p.console_port = 65010;
    CHECK_EQ(modavd_open(&p, &h), MODAVD_E_INVALID);

    /* No frame on this port and starting it is not allowed. */
    p.size = sizeof(p);
    p.flags = MODAVD_OPEN_NO_START;
    CHECK_EQ(modavd_open(&p, &h), MODAVD_E_NOT_READY);

    /* No frame, and no console to start it: normally nothing listens here (NOT_FOUND);
     * if something unrelated does, it will not answer like a console (NO_REPLY or NOT_READY). */
    p.flags = 0;
    p.console_port = 65020;
    p.timeout_ms = 200;
    int rc = modavd_open(&p, &h);
    CHECK(rc == MODAVD_E_NOT_FOUND || rc == MODAVD_E_NO_REPLY || rc == MODAVD_E_NOT_READY);
    CHECK(h == NULL);
}

static uint8_t expected_channel(uint32_t format, int channel, uint32_t x, uint32_t y)
{
    uint8_t b = (uint8_t)x, g = (uint8_t)y, r = (uint8_t)(x ^ y);
    switch (format) {
    case MODAVD_FMT_BGRA: return (uint8_t[]){ b, g, r, 0xFF }[channel];
    case MODAVD_FMT_RGBA: return (uint8_t[]){ r, g, b, 0xFF }[channel];
    default: return (uint8_t[]){ b, g, r, 0 }[channel]; /* 4 entries: GCC -O3 cannot tell channel < 3 here */
    }
}

static void check_capture(modavd_handle h, uint32_t format, int bpp, uint32_t flags, uint32_t w, uint32_t hgt)
{
    modavd_frame_info info;
    memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    size_t size = (size_t)w * hgt * (size_t)bpp;
    uint8_t* buf = (uint8_t*)malloc(size);
    CHECK_EQ(modavd_capture(h, 0, format, flags, buf, size, &info), MODAVD_OK);
    CHECK_EQ(info.width, w);
    CHECK_EQ(info.height, hgt);
    CHECK_EQ(info.stride, w * (uint32_t)bpp);
    CHECK_EQ(info.format, format);
    CHECK_EQ(info.frame_number, 7);
    CHECK_EQ(info.timestamp_us, 123456789ull);
    int bad = 0;
    for (uint32_t row = 0; row < hgt && !bad; ++row) {
        uint32_t y = (flags & MODAVD_CAPTURE_BOTTOM_UP) ? hgt - 1 - row : row;
        for (uint32_t x = 0; x < w && !bad; ++x) {
            for (int c = 0; c < bpp; ++c) {
                if (buf[(size_t)row * info.stride + (size_t)x * bpp + c] != expected_channel(format, c, x, y)) {
                    fprintf(stderr, "format %u flags %u: pixel (%u,%u) channel %d differs\n", format, flags, x, y, c);
                    bad = 1;
                    break;
                }
            }
        }
    }
    CHECK(!bad);
    free(buf);
}

static void test_capture_from_fake_frame(void)
{
    const int port = 65001;
    const uint32_t w = 64, hgt = 32;
    fake_frame f;
    if (fake_frame_create(&f, port, w, hgt, w, hgt) != 0) {
        fprintf(stderr, "cannot create the fake frame\n");
        ++g_failures;
        return;
    }

    modavd_open_params p;
    memset(&p, 0, sizeof(p));
    p.size = sizeof(p);
    p.adb_address = "127.0.0.1:65002"; /* adb port = console + 1 */
    p.flags = MODAVD_OPEN_NO_START;
    p.client_name = "test_core";
    modavd_handle h = NULL;
    CHECK_EQ(modavd_open(&p, &h), MODAVD_OK);
    if (!h) {
        fake_frame_destroy(&f);
        return;
    }
    CHECK_EQ(modavd_console_port(h), port);
    /* no console answers on this port, so nobody says it has "event key" */
    CHECK_EQ(modavd_capabilities(h), MODAVD_CAP_SCREENCAP | MODAVD_CAP_TOUCH | MODAVD_CAP_TEXT);

    check_capture(h, MODAVD_FMT_BGRA, 4, 0, w, hgt);
    check_capture(h, MODAVD_FMT_BGR, 3, 0, w, hgt);
    check_capture(h, MODAVD_FMT_RGBA, 4, 0, w, hgt);
    check_capture(h, MODAVD_FMT_RGBA, 4, MODAVD_CAPTURE_BOTTOM_UP, w, hgt);
    check_capture(h, MODAVD_FMT_BGR, 3, MODAVD_CAPTURE_BOTTOM_UP, w, hgt);

    modavd_frame_info info;
    memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    /* size probe */
    CHECK_EQ(modavd_capture(h, 0, MODAVD_FMT_BGR, 0, NULL, 0, &info), MODAVD_OK);
    CHECK_EQ(info.stride * info.height, w * 3 * hgt);
    /* small buffer */
    uint8_t small[16];
    CHECK_EQ(modavd_capture(h, 0, MODAVD_FMT_BGR, 0, small, sizeof(small), &info), MODAVD_E_BUFFER);
    CHECK_EQ(info.width, w);
    /* bad arguments */
    CHECK_EQ(modavd_capture(h, 1, MODAVD_FMT_BGR, 0, NULL, 0, &info), MODAVD_E_UNSUPPORTED);
    CHECK_EQ(modavd_capture(h, 0, 99, 0, NULL, 0, &info), MODAVD_E_INVALID);
    CHECK_EQ(modavd_capture(h, 0, MODAVD_FMT_BGR, 0, NULL, 0, NULL), MODAVD_E_INVALID);
    info.size = 4;
    CHECK_EQ(modavd_capture(h, 0, MODAVD_FMT_BGR, 0, NULL, 0, &info), MODAVD_E_INVALID);
    info.size = sizeof(info);
    CHECK_EQ(modavd_capture(NULL, 0, MODAVD_FMT_BGR, 0, NULL, 0, &info), MODAVD_E_INVALID);

    /* nothing composed yet */
    fake_frame_set_size(&f, 0, 0);
    CHECK_EQ(modavd_capture(h, 0, MODAVD_FMT_BGR, 0, NULL, 0, &info), MODAVD_E_NOT_READY);
    /* the display grew past the region */
    fake_frame_set_size(&f, w * 4, hgt * 4);
    CHECK_EQ(modavd_capture(h, 0, MODAVD_FMT_BGR, 0, NULL, 0, &info), MODAVD_E_RESIZED);
    CHECK_EQ(info.width, w * 4); /* the new size, for the caller's next buffer */
    CHECK_EQ(info.height, hgt * 4);
    fake_frame_set_size(&f, w, hgt);
    CHECK_EQ(modavd_capture(h, 0, MODAVD_FMT_BGR, 0, NULL, 0, &info), MODAVD_OK);

    /* touch goes through the console, and nothing answers on this port (test_input covers a fake one) */
    CHECK_EQ(modavd_touch_down(h, 0, 0, 1, 1, 1), MODAVD_E_NOT_FOUND);
    CHECK_EQ(modavd_touch_release_all(h), MODAVD_OK);
    /* so do keys and text */
    CHECK_EQ(modavd_key(h, 0, 4, 1), MODAVD_E_NOT_FOUND);
    CHECK_EQ(modavd_input_text(h, "a"), MODAVD_E_NOT_FOUND);

    modavd_close(h);
    modavd_close(NULL);
    fake_frame_destroy(&f);
}

/* A damaged header: sizes whose byte count wraps around 32 or 64 bits must not
 * look as if they fit. Nothing may be copied. */
static void test_capture_impossible_sizes(void)
{
    static const uint32_t kSizes[][2] = {
        { 0x80000000u, 0x80000000u }, { 0x40000000u, 0x40000000u }, { 0x20000000u, 0x20000000u },
        { 0x10000000u, 0x40000000u }, { 0x40000001u, 1u }, { 1u, 0x80000000u }, { 0xFFFFFFFFu, 0xFFFFFFFFu },
        { 0x20000000u, 1u }, { 2u, 3u }, { 5u, 1u },
    };
    static const uint32_t kFormats[] = { MODAVD_FMT_BGRA, MODAVD_FMT_BGR, MODAVD_FMT_RGBA };
    union {
        mx_video_info vi;
        uint8_t bytes[MX_HEADER_SIZE + 2 * 2 * 4];
    } region;
    memset(&region, 0x5A, sizeof(region));
    for (size_t i = 0; i < sizeof(kSizes) / sizeof(kSizes[0]); ++i) {
        mx_video_info vi = { kSizes[i][0], kSizes[i][1], 60, 7, 1 };
        region.vi = vi;
        mx_shm shm = { NULL, region.bytes, sizeof(region.bytes) };
        for (size_t f = 0; f < sizeof(kFormats) / sizeof(kFormats[0]); ++f) {
            uint8_t buf[64];
            memset(buf, 0xA7, sizeof(buf));
            modavd_frame_info info;
            memset(&info, 0, sizeof(info));
            info.size = sizeof(info);
            CHECK_EQ(mx_copy_frame(&shm, kFormats[f], 0, 0, NULL, 0, &info), MODAVD_E_RESIZED);
            CHECK_EQ(mx_copy_frame(&shm, kFormats[f], 0, 0, buf, sizeof(buf), &info), MODAVD_E_RESIZED);
            for (size_t b = 0; b < sizeof(buf); ++b) {
                CHECK_EQ(buf[b], 0xA7);
            }
        }
    }
    /* A region too small for its own header. */
    mx_shm tiny = { NULL, region.bytes, MX_HEADER_SIZE - 1 };
    modavd_frame_info info;
    memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    CHECK_EQ(mx_copy_frame(&tiny, MODAVD_FMT_BGRA, 0, 0, NULL, 0, &info), MODAVD_E_RESIZED);
}

static void test_capture_before_first_frame(void)
{
    fake_frame f;
    if (fake_frame_create(&f, 65012, 8, 4, 8, 4) != 0) {
        ++g_failures;
        return;
    }
    modavd_open_params p = { 0 };
    p.size = sizeof(p);
    p.console_port = f.port;
    p.flags = MODAVD_OPEN_NO_START;
    modavd_handle h = NULL;
    CHECK_EQ(modavd_open(&p, &h), MODAVD_OK);
    if (h) {
        mx_video_info* vi = (mx_video_info*)f.view;
        vi->frame_number = 0;
        vi->ts_us = 0;
        uint8_t buf[8 * 4 * 4];
        modavd_frame_info info = { 0 };
        info.size = sizeof(info);
        for (uint32_t format = MODAVD_FMT_BGRA; format <= MODAVD_FMT_RGBA; ++format) {
            CHECK_EQ(modavd_capture(h, 0, format, 0, NULL, 0, &info), MODAVD_E_NOT_READY);
            memset(buf, 0xA5, sizeof(buf));
            CHECK_EQ(modavd_capture(h, 0, format, 0, buf, sizeof(buf), &info), MODAVD_E_NOT_READY);
            for (size_t i = 0; i < sizeof(buf); ++i) {
                CHECK_EQ(buf[i], 0xA5);
            }
        }
        /* The shim's internal flag is not part of the public API. */
        CHECK_EQ(modavd_capture(h, 0, MODAVD_FMT_BGRA, MX_CAPTURE_UNPUBLISHED, buf, sizeof(buf), &info),
                 MODAVD_E_NOT_READY);
        /* The shim's own call copies the unpublished frame. */
        CHECK_EQ(mx_copy_frame(&h->shm, MODAVD_FMT_BGRA, MX_CAPTURE_UNPUBLISHED, 0, buf, sizeof(buf), &info),
                 MODAVD_OK);
        CHECK_EQ(info.timestamp_us, 0);

        /* A counter may wrap to zero. A published, unchanged black frame is valid. */
        vi->ts_us = 123456789ull;
        memset(f.view + MX_HEADER_SIZE, 0, 8 * 4 * 4);
        for (int i = 0; i < 2; ++i) {
            CHECK_EQ(modavd_capture(h, 0, MODAVD_FMT_BGRA, 0, buf, sizeof(buf), &info), MODAVD_OK);
            CHECK_EQ(info.frame_number, 0);
            CHECK_EQ(info.timestamp_us, 123456789ull);
            for (size_t j = 0; j < sizeof(buf); ++j) {
                CHECK_EQ(buf[j], 0);
            }
        }
        /* The counter alone does not mean the timestamp was published yet. */
        vi->frame_number = 1;
        vi->ts_us = 0;
        CHECK_EQ(modavd_capture(h, 0, MODAVD_FMT_BGRA, 0, buf, sizeof(buf), &info), MODAVD_E_NOT_READY);
        modavd_close(h);
    }
    fake_frame_destroy(&f);
}

/* The emulator writes without a lock. The hook publishes a frame after a copy,
 * as if the emulator wrote one meanwhile. */
typedef struct publish_state {
    fake_frame* frame;
    int remaining; /* how many more copies get a new frame after them */
    int calls;
} publish_state;

static void publish_after_copy(void* user)
{
    publish_state* s = (publish_state*)user;
    ++s->calls;
    if (s->remaining > 0) {
        --s->remaining;
        ++((mx_video_info*)s->frame->view)->frame_number;
    }
}

/* One new frame mid-copy: the next copy is clean. A new frame during every
 * copy: MODAVD_E_NOT_READY rather than a frame that may mix two. */
static void test_capture_new_frame_mid_copy(void)
{
    const int port = 65020;
    const uint32_t w = 8, hgt = 4;
    fake_frame f;
    if (fake_frame_create(&f, port, w, hgt, w, hgt) != 0) {
        fprintf(stderr, "cannot create the fake frame\n");
        ++g_failures;
        return;
    }
    modavd_open_params p;
    memset(&p, 0, sizeof(p));
    p.size = sizeof(p);
    p.console_port = port;
    p.flags = MODAVD_OPEN_NO_START;
    modavd_handle h = NULL;
    CHECK_EQ(modavd_open(&p, &h), MODAVD_OK);
    if (h) {
        uint8_t buf[8 * 4 * 4];
        modavd_frame_info info;
        memset(&info, 0, sizeof(info));
        info.size = sizeof(info);
        uint32_t first = ((mx_video_info*)f.view)->frame_number;
        publish_state s = { &f, 1, 0 };
        mx_test_after_copy = publish_after_copy;
        mx_test_after_copy_user = &s;

        CHECK_EQ(modavd_capture(h, 0, MODAVD_FMT_BGRA, 0, buf, sizeof(buf), &info), MODAVD_OK);
        CHECK_EQ(s.calls, 2);
        CHECK_EQ(info.frame_number, first + 1);

        s.remaining = MX_MAX_COPY_ATTEMPTS;
        s.calls = 0;
        CHECK_EQ(modavd_capture(h, 0, MODAVD_FMT_BGRA, 0, buf, sizeof(buf), &info), MODAVD_E_NOT_READY);
        CHECK_EQ(s.calls, MX_MAX_COPY_ATTEMPTS);

        /* The shim's call: it tries again and then fails, so it needs to tell this apart. */
        s.remaining = MX_MAX_COPY_ATTEMPTS;
        s.calls = 0;
        CHECK_EQ(mx_copy_frame(&h->shm, MODAVD_FMT_RGBA, MODAVD_CAPTURE_BOTTOM_UP, 0, buf, sizeof(buf), &info),
                 MX_TORN);

        mx_test_after_copy = NULL;
        mx_test_after_copy_user = NULL;
        modavd_close(h);
    }
    fake_frame_destroy(&f);
}

static uint64_t test_now_ms(void)
{
#ifdef _WIN32
    LARGE_INTEGER t, f;
    QueryPerformanceCounter(&t);
    QueryPerformanceFrequency(&f);
    return (uint64_t)(t.QuadPart / (f.QuadPart / 1000));
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
#endif
}

static modavd_handle open_fake(int port)
{
    modavd_open_params p;
    memset(&p, 0, sizeof(p));
    p.size = sizeof(p);
    p.console_port = port;
    p.flags = MODAVD_OPEN_NO_START;
    modavd_handle h = NULL;
    CHECK_EQ(modavd_open(&p, &h), MODAVD_OK);
    return h;
}

/* The hook as an emulator in sequence mode: a whole frame (two steps) written
 * after each of the next `remaining` copies. */
static void seq_frame_after_copy(void* user)
{
    publish_state* s = (publish_state*)user;
    ++s->calls;
    if (s->remaining > 0) {
        --s->remaining;
        fake_frame_seq_begin(s->frame);
        fake_frame_seq_end(s->frame, 123456789ull);
    }
}

/* The hook as an emulator in sequence mode that starts the next frame during
 * the copy and is still writing it when the copy ends. */
static void seq_begin_after_copy(void* user)
{
    publish_state* s = (publish_state*)user;
    ++s->calls;
    if (s->remaining > 0) {
        --s->remaining;
        fake_frame_seq_begin(s->frame);
    }
}

/* ModAVD#431, sequence mode, one thread: the frame number callers see, waiting
 * on a frame being written, a frame written during the copy, wrapping. */
static void test_capture_seqlock(void)
{
    const int port = 65024;
    const uint32_t w = 8, hgt = 4;
    fake_frame f;
    if (fake_frame_create(&f, port, w, hgt, w, hgt) != 0) {
        CHECK(!"cannot create the fake frame");
        return;
    }
    fake_frame_use_seqlock(&f, 7); /* sequence number 14 */
    volatile mx_video_info* vi = (volatile mx_video_info*)f.view;
    modavd_handle h = open_fake(port);
    if (!h) {
        fake_frame_destroy(&f);
        return;
    }
    /* Whole frames, every format: frame_number is the sequence number / 2 (check_capture wants 7). */
    check_capture(h, MODAVD_FMT_BGRA, 4, 0, w, hgt);
    check_capture(h, MODAVD_FMT_BGR, 3, MODAVD_CAPTURE_BOTTOM_UP, w, hgt);
    modavd_frame_info info;
    memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    CHECK_EQ(modavd_capture(h, 0, MODAVD_FMT_BGRA, 0, NULL, 0, &info), MODAVD_OK); /* size probe */
    CHECK_EQ(info.frame_number, 7);

    uint8_t buf[8 * 4 * 4];
    int saved_wait = mx_test_seq_wait_ms;
    mx_test_seq_wait_ms = 20;

    /* A frame is being written when the capture starts and stays so: wait, then fail, without copying. */
    vi->frame_number = 15;
    memset(buf, 0xA5, sizeof(buf));
    uint64_t t0 = test_now_ms();
    CHECK_EQ(mx_copy_frame(&h->shm, MODAVD_FMT_BGRA, 0, 0, buf, sizeof(buf), &info), MX_TORN);
    uint64_t took = test_now_ms() - t0;
    CHECK(took >= 19 && took < 2000);
    for (size_t i = 0; i < sizeof(buf); ++i) {
        CHECK_EQ(buf[i], 0xA5);
    }
    CHECK_EQ(modavd_capture(h, 0, MODAVD_FMT_BGRA, 0, buf, sizeof(buf), &info), MODAVD_E_NOT_READY);
    /* The shim's flag does not skip the wait either. */
    CHECK_EQ(mx_copy_frame(&h->shm, MODAVD_FMT_RGBA, MX_CAPTURE_UNPUBLISHED, 0, buf, sizeof(buf), &info), MX_TORN);
    vi->frame_number = 16;
    CHECK_EQ(modavd_capture(h, 0, MODAVD_FMT_BGRA, 0, buf, sizeof(buf), &info), MODAVD_OK);
    CHECK_EQ(info.frame_number, 8);

    /* A whole frame written during the first copy: the second copy is taken. */
    publish_state s = { &f, 1, 0 };
    mx_test_after_copy = seq_frame_after_copy;
    mx_test_after_copy_user = &s;
    CHECK_EQ(modavd_capture(h, 0, MODAVD_FMT_BGRA, 0, buf, sizeof(buf), &info), MODAVD_OK);
    CHECK_EQ(s.calls, 2);
    CHECK_EQ(info.frame_number, 9);
    CHECK_EQ(vi->frame_number, 18);

    /* A frame written during every copy: no frame. */
    s.remaining = MX_MAX_COPY_ATTEMPTS;
    s.calls = 0;
    CHECK_EQ(mx_copy_frame(&h->shm, MODAVD_FMT_BGRA, 0, 0, buf, sizeof(buf), &info), MX_TORN);
    CHECK_EQ(s.calls, MX_MAX_COPY_ATTEMPTS);

    /* The next frame starts during the copy and is not done when the copy
     * ends: the frame number has not changed yet in the old scheme's sense,
     * but it is odd now, so the copy does not count and the next one waits. */
    s.remaining = 1;
    s.calls = 0;
    mx_test_after_copy = seq_begin_after_copy;
    CHECK_EQ(mx_copy_frame(&h->shm, MODAVD_FMT_BGRA, 0, 0, buf, sizeof(buf), &info), MX_TORN);
    CHECK_EQ(s.calls, 1);
    fake_frame_seq_end(&f, 123456789ull);

    /* The sequence number wraps: frame numbers go on from 0. */
    mx_test_after_copy = seq_frame_after_copy;
    vi->frame_number = 0xFFFFFFFEu;
    s.remaining = 0;
    s.calls = 0;
    CHECK_EQ(modavd_capture(h, 0, MODAVD_FMT_BGRA, 0, buf, sizeof(buf), &info), MODAVD_OK);
    CHECK_EQ(info.frame_number, 0x7FFFFFFFu);
    s.remaining = 1;
    CHECK_EQ(modavd_capture(h, 0, MODAVD_FMT_BGRA, 0, buf, sizeof(buf), &info), MODAVD_OK);
    CHECK_EQ(vi->frame_number, 0);
    CHECK_EQ(info.frame_number, 0);

    /* Started, nothing published yet (sequence 0, timestamp 0): not ready, as before. */
    mx_test_after_copy = NULL;
    mx_test_after_copy_user = NULL;
    vi->ts_us = 0;
    CHECK_EQ(modavd_capture(h, 0, MODAVD_FMT_BGRA, 0, buf, sizeof(buf), &info), MODAVD_E_NOT_READY);
    CHECK_EQ(mx_copy_frame(&h->shm, MODAVD_FMT_BGRA, MX_CAPTURE_UNPUBLISHED, 0, buf, sizeof(buf), &info), MODAVD_OK);
    CHECK_EQ(info.frame_number, 0);

    mx_test_seq_wait_ms = saved_wait;
    modavd_close(h);
    fake_frame_destroy(&f);
}

/* An emulator without the sequence flag: an odd frame number is just a
 * number. The capture neither waits nor fails on it. */
static void test_capture_old_odd_frame(void)
{
    const int port = 65025;
    fake_frame f;
    if (fake_frame_create(&f, port, 8, 4, 8, 4) != 0) {
        CHECK(!"cannot create the fake frame");
        return;
    }
    volatile mx_video_info* vi = (volatile mx_video_info*)f.view;
    CHECK_EQ(vi->fps & MX_FPS_SEQLOCK, 0);
    modavd_handle h = open_fake(port);
    if (h) {
        int saved_wait = mx_test_seq_wait_ms;
        mx_test_seq_wait_ms = 5000; /* a wait would show in the time taken */
        uint8_t buf[8 * 4 * 4];
        modavd_frame_info info;
        memset(&info, 0, sizeof(info));
        info.size = sizeof(info);
        uint64_t t0 = test_now_ms();
        for (uint32_t n = 1; n < 40; n += 2) {
            vi->frame_number = n;
            CHECK_EQ(modavd_capture(h, 0, MODAVD_FMT_BGRA, 0, buf, sizeof(buf), &info), MODAVD_OK);
            CHECK_EQ(info.frame_number, n);
        }
        CHECK(test_now_ms() - t0 < 1000);
        mx_test_seq_wait_ms = saved_wait;
        modavd_close(h);
    }
    fake_frame_destroy(&f);
}

static char g_last_open_log[512];
static void keep_open_log(int level, const char* msg, void* user)
{
    (void)level;
    (void)user;
    if (strncmp(msg, "open ", 5) == 0) {
        snprintf(g_last_open_log, sizeof(g_last_open_log), "%s", msg);
    }
}

/* The flag is not part of the frame rate the log shows. */
static void test_open_log_fps(void)
{
    const int port = 65026;
    fake_frame f;
    if (fake_frame_create(&f, port, 8, 4, 8, 4) != 0) {
        CHECK(!"cannot create the fake frame");
        return;
    }
    modavd_set_log(keep_open_log, NULL);
    g_last_open_log[0] = 0;
    modavd_handle h = open_fake(port);
    modavd_close(h);
    CHECK(strstr(g_last_open_log, " fps=60 frame=7 ") != NULL);
    CHECK(strstr(g_last_open_log, "seqlock") == NULL);

    fake_frame_use_seqlock(&f, 7);
    g_last_open_log[0] = 0;
    h = open_fake(port);
    modavd_close(h);
    modavd_set_log(NULL, NULL);
    CHECK(strstr(g_last_open_log, " fps=60 frame=14 ") != NULL);
    CHECK(strstr(g_last_open_log, " seqlock ") != NULL);
    CHECK(strstr(g_last_open_log, "2147483") == NULL);
    fake_frame_destroy(&f);
}

/* ---- sequence mode under a real writer ---- */

typedef struct seq_writer {
    fake_frame* frame;
    uint32_t w, h;
#ifdef _WIN32
    volatile int stop;
#else
    atomic_int stop;
#endif
    uint32_t frames; /* written, read after the thread ended */
} seq_writer;

/* Writes one frame the way the emulator does in sequence mode: every pixel is
 * the frame number callers will see for it, and the timestamp derives from it. */
static void seq_write_frame(fake_frame* f, size_t pixels)
{
    volatile mx_video_info* vi = (volatile mx_video_info*)f->view;
    uint32_t* px = (uint32_t*)(void*)(f->view + MX_HEADER_SIZE);
    uint32_t next = (vi->frame_number + 2u) >> 1;
    fake_frame_seq_begin(f);
    for (size_t i = 0; i < pixels; ++i) {
        px[i] = next;
    }
    fake_frame_seq_end(f, (uint64_t)next * 1000u + 1u);
}

/* Writes frames until told to stop. Between frames it idles for a varying
 * while (busy, so that it does not sleep a whole timer tick), so readers find
 * both quiet moments and frames being written. */
static void seq_writer_run(seq_writer* wr)
{
    volatile uint32_t idle = 0;
    while (!wr->stop) {
        seq_write_frame(wr->frame, (size_t)wr->w * wr->h);
        ++wr->frames;
        /* An instrumented reader may take longer than every spin gap. Give it
         * genuine stable publication windows without reducing churn or the
         * required number of verified full captures. */
        if (wr->frames >= 128 && wr->frames % 32 == 0) {
#ifdef _WIN32
            Sleep(2);
#else
            struct timespec quiet = { 0, 2000000L };
            nanosleep(&quiet, NULL);
#endif
        }
        uint32_t spins = (wr->frames * 7919u) % 40000u;
        for (uint32_t i = 0; i < spins; ++i) {
            idle = idle + 1u;
        }
    }
}

#ifdef _WIN32
static DWORD WINAPI seq_writer_main(LPVOID arg)
{
    seq_writer_run((seq_writer*)arg);
    return 0;
}
#else
static void* seq_writer_main(void* arg)
{
    seq_writer_run((seq_writer*)arg);
    return NULL;
}
#endif

static void count_copy(void* user) { ++*(int*)user; }

/* ModAVD#431: one thread writes frames in sequence mode without pause, this
 * one captures thousands of times. Every capture that succeeds holds exactly
 * one frame: all pixels the same, and the frame number and timestamp match. */
static void test_capture_seqlock_stress(void)
{
    const int port = 65027, captures = 5000;
    const uint32_t w = 256, hgt = 128;
    fake_frame f;
    if (fake_frame_create(&f, port, w, hgt, w, hgt) != 0) {
        CHECK(!"cannot create the fake frame");
        return;
    }
    fake_frame_use_seqlock(&f, 0);
    seq_write_frame(&f, (size_t)w * hgt); /* frame 1, before the writer runs */
    modavd_handle h = open_fake(port);
    size_t size = (size_t)w * hgt * 4;
    uint32_t* buf = (uint32_t*)malloc(size);
    if (!h || !buf) {
        CHECK(!"cannot open the fake frame");
        free(buf);
        modavd_close(h);
        fake_frame_destroy(&f);
        return;
    }
    seq_writer wr;
    memset(&wr, 0, sizeof(wr));
    wr.frame = &f;
    wr.w = w;
    wr.h = hgt;
#ifdef _WIN32
    HANDLE thread = CreateThread(NULL, 0, seq_writer_main, &wr, 0, NULL);
    CHECK(thread != NULL);
#else
    pthread_t thread;
    CHECK(pthread_create(&thread, NULL, seq_writer_main, &wr) == 0);
#endif
    int copies = 0;
    mx_test_after_copy = count_copy;
    mx_test_after_copy_user = &copies;
    int ok = 0, not_ready = 0, torn = 0;
    uint32_t last = 0;
    for (int i = 0; i < captures; ++i) {
        modavd_frame_info info;
        memset(&info, 0, sizeof(info));
        info.size = sizeof(info);
        int rc = modavd_capture(h, 0, MODAVD_FMT_BGRA, 0, buf, size, &info);
        if (rc == MODAVD_E_NOT_READY) {
            ++not_ready;
            continue;
        }
        CHECK_EQ(rc, MODAVD_OK);
        if (rc != MODAVD_OK) {
            continue;
        }
        ++ok;
        size_t bad = 0;
        for (size_t p = 0; p < (size_t)w * hgt; ++p) {
            if (buf[p] != buf[0]) {
                ++bad;
            }
        }
        if (bad || buf[0] != info.frame_number || info.timestamp_us != (uint64_t)info.frame_number * 1000u + 1u) {
            if (torn < 5) {
                fprintf(stderr, "capture %d: frame %u ts %llu, first pixel %u, %zu pixels differ\n", i,
                        info.frame_number, (unsigned long long)info.timestamp_us, buf[0], bad);
            }
            ++torn;
        }
        CHECK(info.frame_number >= last); /* never goes back */
        last = info.frame_number;
    }
    mx_test_after_copy = NULL;
    mx_test_after_copy_user = NULL;
    wr.stop = 1;
#ifdef _WIN32
    if (thread) {
        WaitForSingleObject(thread, INFINITE);
        CloseHandle(thread);
    }
#else
    pthread_join(thread, NULL);
#endif
    printf("test_core: seqlock stress: %d captures, %d whole, %d not ready, %d copies, %u frames written, %d torn\n",
           captures, ok, not_ready, copies, wr.frames, torn);
    CHECK_EQ(torn, 0);
    CHECK(ok >= captures / 100);
    CHECK(wr.frames > 100);
    free(buf);
    modavd_close(h);
    fake_frame_destroy(&f);
}

/* Same frame through the public call at sizes that leave every possible tail after the
 * 16- and 4-pixel blocks, top-down and bottom-up. */
static void test_capture_odd_sizes(void)
{
    static const uint32_t sizes[][2] = { { 1, 1 }, { 1, 5 }, { 3, 4 }, { 15, 3 }, { 17, 5 }, { 33, 2 }, { 1281, 3 } };
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); ++i) {
        const int port = 65003 + (int)i;
        const uint32_t w = sizes[i][0], hgt = sizes[i][1];
        fake_frame f;
        if (fake_frame_create(&f, port, w, hgt, w, hgt) != 0) {
            fprintf(stderr, "cannot create the fake frame %ux%u\n", w, hgt);
            ++g_failures;
            continue;
        }
        modavd_open_params p;
        memset(&p, 0, sizeof(p));
        p.size = sizeof(p);
        p.console_port = port;
        p.flags = MODAVD_OPEN_NO_START;
        modavd_handle h = NULL;
        CHECK_EQ(modavd_open(&p, &h), MODAVD_OK);
        if (h) {
            static const uint32_t all_flags[] = { 0, MODAVD_CAPTURE_BOTTOM_UP };
            for (size_t fi = 0; fi < 2; ++fi) {
                check_capture(h, MODAVD_FMT_BGR, 3, all_flags[fi], w, hgt);
                check_capture(h, MODAVD_FMT_RGBA, 4, all_flags[fi], w, hgt);
                check_capture(h, MODAVD_FMT_BGRA, 4, all_flags[fi], w, hgt);
            }
            modavd_close(h);
        }
        fake_frame_destroy(&f);
    }
}

/* One pixel of the reference: what mx_convert_row must write for BGRA pixel s. */
static void reference_pixel(const uint8_t* s, uint32_t format, uint8_t* out)
{
    switch (format) {
    case MODAVD_FMT_RGBA:
        out[0] = s[2], out[1] = s[1], out[2] = s[0], out[3] = s[3];
        break;
    case MODAVD_FMT_BGR:
        out[0] = s[0], out[1] = s[1], out[2] = s[2];
        break;
    default:
        memcpy(out, s, 4);
        break;
    }
}

/* Row conversion against the per-pixel reference: every width up to a few blocks plus
 * real screen widths, misaligned source and destination, the alpha byte not 0xFF, and
 * guard bytes on both sides of the row to catch a block writing past its end. Runs the
 * portable code and, where the CPU has it, the vector code. */
static void test_convert_row(void)
{
    const size_t GUARD = 64, MAX_W = 1921;
    static const uint32_t extra_widths[] = { 255, 256, 257, 719, 720, 1279, 1280, 1281, 1919, 1920, 1921 };
    static const uint32_t formats[][2] = { { MODAVD_FMT_BGR, 3 }, { MODAVD_FMT_RGBA, 4 }, { MODAVD_FMT_BGRA, 4 } };
    uint8_t* src = (uint8_t*)malloc(MAX_W * 4 + 4);
    uint8_t* dst = (uint8_t*)malloc(GUARD + MAX_W * 4 + 4 + GUARD);
    uint8_t* want = (uint8_t*)malloc(MAX_W * 4);
    if (!src || !dst || !want) {
        ++g_failures;
        free(src), free(dst), free(want);
        return;
    }
    uint32_t seed = 12345;
    for (size_t i = 0; i < MAX_W * 4 + 4; ++i) {
        seed = seed * 1103515245u + 12345u;
        src[i] = (uint8_t)(seed >> 16);
    }

    int simd_levels[2] = { 0, mx_cpu_simd() };
    int n_levels = simd_levels[1] ? 2 : 1;
    printf("test_core: row conversion with portable code%s\n", n_levels == 2 ? " and the vector path" : " only");
    int bad = 0;
    for (int lv = 0; lv < n_levels && !bad; ++lv) {
        for (size_t fi = 0; fi < sizeof(formats) / sizeof(formats[0]) && !bad; ++fi) {
            const uint32_t format = formats[fi][0], bpp = formats[fi][1];
            for (uint32_t wi = 0; wi < 68 + sizeof(extra_widths) / sizeof(extra_widths[0]) && !bad; ++wi) {
                const uint32_t w = wi < 68 ? wi : extra_widths[wi - 68];
                for (uint32_t so = 0; so < 4 && !bad; ++so) {
                    for (uint32_t d_off = 0; d_off < 4 && !bad; ++d_off) {
                        const uint8_t* s = src + so;
                        for (uint32_t x = 0; x < w; ++x) {
                            reference_pixel(s + (size_t)x * 4, format, want + (size_t)x * bpp);
                        }
                        size_t row = (size_t)w * bpp, total = GUARD + MAX_W * 4 + 4 + GUARD;
                        memset(dst, 0xA5, total);
                        uint8_t* d = dst + GUARD + d_off;
                        mx_convert_row(s, d, w, format, simd_levels[lv]);
                        if (memcmp(d, want, row) != 0) {
                            fprintf(stderr, "simd %d format %u width %u offsets %u/%u: row differs\n",
                                    simd_levels[lv], format, w, so, d_off);
                            bad = 1;
                        }
                        for (size_t i = 0; i < total && !bad; ++i) {
                            int inside = i >= (size_t)(d - dst) && i < (size_t)(d - dst) + row;
                            if (!inside && dst[i] != 0xA5) {
                                fprintf(stderr, "simd %d format %u width %u offsets %u/%u: wrote outside the row\n",
                                        simd_levels[lv], format, w, so, d_off);
                                bad = 1;
                            }
                        }
                    }
                }
            }
        }
    }
    CHECK(!bad);
    free(src), free(dst), free(want);
}

static int g_log_lines;
static void count_log(int level, const char* msg, void* user)
{
    (void)level;
    (void)msg;
    (void)user;
    ++g_log_lines;
}

static void test_log_callback(void)
{
    modavd_set_log(count_log, NULL);
    modavd_open_params p;
    memset(&p, 0, sizeof(p));
    p.size = sizeof(p);
    p.console_port = 65011;
    p.flags = MODAVD_OPEN_NO_START;
    modavd_handle h = NULL;
    CHECK_EQ(modavd_open(&p, &h), MODAVD_E_NOT_READY);
    CHECK(g_log_lines > 0);
    modavd_set_log(NULL, NULL);
}

#ifdef _WIN32
/* Another process standing in for the emulator: this test listening on the
 * console port until it is killed (or 60 s pass). */
static HANDLE spawn_listener(int port, DWORD* pid)
{
    char exe[MAX_PATH], cmd[MAX_PATH + 32];
    GetModuleFileNameA(NULL, exe, MAX_PATH);
    snprintf(cmd, sizeof(cmd), "\"%s\" --listen %d", exe, port);
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    if (!CreateProcessA(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
        return NULL;
    }
    CloseHandle(pi.hThread);
    *pid = pi.dwProcessId;
    for (int i = 0; i < 100 && mx_console_owner_pid(port) != pi.dwProcessId; ++i) {
        Sleep(50);
    }
    return pi.hProcess;
}

static int capture_until(modavd_handle h, int want, uint32_t* width)
{
    modavd_frame_info info;
    int rc = MODAVD_E_IO;
    for (int i = 0; i < 60; ++i) {
        memset(&info, 0, sizeof(info));
        info.size = sizeof(info);
        rc = modavd_capture(h, 0, MODAVD_FMT_BGRA, 0, NULL, 0, &info);
        if (rc == want) {
            break;
        }
        Sleep(50);
    }
    if (width) {
        *width = (uint32_t)info.width;
    }
    return rc;
}

/* ModAVD#210: the emulator exits while a client keeps its handle; the next
 * emulator on the port shares frames at a bigger size. The handle must not
 * keep the old region alive, and must pick up the new one. */
static void test_release_when_emulator_exits(void)
{
    const int port = 65015;
    fake_frame f;
    DWORD pid = 0;
    if (fake_frame_create(&f, port, 16, 8, 16, 8) != 0) {
        CHECK(!"cannot create the fake frame");
        return;
    }
    HANDLE emu = spawn_listener(port, &pid);
    CHECK(emu != NULL);
    CHECK_EQ(mx_console_owner_pid(port), pid);
    modavd_open_params p;
    memset(&p, 0, sizeof(p));
    p.size = sizeof(p);
    p.console_port = port;
    p.flags = MODAVD_OPEN_NO_START;
    modavd_handle h = NULL;
    CHECK_EQ(modavd_open(&p, &h), MODAVD_OK);
    uint32_t width = 0;
    CHECK_EQ(capture_until(h, MODAVD_OK, &width), MODAVD_OK);
    CHECK_EQ(width, 16);

    /* The emulator exits: the handle lets go of its region. */
    TerminateProcess(emu, 1);
    WaitForSingleObject(emu, 5000);
    CloseHandle(emu);
    CHECK_EQ(capture_until(h, MODAVD_E_NOT_FOUND, NULL), MODAVD_E_NOT_FOUND);
    fake_frame_destroy(&f);
    HANDLE left = OpenFileMappingA(FILE_MAP_READ, FALSE, "SHM_videmulator65015");
    CHECK(left == NULL);
    if (left) {
        CloseHandle(left);
    }

    /* The next emulator on the port, at a bigger size. */
    if (fake_frame_create(&f, port, 32, 16, 32, 16) != 0) {
        CHECK(!"cannot create the second fake frame");
        modavd_close(h);
        return;
    }
    CHECK_EQ(f.size, MX_HEADER_SIZE + 32 * 16 * 4);
    emu = spawn_listener(port, &pid);
    CHECK(emu != NULL);
    CHECK_EQ(capture_until(h, MODAVD_OK, &width), MODAVD_OK);
    CHECK_EQ(width, 32);
    modavd_close(h);
    if (emu) {
        TerminateProcess(emu, 1);
        WaitForSingleObject(emu, 5000);
        CloseHandle(emu);
    }
    fake_frame_destroy(&f);
}

/* A region with no emulator on the port (left over, held by someone else):
 * an ordinary open does not map it. */
static void test_open_leftover_region(void)
{
    fake_frame f;
    if (fake_frame_create(&f, 65016, 8, 4, 8, 4) != 0) {
        CHECK(!"cannot create the fake frame");
        return;
    }
    modavd_open_params p;
    memset(&p, 0, sizeof(p));
    p.size = sizeof(p);
    p.console_port = 65016;
    modavd_handle h = NULL;
    CHECK_EQ(modavd_open(&p, &h), MODAVD_E_NOT_FOUND);
    CHECK(h == NULL);
    fake_frame_destroy(&f);
    HANDLE left = OpenFileMappingA(FILE_MAP_READ, FALSE, "SHM_videmulator65016");
    CHECK(left == NULL);
    if (left) {
        CloseHandle(left);
    }
}
#endif

int main(int argc, char** argv)
{
#ifdef _WIN32
    if (argc == 3 && strcmp(argv[1], "--listen") == 0) {
        SOCKET s = fake_listen(atoi(argv[2]));
        Sleep(60000);
        fake_unlisten(s);
        return 0;
    }
#else
    (void)argc;
    (void)argv;
#endif
    test_parse_console_port();
    test_version_and_errors();
    test_open_errors();
    test_capture_from_fake_frame();
    test_capture_impossible_sizes();
    test_capture_before_first_frame();
    test_capture_new_frame_mid_copy();
    test_capture_seqlock();
    test_capture_old_odd_frame();
    test_open_log_fps();
    test_capture_seqlock_stress();
    test_capture_odd_sizes();
    test_convert_row();
    test_log_callback();
#ifdef _WIN32
    test_release_when_emulator_exits();
    test_open_leftover_region();
#endif
    if (g_failures) {
        fprintf(stderr, "%d check(s) failed\n", g_failures);
        return 1;
    }
    printf("test_core: all checks passed\n");
    return 0;
}
