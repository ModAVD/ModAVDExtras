/* Opt-in lifetime tracking for Next shared frames.
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */
#ifndef __APPLE__
#define _XOPEN_SOURCE 700
#endif
#include <arpa/inet.h>
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "watch_posix.h"

struct mx_watch {
    pthread_mutex_t lock;
    char* executable;
    char* token;
    int port;
    mx_shm* frame;
    mx_writer writer;
    uint64_t retry, epoch;
    char* avd;
    char identity[64];
};

/* Use the same private-file gate for a legacy binding and for the
 * credential read at first input. O_NONBLOCK also rejects a substituted FIFO
 * without waiting for a writer. */
static int read_private_file(const char* path, char* buf, size_t cap)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        return 0;
    }
    struct stat st;
    int ok = 0;
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_uid == geteuid() &&
        st.st_nlink == 1 && (st.st_mode & 077) == 0 && st.st_size > 0 && (uint64_t)st.st_size < cap &&
        read(fd, buf, cap) == st.st_size && !memchr(buf, 0, (size_t)st.st_size)) {
        buf[st.st_size] = 0;
        ok = 1;
    }
    close(fd);
    return ok;
}

static int bound_instance(const struct mx_watch* w)
{
    if (!w->avd) {
        return 1;
    }
    char id[64];
    struct stat st;
    if (lstat(w->avd, &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != geteuid()) {
        return 0;
    }
    snprintf(id, sizeof(id), "%" PRIuMAX ":%" PRIuMAX, (uintmax_t)st.st_dev, (uintmax_t)st.st_ino);
    return !strcmp(id, w->identity);
}

/* Explicit v4 bridge for clients that expose only adb_address and port.
 * No token or arbitrary credential filename is accepted from the binding.
 * A restart may replace the writer, but never the selected AVD directory. */
static int bind_profile(struct mx_watch* w, const char* file)
{
    char data[2 * PATH_MAX + 128], avd[PATH_MAX], token[PATH_MAX], port[16];
    if (*file != '/' || !read_private_file(file, data, sizeof(data)) || strchr(data, '\r')) {
        return 0;
    }
    char* fields[6];
    char* p = data;
    for (int i = 0; i < 6; ++i) {
        fields[i] = p;
        char* nl = strchr(p, '\n');
        if (!nl || p == nl) {
            return 0;
        }
        *nl = 0;
        p = nl + 1;
    }
    const char* root = fields[4];
    const char* exe = fields[5];
    snprintf(port, sizeof(port), "%d", w->port);
    if (*p || strcmp(fields[0], "modavd-next-v1") || strcmp(fields[1], port) ||
        strlen(fields[2]) != 1 || !strchr("012346789", fields[2][0]) ||
        strlen(fields[3]) >= sizeof(w->identity) || *root != '/' || *exe != '/') {
        return 0;
    }
    int a = snprintf(avd, sizeof(avd), "%s/avd/mas_%s.avd", root, fields[2]);
    int t = snprintf(token, sizeof(token), "%s/runtime/next/home/.emulator_console_auth_token", root);
    if (a <= 0 || (size_t)a >= sizeof(avd) || t <= 0 || (size_t)t >= sizeof(token)) {
        return 0;
    }
    w->executable = realpath(exe, NULL);
    w->avd = realpath(avd, NULL);
    w->token = strdup(token);
    strcpy(w->identity, fields[3]);
    return w->executable && !strcmp(w->executable, exe) && w->avd && !strcmp(w->avd, avd) &&
           w->token && bound_instance(w);
}

int mx_watch_create(modavd_handle h, const modavd_open_params* p)
{
    struct mx_watch* w = calloc(1, sizeof(*w));
    if (!w || pthread_mutex_init(&w->lock, NULL)) {
        free(w);
        return MODAVD_E_IO;
    }
    h->watch = w;
    w->port = h->console_port;
    w->frame = &h->shm;
    if (!p->producer_path) {
        if (!bind_profile(w, p->adb_address + sizeof(MX_NEXT_PROFILE) - 1)) {
            return MODAVD_E_INVALID;
        }
    }
    else {
        w->executable = realpath(p->producer_path, NULL);
        w->token = p->console_token_path ? strdup(p->console_token_path) : NULL;
        if (!w->executable || (p->console_token_path && !w->token)) {
            return MODAVD_E_IO;
        }
    }
    int rc = mx_watch_lock(w);
    if (rc == MODAVD_OK) {
        mx_watch_unlock(w);
    }
    return rc;
}

void mx_watch_destroy(struct mx_watch* w)
{
    if (w) {
        pthread_mutex_destroy(&w->lock);
        free(w->executable);
        free(w->token);
        free(w->avd);
        free(w);
    }
}

/* POSIX readers do not keep an unlinked name alive. Validate on demand,
 * including after idle periods, without a helper thread or unload callback.
 * Return with the lock held only on success. Never enter input.c from here. */
int mx_watch_lock(struct mx_watch* w)
{
    if (!w) {
        return MODAVD_OK;
    }
    pthread_mutex_lock(&w->lock);
    if (w->frame->view && mx_writer_alive(&w->writer, w->port)) {
        return MODAVD_OK;
    }
    mx_shm_close(w->frame);
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t now = (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
    int rc = MODAVD_E_NOT_FOUND;
    if (now >= w->retry) {
        w->retry = now + 250;
        mx_writer writer = { 0 };
        if (bound_instance(w) && mx_writer_find(w->executable, w->port, &writer)) {
            rc = mx_shm_open_next(w->port, w->frame);
            if (rc == MODAVD_OK) {
                if (mx_writer_alive(&writer, w->port)) {
                    w->writer = writer;
                    ++w->epoch;
                    w->retry = 0;
                    return MODAVD_OK;
                }
                mx_shm_close(w->frame);
                rc = MODAVD_E_NOT_FOUND;
            }
        }
    }
    pthread_mutex_unlock(&w->lock);
    return rc;
}

void mx_watch_unlock(struct mx_watch* w)
{
    if (w) {
        pthread_mutex_unlock(&w->lock);
    }
}

int mx_watch_input(struct mx_watch* w) { return w->token != NULL; }

int mx_watch_epoch(struct mx_watch* w, uint64_t* epoch)
{
    if (!w->token) {
        return MODAVD_E_UNSUPPORTED;
    }
    int rc = mx_watch_lock(w);
    if (rc == MODAVD_OK) {
        *epoch = w->epoch;
        mx_watch_unlock(w);
    }
    return rc;
}

static int read_token(const char* path, char* buf, size_t cap)
{
    if (!read_private_file(path, buf, cap)) {
        return MODAVD_E_IO;
    }
    size_t n = strlen(buf);
    if (n && buf[n - 1] == '\n') {
        --n;
        if (n && buf[n - 1] == '\r') {
            --n;
        }
    }
    buf[n] = 0;
    for (size_t i = 0; i < n; ++i) {
        if ((unsigned char)buf[i] < 33 || (unsigned char)buf[i] > 126) {
            return MODAVD_E_IO;
        }
    }
    return n ? MODAVD_OK : MODAVD_E_IO;
}

int mx_watch_auth(struct mx_watch* w, int sock, char* token, size_t cap)
{
    struct sockaddr_in local;
    socklen_t size = sizeof(local);
    if (!w->token || getsockname(sock, (struct sockaddr*)&local, &size) != 0 ||
        size != sizeof(local) || local.sin_family != AF_INET || local.sin_addr.s_addr != htonl(INADDR_LOOPBACK)) {
        return MODAVD_E_IO;
    }
    int rc = mx_watch_lock(w);
    if (rc != MODAVD_OK) {
        return rc;
    }
    /* Check the accepted socket, not the listener. A replacement listener must
     * never receive credentials from another instance on a reused port. */
    rc = MODAVD_E_IO;
    if (mx_writer_peer(&w->writer, w->executable, w->port, ntohs(local.sin_port))) {
        rc = read_token(w->token, token, cap);
    }
    mx_watch_unlock(w);
    return rc;
}
