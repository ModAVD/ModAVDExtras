/*
 * Touch input against a fake emulator console: the commands sent for each
 * action, coordinate scaling, reconnecting after the console drops, lifting
 * contacts on close, the auth line, and telling a console that does not answer
 * from one that is not there.
 *
 * Copyright 2026 qiyinxi
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "fake_frame.h"
#include "fake_ime.h"
#include "modavd_extras.h"

extern int mx_test_ime_adb_port; /* mx_internal.h */

#ifdef _WIN32
#include <winsock2.h>
#include <direct.h>
typedef SOCKET sock_t;
typedef int socklen_t;
#define BAD_SOCK INVALID_SOCKET
#define close_sock closesocket
static void sleep_ms(int ms) { Sleep((DWORD)ms); }
#else
#include <arpa/inet.h>
#include <limits.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#ifndef PATH_MAX
#define PATH_MAX 4096
#endif
typedef int sock_t;
#define BAD_SOCK (-1)
#define close_sock close
static void sleep_ms(int ms)
{
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}
#endif

#ifndef _WIN32
#include <stdatomic.h>
typedef atomic_int test_flag;
static pthread_t server_thread;
#else
typedef volatile int test_flag;
static HANDLE server_thread;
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

#define CHECK_STR(a, b)                                                                                               \
    do {                                                                                                              \
        const char *sa_ = (a), *sb_ = (b);                                                                            \
        if (strcmp(sa_, sb_) != 0) {                                                                                  \
            fprintf(stderr, "%s:%d: CHECK_STR failed:\n  got  %s\n  want %s\n", __FILE__, __LINE__, sa_, sb_);        \
            ++g_failures;                                                                                             \
        }                                                                                                             \
    } while (0)

/* ---- a fake console: replies OK to every line, records what it got ---- */

#define MAX_LINES 96

static struct {
    sock_t listener;
    int port;
    char lines[MAX_LINES][256];
    test_flag count;
    test_flag connections;
    test_flag drop_next; /* close without replying to the next command, this many times */
    test_flag segmented;
    test_flag mute;      /* take connections and read, but never answer (MUTE_*) */
    test_flag stop;
    test_flag event_key;  /* the console has "event key" */
    test_flag bad_token; /* answer KO to "auth" */
    test_flag refuse;    /* answer KO to everything but "auth" and the two questions below */
    test_flag no_ime;     /* the console has no "ime", as on ModAVD's new engine */
    test_flag ime_active; /* "ime status": the host input method is connected and a text field has the focus */
} g_con;

/* Capture each actual requested pause and the console command it follows,
 * without replacing the production sleep or relying on host timer precision. */
static struct {
    int enabled, count;
    int milliseconds[MAX_LINES], after_line[MAX_LINES];
} g_pacing;

void mx_test_keyboard_pacing_observe(int ms)
{
    if (!g_pacing.enabled) return;
    if (g_pacing.count >= MAX_LINES) {
        ++g_failures;
        return;
    }
    int index = g_pacing.count++;
    g_pacing.milliseconds[index] = ms;
    g_pacing.after_line[index] = g_con.count;
}

/* MUTE_ALL: not even the greeting, as when the whole emulator process is stopped.
 * MUTE_LINES: the greeting, then nothing. */
enum { MUTE_NONE = 0, MUTE_ALL = 1, MUTE_LINES = 2 };

/* What the library logged. */
static char g_log[8192];

static void log_sink(int level, const char* msg, void* user)
{
    (void)user;
    size_t used = strlen(g_log);
    snprintf(g_log + used, sizeof(g_log) - used, "%d %s\n", level, msg);
}

static void record(const char* line)
{
    if (g_con.count < MAX_LINES) {
        size_t n = strlen(line);
        if (n >= sizeof(g_con.lines[0])) {
            n = sizeof(g_con.lines[0]) - 1;
        }
        memcpy(g_con.lines[g_con.count], line, n);
        g_con.lines[g_con.count][n] = '\0';
        g_con.count = g_con.count + 1;
    }
}

/* Exercise line reassembly with ordinary successful protocol responses. */
static void send_reply(sock_t c, const char* text)
{
    size_t len = strlen(text), pos = 0;
    while (pos < len) {
        int bytes = (int)(len - pos);
        if (g_con.segmented && bytes > 3) bytes = 3;
        int sent = (int)send(c, text + pos, bytes, 0);
        if (sent <= 0) return;
        pos += (size_t)sent;
    }
}

