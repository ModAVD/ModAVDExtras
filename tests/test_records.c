/* Value checks on bounded, well-formed producer records. No emulator.
 * SPDX-License-Identifier: LGPL-3.0-or-later */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mx_internal.h"

static uint32_t state=0x8c433905u;
static uint32_t next_value(void)
{
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    return state;
}
static int frame_record(uint32_t n)
{
    const uint32_t formats[]={MODAVD_FMT_BGRA,MODAVD_FMT_RGBA,MODAVD_FMT_BGR};
    uint32_t w=1+next_value()%160, h=1+next_value()%9, format=formats[next_value()%3];
    uint32_t flags=next_value()%2 ? MODAVD_CAPTURE_BOTTOM_UP : 0;
    uint32_t bpp=format==MODAVD_FMT_BGR?3:4;
    int seq=(int)(next_value()%2);
    size_t size=MX_HEADER_SIZE+(size_t)w*h*4, outsize=(size_t)w*h*bpp;
    uint8_t* mem=malloc(size);
    uint8_t* out=malloc(outsize);
    if (!mem || !out) { free(mem); free(out); return 0; }
    mx_video_info header={w,h,seq?(60|MX_FPS_SEQLOCK):60,seq?2*n:n,10000u+n};
    memcpy(mem,&header,sizeof(header));
    for (size_t j=MX_HEADER_SIZE;j<size;++j) mem[j]=(uint8_t)next_value();
    mx_shm shm={0}; shm.view=mem; shm.size=size;
    modavd_frame_info info={0}; info.size=sizeof(info);
    int rc=mx_copy_frame(&shm,format,flags,mx_cpu_simd(),out,outsize,&info);
    int ok=rc==MODAVD_OK && info.width==(int32_t)w && info.height==(int32_t)h &&
           info.stride==(int32_t)(w*bpp) && info.frame_number==n && info.timestamp_us==10000u+n;
    for (uint32_t y=0;y<h && ok;++y) for (uint32_t x=0;x<w && ok;++x) {
        uint32_t row=flags?h-1-y:y;
        const uint8_t* s=mem+MX_HEADER_SIZE+4*((size_t)row*w+x);
        for (uint32_t k=0;k<bpp;++k) {
            uint32_t c=(format==MODAVD_FMT_RGBA && (k==0 || k==2)) ? 2-k:k;
            if (out[((size_t)y*w+x)*bpp+k]!=s[c]) ok=0;
        }
    }
    free(out); free(mem); return ok;
}
static int utf8_record(void)
{
    const char* const words[]={"a"," ","\n","\\","\xc3\xa9","\xe6\x96\x87","\xf0\x9f\x8c\xb1"};
    char text[MX_COMMIT_CHUNK*3+16], replay[sizeof(text)], cmd[MX_CONSOLE_LINE_MAX+1];
    size_t len=0, out=0;
    while (len < 2*MX_COMMIT_CHUNK+5u) {
        const char* w=words[next_value()%(sizeof(words)/sizeof(words[0]))];
        size_t l=strlen(w); memcpy(text+len,w,l); len+=l;
    }
    text[len]='\0';
    const char* p=text;
    while (*p) {
        const char* before=p;
        int newline=0, n=mx_text_commit_command(cmd,sizeof(cmd),&p,&newline);
        if (n<0 || p<=before || ((unsigned char)*p & 0xc0)==0x80) return 0;
        if (n) {
            if (n<11 || strncmp(cmd,"ime commit ",11) || (size_t)n!=strlen(cmd)) return 0;
            size_t bytes=(size_t)n-11;
            if (bytes>len-out) return 0;
            memcpy(replay+out,cmd+11,bytes); out+=bytes;
        }
        if (newline) { if (out==len) return 0; replay[out++]='\n'; }
    }
    return out==len && !memcmp(text,replay,len);
}
int main(void)
{
    for (unsigned i=1;i<=128;++i) {
        int port=1024+(int)(next_value()%10000);
        char serial[48], tcp[48];
        snprintf(serial,sizeof(serial),"emulator-%d",port);
        snprintf(tcp,sizeof(tcp),"localhost:%d",port+1);
        if (modavd_parse_console_port(serial)!=port || modavd_parse_console_port(tcp)!=port ||
            !frame_record(i) || !utf8_record()) {
            fprintf(stderr,"valid-record mismatch at case %u / seed 0x8c433905\n",i);
            return 1;
        }
    }
    puts("128 bounded producer frames, UTF-8 round trips and console/TCP address pairs matched");
    return 0;
}
