/* SYS writes compressed bytes. BB publishes complete, CRC-checked frames. */
#pragma once
#include <stdint.h>

enum {
    FL_CAP=32768, FL_DOUBLE=18432, FL_RING_BYTES=32768,
    FL_CODE=0x01000000, FL_SHARED=0x01004000, FL_WORK=0x0100d000,
    FL_PLANES=0x01010000, FL_SCRATCH=0x01058000, FL_STACK=0x0105ff80,
    FL_MAGIC=0x31434c46
};

typedef struct { unsigned rate, bits, frames, block; } FlFormat;
typedef struct { unsigned number, count, assignment; } FlFrame;
typedef struct {
    volatile unsigned magic, request, done, cancel, error;
    volatile unsigned wr, rd, eof, put, take;
    volatile unsigned hw_calls, hw_fault, sw_calls;
    FlFormat fmt;
    unsigned start, target, first_sample, guard;
    FlFrame slot[2];
    uint8_t input[FL_RING_BYTES];
} FlShared;

_Static_assert(FL_SHARED+sizeof(FlShared)<=FL_WORK,"FLAC mailbox");
_Static_assert(FL_PLANES+4*FL_DOUBLE*sizeof(int32_t)<=FL_SCRATCH,"FLAC planes");
_Static_assert(2*FL_CAP<=4*FL_DOUBLE,"FLAC large block");
#define FL_BB ((FlShared *)FL_SHARED)

static inline void fl_barrier(void) { __asm__ volatile("dmb" ::: "memory"); }

static inline unsigned fl_slots(void) { return FL_BB->fmt.block<=FL_DOUBLE ? 2 : 1; }

static inline int32_t *fl_plane(unsigned slot,unsigned channel)
{
    return (int32_t *)FL_PLANES+(slot*2+channel)*FL_BB->fmt.block;
}
