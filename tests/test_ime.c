/*
 * Text through the host input method of ModAVD's new engine (src/ime.c),
 * against a fake adb server: what is sent, when nothing may be sent, and what
 * the answer says about it.
 *
 * Copyright 2027 qiyinxi
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */
#include <time.h>

#include "fake_ime.h"
#include "mx_internal.h"

static int g_failures;
static char g_log[8192];

#define CHECK(cond)                                                                                                   \
    do {                                                                                                              \
        if (!(cond)) {                                                                                                \
            fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond);                                  \
            ++g_failures;                                                                                             \
        }                                                                                                             \
    } while (0)

static void log_sink(int level, const char* msg, void* user)
{
    (void)level;
    (void)user;
    size_t used = strlen(g_log);
    snprintf(g_log + used, sizeof(g_log) - used, "%s\n", msg);
}

#define CONSOLE 20010
#define LU_BU "\xe5\x90\x95\xe5\xb8\x83" /* U+5415 U+5E03 */

/* One call against a fake that behaves like that; says what came back and what arrived. */
static void expect(const char* name, const fake_ime_ways* like, const char* text, int wait, int want, const char* got,
                   int dumps)
{
    fake_ime* f = (fake_ime*)malloc(sizeof(*f));
    if (!f || fake_ime_start(f) != 0) {
        fprintf(stderr, "%s: fake adb server failed\n", name);
        ++g_failures;
        free(f);
        return;
    }
    fake_ime_set(f, *like);
    int rc = mx_ime_type(f->port, CONSOLE, text, wait);
    fake_ime_stop(f);
    if (rc != want || strcmp(f->got, got) != 0 || f->dumps != dumps) {
        fprintf(stderr, "%s: rc %d, want %d; got \"%s\", want \"%s\"; %d dumps, want %d\n", name, rc, want, f->got, got,
                f->dumps, dumps);
        ++g_failures;
    }
    if (!like->refuse && !like->silent) {
        CHECK(strcmp(f->device, "emulator-20010") == 0);
    }
    free(f);
}

static void test_text(void)
{
    static const fake_ime_ways ok = { 0 };
    static const fake_ime_ways late = { .focus_after_ms = 100 };
    static const fake_ime_ways never = { .focus_after_ms = -1 };
    static const fake_ime_ways silent = { .silent = 1 };
    static const fake_ime_ways refuse = { .refuse = 1 };
    static const fake_ime_ways impostor = { .impostor = 1 };
    static const fake_ime_ways old = { .old = 1 };
    static const fake_ime_ways lost = { .lost = 1 };
    static const fake_ime_ways unconfirmed = { .unconfirmed = 1 };

    expect("text", &ok, LU_BU, 1, MODAVD_OK, "C" LU_BU "|", 1);
    expect("lines", &ok, "\na" LU_BU "\n\nb\n", 1, MODAVD_OK, "K66|Ca" LU_BU "|K66|K66|Cb|K66|", 1);
    expect("focus comes late", &late, LU_BU, 1, MODAVD_OK, "C" LU_BU "|", 1);
    expect("focus comes late, not waited for", &late, "abc", 0, MODAVD_E_UNSUPPORTED, "", 0);
    expect("no text field", &never, LU_BU, 1, MODAVD_E_UNSUPPORTED, "", 0);
    expect("no such instance", &refuse, LU_BU, 1, MODAVD_E_UNSUPPORTED, "", 0);
    expect("another app at the socket", &impostor, LU_BU, 1, MODAVD_E_UNSUPPORTED, "", 1);
    expect("input method without Q", &old, LU_BU, 1, MODAVD_E_UNSUPPORTED, "", 0);
    expect("field gone", &lost, LU_BU, 1, MODAVD_E_IO, "C" LU_BU "|", 1);
    expect("not confirmed", &unconfirmed, LU_BU, 1, MODAVD_E_NO_REPLY, "C" LU_BU "|", 1);
    CHECK(strstr(g_log, LU_BU) == NULL);
    CHECK(strstr(g_log, "too old") != NULL);

    /* The caller waits no longer than that in all, and not at all when nobody listens. */
    time_t start = time(NULL);
    mx_ime_ready_ms = 300;
    expect("adb server says nothing", &silent, LU_BU, 1, MODAVD_E_UNSUPPORTED, "", 0);
    mx_ime_ready_ms = 5000;
    fake_ime* f = (fake_ime*)malloc(sizeof(*f));
    if (f && fake_ime_start(f) == 0) {
        fake_ime_stop(f);
        for (int i = 0; i < 3; ++i) CHECK(mx_ime_type(f->port, CONSOLE, LU_BU, 1) == MODAVD_E_UNSUPPORTED);
    }
    CHECK(time(NULL) - start <= 2);
    free(f);
}

/* Long text goes in several frames, never cut inside a character. */
static void test_long_text(void)
{
    enum { kChars = 11000 }; /* three bytes each: 16384 is not a multiple of three */
    char* text = (char*)malloc(kChars * 3 + 1);
    char* want = (char*)malloc(kChars * 3 + 16);
    static const fake_ime_ways ok = { 0 };
    if (text && want) {
        for (int i = 0; i < kChars; ++i) memcpy(text + 3 * i, "\xe4\xb8\xad", 3);
        text[kChars * 3] = '\0';
        snprintf(want, kChars * 3 + 16, "C%.16383s|C%.16383s|C%s|", text, text, text + 2 * 16383);
        expect("long text", &ok, text, 1, MODAVD_OK, want, 1);
    }
    free(text);
    free(want);
}

static void test_adb_port(void)
{
    CHECK(mx_adb_port_of("{\n  \"portBase\": 31100,\n  \"adbServerPort\": 31199,\n  \"scriptAdbServerPort\": 31198\n}") == 31199);
    CHECK(mx_adb_port_of("{\"scriptAdbServerPort\": 31198}") == 20050);
    CHECK(mx_adb_port_of("{\"adbServerPort\" : \"20089\"}") == 20089);
    CHECK(mx_adb_port_of("{\"adbServerPort\": 5037}") == 20050);
    CHECK(mx_adb_port_of("{\"adbServerPort\": 80}") == 20050);
    CHECK(mx_adb_port_of("{\"adbServerPort\": null}") == 20050);
    CHECK(mx_adb_port_of("{\"adbServerPort\"") == 20050);
    CHECK(mx_adb_port_of("") == 20050);
}

int main(void)
{
#ifdef _WIN32
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
#endif
    modavd_set_log(log_sink, NULL);
    test_text();
    test_long_text();
    test_adb_port();
#ifdef _WIN32
    WSACleanup();
#endif
    if (g_failures) {
        fprintf(stderr, "%d check(s) failed\n", g_failures);
        return 1;
    }
    printf("test_ime: all passed\n");
    return 0;
}
