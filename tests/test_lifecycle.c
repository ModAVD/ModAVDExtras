/* SPDX-License-Identifier: LGPL-3.0-or-later */
#include <dirent.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include "fake_frame.h"

static modavd_handle open_frame(int port)
{
    modavd_open_params p = {0};
    modavd_handle h = NULL;
    p.size = sizeof(p); p.console_port = port; p.flags = MODAVD_OPEN_NO_START;
    if (modavd_open(&p, &h) != MODAVD_OK) return NULL;
    return h;
}

/* captures counts whole frames; the reader goes on until told to stop. */
typedef struct reader { modavd_handle h; int w; int failed; atomic_int captures, stop; } reader;
static void* capture_many(void* opaque)
{
    reader* r = opaque;
    uint8_t bytes[39*4*4];
    for (int i=0; i<128 || !r->stop; ++i) {
        modavd_frame_info info = {0}; info.size = sizeof(info);
        if (modavd_capture(r->h,0,MODAVD_FMT_RGBA,0,bytes,sizeof(bytes),&info) != MODAVD_OK ||
            info.width != r->w || info.height != 4 || info.stride != r->w*4 ||
            info.timestamp_us != 123456789ull) { r->failed=1; atomic_fetch_add(&r->captures,1); break; }
        for (int y=0;y<4;++y) for (int x=0;x<r->w;++x) {
            uint8_t* p=bytes+4*(y*r->w+x);
            if (p[0]!=(x^y) || p[1]!=y || p[2]!=x || p[3]!=255) r->failed=1;
        }
        atomic_fetch_add(&r->captures,1);
    }
    return NULL;
}

#ifdef __linux__
static int entries(const char* path)
{
    DIR* dir=opendir(path);
    int seen=0;
    if (!dir) return -1;
    while (readdir(dir)) ++seen;
    closedir(dir);
    return seen;
}
static int frame_mappings(void)
{
    FILE* fp=fopen("/proc/self/maps","r");
    char line[1024];
    int n=0;
    if (!fp) return -1;
    while (fgets(line,sizeof(line),fp)) if (strstr(line,"videmulator65136")) ++n;
    fclose(fp);
    return n;
}
#endif

int main(void)
{
    const int port=65136;
    fake_frame f;
    if (fake_frame_create(&f,port,31,4,31,4)) return 1;
    fake_frame_set_size(&f,31,4);
    modavd_handle old=open_frame(port);
    if (!old) return 1;
    reader a={old,31,0,0,0};
    pthread_t thread;
    if (pthread_create(&thread,NULL,capture_many,&a)) return 1;
    /* Retire the producer and publish a new geometry at the same name while
     * an in-flight POSIX reader still owns its old mapping. */
    while (!a.captures) sched_yield();
    fake_frame_destroy(&f);
    if (fake_frame_create(&f,port,39,4,39,4)) return 1;
    int seen=a.captures;
    while (a.captures<seen+16 && !a.failed) sched_yield(); /* and it captures on */
    a.stop=1;
    reader b={open_frame(port),39,0,0,1};
    if (!b.h) return 1;
    capture_many(&b);
    if (pthread_join(thread,NULL)) return 1;
    modavd_close(a.h); modavd_close(b.h);
    if (a.failed || b.failed) return 1;
#ifdef __linux__
    int fd=entries("/proc/self/fd"), tasks=entries("/proc/self/task"), maps=frame_mappings();
    if (fd<0 || tasks<0 || maps!=1) return 1;
#endif
    for (int n=0;n<1000;++n) {
        modavd_handle h1=open_frame(port), h2=open_frame(port);
        if (!h1 || !h2 || h1==h2 || modavd_console_port(h1)!=port) return 1;
        modavd_close(h1); modavd_close(h2);
    }
#ifdef __linux__
    int endfd=entries("/proc/self/fd"), endtasks=entries("/proc/self/task"), endmaps=frame_mappings();
    printf("fd %d->%d, tasks %d->%d, frame mappings %d->%d\n",fd,endfd,tasks,endtasks,maps,endmaps);
    if (endfd!=fd || endtasks>tasks || endmaps!=maps) return 1;
#endif
    fake_frame_destroy(&f);
    puts("2000 handles closed; both generations retained distinct, correct pixels");
    return 0;
}
