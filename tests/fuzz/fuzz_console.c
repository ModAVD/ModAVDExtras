/*
 * Fuzz target: whatever a console port may answer, in pieces of any size, cut
 * off anywhere. console.c is compiled into this file with its socket calls
 * replaced, so no port is opened.
 *
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "mx_internal.h"

#define TOKEN "fuzz-auth-token"
#define TYPED "~Q~" /* starts every typed text, to find it in the log */

#define REQUIRE(cond)                                                                                                 \
    do {                                                                                                              \
        if (!(cond)) {                                                                                                \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #cond);                                                \
            abort();                                                                                                  \
        }                                                                                                             \
    } while (0)

/* A session's answers, split at 0xFF: the first is the greeting, every line
 * sent opens the next one, as a console answers only what it was asked. What
 * was not read of an answer is gone, and past its end nothing comes. */
#define NEXT_ANSWER 0xFF

static struct {
    const uint8_t* rest; /* the answers not opened yet */
    size_t rest_size;
    int whole;           /* rest is a single answer, 0xFF and all */
    const uint8_t* in;   /* the open answer */
    size_t left;
    unsigned step;  /* 0: as much as fits; else pieces of 1 to 5 bytes */
    unsigned calls;
    int time_out;   /* at the end of the input: 1 a timeout, 0 a closed connection */
} g_feed;

static void next_answer(void)
{
    const uint8_t* end = g_feed.whole || !g_feed.rest_size
                             ? NULL
                             : (const uint8_t*)memchr(g_feed.rest, NEXT_ANSWER, g_feed.rest_size);
    g_feed.in = g_feed.rest;
    g_feed.left = end ? (size_t)(end - g_feed.rest) : g_feed.rest_size;
    size_t used = g_feed.left + (end ? 1 : 0);
    g_feed.rest += used;
    g_feed.rest_size -= used;
}

static void feed(const uint8_t* in, size_t size, int whole, unsigned step, int time_out)
{
    g_feed.rest = in;
    g_feed.rest_size = size;
    g_feed.whole = whole;
    g_feed.left = 0;
    g_feed.step = step;
    g_feed.calls = 0;
    g_feed.time_out = time_out;
}

static int fake_socket(int family, int type, int protocol)
{
    (void)family;
    (void)type;
    (void)protocol;
    return 3;
}

static int fake_connect(int s, const struct sockaddr* addr, socklen_t len)
{
    (void)s;
    (void)addr;
    (void)len;
    next_answer();
    return 0;
}

static int fake_setsockopt(int s, int level, int name, const void* value, socklen_t len)
{
    (void)s;
    (void)level;
    (void)name;
    (void)value;
    (void)len;
    return 0;
}

static int fake_close(int s)
{
    (void)s;
    return 0;
}

static ssize_t fake_recv(int s, void* buf, size_t cap, int flags)
{
    (void)s;
    (void)flags;
    REQUIRE(cap > 0);
    size_t n = g_feed.left < cap ? g_feed.left : cap;
    if (!n) {
        errno = EAGAIN;
        return g_feed.time_out ? -1 : 0;
    }
    if (g_feed.step) {
        size_t piece = 1 + (g_feed.step * ++g_feed.calls) % 5;
        n = n < piece ? n : piece;
    }
    memcpy(buf, g_feed.in, n);
    g_feed.in += n;
    g_feed.left -= n;
    return (ssize_t)n;
}

/* One command per line: text from a caller must not smuggle in a second one. */
static ssize_t fake_send(int s, const void* buf, size_t n, int flags)
{
    (void)s;
    (void)flags;
    const char* line = (const char*)buf;
    REQUIRE(n >= 2 && line[n - 2] == '\r' && line[n - 1] == '\n');
    REQUIRE(!memchr(line, '\r', n - 2) && !memchr(line, '\n', n - 2));
    if (n != 6 || memcmp(line, "quit", 4) != 0) { /* nobody waits for an answer to that */
        next_answer();
    }
    return (ssize_t)n;
}

#define socket(a, b, c) fake_socket(a, b, c)
#define connect(a, b, c) fake_connect(a, b, c)
#define setsockopt(a, b, c, d, e) fake_setsockopt(a, b, c, d, e)
#define close(a) fake_close(a)
#define recv(a, b, c, d) fake_recv(a, b, c, d)
#define send(a, b, c, d) fake_send(a, b, c, d)
#include "../../src/console.c"
#undef socket
#undef connect
#undef setsockopt
#undef close
#undef recv
#undef send

