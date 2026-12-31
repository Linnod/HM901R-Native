/* Unified tiny resident stub for dual-core BB codecs (ALAC, WMA, OGG, AAC).
 * All four share the exact same host overlay slot (0x03014000), BB code base
 * (0x01000000), services struct, and API vtable. */
#pragma once
#include "host.h"

#define DUAL_HOST_API ((const HostApi *)HOST_BASE)

static int host_seek(unsigned pos) { return music_file_seek(&current, pos); }
static unsigned host_pos(void) { return current.position; }
static unsigned host_size(void) { return current.size; }
static const HostServices host_services = {
    read_exact, host_seek, host_pos, host_size,
    kick, native_ticks24, delay_us, native_failure
};

_Static_assert(ALAC_HOST_BYTES<=HOST_CODE_BYTES && WMA_HOST_BYTES<=HOST_CODE_BYTES &&
               OGG_HOST_BYTES<=HOST_CODE_BYTES && AAC_HOST_BYTES<=HOST_CODE_BYTES,
               "SYS code overlaps host state");

// BB is held in reset. Another decoder, a probe or mutable data can
// invalidate either image. Never trust a previous selection on its own.
static int dual_segment(unsigned off, unsigned dst, unsigned len, unsigned crc,
                        int reuse, unsigned *reads, unsigned *checks)
{
    if (!len) return 0;
    if (reuse && preload_part(off,dst,len)) reuse=0;
    for (;;) {
        unsigned t=native_ticks24();
        if (!reuse) {
            if (!decoder_resource(off,(void *)dst,len)) return 0;
            unsigned now=native_ticks24();
            *reads+=now-t;
            t=now;
        }
        unsigned actual=crc32_bytes((const uint8_t *)dst,len);
        *checks+=native_ticks24()-t;
        if (actual==crc) return 1;
        if (!reuse) return 0;
        reuse=0;
    }
}

static __attribute__((noinline)) int dual_load(unsigned idx)
{
    static unsigned resident;
    if (idx>=sizeof dual_codecs) return 0;
    const DecoderImage *image=images+dual_codecs[idx];
    int reuse=resident==idx+1;
    resident=0;
    CRU(0xcc) = 0x40004;
    delay_us(5);
    unsigned reads=0, checks=0;
    if (!dual_segment(image->bb.off, BB_CODE_BASE, image->bb.len, image->bb.crc, reuse, &reads, &checks) ||
        !dual_segment(image->host.off, HOST_BASE, image->host.len, image->host.crc, reuse, &reads, &checks))
        return 0;
    native_log(EV_AUDIO_TIME,13,reads);
    native_log(EV_AUDIO_TIME,14,checks);
    resident=idx+1;
    return 1;
}

static int dual_header(void)
{
    unsigned idx = software == WMA_ID ? 1u : software == OGG_ID ? 2u : software == AAC_ID ? 3u : 0u;
    if (!dual_load(idx)) return 0;
    unsigned file_ticks=audio.file_ticks, t=native_ticks24();
    int ok=DUAL_HOST_API->open(&host_services, &audio.rate, &audio.bits, &sw.frames);
    native_log(EV_AUDIO_TIME,15,native_ticks24()-t);
    native_log(EV_AUDIO_TIME,16,audio.file_ticks-file_ticks);
    return ok;
}

static int dual_seek_prepare(unsigned target_frame)
{
    sw.offset = sw.group = 0u;
    unsigned t=native_ticks24();
    int ok=DUAL_HOST_API->seek(&host_services, target_frame);
    native_log(EV_AUDIO_TIME,17,native_ticks24()-t);
    return ok;
}

static int dual_decode_next(void)
{
    int eof = 0;
    sw.offset = 0u;
    int ok = DUAL_HOST_API->decode_next(&host_services, &sw.group, &eof);
    if (eof) audio.end = 1u;
    return ok;
}

static void dual_pcm_out(uint32_t *dst, unsigned frames)
{
    DUAL_HOST_API->pcm_out(dst, sw.offset, frames);
    sw.offset += frames;
}
