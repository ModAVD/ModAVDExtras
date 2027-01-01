/* Linux Next uses /dev/shm and procfs. Missing process information fails
 * closed. Other POSIX systems retain NO_START without WATCH.
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */
#include <arpa/inet.h>
#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "watch_posix.h"

static int number(const char* name)
{
    char* end;
    long value = strtol(name, &end, 10);
    return end != name && !*end && value >= 0 && value < INT_MAX ? (int)value : -1;
}

static int is_executable(pid_t pid, const char* path)
{
    char link[64], target[4096];
    struct stat st;
    snprintf(link, sizeof(link), "/proc/%d/exe", (int)pid);
    if (lstat(link, &st) != 0 || st.st_uid != geteuid()) {
        return 0;
    }
    ssize_t n = readlink(link, target, sizeof(target));
    return n > 0 && (size_t)n == strlen(path) && !memcmp(target, path, (size_t)n);
}

static uint64_t birth(pid_t pid, pid_t* parent)
{
    char path[64], buf[4096];
    snprintf(path, sizeof(path), "/proc/%d/stat", (int)pid);
    FILE* file = fopen(path, "r");
    if (!file) {
        return 0;
    }
    char* end = fgets(buf, sizeof(buf), file) ? strrchr(buf, ')') : NULL;
    fclose(file);
    if (!end || end[1] != ' ') {
        return 0;
    }
    char* state = NULL;
    char* field = strtok_r(end + 2, " ", &state);
    for (int i = 3; field && i < 22; ++i) {
        if (i == 4) {
            *parent = number(field);
        }
        field = strtok_r(NULL, " ", &state);
    }
    return field ? strtoull(field, NULL, 10) : 0;
}

static int writable(pid_t pid, int fd)
{
    char path[80], buf[128];
    snprintf(path, sizeof(path), "/proc/%d/fdinfo/%d", (int)pid, fd);
    FILE* file = fopen(path, "r");
    if (!file) {
        return 0;
    }
    unsigned int flags = 0;
    while (fgets(buf, sizeof(buf), file) && sscanf(buf, "flags: %o", &flags) != 1) {
    }
    fclose(file);
    return (flags & O_ACCMODE) == O_RDWR;
}

static uint64_t frame_object(pid_t pid, int fd, int port)
{
    char path[80], name[64];
    mx_shm_name(port, name, sizeof(name));
    struct stat frame, file;
    snprintf(path, sizeof(path), "/dev/shm%s", name);
    if (lstat(path, &frame) || !S_ISREG(frame.st_mode) || frame.st_uid != geteuid()) {
        return 0;
    }
    snprintf(path, sizeof(path), "/proc/%d/fd/%d", (int)pid, fd);
    if (stat(path, &file) || file.st_dev != frame.st_dev || file.st_ino != frame.st_ino) {
        return 0;
    }
    return file.st_ino;
}

int mx_writer_alive(const mx_writer* w, int port)
{
    pid_t parent = -1;
    return birth(w->pid, &parent) == w->start && parent == w->parent &&
           frame_object(w->pid, w->fd, port) == w->object;
}

static DIR* descriptors(pid_t pid)
{
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/fd", (int)pid);
    return opendir(path);
}

int mx_writer_find(const char* path, int port, mx_writer* w)
{
    DIR* proc = opendir("/proc");
    if (!proc) {
        return 0;
    }
    struct dirent* ent;
    int found = 0;
    while (!found && (ent = readdir(proc))) {
        pid_t pid = number(ent->d_name), parent = -1;
        if (pid <= 0 || !is_executable(pid, path)) {
            continue;
        }
        uint64_t start = birth(pid, &parent);
        DIR* files = start ? descriptors(pid) : NULL;
        if (!files) {
            continue;
        }
        while ((ent = readdir(files))) {
            int fd = number(ent->d_name);
            uint64_t object = fd >= 0 ? frame_object(pid, fd, port) : 0;
            if (object && writable(pid, fd)) {
                *w = (mx_writer){ pid, parent, start, fd, object };
                found = 1;
                break;
            }
        }
        closedir(files);
    }
    closedir(proc);
    return found;
}

/* Match the established loopback pair and require its server socket inode
 * among the verified process's open descriptors. */
static int accepted(pid_t pid, int port, int client_port)
{
    FILE* tcp = fopen("/proc/net/tcp", "r");
    if (!tcp) {
        return 0;
    }
    char buf[1024];
    unsigned long long inode = 0;
    while (fgets(buf, sizeof(buf), tcp)) {
        unsigned int a, b, p, q, state;
        unsigned long long ino;
        if (sscanf(buf, "%*d: %x:%x %x:%x %x %*s %*s %*s %*s %*s %llu", &a, &p, &b, &q, &state, &ino) == 6 &&
            a == htonl(INADDR_LOOPBACK) && b == a && p == (unsigned)port && q == (unsigned)client_port && state == 1) {
            inode = ino;
            break;
        }
    }
    fclose(tcp);
    DIR* files = inode ? descriptors(pid) : NULL;
    if (!files) {
        return 0;
    }
    int found = 0;
    struct dirent* ent;
    while ((ent = readdir(files))) {
        struct stat st;
        if (number(ent->d_name) >= 0 && !fstatat(dirfd(files), ent->d_name, &st, 0) &&
            S_ISSOCK(st.st_mode) && st.st_ino == inode) {
            found = 1;
            break;
        }
    }
    closedir(files);
    return found;
}

int mx_writer_peer(const mx_writer* w, const char* path, int port, int client_port)
{
    if (is_executable(w->pid, path) && accepted(w->pid, port, client_port)) {
        return 1;
    }
    const char* bin = strrchr(path, '/');
    if (!bin || bin - path < 4 || strncmp(bin - 4, "/bin/qemu-system-", 17)) {
        return 0;
    }
    char launcher[4096];
    int n = snprintf(launcher, sizeof(launcher), "%.*s/emulator", (int)(bin - 4 - path), path);
    return n > 0 && (size_t)n < sizeof(launcher) && is_executable(w->parent, launcher) &&
           accepted(w->parent, port, client_port) && mx_writer_alive(w, port);
}
