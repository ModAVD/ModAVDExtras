/* A real producer, an isolated credential, and two generations at one port.
 * SPDX-License-Identifier: LGPL-3.0-or-later
 */
#ifndef __APPLE__
#define _XOPEN_SOURCE 700
#endif
#include <arpa/inet.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "mx_internal.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%d: %s\n", __LINE__, #x); exit(1); } } while (0)

static char name[64], token[128], dir[] = "/tmp/mx-test-XXXXXX";
static int listener, port, ready[2];
static pid_t child;

static void retire(void)
{
    if (child > 0) {
        int status;
        kill(child, SIGTERM);
        CHECK(waitpid(child, &status, 0) == child);
        child = 0;
        CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGTERM);
    }
}

static void cleanup(void)
{
    if (child > 0) {
        kill(child, SIGTERM);
        waitpid(child, NULL, 0);
    }
    if (name[0]) {
        shm_unlink(name);
    }
    unlink(token);
    rmdir(dir);
}

static void publish(int width)
{
    int fd = shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
    CHECK(fd >= 0 && ftruncate(fd, 4096) == 0);
    mx_video_info* vi = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK((void*)vi != MAP_FAILED);
    *vi = (mx_video_info){ (uint32_t)width, 4, 60, 8, 1000 };
    CHECK(write(ready[1], ".", 1) == 1);
    /* Just one accepted socket. A bare listener must never pass peer checks. */
    int s = accept(listener, NULL, NULL);
    CHECK(s >= 0 && write(s, "OK\r\n", 4) == 4);
    char line[128] = { 0 };
    size_t n = 0;
    while (n < sizeof(line) - 1 && read(s, line + n, 1) == 1 && line[n++] != '\n') {
    }
    CHECK(strcmp(line, "auth local-fixture\r\n") == 0);
    CHECK(write(s, "OK\r\n", 4) == 4);
    CHECK(write(ready[1], ".", 1) == 1);
    for (;;) {
        pause();
    }
}

static void barrier(void)
{
    char c;
    CHECK(read(ready[0], &c, 1) == 1 && c == '.');
}

static void spawn_writer(int width)
{
    CHECK(pipe(ready) == 0);
    child = fork();
    CHECK(child >= 0);
    if (!child) {
        close(ready[0]);
        alarm(25);
        publish(width);
        _exit(1);
    }
    close(ready[1]);
    barrier();
}

static int capture(modavd_handle h, int width)
{
    modavd_frame_info info = { 0 };
    info.size = sizeof(info);
    uint8_t buf[4096];
    int rc = modavd_capture(h, 0, MODAVD_FMT_BGRA, 0, buf, sizeof(buf), &info);
    if (rc == MODAVD_OK) {
        CHECK(info.width == width);
    }
    return rc;
}

static void write_token(const char* text)
{
    int fd = open(token, O_CREAT | O_TRUNC | O_WRONLY, 0600);
    CHECK(fd >= 0);
    CHECK(write(fd, text, strlen(text)) == (ssize_t)strlen(text));
    close(fd);
}

/* A v4 client has neither flag selection nor the path fields. It must opt in
 * with an explicit address. A bad or stale binding cannot start Classic. */
