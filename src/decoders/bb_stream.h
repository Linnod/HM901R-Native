/* Shared SYS/BB interface for MP3, DSF and DFF. */
#pragma once
#include <stdint.h>
enum {
    STREAM_MAGIC=0x31525453, STREAM_CODE=0x01000000, STREAM_STACK=0x01049f80,
    STREAM_MAILBOX=0x01018000, STREAM_STATE=0x0101A000,
    STREAM_MP3=0, STREAM_DFF=8, STREAM_DSF=9,
    STREAM_OPEN=1, STREAM_SEEK, STREAM_NEXT,
    STREAM_READ=1, STREAM_POSITION, STREAM_TRACE,
    STREAM_FRAMES=512
};
typedef struct { uint32_t dst, bytes; } StreamRead;
typedef struct {
    volatile uint32_t magic, command, seq, ack, ok, format;
    volatile uint32_t request, reply, op, arg, value, success;
    uint32_t size, position, rate, bits, frames, target, count, eof;
    uint32_t stride;
    // SYS snapshots this span before NEXT, then fills it before the
    // following command. A zero length means no read this turn.
    StreamRead ahead;
    uint32_t pcm[2*STREAM_FRAMES];
} BbStream;
_Static_assert(STREAM_MAILBOX+sizeof(BbStream)<=STREAM_STATE,"stream mailbox overlaps state");
static BbStream *const stream=(BbStream *)STREAM_MAILBOX;
static inline void stream_barrier(void) { __asm__ volatile("dmb" ::: "memory"); }