static void serve_client(sock_t c)
{
    static const char kBanner[] = "Android Console: fake\r\nOK\r\n";
    if (g_con.mute != MUTE_ALL) {
        send_reply(c, kBanner);
    }
    char buf[2048];
    int len = 0;
    for (;;) {
        int n = (int)recv(c, buf + len, (int)sizeof(buf) - 1 - len, 0);
        if (n <= 0) {
            return;
        }
        len += n;
        buf[len] = '\0';
        char* eol;
        while ((eol = strstr(buf, "\r\n")) != NULL) {
            *eol = '\0';
            record(buf);
            int quit = strcmp(buf, "quit") == 0;
            int drop = !quit && strncmp(buf, "auth ", 5) != 0 && g_con.drop_next;
            int rest = len - (int)(eol + 2 - buf);
            memmove(buf, eol + 2, (size_t)rest + 1);
            len = rest;
            if (quit) {
                return;
            }
            if (g_con.mute) {
                continue;
            }
            if (drop) {
                g_con.drop_next = g_con.drop_next - 1;
                return;
            }
            const char* reply = "OK\r\n";
            const char* last = g_con.lines[g_con.count - 1];
            if (strncmp(last, "event key", 9) == 0 && !g_con.event_key) {
                reply = "allows you to send fake hardware events to the kernel\r\nKO:  bad sub-command\r\n";
            }
            else if (strcmp(last, "event key") == 0) {
                reply = "KO: usage: event key <code> <0|1>\r\n";
            }
            else if (g_con.no_ime && strncmp(last, "ime ", 4) == 0) {
                reply = "KO: unknown command, try 'help'\r\n";
            }
            else if (strcmp(last, "ime status") == 0) {
                reply = g_con.ime_active ? "connected=1\r\nversion=1\r\ntextmode=0\r\nactive=1\r\nOK\r\n"
                                         : "connected=1\r\nversion=1\r\ntextmode=0\r\nactive=0\r\nOK\r\n";
            }
            else if (g_con.bad_token && strncmp(last, "auth ", 5) == 0) {
                reply = "KO: authentication token does not match\r\n";
            }
            else if (g_con.refuse && strncmp(last, "auth ", 5) != 0) {
                reply = "KO: refused\r\n";
            }
            send_reply(c, reply);
        }
    }
}

#ifdef _WIN32
static DWORD WINAPI server_main(LPVOID arg)
#else
static void* server_main(void* arg)
#endif
{
    (void)arg;
    while (!g_con.stop) {
        sock_t c = accept(g_con.listener, NULL, NULL);
        if (c == BAD_SOCK || g_con.stop) {
            if (c != BAD_SOCK) {
                close_sock(c);
            }
            break;
        }
        g_con.connections = g_con.connections + 1;
        serve_client(c);
        close_sock(c);
    }
    return 0;
}

static int start_console(void)
{
    memset(&g_con, 0, sizeof(g_con));
    g_con.listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (g_con.listener == BAD_SOCK) {
        return -1;
    }
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t alen = sizeof(addr);
    if (bind(g_con.listener, (struct sockaddr*)&addr, sizeof(addr)) != 0 || listen(g_con.listener, 4) != 0 ||
        getsockname(g_con.listener, (struct sockaddr*)&addr, &alen) != 0) {
        return -1;
    }
    g_con.port = ntohs(addr.sin_port);
#ifdef _WIN32
    server_thread = CreateThread(NULL, 0, server_main, NULL, 0, NULL);
    if (!server_thread) {
        return -1;
    }
#else
    if (pthread_create(&server_thread, NULL, server_main, NULL) != 0) {
        return -1;
    }
#endif
    return 0;
}

