/*
 * A minimal client for the emulator console (telnet-style text on 127.0.0.1).
 * Used to start frame sharing (one-off connections) and to send touch input
 * (a session kept open per handle).
 *
 * Copyright 2026 qiyinxi
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mx_internal.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <windows.h>
#include <iphlpapi.h>
typedef SOCKET mx_socket;
#define MX_BAD_SOCKET INVALID_SOCKET
#define mx_close_socket closesocket
#else
#include <errno.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
typedef int mx_socket;
#define MX_BAD_SOCKET (-1)
#define mx_close_socket close
#endif

/* A write to a closed console must not raise SIGPIPE in the host process. */
#if defined(MSG_NOSIGNAL)
#define MX_SEND_FLAGS MSG_NOSIGNAL
#else
#define MX_SEND_FLAGS 0
#endif

/* Reads ~/.emulator_console_auth_token into buf (first line). Empty if absent. */
static void read_auth_token(char* buf, size_t cap)
{
    buf[0] = '\0';
#ifdef _WIN32
    const char* home = getenv("USERPROFILE");
#else
    const char* home = getenv("HOME");
#endif
    if (!home || !home[0]) {
        return;
    }
    char path[1024];
    int n = snprintf(path, sizeof(path), "%s/.emulator_console_auth_token", home);
    if (n <= 0 || (size_t)n >= sizeof(path)) {
        return;
    }
    FILE* f = fopen(path, "rb");
    if (!f) {
        return;
    }
    size_t r = fread(buf, 1, cap - 1, f);
    fclose(f);
    buf[r] = '\0';
    buf[strcspn(buf, "\r\n")] = '\0';
}

static int last_socket_error(void)
{
#ifdef _WIN32
    return WSAGetLastError();
#else
    return errno;
#endif
}

static int is_timeout(int err)
{
#ifdef _WIN32
    return err == WSAETIMEDOUT;
#else
    return err == EAGAIN || err == EWOULDBLOCK;
#endif
}

/* Writes why there was no answer: err is 0 when the other side closed the
 * connection, else the socket error. Never put the command in the log: it may
 * hold text the user typed. */
static void log_no_reply(int level, int port, const char* to, int err)
{
    if (err == 0) {
        mx_log(level, "console %d: connected, but it closed the connection without answering %s", port, to);
    }
    else if (is_timeout(err)) {
        mx_log(level, "console %d: connected, but no answer to %s in time (the emulator is stalled or crashing)", port,
               to);
    }
    else {
        mx_log(level, "console %d: connected, but the connection broke before the answer to %s (error %d)", port, to,
               err);
    }
}

/* Reads until a whole "OK" line (returns 1) or a whole "KO" line (returns 0).
 * Returns -1 on a socket error, a timeout, a closed connection (*err = 0) or an
 * overlong reply. */
static int read_until_ok(mx_socket s, char* buf, int cap, int* err)
{
    int len = 0, line = 0, scanned = 0;
    *err = 0;
    for (;;) {
        int n = (int)recv(s, buf + len, cap - 1 - len, 0);
        if (n <= 0) {
            *err = n < 0 ? last_socket_error() : 0;
            return -1;
        }
        len += n;
        buf[len] = '\0';
        /* The reason after "KO:" can be needed by the caller. A recv() can
         * end in the middle of either status word or the rest of the line. */
        while (scanned < len) {
            if (buf[scanned++] != '\n') continue;
            int end = scanned - 1;
            if (end > line && buf[end - 1] == '\r') --end;
            int count = end - line;
            /* "OK" and "KO: reason", but some commands say "OK: ..." or "KO usage: ...". */
            if (count >= 2 && (count == 2 || buf[line + 2] == ':' || buf[line + 2] == ' ')) {
                int ok = memcmp(buf + line, "OK", 2) == 0;
                if (ok || memcmp(buf + line, "KO", 2) == 0) {
                    buf[scanned] = '\0'; /* the reply ends here, whatever came with it */
                    return ok;
                }
            }
            line = scanned;
        }
        if (len >= cap - 1) {
#ifdef _WIN32
            *err = WSAEMSGSIZE;
#else
            *err = EMSGSIZE;
#endif
            return -1;
        }
    }
}

static int send_line(mx_socket s, const char* line)
{
    char cmd[MX_CONSOLE_LINE_MAX + 3];
    int n = snprintf(cmd, sizeof(cmd), "%s\r\n", line);
    if (n <= 0 || (size_t)n >= sizeof(cmd)) {
        return -1;
    }
    return send(s, cmd, n, MX_SEND_FLAGS) == n ? 0 : -1;
}

int mx_console_open(int port, int timeout_ms, mx_console* c, struct mx_watch* watch)
{
    c->sock = (intptr_t)MX_BAD_SOCKET;
    c->port = port;
    char token[256] = { 0 };
    if (!watch) {
        read_auth_token(token, sizeof(token));
    }

#ifdef _WIN32
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        return MODAVD_E_IO;
    }
#endif
    mx_socket s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == MX_BAD_SOCKET) {
#ifdef _WIN32
        WSACleanup();
#endif
        return MODAVD_E_IO;
    }
