#pragma once
#include "../core/crc32.h"

/* Physical LBAs in the reserve immediately below battery history. Each
   rotating head duplicates a committed data page, published last. */
enum {
    BJ_BASE=0xe7e000, BJ_SECTORS=8192, BJ_HEADS=16, BJ_DATA=BJ_SECTORS-BJ_HEADS,
    BJ_MAGIC=0x314a4250, BJ_COUNT=29, BJ_ERROR=1, BJ_RECOVERED=2
};
typedef struct { unsigned tick, code, a, b; } BootEvent;
typedef union {
    struct {
        unsigned magic, owner, seq, prev, boot, loader, error, count, flags, lost, first;
        BootEvent events[BJ_COUNT];
        unsigned checksum;
    };
    unsigned words[128];
} BootPage;
_Static_assert(sizeof(BootPage)==512,"boot log sector");

static inline unsigned boot_crc(const BootPage *p)
{
    return ~ieee_crc32_update(~0u,p,508);
}

static inline int boot_valid(const BootPage *p)
{
    return p->magic==BJ_MAGIC && p->owner && p->seq && p->prev<p->seq &&
        p->boot && p->boot<=p->seq && p->error<=p->seq &&
        p->count && p->count<=BJ_COUNT && p->checksum==boot_crc(p);
}

static inline unsigned boot_data(unsigned seq) { return BJ_BASE+BJ_HEADS+(seq-1)%BJ_DATA; }
static inline unsigned boot_head(unsigned seq) { return BJ_BASE+seq%BJ_HEADS; }