static void stop_console(void)
{
    g_con.stop = 1;
    /* Wake the blocked accept() with a connection of our own. */
    sock_t s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((unsigned short)g_con.port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    connect(s, (struct sockaddr*)&addr, sizeof(addr));
    close_sock(s);
#ifdef _WIN32
    WaitForSingleObject(server_thread, INFINITE);
    CloseHandle(server_thread);
#else
    pthread_join(server_thread, NULL);
#endif
    close_sock(g_con.listener);
}

/* Waits until the console has recorded n lines (the "quit" of a close is not replied to). */
static int wait_lines(int n)
{
    for (int i = 0; i < 200 && g_con.count < n; ++i) {
        sleep_ms(10);
    }
    return g_con.count;
}

/* Points the console auth token at a file holding "secret". */
static int use_auth_token(void)
{
    static const char kHome[] = "test_input_home";
#ifdef _WIN32
    _mkdir(kHome);
    char full[1024];
    if (!_fullpath(full, kHome, sizeof(full)) || _putenv_s("USERPROFILE", full) != 0) {
        return -1;
    }
#else
    mkdir(kHome, 0700);
    /* realpath() needs PATH_MAX bytes (4096 on Linux); fortified glibc aborts on less. */
    char full[PATH_MAX];
    if (!realpath(kHome, full) || setenv("HOME", full, 1) != 0) {
        return -1;
    }
#endif
    char path[sizeof(full) + 64];
    snprintf(path, sizeof(path), "%s/.emulator_console_auth_token", full);
    FILE* f = fopen(path, "wb");
    if (!f) {
        return -1;
    }
    fputs("secret\n", f);
    fclose(f);
    return 0;
}

/* ---- tests ---- */

static void test_axis_and_commands(void)
{
    CHECK_EQ(mx_touch_axis(0, 1280), 0);
    CHECK_EQ(mx_touch_axis(-5, 1280), 0);
    CHECK_EQ(mx_touch_axis(640, 1280), 16383);
    CHECK_EQ(mx_touch_axis(1100, 1280), 28159); /* what the emulator sent for "event mouse 1100 ..." */
    CHECK_EQ(mx_touch_axis(1279, 1280), 32741);
    CHECK_EQ(mx_touch_axis(5000, 1280), 32741); /* clamped to the last pixel */
    CHECK_EQ(mx_touch_axis(10, 0), 0);

    char buf[256];
    CHECK(mx_touch_command(buf, sizeof(buf), MX_TOUCH_DOWN, 2, 100, 200, 1024) > 0);
    CHECK_STR(buf, "event send 3:47:2 3:57:2 3:53:100 3:54:200 3:58:1024 3:48:1280 3:49:1280 0:0:0");
    CHECK(mx_touch_command(buf, sizeof(buf), MX_TOUCH_MOVE, 2, 300, 400, 512) > 0);
    CHECK_STR(buf, "event send 3:47:2 3:53:300 3:54:400 3:58:512 0:0:0");
    CHECK(mx_touch_command(buf, sizeof(buf), MX_TOUCH_UP, 2, 0, 0, 0) > 0);
    CHECK_STR(buf, "event send 3:47:2 3:58:0 3:57:-1 0:0:0");
    CHECK_EQ(mx_touch_command(buf, 10, MX_TOUCH_DOWN, 0, 1, 1, 1), -1);
    CHECK_EQ(mx_touch_command(buf, sizeof(buf), 9, 0, 1, 1, 1), -1);
}

static void test_touch_session(void)
{
    if (start_console() != 0 || use_auth_token() != 0) {
        fprintf(stderr, "fake console setup failed\n");
        ++g_failures;
        return;
    }
    fake_frame f;
    if (fake_frame_create(&f, g_con.port, 1280, 720, 1280, 720) != 0) {
        fprintf(stderr, "fake frame setup failed\n");
        ++g_failures;
        stop_console();
        return;
    }

    modavd_open_params p;
    memset(&p, 0, sizeof(p));
    p.size = sizeof(p);
    p.console_port = g_con.port;
    p.flags = MODAVD_OPEN_NO_START;
    modavd_handle h = NULL;
    CHECK_EQ(modavd_open(&p, &h), MODAVD_OK);
    if (!h) {
        fake_frame_destroy(&f);
        stop_console();
        return;
    }
    CHECK_EQ(g_con.connections, 0); /* the session opens on the first touch */

    /* tap at the centre: auth, down, up on one session */
    CHECK_EQ(modavd_touch_down(h, 0, 0, 640, 360, 0), MODAVD_OK);
    CHECK_EQ(modavd_touch_up(h, 0, 0), MODAVD_OK);
    CHECK_EQ(g_con.connections, 1);
    CHECK_EQ(g_con.count, 3);
    CHECK_STR(g_con.lines[0], "auth secret");
    CHECK_STR(g_con.lines[1], "event send 3:47:0 3:57:0 3:53:16383 3:54:16383 3:58:1024 3:48:1280 3:49:1280 0:0:0");
    CHECK_STR(g_con.lines[2], "event send 3:47:0 3:58:0 3:57:-1 0:0:0");

    /* lifting it again sends nothing; moving a lifted contact is an error */
    CHECK_EQ(modavd_touch_up(h, 0, 0), MODAVD_OK);
    CHECK_EQ(modavd_touch_move(h, 0, 0, 1, 1, 0), MODAVD_E_INVALID);
    CHECK_EQ(g_con.count, 3);

    /* arguments */
    CHECK_EQ(modavd_touch_down(h, 0, MX_MAX_CONTACTS, 1, 1, 0), MODAVD_E_INVALID);
    CHECK_EQ(modavd_touch_down(h, 0, -1, 1, 1, 0), MODAVD_E_INVALID);
    CHECK_EQ(modavd_touch_down(h, 1, 0, 1, 1, 0), MODAVD_E_UNSUPPORTED);
    CHECK_EQ(modavd_touch_down(NULL, 0, 0, 1, 1, 0), MODAVD_E_INVALID);
    CHECK_EQ(g_con.count, 3);

    /* a swipe with its own pressure, clamped to the screen; pressing again moves */
    CHECK_EQ(modavd_touch_down(h, 0, 3, 100, 100, 500), MODAVD_OK);
    CHECK_EQ(modavd_touch_move(h, 0, 3, 5000, 719, 0), MODAVD_OK);
    CHECK_EQ(modavd_touch_down(h, 0, 3, 640, 360, 0), MODAVD_OK);
    CHECK_STR(g_con.lines[3], "event send 3:47:3 3:57:3 3:53:2559 3:54:4550 3:58:500 3:48:1280 3:49:1280 0:0:0");
    CHECK_STR(g_con.lines[4], "event send 3:47:3 3:53:32741 3:54:32721 3:58:1024 0:0:0");
    CHECK_STR(g_con.lines[5], "event send 3:47:3 3:53:16383 3:54:16383 3:58:1024 0:0:0");

    /* two fingers, then release all lifts both */
    CHECK_EQ(modavd_touch_down(h, 0, 1, 10, 10, 0), MODAVD_OK);
    CHECK_EQ(modavd_touch_release_all(h), MODAVD_OK);
    CHECK_EQ(g_con.count, 9);
    CHECK_STR(g_con.lines[7], "event send 3:47:1 3:58:0 3:57:-1 0:0:0");
    CHECK_STR(g_con.lines[8], "event send 3:47:3 3:58:0 3:57:-1 0:0:0");

    /* nothing published yet: no size to scale with */
    fake_frame_set_size(&f, 0, 0);
    CHECK_EQ(modavd_touch_down(h, 0, 0, 1, 1, 0), MODAVD_E_NOT_READY);
    fake_frame_set_size(&f, 1280, 720);
    CHECK_EQ(g_con.count, 9);

    /* the console drops the session mid-command: reconnect once and resend */
    g_con.drop_next = 1;
    CHECK_EQ(modavd_touch_down(h, 0, 4, 0, 0, 0), MODAVD_OK);
    CHECK_EQ(g_con.connections, 2);
    CHECK_EQ(g_con.count, 12);
    CHECK_STR(g_con.lines[9], g_con.lines[11]);
    CHECK_STR(g_con.lines[10], "auth secret");

    /* closing lifts contact 4, then quits */
    modavd_close(h);
    CHECK_EQ(wait_lines(14), 14);
    CHECK_STR(g_con.lines[12], "event send 3:47:4 3:58:0 3:57:-1 0:0:0");
    CHECK_STR(g_con.lines[13], "quit");

    fake_frame_destroy(&f);
    stop_console();
}

static void test_key_and_text_commands(void)
{
    CHECK_EQ(mx_key_linux_code(4), 158);   /* BACK */
    CHECK_EQ(mx_key_linux_code(3), 102);   /* HOME: the goldfish keyboard layout, not Generic.kl */
    CHECK_EQ(mx_key_linux_code(66), 28);   /* ENTER */
    CHECK_EQ(mx_key_linux_code(29), 30);   /* A */
    CHECK_EQ(mx_key_linux_code(187), 580); /* APP_SWITCH */
    CHECK_EQ(mx_key_linux_code(111), 1);   /* ESCAPE: the Esc key */
    CHECK_EQ(mx_key_linux_code(112), 0);   /* FORWARD_DEL: not on that keyboard */
    CHECK_EQ(mx_key_linux_code(9999), 0);
    CHECK_EQ(mx_key_char(29), 'a');
    CHECK_EQ(mx_key_char(7), '0');
    CHECK_EQ(mx_key_char(66), '\n');
    CHECK_EQ(mx_key_char(4), 0);

    CHECK(mx_text_is_keyboard("Ab1 ~\n\t"));
    CHECK(!mx_text_is_keyboard("caf\xc3\xa9"));

    /* a few characters per command; spaces, tabs, line ends and '\' escaped */
    char buf[64];
    const char* p = "ab cd\\\n\te";
    static const char* const escaped[] = {
        "event text a", "event text b", "event text \\x20", "event text c",
        "event text d", "event text \\\\", "event text \\n", "event text \\x09", "event text e"
    };
    for (size_t i = 0; i < sizeof(escaped) / sizeof(*escaped); ++i) {
        CHECK(mx_text_keyboard_command(buf, sizeof(buf), &p) > 0);
        CHECK_STR(buf, escaped[i]);
    }
    CHECK_EQ(mx_text_keyboard_command(buf, sizeof(buf), &p), 0);
    p = "abcd";
    CHECK_EQ(mx_text_keyboard_command(buf, 12, &p), -1);

    /* commits stop at a line end, which is taken with them */
    char big[MX_CONSOLE_LINE_MAX + 1];
    int newline = 0;
    p = "\xe4\xb8\xad\xe6\x96\x87 a\n\nb";
    CHECK(mx_text_commit_command(big, sizeof(big), &p, &newline) > 0);
    CHECK_STR(big, "ime commit \xe4\xb8\xad\xe6\x96\x87 a");
    CHECK_EQ(newline, 1);
    CHECK_EQ(mx_text_commit_command(big, sizeof(big), &p, &newline), 0);
    CHECK_EQ(newline, 1);
    CHECK(mx_text_commit_command(big, sizeof(big), &p, &newline) > 0);
    CHECK_STR(big, "ime commit b");
    CHECK_EQ(newline, 0);
    CHECK_EQ(*p, '\0');

    /* a long text is cut between characters, never inside one */
    char longtext[MX_COMMIT_CHUNK + 8];
    memset(longtext, 'x', MX_COMMIT_CHUNK - 1);
    memcpy(longtext + MX_COMMIT_CHUNK - 1, "\xe4\xb8\xad!", 5);
    p = longtext;
    CHECK_EQ(mx_text_commit_command(big, sizeof(big), &p, &newline), 11 + MX_COMMIT_CHUNK - 1);
    CHECK_EQ(newline, 0);
    CHECK(mx_text_commit_command(big, sizeof(big), &p, &newline) > 0);
    CHECK_STR(big, "ime commit \xe4\xb8\xad!");

    /* not UTF-8: continuation bytes only. Every call must take some of them,
     * or modavd_input_text() never returns. */
    char broken[2 * MX_COMMIT_CHUNK + 8];
    memset(broken, 0x80, sizeof(broken) - 1);
    broken[sizeof(broken) - 1] = '\0';
    p = broken;
    CHECK_EQ(mx_text_commit_command(big, sizeof(big), &p, &newline), 11 + MX_COMMIT_CHUNK);
    CHECK_EQ(p - broken, MX_COMMIT_CHUNK);
}

/* Opens a handle on the fake console and frame; NULL (and a failure counted) if that fails. */
static modavd_handle open_fake(fake_frame* f)
{
    if (start_console() != 0 || use_auth_token() != 0) {
        fprintf(stderr, "fake console setup failed\n");
        ++g_failures;
        return NULL;
    }
    if (fake_frame_create(f, g_con.port, 1280, 720, 1280, 720) != 0) {
        fprintf(stderr, "fake frame setup failed\n");
        ++g_failures;
        stop_console();
        return NULL;
    }
    modavd_open_params p;
    memset(&p, 0, sizeof(p));
    p.size = sizeof(p);
    p.console_port = g_con.port;
    p.flags = MODAVD_OPEN_NO_START;
    modavd_handle h = NULL;
    CHECK_EQ(modavd_open(&p, &h), MODAVD_OK);
    if (!h) {
        fake_frame_destroy(f);
        stop_console();
    }
    return h;
}

/* An emulator without "event key": characters through the keyboard, editing keys and other text through the
 * input method while a text field has the focus. */
static void test_keys_and_text_old_emulator(void)
{
    fake_frame f;
    modavd_handle h = open_fake(&f);
    if (!h) {
        return;
    }
    uint32_t caps = modavd_capabilities(h);
    CHECK(caps & MODAVD_CAP_TOUCH);
    CHECK(caps & MODAVD_CAP_TEXT);
    CHECK(!(caps & MODAVD_CAP_KEY));
    CHECK_STR(g_con.lines[1], "event key"); /* asked once */
    CHECK_EQ(g_con.count, 2);

    /* no text field: a character key types, BACK and DEL cannot be sent */
    CHECK_EQ(modavd_key(h, 0, 66, 1), MODAVD_OK);
    CHECK_STR(g_con.lines[2], "event text \\n");
    CHECK_EQ(modavd_key(h, 0, 66, 0), MODAVD_OK); /* the press already released it */
    CHECK_EQ(g_con.count, 3);
    CHECK_EQ(modavd_key(h, 0, 4, 1), MODAVD_E_UNSUPPORTED);
    CHECK_EQ(g_con.count, 3);
    CHECK_EQ(modavd_key(h, 0, 67, 1), MODAVD_E_UNSUPPORTED);
    CHECK_STR(g_con.lines[3], "ime status");
    CHECK_EQ(modavd_key(h, 1, 66, 1), MODAVD_E_UNSUPPORTED);
    CHECK_EQ(modavd_key(h, 0, 0, 1), MODAVD_E_INVALID);
    CHECK_EQ(g_con.count, 4);

    /* No text field: each ASCII character is one acknowledged console command
     * followed by the measured 8 ms pause, including the final character.
     * Independent literals ensure an accidental change to the constants or
     * loop is not silently accepted by recomputing the oracle from them. */
    memset(&g_pacing, 0, sizeof(g_pacing));
    g_pacing.enabled = 1;
    CHECK_EQ(modavd_input_text(h, "hello you"), MODAVD_OK);
    g_pacing.enabled = 0;
    CHECK_STR(g_con.lines[4], "ime status");
    static const char* const typed[] = {
        "event text h", "event text e", "event text l", "event text l",
        "event text o", "event text \\x20", "event text y", "event text o", "event text u"
    };
    CHECK_EQ(g_pacing.count, 9);
    for (int i = 0; i < 9; ++i) {
        CHECK_STR(g_con.lines[5 + i], typed[i]);
        CHECK_EQ(g_pacing.milliseconds[i], 8);
        CHECK_EQ(g_pacing.after_line[i], 6 + i);
    }
    CHECK_EQ(modavd_input_text(h, "\xe4\xb8\xad"), MODAVD_E_UNSUPPORTED);
    CHECK_STR(g_con.lines[14], "ime status");
    CHECK_EQ(g_con.count, 15);
    CHECK_EQ(modavd_input_text(h, "a\x01"), MODAVD_E_INVALID);
    CHECK_EQ(modavd_input_text(h, NULL), MODAVD_E_INVALID);
    CHECK_EQ(modavd_input_text(h, ""), MODAVD_OK);
    CHECK_EQ(g_con.count, 15);

    /* IME handles a focusable text field as before, with no keyboard pacing. */
    g_con.ime_active = 1;
    memset(&g_pacing, 0, sizeof(g_pacing));
    g_pacing.enabled = 1;
    CHECK_EQ(modavd_input_text(h, "\xe4\xb8\xad a\nb"), MODAVD_OK);
    g_pacing.enabled = 0;
    CHECK_EQ(g_pacing.count, 0);
    CHECK_STR(g_con.lines[16], "ime commit \xe4\xb8\xad a");
    CHECK_STR(g_con.lines[17], "ime key 66");
    CHECK_STR(g_con.lines[18], "ime commit b");
    CHECK_EQ(modavd_key(h, 0, 67, 1), MODAVD_OK);
    CHECK_STR(g_con.lines[20], "ime key 67");
    CHECK_EQ(modavd_key(h, 0, 67, 0), MODAVD_OK);
    CHECK_EQ(g_con.count, 22); /* the release asked for the status and sent nothing */

    modavd_close(h);
    fake_frame_destroy(&f);
    stop_console();
}

/* ModAVD's new engine has no "ime" on the console: text goes to the input method directly. ASCII falls back to the
 * keyboard when that takes nothing, but not when a part of it may have arrived. */
static void test_text_new_engine(void)
{
    fake_frame f;
    modavd_handle h = open_fake(&f);
    if (!h) {
        return;
    }
    g_con.no_ime = 1;
    fake_ime* ime = (fake_ime*)malloc(sizeof(*ime));
    if (ime && fake_ime_start(ime) == 0) {
        mx_test_ime_adb_port = ime->port;
        CHECK_EQ(modavd_input_text(h, "\xe5\x90\x95 a"), MODAVD_OK);
        CHECK_EQ(modavd_input_text(h, "b"), MODAVD_OK);
        fake_ime_set(ime, (fake_ime_ways){ .unconfirmed = 1 });
        CHECK_EQ(modavd_input_text(h, "c"), MODAVD_E_NO_REPLY);
        int lines = g_con.count;
        CHECK_STR(g_con.lines[lines - 1], "ime status"); /* nothing on the keyboard */
        fake_ime_set(ime, (fake_ime_ways){ .focus_after_ms = -1 });
        CHECK_EQ(modavd_input_text(h, "d"), MODAVD_OK);
        CHECK_STR(g_con.lines[lines + 1], "event text d");
        CHECK_EQ(modavd_input_text(h, "\xe5\x90\x95"), MODAVD_E_UNSUPPORTED);
        fake_ime_stop(ime);
        CHECK_STR(ime->got, "C\xe5\x90\x95 a|Cb|Cc|");
        /* the adb server is gone */
        CHECK_EQ(modavd_input_text(h, "\xe5\x90\x95"), MODAVD_E_UNSUPPORTED);
        CHECK_EQ(modavd_input_text(h, "e"), MODAVD_OK);
        CHECK_STR(g_con.lines[g_con.count - 1], "event text e");
        mx_test_ime_adb_port = 0;
    }
    free(ime);
    modavd_close(h);
    fake_frame_destroy(&f);
    stop_console();
}

/* An emulator with "event key": every key is a real press and release. */
static void test_keys_new_emulator(void)
{
    fake_frame f;
    modavd_handle h = open_fake(&f);
    if (!h) {
        return;
    }
    g_con.event_key = 1;
    CHECK_EQ(modavd_key(h, 0, 4, 1), MODAVD_OK);
    CHECK_EQ(modavd_key(h, 0, 4, 0), MODAVD_OK);
    CHECK_STR(g_con.lines[1], "event key");
    CHECK_STR(g_con.lines[2], "event key 158 1");
    CHECK_STR(g_con.lines[3], "event key 158 0");
    CHECK_EQ(modavd_key(h, 0, 66, 1), MODAVD_OK);
    CHECK_STR(g_con.lines[4], "event key 28 1");
    CHECK_EQ(modavd_key(h, 0, 9999, 1), MODAVD_E_UNSUPPORTED);
    CHECK_EQ(g_con.count, 5);
    CHECK(modavd_capabilities(h) & MODAVD_CAP_KEY);
    CHECK_EQ(g_con.count, 5); /* not asked again on this session */

    modavd_close(h);
    fake_frame_destroy(&f);
    stop_console();
}

/* The console port takes connections but nothing answers, as while a crashing
 * emulator writes its dump: MODAVD_E_NO_REPLY after exactly one reconnect.
 * Nothing listening at all stays MODAVD_E_NOT_FOUND. */
static void test_no_reply(void)
{
    fake_frame f;
    modavd_handle h = open_fake(&f);
    if (!h) {
        return;
    }
    modavd_set_log(log_sink, NULL);
    CHECK_EQ(modavd_touch_down(h, 0, 0, 1, 1, 0), MODAVD_OK);
    CHECK_EQ(modavd_touch_up(h, 0, 0), MODAVD_OK);
    CHECK_EQ(g_con.connections, 1);
    CHECK_STR(g_log, "");

    /* the emulator stops in the middle of a session */
    g_con.mute = MUTE_ALL;
    CHECK_EQ(modavd_touch_down(h, 0, 0, 1, 1, 0), MODAVD_E_NO_REPLY);
    CHECK_EQ(g_con.connections, 2);
    CHECK(strstr(g_log, "no answer to a command in time") != NULL);
    CHECK(strstr(g_log, "no answer to the connection in time") != NULL);
    CHECK(strstr(g_log, "cannot connect") == NULL);

    /* it greets, but does not answer auth; the log never holds the token */
    g_log[0] = '\0';
    g_con.mute = MUTE_LINES;
    CHECK_EQ(modavd_touch_down(h, 0, 0, 1, 1, 0), MODAVD_E_NO_REPLY);
    CHECK_EQ(g_con.connections, 3);
    CHECK(strstr(g_log, "no answer to auth in time") != NULL);
    CHECK(strstr(g_log, "secret") == NULL);

    /* keys and text say the same */
    CHECK_EQ(modavd_key(h, 0, 4, 1), MODAVD_E_NO_REPLY);
    CHECK_EQ(modavd_input_text(h, "a"), MODAVD_E_NO_REPLY);

    /* it answers again: the same handle goes on, and the failed press left nothing down */
    g_con.mute = MUTE_NONE;
    CHECK_EQ(modavd_touch_move(h, 0, 0, 1, 1, 0), MODAVD_E_INVALID);
    CHECK_EQ(modavd_touch_down(h, 0, 0, 1, 1, 0), MODAVD_OK);
    CHECK_EQ(modavd_touch_up(h, 0, 0), MODAVD_OK);

    /* it closes every session instead of answering */
    g_log[0] = '\0';
    int connections = g_con.connections;
    g_con.drop_next = 2;
    CHECK_EQ(modavd_touch_down(h, 0, 0, 1, 1, 0), MODAVD_E_NO_REPLY);
    CHECK_EQ(g_con.connections, connections + 1);
    CHECK(strstr(g_log, "also after reconnecting") != NULL);
    CHECK(strstr(g_log, "event send") == NULL);

    /* opening an instance whose console does not answer */
    g_con.mute = MUTE_ALL;
    modavd_open_params p;
    memset(&p, 0, sizeof(p));
    p.size = sizeof(p);
    p.console_port = g_con.port;
    p.timeout_ms = 100;
    fake_frame_destroy(&f);
    modavd_handle second = NULL;
    modavd_close(h); /* it holds the mapping */
    CHECK_EQ(modavd_open(&p, &second), MODAVD_E_NO_REPLY);
    CHECK(second == NULL);

    /* nothing listens any more */
    g_con.mute = MUTE_NONE;
    stop_console();
    g_log[0] = '\0';
    CHECK_EQ(modavd_open(&p, &second), MODAVD_E_NOT_FOUND);
    CHECK(strstr(g_log, "cannot connect") != NULL);
    modavd_set_log(NULL, NULL);
}

/* The console refuses the token: no command was sent, so there is no answer to look into. */
static void test_refused_token(void)
{
    fake_frame f;
    modavd_handle h = open_fake(&f);
    if (!h) {
        return;
    }
    g_con.bad_token = 1;
    g_con.event_key = 1;
    CHECK(!(modavd_capabilities(h) & MODAVD_CAP_KEY));
    CHECK_EQ(modavd_key(h, 0, 4, 1), MODAVD_E_IO);
    CHECK_EQ(modavd_touch_down(h, 0, 0, 1, 1, 0), MODAVD_E_IO);
    CHECK_EQ(modavd_input_text(h, "a"), MODAVD_E_IO);
    for (int i = 0; i < g_con.count; ++i) {
        CHECK(strncmp(g_con.lines[i], "auth ", 5) == 0);
    }
    g_con.bad_token = 0;
    CHECK(modavd_capabilities(h) & MODAVD_CAP_KEY); /* asked again on the new session */
    modavd_close(h);
    fake_frame_destroy(&f);
    stop_console();
}

/* What the user types is not for the log, also when the emulator refuses it. */
static void test_refused_text_is_not_logged(void)
{
    fake_frame f;
    modavd_handle h = open_fake(&f);
    if (!h) {
        return;
    }
    CHECK(modavd_capabilities(h) & MODAVD_CAP_TEXT); /* establish auth and probe before counting send commands */
    g_log[0] = '\0';
    modavd_set_log(log_sink, NULL);
    g_con.refuse = 1;
    int count_before = g_con.count;
    memset(&g_pacing, 0, sizeof(g_pacing));
    g_pacing.enabled = 1;
    CHECK_EQ(modavd_input_text(h, "hunter2"), MODAVD_E_IO);
    g_pacing.enabled = 0;
    CHECK_STR(g_con.lines[g_con.count - 1], "event text h");
    CHECK_EQ(g_con.count, count_before + 2); /* status plus the first unsuccessful character */
    CHECK_EQ(g_pacing.count, 0); /* no pause or later character after a refusal */
    CHECK(strstr(g_log, "event text -> KO") != NULL);
    CHECK(strstr(g_log, "event text h") == NULL);
    g_con.ime_active = 1;
    CHECK_EQ(modavd_input_text(h, "hunter2"), MODAVD_E_IO);
    CHECK_STR(g_con.lines[g_con.count - 1], "ime commit hunter2");
    CHECK(strstr(g_log, "ime commit -> KO") != NULL);
    CHECK(strstr(g_log, "hunt") == NULL);
    modavd_set_log(NULL, NULL);
    modavd_close(h);
    fake_frame_destroy(&f);
    stop_console();
}

#ifdef _WIN32
static DWORD WINAPI ask_capabilities(LPVOID arg)
{
    modavd_capabilities((modavd_handle)arg);
    return 0;
}

static DWORD WINAPI touch_once(LPVOID arg)
{
    return (DWORD)modavd_touch_down((modavd_handle)arg, 0, 0, 1, 1, 0);
}

static HANDLE header_arrived;
static HANDLE header_continue;

static void pause_header_read(void)
{
    if (!SetEvent(header_arrived) || WaitForSingleObject(header_continue, INFINITE) != WAIT_OBJECT_0) {
        fprintf(stderr, "header-read rendezvous failed\n");
        exit(1);
    }
}

/* The emulator exits just as a touch is about to read the mapping. Pause the
 * test-only reader at that exact point. A concurrent input request must
 * complete before we unmap and let the touch acquire shm_lock. */
static void test_touch_while_unmapping(void)
{
    fake_frame f;
    modavd_handle h = open_fake(&f);
    if (!h) {
        return;
    }
    header_arrived = CreateEventW(NULL, TRUE, FALSE, NULL);
    header_continue = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!header_arrived || !header_continue) {
        fprintf(stderr, "could not create header-read rendezvous events\n");
        exit(1);
    }
    mx_test_before_header_lock = pause_header_read;
    AcquireSRWLockExclusive((PSRWLOCK)&h->shm_lock);
    HANDLE t = CreateThread(NULL, 0, touch_once, h, 0, NULL);
    if (!t || WaitForSingleObject(header_arrived, 10000) != WAIT_OBJECT_0) {
        fprintf(stderr, "touch did not reach the header-read rendezvous\n");
        exit(1);
    }
    /* The touch has reached mx_read_header but cannot proceed. If it holds
     * the input lock already, this capabilities query cannot finish. */
    HANDLE other = CreateThread(NULL, 0, ask_capabilities, h, 0, NULL);
    if (!other || WaitForSingleObject(other, 10000) != WAIT_OBJECT_0) {
        fprintf(stderr, "a touch waiting for shm_lock holds the input lock\n");
        exit(1); /* both threads may still use the handle */
    }
    CloseHandle(other);
    /* Let the touch go on while shm_lock is still held: it must wait for the
     * lock. Without it the read would run into the unmapping. */
    CHECK(SetEvent(header_continue));
    CHECK_EQ(WaitForSingleObject(t, 300), WAIT_TIMEOUT);
    mx_shm_close(&h->shm); /* as emulator_exited() does */
    ReleaseSRWLockExclusive((PSRWLOCK)&h->shm_lock);
    if (WaitForSingleObject(t, 10000) != WAIT_OBJECT_0) {
        fprintf(stderr, "the touch never came back\n");
        exit(1);
    }
    DWORD rc = 0;
    CHECK(GetExitCodeThread(t, &rc));
    CHECK_EQ((int)rc, MODAVD_E_NOT_READY);
    CloseHandle(t);
    mx_test_before_header_lock = NULL;
    CloseHandle(header_arrived);
    CloseHandle(header_continue);
    modavd_close(h);
    fake_frame_destroy(&f);
    stop_console();
}
#endif

