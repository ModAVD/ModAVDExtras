/*
 * Fuzz target: adb addresses, and any text a caller may pass on its way into
 * console commands. Every byte must arrive, in order, and every call must take
 * something: modavd_input_text() loops until the text is used up.
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mx_internal.h"

#define REQUIRE(cond)                                                                                                 \
    do {                                                                                                              \
        if (!(cond)) {                                                                                                \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #cond);                                                \
            abort();                                                                                                  \
        }                                                                                                             \
    } while (0)

static void check_address(const char* text)
{
    int port = modavd_parse_console_port(text);
    REQUIRE(port == MODAVD_E_INVALID || (port >= 1 && port <= 65535));
    if (port > 0) {
        char serial[32];
        snprintf(serial, sizeof(serial), "emulator-%d", port);
        REQUIRE(modavd_parse_console_port(serial) == port);
    }
}

static void check_commit(const char* text, size_t len)
{
    char cmd[MX_CONSOLE_LINE_MAX + 1];
    const char* p = text;
    size_t done = 0;
    while (*p) {
        const char* before = p;
        int newline = 0;
        int n = mx_text_commit_command(cmd, sizeof(cmd), &p, &newline);
        REQUIRE(n >= 0 && p > before && p <= text + len);
        if (n) {
            size_t bytes = (size_t)n - 11;
            REQUIRE(n > 11 && strlen(cmd) == (size_t)n && !memcmp(cmd, "ime commit ", 11));
            REQUIRE(bytes <= MX_COMMIT_CHUNK && bytes <= len - done && !memcmp(cmd + 11, text + done, bytes));
            REQUIRE(!strchr(cmd, '\n'));
            done += bytes;
        }
        if (newline) {
            REQUIRE(text[done] == '\n');
            ++done;
        }
        REQUIRE(p == text + done);
        /* Cut inside a sequence only where no sequence can be. */
        if ((p[0] & 0xc0) == 0x80 && n && !newline) {
            REQUIRE(p - text >= 3 && (p[-1] & 0xc0) == 0x80 && (p[-2] & 0xc0) == 0x80 && (p[-3] & 0xc0) == 0x80);
        }
    }
    REQUIRE(done == len);
}

static void check_keyboard(const char* text, size_t len)
{
    if (!mx_text_is_keyboard(text)) {
        return;
    }
    char cmd[64];
    const char* p = text;
    size_t done = 0;
    int n;
    while ((n = mx_text_keyboard_command(cmd, sizeof(cmd), &p)) > 0) {
        REQUIRE(strlen(cmd) == (size_t)n && !memcmp(cmd, "event text ", 11));
        /* Read it back as the console does. */
        for (const char* c = cmd + 11; *c; ++done) {
            int ch = (unsigned char)*c++;
            REQUIRE(ch > ' ' && ch <= '~');
            if (ch == '\\') {
                ch = *c++;
                if (ch == 'n') {
                    ch = '\n';
                }
                else if (ch == 'x') {
                    char hex[3] = { c[0], c[0] ? c[1] : '\0', '\0' };
                    ch = (int)strtol(hex, NULL, 16);
                    c += strlen(hex);
                }
                else {
                    REQUIRE(ch == '\\');
                }
            }
            REQUIRE(done < len && ch == (unsigned char)text[done]);
        }
        REQUIRE(p == text + done);
    }
    REQUIRE(n == 0 && done == len);
}

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size)
{
    char* text = (char*)malloc(size + 1);
    if (!text) {
        return 0;
    }
    if (size) {
        memcpy(text, data, size);
    }
    text[size] = '\0';
    size_t len = strlen(text);
    check_address(text);
    check_commit(text, len);
    check_keyboard(text, len);
    free(text);
    return 0;
}
