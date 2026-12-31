/* SPDX-License-Identifier: LGPL-3.0-or-later */
#ifndef MX_WATCH_POSIX_H
#define MX_WATCH_POSIX_H

#include <sys/types.h>

#include "mx_internal.h"

typedef struct mx_writer {
    pid_t pid;
    pid_t parent;
    uint64_t start;
    int fd;
    uint64_t object;
} mx_writer;

/* Discover only writers of this particular port's frame from the nominated
 * executable. The hot path checks just the pinned PID and writable fd. */
int mx_writer_find(const char* path, int port, mx_writer* writer);
int mx_writer_alive(const mx_writer* writer, int port);
int mx_writer_peer(const mx_writer* writer, const char* path, int port, int client_port);

#endif
