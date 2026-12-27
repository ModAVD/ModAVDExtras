/* SPDX-License-Identifier: LGPL-3.0-or-later */
#include <stdio.h>
#include "fake_frame.h"
#include <psapi.h>
#include <tlhelp32.h>

typedef struct sample { DWORD handles, threads; SIZE_T bytes; } sample;

static int sample_process(sample* s)
{
    PROCESS_MEMORY_COUNTERS_EX pm={0};
    HANDLE self=GetCurrentProcess(), snap=CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD,0);
    if (snap==INVALID_HANDLE_VALUE) return 0;
    THREADENTRY32 e={0};
    e.dwSize=sizeof(e); s->threads=0;
    BOOL ok=Thread32First(snap,&e);
    if (ok) do { if (e.th32OwnerProcessID==GetCurrentProcessId()) ++s->threads; } while (Thread32Next(snap,&e));
    CloseHandle(snap);
    pm.cb=sizeof(pm);
    if (!ok || !s->threads || !GetProcessHandleCount(self,&s->handles) ||
        !GetProcessMemoryInfo(self,(PROCESS_MEMORY_COUNTERS*)&pm,sizeof(pm))) return 0;
    s->bytes=pm.PrivateUsage;
    return 1;
}

static int cycle(int port)
{
    modavd_open_params p={0};
    modavd_handle a=NULL,b=NULL;
    modavd_frame_info info={0};
    uint8_t bytes[4*33*2];
    p.size=sizeof(p); p.flags=MODAVD_OPEN_NO_START; p.console_port=port;
    info.size=sizeof(info);
    int ok=modavd_open(&p,&a)==MODAVD_OK && modavd_open(&p,&b)==MODAVD_OK && a && b && a!=b;
    modavd_close(a);
    if (ok) ok=modavd_capture(b,0,MODAVD_FMT_RGBA,0,bytes,sizeof(bytes),&info)==MODAVD_OK &&
               info.width==33 && info.height==2 && bytes[0]==0 && bytes[sizeof(bytes)-1]==255;
    modavd_close(b);
    return ok;
}
int main(void)
{
    const int port=65136;
    fake_frame f;
    sample prev={0};
    if (fake_frame_create(&f,port,33,2,33,2)) return 1;
    fake_frame_set_size(&f,33,2);
    /* NO_START, no console owner or process watch. Warm the OS lookup and
     * allocator before comparing three equal-size batches. */
    for (int batch=0;batch<4;++batch) {
        for (int i=0;i<32;++i) if (!cycle(port)) return 1;
        sample now;
        if (!sample_process(&now)) return 1;
        printf("batch %d: handles %lu, threads %lu, private bytes %zu\n",batch,now.handles,now.threads,now.bytes);
        if (batch>0 && (now.handles>prev.handles+2 || now.threads>prev.threads+1)) return 1;
#ifndef __SANITIZE_ADDRESS__
        /* Page-granular process accounting: a coarse ceiling, not a proof of
         * zero leaks. AddressSanitizer quarantine deliberately retains blocks. */
        if (batch>0 && now.bytes>prev.bytes+2u*1024u*1024u) return 1;
#endif
        if (!batch) prev=now;
    }
    fake_frame_destroy(&f);
    return 0;
}
