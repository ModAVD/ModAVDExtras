/*
 * A fake adb server with ModAVD's host input method behind it, for the tests.
 * It answers the two services src/ime.c asks for and records the text and keys
 * it gets. Include it after the platform's socket headers.
 *
 * Copyright 2027 qiyinxi
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */
#ifndef FAKE_IME_H
#define FAKE_IME_H

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <winsock2.h>
#include <windows.h>
typedef SOCKET ime_sock;
typedef int ime_socklen;
typedef HANDLE ime_thread;
typedef SRWLOCK ime_mutex;
#define ime_mutex_init(m) InitializeSRWLock(m)
#define ime_lock(m) AcquireSRWLockExclusive(m)
#define ime_unlock(m) ReleaseSRWLockExclusive(m)
#define IME_BAD_SOCK INVALID_SOCKET
#define ime_close closesocket
#define IME_THREAD_MAIN(name) static DWORD WINAPI name(LPVOID arg)
#define ime_start(t, fn, arg) ((*(t) = CreateThread(NULL, 0, fn, arg, 0, NULL)) != NULL)
#define ime_join(t) (WaitForSingleObject(t, INFINITE), CloseHandle(t))
#define ime_sleep(ms) Sleep(ms)
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
typedef int ime_sock;
typedef socklen_t ime_socklen;
typedef pthread_t ime_thread;
typedef pthread_mutex_t ime_mutex;
#define ime_mutex_init(m) pthread_mutex_init(m, NULL)
#define ime_lock(m) pthread_mutex_lock(m)
#define ime_unlock(m) pthread_mutex_unlock(m)
#define IME_BAD_SOCK (-1)
#define ime_close close
#define IME_THREAD_MAIN(name) static void* name(void* arg)
#define ime_start(t, fn, arg) (pthread_create(t, NULL, fn, arg) == 0)
#define ime_join(t) pthread_join(t, NULL)
static void ime_sleep(int ms)
{
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}
#endif

/* The library may hang up while this still writes: no SIGPIPE here, but leave the signal alone for the library's own
 * writes, which must not raise it either. */
#if defined(MSG_NOSIGNAL)
#define IME_SEND_FLAGS MSG_NOSIGNAL
#else
#define IME_SEND_FLAGS 0
#endif

#define FAKE_IME_CONNECTIONS 32

/* How it behaves towards the next connections, see fake_ime_set(). */
typedef struct fake_ime_ways {
    int focus_after_ms; /* a text field gets the focus that long after the greeting; -1: never */
    int silent;         /* the adb server takes connections and says nothing */
    int refuse;         /* the adb server knows no such device */
    int impostor;       /* the one at the socket is not the input method */
    int old;            /* ends the connection on Q, as input methods before Q do */
    int lost;           /* commands that reach no text field */
    int unconfirmed;    /* does not answer the second Q */
} fake_ime_ways;

/* Read what it got after fake_ime_stop(), which joins every thread. */
typedef struct fake_ime {
    int port;
    ime_mutex lock; /* for the next five */
    fake_ime_ways ways;
    int dumps;        /* how often the identity was asked for */
    char got[65536];  /* "C<text>|", "K<code>|" */
    size_t got_len;
    char device[256]; /* the last transport asked for */
    ime_sock listener;
    ime_thread server, clients[FAKE_IME_CONNECTIONS];
    ime_sock socks[FAKE_IME_CONNECTIONS];
    int count;
} fake_ime;

typedef struct fake_ime_client {
    fake_ime* ime;
    ime_sock s;
} fake_ime_client;

static int fake_ime_read(ime_sock s, void* out, int len)
{
    for (int got = 0; got < len;) {
        int n = (int)recv(s, (char*)out + got, len - got, 0);
        if (n <= 0) return -1;
        got += n;
    }
    return 0;
}