static void check_log(int level, const char* msg, void* user)
{
    (void)level;
    (void)user;
    REQUIRE(!strstr(msg, TOKEN) && !strstr(msg, TYPED));
    REQUIRE(!strstr(msg, "event text ~") && !strstr(msg, "event text Q") &&
            !strstr(msg, "event text a") && !strstr(msg, "event text b") && !strstr(msg, "event text c"));
}

static mx_video_info g_frame = { 1280, 720, 60, 7, 1 };

static int open_handle(struct modavd_instance* h)
{
    memset(h, 0, sizeof(*h));
    h->shm.view = (const uint8_t*)&g_frame;
    h->shm.size = sizeof(g_frame);
    h->input = mx_input_create(5554);
    return h->input != NULL;
}

#define S "\xff"
#define HELLO "Android Console\r\nOK\r\n" S "OK\r\n" S
#define HAS_KEY "KO: usage: event key <code> <0|1>\r\n" S
#define IME_ON "connected=1\r\nactive=1\r\nOK\r\n" S
#define IME_OFF "connected=1\r\nactive=0\r\nOK\r\n" S

/* Ordinary sessions with their results, in one piece and in small ones. If
 * these do not reach the commands, the fuzzing below does not either. */
static void known_sessions(void)
{
    static const struct {
        const char* answers;
        int op; /* 0 capabilities, 1 key BACK, 2 text, 3 text beyond ASCII, 4 touch */
        int want;
    } kSessions[] = {
        { HELLO HAS_KEY, 0, MODAVD_CAP_KEY },
        { HELLO "help\r\nKO:  bad sub-command\r\n", 0, 0 },
        { HELLO HAS_KEY "OK\r\n", 1, MODAVD_OK },
        { HELLO HAS_KEY "KO: refused\r\n", 1, MODAVD_E_IO },
        { HELLO IME_ON "OK\r\n", 2, MODAVD_OK },
        { HELLO IME_ON "KO: refused\r\n", 2, MODAVD_E_IO },
        { HELLO IME_ON "OK\r\n", 3, MODAVD_OK },
        /* Six typed characters, one independently acknowledged command each. */
        { HELLO IME_OFF "OK\r\n" S "OK\r\n" S "OK\r\n" S "OK\r\n" S "OK\r\n" S "OK\r\n", 2, MODAVD_OK },
        { HELLO IME_OFF, 3, MODAVD_E_UNSUPPORTED },
        /* what comes after the status line is not part of the answer */
        { HELLO "connected=1\r\nOK\r\nactive=1\r\n" S, 3, MODAVD_E_UNSUPPORTED },
        { HELLO "OK\r\n", 4, MODAVD_OK },
        { HELLO "KO: refused\r\n", 4, MODAVD_E_IO },
        { "Android Console\r\nOK\r\n" S "KO: bad token\r\n", 0, 0 },
        { "Android Console\r\nOK\r\n" S "KO: bad token\r\n", 1, MODAVD_E_IO },
        { "KO: go away\r\n", 4, MODAVD_E_IO },
        { "", 4, MODAVD_E_NO_REPLY },
        { HELLO, 4, MODAVD_E_NO_REPLY },
        /* the session breaks and the second one answers */
        { HELLO S HELLO "OK\r\n", 4, MODAVD_OK },
    };
    for (size_t i = 0; i < sizeof(kSessions) / sizeof(kSessions[0]); ++i) {
        for (unsigned step = 0; step < 5; ++step) {
            struct modavd_instance h;
            REQUIRE(open_handle(&h));
            feed((const uint8_t*)kSessions[i].answers, strlen(kSessions[i].answers), 0, step, 0);
            int got;
            switch (kSessions[i].op) {
            case 0: got = (int)mx_input_capabilities(h.input); break;
            case 1: got = modavd_key(&h, 0, 4, 1); break;
            case 2: got = modavd_input_text(&h, TYPED "abc"); break;
            case 3: got = modavd_input_text(&h, TYPED "\xe4\xb8\xad"); break;
            default: got = modavd_touch_down(&h, 0, 0, 1, 1, 0); break;
            }
            if (got != kSessions[i].want) {
                fprintf(stderr, "session %zu, step %u: got %d, want %d\n", i, step, got, kSessions[i].want);
                abort();
            }
            mx_input_destroy(h.input);
        }
    }
}