/* One shared handle, independent capture, contact and key users; each worker
 * reports privately and the main thread observes results only after join. */
typedef struct parallel_arg { modavd_handle handle; unsigned kind; int failed; } parallel_arg;
#ifdef _WIN32
static DWORD WINAPI parallel_call(LPVOID arg)
#else
static void* parallel_call(void* arg)
#endif
{
    parallel_arg* a=arg;
    for (int i=0;i<16;++i) {
        if (a->kind == 0) {
            modavd_frame_info info={0};
            info.size=sizeof(info);
            size_t bytes=1280u*720u*4u;
            uint8_t* frame=malloc(bytes);
            if (!frame) { a->failed=1; break; }
            int rc=modavd_capture(a->handle,0,MODAVD_FMT_BGRA,0,frame,bytes,&info);
            if (rc!=MODAVD_OK || info.width!=1280 || info.height!=720 || info.stride!=5120 ||
                frame[bytes-4]!=(1279u & 255u) || frame[bytes-3]!=(719u & 255u) || frame[bytes-1]!=255)
                a->failed=1;
            free(frame);
        } else if (a->kind == 1) {
            if (modavd_touch_down(a->handle,0,0,i+1,i+2,300)!=MODAVD_OK ||
                modavd_touch_up(a->handle,0,0)!=MODAVD_OK) a->failed=1;
        } else {
            if (modavd_key(a->handle,0,66,1)!=MODAVD_OK ||
                modavd_key(a->handle,0,66,0)!=MODAVD_OK) a->failed=1;
        }
        if (a->failed) break;
    }
    return 0;
}
static void test_parallel_callers(void)
{
    fake_frame f;
    modavd_handle h=open_fake(&f);
    if (!h) return;
    g_con.segmented=1;
    g_con.event_key=1;
    CHECK(modavd_capabilities(h)&MODAVD_CAP_KEY);
#ifdef _WIN32
    HANDLE threads[3];
#else
    pthread_t threads[3];
#endif
    parallel_arg args[3];
    unsigned n=0;
    for (;n<3;++n) {
        args[n].handle=h; args[n].kind=n; args[n].failed=0;
#ifdef _WIN32
        threads[n]=CreateThread(NULL,0,parallel_call,&args[n],0,NULL);
        if (!threads[n]) { ++g_failures; break; }
#else
        if (pthread_create(&threads[n],NULL,parallel_call,&args[n])) { ++g_failures; break; }
#endif
    }
    for (unsigned j=0;j<n;++j) {
#ifdef _WIN32
        CHECK_EQ(WaitForSingleObject(threads[j],INFINITE),WAIT_OBJECT_0);
        CloseHandle(threads[j]);
#else
        CHECK_EQ(pthread_join(threads[j],NULL),0);
#endif
        CHECK_EQ(args[j].failed,0);
    }
    modavd_close(h);
    CHECK_EQ(wait_lines(67),67);
    stop_console();
    int downs=0, ups=0, keydowns=0, keyups=0;
    for (int i=0;i<g_con.count;++i) {
        const char* line=g_con.lines[i];
        if (strstr(line,"3:57:0 ")) ++downs;
        if (strstr(line,"3:57:-1 ")) ++ups;
        if (!strcmp(line,"event key 28 1")) ++keydowns;
        if (!strcmp(line,"event key 28 0")) ++keyups;
    }
    CHECK_EQ(downs,16); CHECK_EQ(ups,16); CHECK_EQ(keydowns,16); CHECK_EQ(keyups,16);
    fake_frame_destroy(&f);
}

int main(void)
{
#ifdef _WIN32
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
#endif
    test_axis_and_commands();
    test_touch_session();
    test_key_and_text_commands();
    test_keys_and_text_old_emulator();
    test_text_new_engine();
    test_keys_new_emulator();
    test_no_reply();
    test_refused_token();
    test_refused_text_is_not_logged();
#ifdef _WIN32
    test_touch_while_unmapping();
#endif
    test_parallel_callers();
#ifdef _WIN32
    WSACleanup();
#endif
    if (g_failures) {
        fprintf(stderr, "%d check(s) failed\n", g_failures);
        return 1;
    }
    printf("test_input: all passed\n");
    return 0;
}
