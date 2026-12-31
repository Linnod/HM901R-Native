#pragma once
/* Physical sectors. Provision only on a verified volume. Never use a
   physical address from an update, a radio command or an SD file. */
#include "ota_layout.h"
#define FULL_MAGIC 0x3241544fu
#define FULL_FAMILY 0x4c320003u
#define FULL_VOLUME 0xd000u
#define FULL_ROOT 0x10000u
#define FULL_A (FULL_ROOT+1)
#define FULL_B (FULL_A+1+0x4800)
#define FULL_STAGE (FULL_B+1+0x4800)
#define FULL_MAP 9u
#define FULL_MAX (1+FULL_MAP+0x4800)
#define FULL_END (FULL_STAGE+FULL_MAX)
_Static_assert(FULL_ROOT >= FULL_VOLUME + 0x3000 && FULL_END <= 0x20000, "OTA bounds");
#define FULL_SLOT(i) ((i)==0 ? FULL_A : FULL_B)
enum { PACK_FULL = 1, PACK_DELTA = 2, APP_NATIVE = 2,
       SOURCE_CARD = 1, SOURCE_STAGE = 2 };
/* Wire words 0..11 are protected by word 12. On disk only, word 4 is
   TRIAL/GOOD and words 13..15 are order, source and pending receipt. */
#define FULL_PREFIX 64u
static inline int full_valid(const unsigned *h)
{
    if (h[0]!=FULL_MAGIC || h[1]!=OTA_BOARD || !h[2] || h[2]>9999 ||
        h[5]!=FULL_FAMILY || h[6]<(1+FULL_MAP)*512 || h[6]>FULL_MAX*512 ||
        (h[6]&511) || h[11]!=APP_NATIVE) return 0;
    for (unsigned i=FULL_PREFIX/4;i<128;i++) if (h[i]) return 0;
    if (h[4]) {
        if ((h[4]!=OTA_TRIAL && h[4]!=OTA_GOOD) || !h[13] ||
            (h[14]!=SOURCE_CARD && h[14]!=SOURCE_STAGE) || h[15]>1) return 0;
    } else if (h[13] || h[14] || h[15]) return 0;
    return h[10]==PACK_FULL ? (!h[7] && !h[9]) :
           h[10]==PACK_DELTA && h[7] && h[7]<=9999;
}
static inline int full_base_matches(const unsigned *h, unsigned version, unsigned crc)
{
    return h[10]==PACK_FULL || (h[7]==version && h[9]==crc);
}
static inline int full_accept(const unsigned *h, unsigned version, unsigned crc)
{
    return full_valid(h) && !h[4] && full_base_matches(h,version,crc);
}