#ifdef _WIN32
    DWORD tv = (DWORD)timeout_ms;
#else
    struct timeval tv = { timeout_ms / 1000, (timeout_ms % 1000) * 1000 };
#endif
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char*)&tv, sizeof(tv));
#if defined(SO_NOSIGPIPE)
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((unsigned short)port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    char buf[4096];
    int rc = MODAVD_OK;
    int err = 0;
    if (connect(s, (struct sockaddr*)&addr, sizeof(addr)) != 0) {
        mx_log(MODAVD_LOG_WARN, "console %d: cannot connect, no emulator listens there (error %d)", port,
               last_socket_error());
        rc = MODAVD_E_NOT_FOUND;
    }
    else {
        int r = read_until_ok(s, buf, sizeof(buf), &err);
        if (r < 0) {
            log_no_reply(MODAVD_LOG_WARN, port, "the connection", err);
            rc = MODAVD_E_NO_REPLY;
        }
        else if (r == 0) {
            mx_log(MODAVD_LOG_WARN, "console %d refused the connection", port);
            rc = MODAVD_E_IO;
        }
    }
#ifndef _WIN32
    if (watch && rc == MODAVD_OK) {
        rc = mx_watch_auth(watch, s, token, sizeof(token));
    }
#endif
    if (rc == MODAVD_OK && token[0]) {
        char auth[300];
        snprintf(auth, sizeof(auth), "auth %s", token);
        int r = -1;
        if (send_line(s, auth) != 0) {
            err = last_socket_error();
        }
        else {
            r = read_until_ok(s, buf, sizeof(buf), &err);
        }
        if (r < 0) {
            log_no_reply(MODAVD_LOG_WARN, port, "auth", err);
            rc = MODAVD_E_NO_REPLY;
        }
        else if (r == 0) {
            mx_log(MODAVD_LOG_WARN, "console %d auth failed", port);
            rc = MODAVD_E_IO;
        }
    }
    if (rc != MODAVD_OK) {
        mx_close_socket(s);
#ifdef _WIN32
        WSACleanup();
#endif
        return rc;
    }
    c->sock = (intptr_t)s;
    return MODAVD_OK;
}

int mx_console_query(mx_console* c, const char* command, char* reply, size_t cap)
{
    if (cap) {
        reply[0] = '\0';
    }
    if (c->sock == (intptr_t)MX_BAD_SOCKET) {
        return MODAVD_E_NOT_FOUND;
    }
    mx_socket s = (mx_socket)c->sock;
    char buf[4096];
    int err = 0;
    int r = -1;
    if (send_line(s, command) != 0) {
        err = last_socket_error();
    }
    else {
        r = read_until_ok(s, buf, sizeof(buf), &err);
    }
    if (r < 0) {
        /* The emulator went away or stopped answering: the session is unusable.
         * Only a note: the caller may reconnect and succeed. */
        log_no_reply(MODAVD_LOG_INFO, c->port, "a command", err);
        mx_console_close(c);
        return MODAVD_E_NO_REPLY;
    }
    if (cap) {
        snprintf(reply, cap, "%s", buf);
    }
    return r == 1 ? MODAVD_OK : MODAVD_E_IO;
}

int mx_console_send(mx_console* c, const char* command) { return mx_console_query(c, command, NULL, 0); }

#ifdef _WIN32
unsigned long mx_console_owner_pid(int port)
{
    /* The listener table, filtered by Windows itself: no need to know what
     * value this Windows build uses for the listening state. */
    ULONG size = 0;
    MIB_TCPTABLE_OWNER_PID* table = NULL;
    DWORD rc = ERROR_INSUFFICIENT_BUFFER;
    for (int attempt = 0; attempt < 4 && rc == ERROR_INSUFFICIENT_BUFFER; ++attempt) {
        free(table);
        table = size ? (MIB_TCPTABLE_OWNER_PID*)malloc(size) : NULL;
        if (size && !table) {
            return 0;
        }
        rc = GetExtendedTcpTable(table, &size, FALSE, AF_INET, TCP_TABLE_OWNER_PID_LISTENER, 0);
    }
    unsigned long pid = 0;
    if (rc == NO_ERROR && table) {
        for (DWORD i = 0; i < table->dwNumEntries; ++i) {
            const MIB_TCPROW_OWNER_PID* row = &table->table[i];
            DWORD addr = ntohl(row->dwLocalAddr);
            if (ntohs((u_short)row->dwLocalPort) == (u_short)port &&
                (addr == INADDR_LOOPBACK || addr == INADDR_ANY)) {
                pid = row->dwOwningPid;
                break;
            }
        }
    }
    free(table);
    return pid;
}
#endif

void mx_console_close(mx_console* c)
{
    if (c->sock == (intptr_t)MX_BAD_SOCKET) {
        return;
    }
    mx_socket s = (mx_socket)c->sock;
    send_line(s, "quit");
    mx_close_socket(s);
    c->sock = (intptr_t)MX_BAD_SOCKET;
#ifdef _WIN32
    WSACleanup();
#endif
}
