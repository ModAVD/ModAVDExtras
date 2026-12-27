/* SPDX-License-Identifier: LGPL-3.0-or-later */
#include <stdio.h>
#include <string.h>
#include "mx_internal.h"

/* This oracle only indexes source channels. It does not call either of the
 * production conversion paths. Check every alignment and vector tail plus
 * both canaries; the alpha channel is deliberately not constant. */
int main(void)
{
    uint8_t src[16 + 4 * 131], dst[32 + 4 * 131];
    const uint32_t fmts[] = { MODAVD_FMT_BGRA, MODAVD_FMT_BGR, MODAVD_FMT_RGBA };
    const int native = mx_cpu_simd();
#if defined(__aarch64__) || defined(_M_ARM64)
    if (!native) { fputs("ARM64 SIMD not selected\n", stderr); return 1; }
#endif
    for (size_t i = 0; i < sizeof(src); ++i) src[i] = (uint8_t)(i * 73 + i / 3);
    unsigned long rows = 0;
    for (uint32_t width = 1; width <= 131; ++width) {
        for (size_t off = 0; off < 16; ++off) {
            for (size_t f = 0; f < sizeof(fmts) / sizeof(fmts[0]); ++f) {
                unsigned bpp = fmts[f] == MODAVD_FMT_BGR ? 3 : 4;
                for (int path = 0; path <= 1; ++path) {
                    const uint8_t* in = src + off;
                    size_t start = 16 - off;
                    memset(dst, 0xA7, sizeof(dst));
                    mx_convert_row(in, dst + start, width, fmts[f], path ? native : 0);
                    for (size_t j = 0; j < sizeof(dst); ++j) {
                        uint8_t want = 0xA7;
                        if (j >= start && j - start < (size_t)width * bpp) {
                            size_t pos = j - start, c = pos % bpp;
                            if (fmts[f] == MODAVD_FMT_RGBA && (c == 0 || c == 2)) c = 2 - c;
                            want = in[4 * (pos / bpp) + c];
                        }
                        if (dst[j] != want) {
                            fprintf(stderr, "reference mismatch: width=%u offset=%zu format=%u path=%d byte=%zu got=%u expected=%u\n",
                                    width, off, fmts[f], path, j, dst[j], want);
                            return 1;
                        }
                    }
                    ++rows;
                }
            }
        }
    }
    printf("%lu rows matched independent reference, SIMD=%d\n", rows, native);
    return 0;
}