static modavd_handle profile_client(const char* exe)
{
    char root[PATH_MAX], writer[PATH_MAX], path[128], slot[128], binding[128], addr[160];
    CHECK(realpath(dir, root) && realpath(exe, writer));
    snprintf(path, sizeof(path), "%s/avd", dir);
    snprintf(slot, sizeof(slot), "%s/avd/mas_1.avd", dir);
    snprintf(binding, sizeof(binding), "%s/next.conf", dir);
    snprintf(addr, sizeof(addr), "modavd-next:%s", binding);
    CHECK(mkdir(path, 0700) == 0 && mkdir(slot, 0700) == 0);
    struct stat st;
    CHECK(stat(slot, &st) == 0);
    modavd_handle h = NULL;
    modavd_open_params v4 = { 0 };
    v4.size = offsetof(modavd_open_params, producer_path);
    v4.adb_address = addr;
    v4.console_port = port;
    CHECK(modavd_open(&v4, &h) == MODAVD_E_INVALID);
    int fd = open(binding, O_WRONLY | O_CREAT | O_EXCL, 0600);
    CHECK(fd >= 0 && dprintf(fd, "modavd-next-v1\n%d\n1\n%" PRIuMAX ":%" PRIuMAX "\n%s\n%s\n",
                             port, (uintmax_t)st.st_dev, (uintmax_t)st.st_ino, root, writer) > 0);
    close(fd);
    CHECK(chmod(binding, 0644) == 0 && modavd_open(&v4, &h) == MODAVD_E_INVALID);
    CHECK(chmod(binding, 0600) == 0);
    v4.console_port = port - 1;
    CHECK(modavd_open(&v4, &h) == MODAVD_E_INVALID);
    v4.console_port = port;
    CHECK(modavd_open(&v4, &h) == MODAVD_OK && capture(h, 16) == MODAVD_OK);
    char serial[32];
    snprintf(serial, sizeof(serial), "emulator-%d", port);
    modavd_open_params legacy = { 0 };
    legacy.size = v4.size;
    legacy.adb_address = serial;
    modavd_handle child = NULL;
    CHECK(setenv("MODAVD_NEXT_PROFILE", "relative.conf", 1) == 0);
    CHECK(modavd_open(&legacy, &child) == MODAVD_E_INVALID && !child);
    CHECK(setenv("MODAVD_NEXT_PROFILE", binding, 1) == 0);
    CHECK(modavd_open(&legacy, &child) == MODAVD_OK && capture(child, 16) == MODAVD_OK);
    modavd_close(child);
    legacy.console_port = port - 1;
    CHECK(modavd_open(&legacy, &child) == MODAVD_E_INVALID && !child);
    legacy.console_port = 0;
    legacy.adb_address = "127.0.0.1:5555";
    CHECK(modavd_open(&legacy, &child) == MODAVD_E_INVALID && !child);
    snprintf(serial, sizeof(serial), "emulator-%d", port - 1);
    legacy.adb_address = serial;
    CHECK(modavd_open(&legacy, &child) == MODAVD_E_INVALID && !child);
    CHECK(unsetenv("MODAVD_NEXT_PROFILE") == 0);
    CHECK(rmdir(slot) == 0 && rmdir(path) == 0);
    modavd_handle other = NULL;
    CHECK(modavd_open(&v4, &other) == MODAVD_E_INVALID);
    CHECK(unlink(binding) == 0);
    return h;
}