int LLVMFuzzerInitialize(int* argc, char*** argv)
{
    (void)argc;
    (void)argv;
    char home[] = "/tmp/fuzz-console-XXXXXX";
    REQUIRE(mkdtemp(home));
    char path[128];
    snprintf(path, sizeof(path), "%s/.emulator_console_auth_token", home);
    FILE* f = fopen(path, "wb");
    REQUIRE(f && fputs(TOKEN "\n", f) >= 0 && fclose(f) == 0);
    REQUIRE(setenv("HOME", home, 1) == 0);
    modavd_set_log(check_log, NULL);
    known_sessions();
    return 0;
}

/* The answer to one command, by the lines alone; *end is where it ends. */
static int expected(const uint8_t* in, size_t size, size_t* end)
{
    size_t limit = size < 4095 ? size : 4095, line = 0;
    for (size_t i = 0; i < limit; ++i) {
        if (in[i] != '\n') {
            continue;
        }
        size_t n = i - line;
        if (n && in[i - 1] == '\r') {
            --n;
        }
        *end = i + 1;
        if (n >= 2 && (n == 2 || in[line + 2] == ':' || in[line + 2] == ' ')) {
            if (in[line] == 'O' && in[line + 1] == 'K') {
                return MODAVD_OK;
            }
            if (in[line] == 'K' && in[line + 1] == 'O') {
                return MODAVD_E_IO;
            }
        }
        line = i + 1;
    }
    return MODAVD_E_NO_REPLY;
}

static void check_query(const uint8_t* in, size_t size, unsigned step, int time_out, size_t cap)
{
    mx_console c = { 3, 5554 };
    char* reply = (char*)malloc(cap ? cap : 1);
    if (!reply) {
        return;
    }
    feed(in, size, 1, step, time_out);
    int rc = mx_console_query(&c, "event key", reply, cap);
    size_t end = 0;
    REQUIRE(rc == expected(in, size, &end));
    if (cap && rc != MODAVD_E_NO_REPLY) {
        /* The bytes up to the end of the status line, cut at a zero byte or at cap. */
        size_t want = strnlen((const char*)in, end);
        want = want < cap ? want : cap - 1;
        REQUIRE(strlen(reply) == want && !memcmp(reply, in, want));
    }
    REQUIRE((c.sock == -1) == (rc == MODAVD_E_NO_REPLY));
    free(reply);
}

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size)
{
    if (size < 7) {
        return 0;
    }
    int time_out = data[0] & 1;
    unsigned step = data[1];
    size_t typed = data[2] % 16;
    const uint8_t* ops = data + 3;
    data += 7;
    size -= 7;
    typed = typed < size ? typed : size;
    char text[sizeof(TYPED) + 16] = TYPED;
    memcpy(text + strlen(TYPED), data, typed); /* the rest of text is zero */
    data += typed;
    size -= typed;

    /* The same bytes mean the same, however they arrive. */
    check_query(data, size, 0, time_out, ops[0]);
    check_query(data, size, step | 1u, time_out, ops[0]);

    struct modavd_instance h;
    if (!open_handle(&h)) {
        return 0;
    }
    feed(data, size, 0, step, time_out);
    for (int i = 0; i < 4; ++i) {
        int arg = ops[i] >> 3;
        switch (ops[i] & 7) {
        case 0: modavd_capabilities(&h); break;
        case 1: modavd_key(&h, 0, arg * 4, 1); break;
        case 2: modavd_key(&h, 0, 67, arg & 1); break;
        case 3: modavd_input_text(&h, text); break;
        case 4: modavd_touch_down(&h, 0, arg % 10, arg * 41, arg * 23, 0); break;
        case 5: modavd_touch_move(&h, 0, arg % 10, -arg, 5000, 9999); break;
        case 6: modavd_touch_up(&h, 0, arg % 10); break;
        default: modavd_touch_release_all(&h); break;
        }
    }
    mx_input_destroy(h.input);
    return 0;
}
