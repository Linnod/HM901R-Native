/* Resident adapter for the dual-core FLAC overlays. */
#pragma once
#include "dual.h"
#include "flac/host_overlay.h"

#define FL_HOST ((const FlHostApi *)HOST_BASE)
_Static_assert(FLAC_OV_BYTES<=FL_SHARED-FL_CODE,"FLAC BB code overlaps mailbox");
_Static_assert(FLAC_HOST_BYTES<=HOST_CODE_BYTES,"FLAC host slot");

static int fl_load(unsigned off, unsigned dst, unsigned len, unsigned crc)
{
    return len && decoder_resource(off,(void *)dst,len) &&
           crc32_bytes((const uint8_t *)dst,len)==crc;
}

static int fl_header(void)
{
    if (!fl_load(FLAC_OV_OFFSET,FL_CODE,FLAC_OV_BYTES,FLAC_OV_CRC) ||
        !fl_load(FLAC_HOST_OFFSET,HOST_BASE,FLAC_HOST_BYTES,FLAC_HOST_CRC)) return 0;
    if (!FL_HOST->open(&host_services,&audio.rate,&audio.bits,&sw.frames)) return 0;
    native_log(EV_FLAC,0,FL_BB->fmt.block);
    return 1;
}

static void fl_report(void)
{
    if (software!=FLAC_ID) return;
    native_log(EV_FLAC,13,FL_BB->hw_calls);
    native_log(EV_FLAC,14,FL_BB->sw_calls);
    native_log(EV_FLAC,15,FL_BB->hw_fault);
}