int main(int argc, char** argv)
{
    CHECK(argc && argv[0][0] == '/');
    CHECK(mkdtemp(dir) == dir);
    CHECK(atexit(cleanup) == 0);
    snprintf(token, sizeof(token), "%s/.emulator_console_auth_token", dir);
    write_token("local-fixture\n");
    listener = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in addr = { 0 };
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t len = sizeof(addr);
    CHECK(listener >= 0 && bind(listener, (struct sockaddr*)&addr, len) == 0);
    CHECK(getsockname(listener, (struct sockaddr*)&addr, &len) == 0 && listen(listener, 2) == 0);
    port = ntohs(addr.sin_port);
    char expected[64];
    snprintf(expected, sizeof(expected), "/videmulator%d", port);
    mx_shm_name(port, name, sizeof(name));
    CHECK(!strcmp(name, expected));
    int existing = shm_open(expected, O_RDONLY, 0);
    if (existing >= 0) {
        name[0] = 0;
        CHECK(0);
    }
    modavd_open_params params = { 0 };
    params.console_port = port;
    params.size = offsetof(modavd_open_params, producer_path);
    params.flags = MODAVD_OPEN_NO_START;
    modavd_handle h = NULL;
    CHECK(modavd_open(&params, &h) == MODAVD_E_NOT_READY); /* v4 caller */
    params.flags |= MODAVD_OPEN_WATCH;
    CHECK(modavd_open(&params, &h) == MODAVD_E_INVALID);
    params.size = sizeof(params);
    params.producer_path = argv[0];
    params.console_token_path = "relative";
    CHECK(modavd_open(&params, &h) == MODAVD_E_INVALID);
    params.console_token_path = token;
    CHECK(modavd_open(&params, &h) == MODAVD_E_NOT_FOUND);
    spawn_writer(16);
    modavd_handle stale = profile_client(argv[0]);
    CHECK(modavd_open(&params, &h) == MODAVD_OK);
    CHECK(capture(h, 16) == MODAVD_OK);
    modavd_handle other = NULL;
    params.console_token_path = NULL;
    CHECK(modavd_open(&params, &other) == MODAVD_OK);
    CHECK(modavd_capabilities(other) == MODAVD_CAP_SCREENCAP);
    CHECK(capture(other, 16) == MODAVD_OK);
    CHECK(modavd_key(other, 0, 4, 1) == MODAVD_E_UNSUPPORTED);
    CHECK(modavd_touch_down(other, 0, 0, 1, 1, 1) == MODAVD_E_UNSUPPORTED);
    modavd_close(other);

    mx_console c;
    CHECK(mx_console_open(port, 2000, &c, h->watch) == MODAVD_OK);
    barrier();
    close(ready[0]);
    /* A different process takes a connection on the identical port. */
    int rogue = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(rogue >= 0 && connect(rogue, (struct sockaddr*)&addr, len) == 0);
    int receiver = accept(listener, NULL, NULL);
    char text[256] = { 0 };
    CHECK(receiver >= 0 && mx_watch_auth(h->watch, rogue, text, sizeof(text)) == MODAVD_E_IO);
    CHECK(text[0] == 0);
    close(receiver);
    close(rogue);

    write_token("local-fixture\nanother-line");
    CHECK(mx_watch_auth(h->watch, (int)c.sock, text, sizeof(text)) == MODAVD_E_IO);
    write_token("local-fixture\n");
    CHECK(chmod(token, 0644) == 0);
    CHECK(mx_watch_auth(h->watch, (int)c.sock, text, sizeof(text)) == MODAVD_E_IO);
    CHECK(chmod(token, 0600) == 0);
    CHECK(mx_watch_auth(h->watch, (int)c.sock, text, sizeof(text)) == MODAVD_OK);
    char original[160];
    snprintf(original, sizeof(original), "%s.original", token);
    CHECK(rename(token, original) == 0 && symlink(original, token) == 0);
    CHECK(mx_watch_auth(h->watch, (int)c.sock, text, sizeof(text)) == MODAVD_E_IO);
    unlink(original);
    mx_console_close(&c);
    retire();
    /* SIGTERM leaves a complete frame and its name behind. */
    CHECK(capture(h, 16) == MODAVD_E_NOT_FOUND);
    mx_video_info vi;
    CHECK(!mx_read_header(h, &vi) && !vi.width && !h->shm.view);
    CHECK(modavd_open(&params, &other) == MODAVD_E_NOT_FOUND);
    CHECK(shm_unlink(name) == 0);
    spawn_writer(31);
    int rc = MODAVD_E_NOT_FOUND;
    for (int i = 0; rc == MODAVD_E_NOT_FOUND && i < 100; ++i) {
        struct timespec ts = { 0, 10000000L };
        nanosleep(&ts, NULL);
        rc = capture(h, 31);
    }
    CHECK(rc == MODAVD_OK);
    CHECK(capture(stale, 31) == MODAVD_E_NOT_FOUND);
    modavd_close(stale);
    close(ready[0]);
    retire();
    modavd_close(h);
    close(listener);
    return 0;
}