/* In small pieces, as a stream may arrive. */
static void fake_ime_write(ime_sock s, const void* data, int len)
{
    for (int at = 0; at < len;) {
        int part = len - at > 7 ? 7 : len - at;
        int n = (int)send(s, (const char*)data + at, part, IME_SEND_FLAGS);
        if (n <= 0) return;
        at += n;
    }
}

static void fake_ime_note(fake_ime* f, char kind, const char* text, size_t len)
{
    ime_lock(&f->lock);
    if (f->got_len + len + 3 <= sizeof(f->got)) {
        f->got[f->got_len++] = kind;
        memcpy(f->got + f->got_len, text, len);
        f->got_len += len;
        f->got[f->got_len++] = '|';
        f->got[f->got_len] = '\0';
    }
    ime_unlock(&f->lock);
}

static void fake_ime_focus(ime_sock s, int active)
{
    unsigned char f[14] = { 10, 0, 0, 0, 'F', 0, 1, 0, 0x28, 0, 6, 0, 0, 2 };
    f[5] = (unsigned char)active;
    fake_ime_write(s, f, sizeof(f));
}

static void fake_ime_serve(fake_ime* f, const fake_ime_ways* ways, ime_sock s)
{
    static const unsigned char kHello[9] = { 5, 0, 0, 0, 'V', 1, 0, 0, 0 };
    static const unsigned char kCursor[21] = { 17, 0, 0, 0, 'R', 1 };
    fake_ime_write(s, kHello, sizeof(kHello));
    unsigned char head[5];
    unsigned char* body = (unsigned char*)malloc(65536);
    int greeted = 0, asked = 0;
    while (body && fake_ime_read(s, head, 5) == 0) {
        int len = (int)(head[0] | head[1] << 8 | head[2] << 16) - 1;
        if (len < 0 || len > 65535 || (len && fake_ime_read(s, body, len) != 0)) break;
        if (!greeted) {
            if (head[4] != 'V' || len != 4 || body[0] != 1) break;
            greeted = 1;
            if (ways->focus_after_ms != 0) {
                fake_ime_focus(s, 0);
                if (ways->focus_after_ms > 0) ime_sleep(ways->focus_after_ms);
            }
            if (ways->focus_after_ms >= 0) fake_ime_focus(s, 1);
            fake_ime_write(s, kCursor, sizeof(kCursor));
        }
        else if (head[4] == 'C') {
            fake_ime_note(f, 'C', (const char*)body, (size_t)len);
        }
        else if (head[4] == 'K' && len == 9 && body[8] == 2) {
            char code[16];
            snprintf(code, sizeof(code), "%d", body[0]);
            fake_ime_note(f, 'K', code, strlen(code));
        }
        else if (head[4] == 'Q' && len == 4 && !ways->old) {
            if (++asked == 2 && ways->unconfirmed) break;
            unsigned char a[29] = { 25, 0, 0, 0, 'A' };
            memcpy(a + 5, body, 4);
            a[9] = (unsigned char)(asked == 2 ? ways->lost : 0);
            for (int i = 0; i < 16; ++i) a[13 + i] = (unsigned char)(ways->impostor ? i : 0xa0 + i);
            fake_ime_write(s, kCursor, sizeof(kCursor)); /* other frames come in between */
            fake_ime_write(s, a, sizeof(a));
        }
        else {
            break;
        }
    }
    free(body);
}

