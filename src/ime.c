/*
 * Text for ModAVD's new engine, whose console has no "ime" command: a direct
 * connection to ModAVD's host input method in the instance (org.modavd.ime,
 * ModAVDHostIME docs/protocol-v1.md). It listens on a socket inside Android,
 * which only an adb server can reach, so this asks the one ModAVD runs for its
 * instances. Plain sockets; no adb program is started and no text is logged.
 *
 * Copyright 2027 qiyinxi
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */
#if !defined(_WIN32) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE /* dladdr() */
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mx_internal.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <windows.h>
typedef SOCKET mx_socket;
#define MX_BAD_SOCKET INVALID_SOCKET
#define mx_close_socket closesocket
#else
#include <arpa/inet.h>
#include <dlfcn.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
typedef int mx_socket;
#define MX_BAD_SOCKET (-1)
#define mx_close_socket close
#endif

/* A write to a closed connection must not raise SIGPIPE in the host process. */
#if defined(MSG_NOSIGNAL)
#define MX_SEND_FLAGS MSG_NOSIGNAL
#else
#define MX_SEND_FLAGS 0
#endif

#define MX_IME_SEND_MS 5000  /* for one write, and for the answer after the text */
#define MX_IME_FOCUS_MS 400  /* a tap on a field and the text can come so close that the focus has not moved yet */
#define MX_IME_KEY_MS 200    /* ENTER takes a longer way through the app than text: what follows it waits this long */
#define MX_IME_PAYLOAD_MAX 65536
#define MX_IME_PIECE 16384   /* bytes of text in one frame */
#define MX_IME_ID_SIZE 16

int mx_test_ime_adb_port = 0;
int mx_ime_ready_ms = 5000;

static uint64_t now_ms(void)
{
#ifdef _WIN32
    return GetTickCount64();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
#endif
}

static void pause_ms(int ms)
{
#ifdef _WIN32
    Sleep((DWORD)ms);
#else
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
#endif
}

/* ---- which adb server ---- */

int mx_adb_port_of(const char* metadata)
{
    static const char kKey[] = "\"adbServerPort\"";
    const char* p = strstr(metadata, kKey);
    if (p) {
        p += sizeof(kKey) - 1;
        p += strspn(p, " \t\r\n");
        if (*p == ':') {
            ++p;
            p += strspn(p, " \t\r\n\"");
            long port = strtol(p, NULL, 10);
            if (port >= 1024 && port <= 65535 && port != 5037) {
                return (int)port;
            }
        }
    }
    return MX_ADB_PORT_DEFAULT;
}

/* Opens <root>/mas-avd.json, this library being <root>/extras/<name>. */
static FILE* open_metadata(void)
{
#ifdef _WIN32
    static const wchar_t kName[] = L"mas-avd.json";
    wchar_t path[2048];
    HMODULE self = NULL;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCWSTR)(void*)&mx_test_ime_adb_port, &self)) {
        return NULL;
    }
    size_t cap = sizeof(path) / sizeof(path[0]);
    DWORD n = GetModuleFileNameW(self, path, (DWORD)cap);
    if (n == 0 || n >= cap) {
        return NULL;
    }
    for (int up = 0; up < 2; ++up) {
        wchar_t* cut = wcsrchr(path, L'\\');
        if (!cut) {
            return NULL;
        }
        *cut = L'\0';
    }
    size_t len = wcslen(path);
    if (len + 1 + sizeof(kName) / sizeof(kName[0]) > cap) {
        return NULL;
    }
    path[len] = L'\\';
    memcpy(path + len + 1, kName, sizeof(kName));
    return _wfopen(path, L"rb");
#else
    Dl_info info;
    char path[4096];
    if (!dladdr((void*)&mx_test_ime_adb_port, &info) || !info.dli_fname) {
        return NULL;
    }
    char* full = realpath(info.dli_fname, NULL); /* dli_fname may be relative, as dlopen() got it */
    if (!full) {
        return NULL;
    }
    int n = snprintf(path, sizeof(path), "%s", full);
    free(full);
    if (n <= 0 || (size_t)n >= sizeof(path)) {
        return NULL;
    }
    for (int up = 0; up < 2; ++up) {
        char* cut = strrchr(path, '/');
        if (!cut) {
            return NULL;
        }
        *cut = '\0';
    }
    size_t len = strlen(path);
    n = snprintf(path + len, sizeof(path) - len, "/mas-avd.json");
    if (n <= 0 || (size_t)n >= sizeof(path) - len) {
        return NULL;
    }
    return fopen(path, "rb");
