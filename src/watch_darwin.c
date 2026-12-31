/* SPDX-License-Identifier: LGPL-3.0-or-later */
#include <arpa/inet.h>
#include <fcntl.h>
#include <libproc.h>
#include <stdlib.h>
#include <string.h>
#include <sys/proc_info.h>
#include <unistd.h>

#include "watch_posix.h"

static uint64_t birth(pid_t pid, pid_t* parent)
{
    struct proc_bsdinfo info;
    if (proc_pidinfo(pid, PROC_PIDTBSDINFO, 0, &info, sizeof(info)) != sizeof(info) || info.pbi_uid != geteuid()) {
        return 0;
    }
    *parent = (pid_t)info.pbi_ppid;
    return (uint64_t)info.pbi_start_tvsec * 1000000 + info.pbi_start_tvusec;
}

static int is_executable(pid_t pid, const char* path)
{
    char current[PROC_PIDPATHINFO_MAXSIZE];
    return proc_pidpath(pid, current, sizeof(current)) > 0 && strcmp(path, current) == 0;
}

/* Darwin reports zero inode and device for POSIX shared memory. Check the
 * producer's actual writable descriptor and mapped address instead. */
static uint64_t frame_object(pid_t pid, int fd, int port)
{
    char name[64];
    mx_shm_name(port, name, sizeof(name));
    struct pshm_fdinfo info;
    if (proc_pidfdinfo(pid, fd, PROC_PIDFDPSHMINFO, &info, sizeof(info)) != sizeof(info) ||
        !(info.pfi.fi_openflags & FWRITE) || strcmp(info.pshminfo.pshm_name, name) != 0) {
        return 0;
    }
    return info.pshminfo.pshm_mappaddr;
}

int mx_writer_alive(const mx_writer* w, int port)
{
    pid_t parent;
    return birth(w->pid, &parent) == w->start && parent == w->parent &&
           frame_object(w->pid, w->fd, port) == w->object;
}

static struct proc_fdinfo* descriptors(pid_t pid, int* count)
{
    int size = proc_pidinfo(pid, PROC_PIDLISTFDS, 0, NULL, 0);
    if (size <= 0 || size > 16 * 1024 * 1024) {
        return NULL;
    }
    size += 32 * sizeof(struct proc_fdinfo);
    struct proc_fdinfo* fds = malloc((size_t)size);
    if (!fds) {
        return NULL;
    }
    int n = proc_pidinfo(pid, PROC_PIDLISTFDS, 0, fds, size);
    if (n <= 0 || n >= size) {
        free(fds);
        return NULL;
    }
    *count = n / (int)sizeof(*fds);
    return fds;
}

int mx_writer_find(const char* path, int port, mx_writer* w)
{
    pid_t pids[256];
    int n = proc_listpidspath(PROC_UID_ONLY, geteuid(), path, 0, pids, sizeof(pids));
    if (n <= 0 || n >= (int)sizeof(pids)) {
        return 0;
    }
    for (int i = 0; i < n / (int)sizeof(*pids); ++i) {
        pid_t pid = pids[i], parent;
        uint64_t start = birth(pid, &parent);
        if (!start || !is_executable(pid, path)) {
            continue;
        }
        int count = 0;
        struct proc_fdinfo* fds = descriptors(pid, &count);
        for (int j = 0; j < count; ++j) {
            if (fds[j].proc_fdtype == PROX_FDTYPE_PSHM) {
                int fd = fds[j].proc_fd;
                uint64_t object = frame_object(pid, fd, port);
                if (object) {
                    *w = (mx_writer){ pid, parent, start, fd, object };
                    free(fds);
                    return 1;
                }
            }
        }
        free(fds);
    }
    return 0;
}

static int accepted(pid_t pid, int port, int client_port)
{
    int count = 0;
    struct proc_fdinfo* fds = descriptors(pid, &count);
    int found = 0;
    for (int i = 0; i < count; ++i) {
        struct socket_fdinfo s;
        if (fds[i].proc_fdtype != PROX_FDTYPE_SOCKET ||
            proc_pidfdinfo(pid, fds[i].proc_fd, PROC_PIDFDSOCKETINFO, &s, sizeof(s)) != sizeof(s) ||
            s.psi.soi_kind != SOCKINFO_TCP || s.psi.soi_family != AF_INET ||
            s.psi.soi_proto.pri_tcp.tcpsi_state != TSI_S_ESTABLISHED) {
            continue;
        }
        const struct in_sockinfo* a = &s.psi.soi_proto.pri_tcp.tcpsi_ini;
        if (ntohs(a->insi_lport) == port && ntohs(a->insi_fport) == client_port &&
            a->insi_laddr.ina_46.i46a_addr4.s_addr == htonl(INADDR_LOOPBACK) &&
            a->insi_faddr.ina_46.i46a_addr4.s_addr == htonl(INADDR_LOOPBACK)) {
            found = 1;
            break;
        }
    }
    free(fds);
    return found;
}

int mx_writer_peer(const mx_writer* w, const char* path, int port, int client_port)
{
    if (is_executable(w->pid, path) && accepted(w->pid, port, client_port)) {
        return 1;
    }
    /* Next launches bin/qemu-system-aarch64 as a direct child of emulator.
     * The launcher owns the accepted console socket. */
    char launcher[PROC_PIDPATHINFO_MAXSIZE];
    static const char suffix[] = "/bin/qemu-system-aarch64";
    size_t n = strlen(path);
    if (n < sizeof(suffix) || n >= sizeof(launcher) || strcmp(path + n - (sizeof(suffix) - 1), suffix) != 0) {
        return 0;
    }
    n -= sizeof(suffix) - 1;
    memcpy(launcher, path, n);
    memcpy(launcher + n, "/emulator", sizeof("/emulator"));
    pid_t parent;
    return birth(w->parent, &parent) && is_executable(w->parent, launcher) &&
           accepted(w->parent, port, client_port) && mx_writer_alive(w, port);
}
