/*
 * Fuzz target: mx_copy_frame() on any header, region size and caller buffer.
 * The region and the buffer are heap blocks of exactly their size, so
 * AddressSanitizer sees every byte read or written outside them. The result
 * code is compared with one worked out in 128-bit arithmetic, a copied frame
 * pixel by pixel.
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mx_internal.h"

/* Input: format, flags, region size, buffer size, two spare bytes, the 24-byte
 * header, then the pixels (repeated to fill the region). See make_seeds.py. */
#define PREFIX 8

enum { F_BOTTOM_UP = 1, F_UNPUBLISHED = 2, F_SIMD = 4, F_PROBE = 8, F_SMALL = 16, F_EXACT = 32 };

static void fail(const char* what, const mx_video_info* vi, int got, int want)
{
    fprintf(stderr, "%s: %ux%u fps=%#x frame=%u: got %d, want %d\n", what, vi->width, vi->height, vi->fps,
            vi->frame_number, got, want);
    abort();
}

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size)
{
    if (size < PREFIX + MX_HEADER_SIZE) {
        return 0;
    }
    uint32_t format = data[0] % 5; /* 0 and 4 are not formats */
    unsigned f = data[1];
    size_t region = data[2] | (size_t)data[3] << 8;
    size_t buf_size = data[4] | (size_t)data[5] << 8;
    mx_video_info vi;
    memcpy(&vi, data + PREFIX, sizeof(vi));
    if (f & F_SMALL) {
        vi.width %= 48;
        vi.height %= 48;
    }
    const uint8_t* fill = data + PREFIX + MX_HEADER_SIZE;
    size_t fill_size = size - PREFIX - MX_HEADER_SIZE;

    uint8_t* mem = (uint8_t*)malloc(region ? region : 1);
    if (!mem) {
        return 0;
    }
    for (size_t i = 0; i < region; ++i) {
        mem[i] = fill_size ? fill[i % fill_size] : (uint8_t)i;
    }
    memcpy(mem, &vi, region < sizeof(vi) ? region : sizeof(vi));

    unsigned bpp = format == MODAVD_FMT_BGR ? 3 : 4;
    unsigned __int128 row = (unsigned __int128)vi.width * bpp;
    unsigned __int128 need = row * vi.height;
    if ((f & F_EXACT) && need <= 65536) {
        buf_size = (size_t)need;
    }
    uint8_t* out = (f & F_PROBE) ? NULL : (uint8_t*)malloc(buf_size ? buf_size : 1);

    int want = MODAVD_OK;
    if (format < 1 || format > 3) {
        want = MODAVD_E_INVALID;
    }
    else if (region < MX_HEADER_SIZE || row > INT32_MAX || vi.height > INT32_MAX) {
        want = MODAVD_E_RESIZED;
    }
    else if (!vi.width || !vi.height || (!vi.ts_us && !(f & F_UNPUBLISHED))) {
        want = MODAVD_E_NOT_READY;
    }
    else if ((unsigned __int128)vi.width * vi.height * 4 + MX_HEADER_SIZE > region) {
        want = MODAVD_E_RESIZED;
    }
    else if (out && buf_size) {
        if (need > buf_size) {
            want = MODAVD_E_BUFFER;
        }
        else if ((vi.fps & MX_FPS_SEQLOCK) && (vi.frame_number & 1)) {
            want = MX_TORN;
        }
    }

    mx_test_seq_wait_ms = 0;
    mx_shm shm = { NULL, mem, region };
    modavd_frame_info info;
    memset(&info, 0, sizeof(info));
    info.size = sizeof(info);
    uint32_t flags = ((f & F_BOTTOM_UP) ? MODAVD_CAPTURE_BOTTOM_UP : 0) |
                     ((f & F_UNPUBLISHED) ? MX_CAPTURE_UNPUBLISHED : 0);
    int rc = mx_copy_frame(&shm, format, flags, (f & F_SIMD) ? mx_cpu_simd() : 0, out, buf_size, &info);
    if (rc != want) {
        fail("result", &vi, rc, want);
    }
    if (rc == MODAVD_OK) {
        if (info.width != (int32_t)vi.width || info.height != (int32_t)vi.height || info.stride != (int32_t)row) {
            fail("frame info", &vi, info.stride, (int)row);
        }
        for (uint32_t y = 0; out && buf_size && y < vi.height; ++y) {
            uint32_t sy = (f & F_BOTTOM_UP) ? vi.height - 1 - y : y;
            for (uint32_t x = 0; x < vi.width; ++x) {
                const uint8_t* s = mem + MX_HEADER_SIZE + ((size_t)sy * vi.width + x) * 4;
                const uint8_t* d = out + ((size_t)y * vi.width + x) * bpp;
                for (unsigned c = 0; c < bpp; ++c) {
                    unsigned from = (format == MODAVD_FMT_RGBA && c != 1 && c != 3) ? 2 - c : c;
                    if (d[c] != s[from]) {
                        fail("pixel", &vi, d[c], s[from]);
                    }
                }
            }
        }
    }
    free(out);
    free(mem);
    return 0;
}
