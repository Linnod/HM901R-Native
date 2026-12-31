/* BB owns parsing, seeking, decoding and PCM packing. SYS services file I/O. */
#include "bb_stream.h"
#include "../core/bb_load.h"
#include "mp3/overlay.h"
#include <string.h>


static int memcmp(const void *x,const void *y,size_t n)
{
    const uint8_t *a=x,*b=y;
    while (n--) {
        int diff=*a++-*b++;
        if (diff) return diff;
    }
    return 0;
}

static int service(unsigned op,unsigned arg,unsigned value)
{
    unsigned next=stream->request+1;
    stream->op=op;
    stream->arg=arg;
    stream->value=value;
    stream_barrier();
    bb_end();
    stream->request=next;
    while (stream->reply!=next) {}
    stream_barrier();
    bb_begin();
    return stream->success;
}

static int read_exact(void *dst,unsigned bytes)
{
    return service(STREAM_READ,(uintptr_t)dst,bytes);
}

static int file_seek(unsigned pos) { return service(STREAM_POSITION,pos,0); }
static void seek_trace(unsigned event,unsigned value) { service(STREAM_TRACE,event,value); }

static int skip_chunk(unsigned start,unsigned n,unsigned end)
{
    if ((n&1) && n==end-start) return 0;
    return file_seek(start+n+(n&1));
}

#define FOUR(a,b,c,d) ((unsigned)(a)|((unsigned)(b)<<8)|((unsigned)(c)<<16)|((unsigned)(d)<<24))
static unsigned le32(const uint8_t *p) { return FOUR(p[0],p[1],p[2],p[3]); }
static unsigned be32(const uint8_t *p) { return __builtin_bswap32(le32(p)); }
static unsigned be16(const uint8_t *p) { return ((unsigned)p[0]<<8)|p[1]; }
enum { DSD_BANKS=3, PLANE=4096, HISTORY=48, SLICE=256, DSF_HEADER=92, LEAD=512-DSF_HEADER };
typedef union {
    uint8_t plane[2][HISTORY+PLANE+LEAD];
    uint8_t dff[2*HISTORY+2*PLANE+511+3];
} DsdBank;
typedef struct {
    uint32_t table[8][256][3];
    // At a group boundary BB uses both the old history and the new
    // planes. SYS may already be filling the following group's left plane.
    DsdBank bank[DSD_BANKS];
} DecodeWork;

static DecodeWork *const work_area=(DecodeWork *)0x01030000;
_Static_assert(MP3_ARENA_BASE+sizeof(Mp3Arena)<=0x01030000,"MP3 arena overlap");
_Static_assert(0x01030000+sizeof(DecodeWork)<=0x01040000,"DSD stack overlap");
typedef struct { unsigned data,frames,at,stride,group,offset,prime,bank,dsf_silence; } StreamState;
_Static_assert(STREAM_STATE+sizeof(StreamState)<=MP3_ARENA_BASE,"stream state overlaps MP3");
#define sw (*(StreamState *)STREAM_STATE)
#include "mp3.h"
#include "dsd.h"

static int process(unsigned command)
{
    int mp3=stream->format==STREAM_MP3;
    int dff=stream->format==STREAM_DFF;
    stream->count=stream->eof=0;
    if (command==STREAM_OPEN) {
        memset(&sw,0,sizeof(sw));
        if (!(mp3 ? mp3_header() : dff ? dff_header() : dsf_header())) return 0;
        stream->frames=sw.frames;
        stream->stride=sw.stride;
        return 1;
    }
    if (command==STREAM_SEEK) {
        sw.at=stream->target;
        sw.bank=0;
        sw.prime=1;
        int ok=mp3 ? mp3_seek_prepare(sw.at) : dff ? load_dff_block() : load_planes();
        sw.prime=0;
        if (ok && !mp3) plan_dsd_read();
        return ok;
    }
    if (command!=STREAM_NEXT) return 0;
    unsigned n;
    if (mp3) {
        Mp3Arena *a=MP3_ARENA;
        if (a->pcm_off==a->pcm_ready && !mp3_decode_frame()) return 0;
        if (a->eof) { stream->eof=1; return 1; }
        n=a->pcm_ready-a->pcm_off;
        if (n>STREAM_FRAMES) n=STREAM_FRAMES;
        mp3_pcm_out(stream->pcm,n);
    } else {
        if (sw.offset==sw.group) {
            sw.bank=next_bank(sw.bank);
            if (!(dff ? load_dff_block() : load_planes())) return 0;
        }
        n=sw.frames-sw.at;
        if (n>sw.group-sw.offset) n=sw.group-sw.offset;
        if (n>SLICE) n=SLICE;
        decimate(stream->pcm,n);
        sw.offset+=n;
        sw.at+=n;
        stream->eof=sw.at==sw.frames;
        plan_dsd_read();
    }
    stream->count=n;
    return 1;
}

__attribute__((noreturn)) void bb_reset(void)
{
    unsigned seen=0;
    bb_clock_init();
    stream->magic=STREAM_MAGIC;
    for (;;) {
        unsigned seq=stream->seq;
        if (seq==seen) continue;
        stream_barrier();
        bb_begin();
        stream->ok=process(stream->command);
        bb_end();
        stream_barrier();
        stream->ack=seen=seq;
    }
}

__attribute__((section(".vectors"), used))
const uintptr_t vectors[16]={STREAM_STACK,(uintptr_t)bb_reset};