#endif
}

int mx_ime_adb_port(void)
{
    if (mx_test_ime_adb_port) {
        return mx_test_ime_adb_port;
    }
    FILE* f = open_metadata();
    if (!f) {
        return 0;
    }
    enum { kMax = 4 << 20 };
    size_t cap = 65536, len = 0;
    char* text = (char*)malloc(cap + 1);
    while (text) {
        size_t n = fread(text + len, 1, cap - len, f);
        len += n;
        if (len < cap || cap >= kMax) {
            break;
        }
        cap *= 2;
        char* more = (char*)realloc(text, cap + 1);
        if (!more) {
            break;
        }
        text = more;
    }
    fclose(f);
    if (!text) {
        return 0;
    }
    text[len] = '\0';
    int port = mx_adb_port_of(text);
    free(text);
    return port;
}

/* ---- sockets ---- */

/* 1 when there is something to read (or the connection ended), 0 at the deadline. */
static int readable(mx_socket s, uint64_t deadline)
{
    uint64_t now = now_ms();
    int ms = deadline > now ? (int)(deadline - now) : 0;
#ifdef _WIN32
    WSAPOLLFD p = { s, POLLRDNORM, 0 };
    return WSAPoll(&p, 1, ms) > 0;
#else
    struct pollfd p = { s, POLLIN, 0 };
    int rc;
    while ((rc = poll(&p, 1, ms)) < 0 && errno == EINTR) {
        now = now_ms();
        ms = deadline > now ? (int)(deadline - now) : 0;
    }
    return rc > 0;
#endif
}

static int read_all(mx_socket s, void* out, size_t len, uint64_t deadline)
{
    char* p = (char*)out;
    while (len) {
        if (!readable(s, deadline)) {
            return -1;
        }
        int n = (int)recv(s, p, (int)len, 0);
        if (n <= 0) {
            return -1;
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static int write_all(mx_socket s, const void* data, size_t len)
{
    const char* p = (const char*)data;
    while (len) {
        int n = (int)send(s, p, (int)len, MX_SEND_FLAGS);
        if (n <= 0) {
            return -1;
        }
        p += n;
        len -= (size_t)n;
    }
    return 0;
}

static mx_socket dial(int port)
{
#ifdef _WIN32
    /* Windows tries a refused loopback connection again for two seconds. */
    if (!mx_console_owner_pid(port)) {
        return MX_BAD_SOCKET;
    }
#endif
    mx_socket s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == MX_BAD_SOCKET) {
        return s;
    }
#if defined(SO_NOSIGPIPE)
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
#ifdef _WIN32
    DWORD tv = MX_IME_SEND_MS;
#else
    struct timeval tv = { MX_IME_SEND_MS / 1000, 0 };
#endif
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char*)&tv, sizeof(tv));
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((unsigned short)port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(s, (struct sockaddr*)&addr, sizeof(addr)) != 0) {
        mx_close_socket(s);
        return MX_BAD_SOCKET;
    }
    return s;
}

/* One request to an adb server: four hex digits with its length, then the
 * request; the answer starts with OKAY or FAIL. */
static int adb_request(mx_socket s, const char* request, uint64_t deadline)
{
    char line[256], status[4];
    int n = snprintf(line, sizeof(line), "%04x%s", (unsigned)strlen(request), request);
    if (n <= 0 || (size_t)n >= sizeof(line) || write_all(s, line, (size_t)n) != 0 ||
        read_all(s, status, sizeof(status), deadline) != 0) {
        return -1;
    }
    return memcmp(status, "OKAY", 4) == 0 ? 0 : -1;
}