IME_THREAD_MAIN(fake_ime_client_main)
{
    fake_ime* f = ((fake_ime_client*)arg)->ime;
    ime_sock s = ((fake_ime_client*)arg)->s;
    free(arg);
    ime_lock(&f->lock);
    fake_ime_ways ways = f->ways;
    ime_unlock(&f->lock);
    for (;;) {
        char size[5] = { 0 }, request[256];
        if (fake_ime_read(s, size, 4) != 0) break;
        int len = (int)strtol(size, NULL, 16);
        if (len <= 0 || len >= (int)sizeof(request) || fake_ime_read(s, request, len) != 0) break;
        request[len] = '\0';
        if (ways.silent) continue;
        if (ways.refuse) {
            fake_ime_write(s, "FAIL0010device not found", 24);
            break;
        }
        fake_ime_write(s, "OKAY", 4);
        if (strncmp(request, "host:transport:", 15) == 0) {
            ime_lock(&f->lock);
            snprintf(f->device, sizeof(f->device), "%s", request + 15);
            ime_unlock(&f->lock);
            continue;
        }
        if (strcmp(request, "localabstract:modavd_ime") == 0) {
            fake_ime_serve(f, &ways, s);
        }
        else if (strcmp(request, "exec:dumpsys activity service org.modavd.ime/.HostImeService modavd-id") == 0) {
            static const char kDump[] = "SERVICE org.modavd.ime/.HostImeService 1a2b pid=1918 user=0\n  Client:\n"
                                        "    ModAVDIme a0a1a2a3a4a5a6a7a8a9aaabacadaeaf\n";
            ime_lock(&f->lock);
            ++f->dumps;
            ime_unlock(&f->lock);
            fake_ime_write(s, kDump, (int)sizeof(kDump) - 1);
        }
        break;
    }
#ifdef _WIN32
    shutdown(s, SD_BOTH);
#else
    shutdown(s, SHUT_RDWR);
#endif
    return 0;
}

IME_THREAD_MAIN(fake_ime_server_main)
{
    fake_ime* f = (fake_ime*)arg;
    while (f->count < FAKE_IME_CONNECTIONS) {
        ime_sock s = accept(f->listener, NULL, NULL);
        if (s == IME_BAD_SOCK) break;
#if defined(SO_NOSIGPIPE)
        int one = 1;
        setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
        char first;
        /* fake_ime_stop() connects and says nothing. */
        if (recv(s, &first, 1, MSG_PEEK) <= 0) {
            ime_close(s);
            break;
        }
        fake_ime_client* c = (fake_ime_client*)malloc(sizeof(*c));
        if (!c) {
            ime_close(s);
            break;
        }
        c->ime = f;
        c->s = s;
        f->socks[f->count] = s;
        if (!ime_start(&f->clients[f->count], fake_ime_client_main, c)) {
            free(c);
            ime_close(s);
            break;
        }
        ++f->count;
    }
    return 0;
}

static ime_sock fake_ime_loopback(int port, struct sockaddr_in* addr)
{
    memset(addr, 0, sizeof(*addr));
    addr->sin_family = AF_INET;
    addr->sin_port = htons((unsigned short)port);
    addr->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    return socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
}

static int fake_ime_start(fake_ime* f)
{
    memset(f, 0, sizeof(*f));
    ime_mutex_init(&f->lock);
    struct sockaddr_in addr;
    ime_socklen len = sizeof(addr);
    f->listener = fake_ime_loopback(0, &addr);
    if (f->listener == IME_BAD_SOCK || bind(f->listener, (struct sockaddr*)&addr, sizeof(addr)) != 0 ||
        listen(f->listener, 8) != 0 || getsockname(f->listener, (struct sockaddr*)&addr, &len) != 0) {
        return -1;
    }
    f->port = ntohs(addr.sin_port);
    return ime_start(&f->server, fake_ime_server_main, f) ? 0 : -1;
}

/* For the connections from now on. */
static void fake_ime_set(fake_ime* f, fake_ime_ways ways)
{
    ime_lock(&f->lock);
    f->ways = ways;
    ime_unlock(&f->lock);
}

static void fake_ime_stop(fake_ime* f)
{
    struct sockaddr_in addr;
    ime_sock s = fake_ime_loopback(f->port, &addr);
    connect(s, (struct sockaddr*)&addr, sizeof(addr));
    ime_close(s);
    ime_join(f->server);
    for (int i = 0; i < f->count; ++i) {
        ime_join(f->clients[i]);
        ime_close(f->socks[i]);
    }
    ime_close(f->listener);
}

#endif