/* A connection to a service of the instance, or MX_BAD_SOCKET. */
static mx_socket open_service(int adb_port, int console_port, const char* service, uint64_t deadline)
{
    char transport[64];
    snprintf(transport, sizeof(transport), "host:transport:emulator-%d", console_port);
    mx_socket s = dial(adb_port);
    if (s != MX_BAD_SOCKET && (adb_request(s, transport, deadline) != 0 || adb_request(s, service, deadline) != 0)) {
        mx_close_socket(s);
        s = MX_BAD_SOCKET;
    }
    return s;
}

/* ---- the input method's frames ---- */

static void put_u32(uint8_t* p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static uint32_t get_u32(const uint8_t* p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static int send_frame(mx_socket s, char type, const void* fields, size_t len)
{
    uint8_t head[5];
    put_u32(head, (uint32_t)len + 1);
    head[4] = (uint8_t)type;
    return write_all(s, head, sizeof(head)) == 0 && write_all(s, fields, len) == 0 ? 0 : -1;
}

/* Reads one frame. fields gets the first cap bytes after the type, *len says
 * how many of them there were. Returns the type, or -1. */
static int read_frame(mx_socket s, uint8_t* fields, size_t cap, size_t* len, uint64_t deadline)
{
    uint8_t head[5], rest[256];
    if (read_all(s, head, sizeof(head), deadline) != 0) {
        return -1;
    }
    uint32_t n = get_u32(head);
    if (n < 1 || n > MX_IME_PAYLOAD_MAX) {
        return -1;
    }
    size_t left = n - 1;
    *len = left < cap ? left : cap;
    if (read_all(s, fields, *len, deadline) != 0) {
        return -1;
    }
    for (left -= *len; left;) {
        size_t part = left < sizeof(rest) ? left : sizeof(rest);
        if (read_all(s, rest, part, deadline) != 0) {
            return -1;
        }
        left -= part;
    }
    return head[4];
}

/* Q, then its A: everything sent before has reached the field, but for *lost
 * commands. F frames in between keep *active up to date. */
static int ask(mx_socket s, uint32_t number, uint32_t* lost, uint8_t id[MX_IME_ID_SIZE], int* active,
               uint64_t deadline)
{
    uint8_t f[8 + MX_IME_ID_SIZE];
    size_t len = 0;
    put_u32(f, number);
    if (send_frame(s, 'Q', f, 4) != 0) {
        return -1;
    }
    for (;;) {
        int type = read_frame(s, f, sizeof(f), &len, deadline);
        if (type < 0) {
            return -1;
        }
        if (type == 'F' && len >= 1) {
            *active = f[0] == 1;
        }
        if (type == 'A' && len == sizeof(f) && get_u32(f) == number) {
            *lost = get_u32(f + 4);
            memcpy(id, f + 8, MX_IME_ID_SIZE);
            return 0;
        }
    }
}

static int hex_digit(char c)
{
    return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

/* Any app can take the socket's name before the input method does and would
 * get what is typed. Android says which service is the real one: only that one
 * answers this dump, and apps may not ask for it. */
static int read_identity(int adb_port, int console_port, uint8_t id[MX_IME_ID_SIZE], uint64_t deadline)
{
    static const char kMark[] = "ModAVDIme ";
    mx_socket s = open_service(adb_port, console_port,
                               "exec:dumpsys activity service org.modavd.ime/.HostImeService modavd-id", deadline);
    if (s == MX_BAD_SOCKET) {
        return -1;
    }
    char text[4096];
    size_t len = 0;
    while (len < sizeof(text) - 1 && readable(s, deadline)) {
        int n = (int)recv(s, text + len, (int)(sizeof(text) - 1 - len), 0);
        if (n <= 0) {
            break;
        }
        len += (size_t)n;
    }
    mx_close_socket(s);
    text[len] = '\0';
    const char* p = strstr(text, kMark);
    if (!p) {
        return -1;
    }
    p += sizeof(kMark) - 1;
    for (int i = 0; i < MX_IME_ID_SIZE; ++i) {
        int high = hex_digit(p[2 * i]);
        int low = high < 0 ? -1 : hex_digit(p[2 * i + 1]);
        if (low < 0) {
            return -1;
        }
        id[i] = (uint8_t)(high << 4 | low);
    }
    return 0;
}

/* V both ways, then F, and who is there. 1: a text field has the focus and the
 * real input method is at the other end; 0: nothing may be typed. */
static int greet(mx_socket s, int adb_port, int console_port, int wait_focus, uint64_t deadline)
{
    uint8_t f[16], id[MX_IME_ID_SIZE], real[MX_IME_ID_SIZE];
    size_t len = 0;
    if (read_frame(s, f, sizeof(f), &len, deadline) != 'V' || len < 4 || get_u32(f) < 1) {
        mx_log(MODAVD_LOG_WARN,
               "instance %d: its input method does not answer. An old one does that while the instance's window is open: "
               "restart the instance to update it",
               console_port);
        return 0;
    }
    put_u32(f, 1);
    if (send_frame(s, 'V', f, 4) != 0) {
        return 0;
    }
    int active = -1;
    uint64_t until = deadline;
    while (active != 1) {
        int type = read_frame(s, f, sizeof(f), &len, until);
        if (type < 0) {
            mx_log(MODAVD_LOG_INFO, "instance %d: no text field has the focus", console_port);
            return 0;
        }
        if (type == 'F' && len >= 9) {
            int first = active < 0;
            active = f[0] == 1;
            if (!active && !wait_focus) {
                return 0;
            }
            if (first && now_ms() + MX_IME_FOCUS_MS < deadline) {
                until = now_ms() + MX_IME_FOCUS_MS;
            }
        }
    }
    uint32_t lost = 0;
    if (ask(s, 1, &lost, id, &active, deadline) != 0) {
        mx_log(MODAVD_LOG_WARN, "instance %d: its input method is too old for this; restart the instance to update it",
               console_port);
        return 0;
    }
    if (read_identity(adb_port, console_port, real, deadline) != 0 || memcmp(id, real, sizeof(id)) != 0) {
        mx_log(MODAVD_LOG_WARN, "instance %d: cannot tell that ModAVD's input method is at the other end, sent nothing",
               console_port);
        return 0;
    }
    return active == 1;
}

static int type_text(mx_socket s, int console_port, const char* utf8)
{
    static const uint8_t kEnter[9] = { 66, 0, 0, 0, 0, 0, 0, 0, 2 }; /* KEYCODE_ENTER, no modifiers, down and up */
    for (const char* p = utf8; *p;) {
        size_t len = mx_text_piece(p, MX_IME_PIECE);
        if (len > 0) {
            if (send_frame(s, 'C', p, len) != 0) {
                return MODAVD_E_NO_REPLY;
            }
            p += len;
        }
        if (*p == '\n') {
            if (send_frame(s, 'K', kEnter, sizeof(kEnter)) != 0) {
                return MODAVD_E_NO_REPLY;
            }
            if (*++p) {
                pause_ms(MX_IME_KEY_MS);
            }
        }
    }
    uint8_t id[MX_IME_ID_SIZE];
    uint32_t lost = 0;
    int active = 1;
    if (ask(s, 2, &lost, id, &active, now_ms() + MX_IME_SEND_MS) != 0) {
        mx_log(MODAVD_LOG_WARN, "instance %d: its input method did not confirm the text", console_port);
        return MODAVD_E_NO_REPLY;
    }
    if (lost) {
        mx_log(MODAVD_LOG_WARN, "instance %d: the text field was gone before all of the text was in it", console_port);
        return MODAVD_E_IO;
    }
    return MODAVD_OK;
}

int mx_ime_type(int adb_port, int console_port, const char* utf8, int wait_focus)
{
#ifdef _WIN32
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        return MODAVD_E_UNSUPPORTED;
    }
#endif
    int rc = MODAVD_E_UNSUPPORTED;
    uint64_t deadline = now_ms() + (uint64_t)mx_ime_ready_ms; /* for everything before the text */
    mx_socket s = open_service(adb_port, console_port, "localabstract:modavd_ime", deadline);
    if (s == MX_BAD_SOCKET) {
        mx_log(MODAVD_LOG_INFO, "instance %d: cannot reach its input method through the adb server on port %d",
               console_port, adb_port);
    }
    else {
        if (greet(s, adb_port, console_port, wait_focus, deadline)) {
            rc = type_text(s, console_port, utf8);
        }
        mx_close_socket(s);
    }
#ifdef _WIN32
    WSACleanup();
#endif
    return rc;
}
