/* Thin SYS host driver for the dual-core BB (Cortex-M3 #1) libdemac APE decoder.
   BB code runs at 0x00000000 (loaded at 0x01000000).
   Both cores share ApeBbShared at 0x01010000. */
#pragma once
#include "ape/bb_ape.h"

static unsigned ape_slot_off, ape_last_chunk;

static inline void ape_dmb(void) { __asm__ volatile("dmb" ::: "memory"); }

static int ape_bb_send(unsigned cmd)
{
    ApeBbShared *s = APE_BB;
    s->cmd = cmd;
    ape_dmb();
    unsigned seq = s->cmd_seq + 1u;
    s->cmd_seq = seq;
    unsigned t0 = native_ticks24();
    while (s->ack_seq != seq) {
        kick();
        if (native_ticks24() - t0 > 200u * 24000u) return 0;
    }
    if (cmd==APE_BB_CMD_STOP) decoder_clock_ape_stop();
    return 1;
}

static int ape_pump_input(void)
{
    ApeBbShared *s = APE_BB;
    if (s->in_eof) return 1;
    unsigned wr = s->in_wr, used = wr - s->in_rd;
    if (used >= APE_BB_IN_BYTES - 4096u) return 1;
    unsigned left = s->file_size > current.position ? s->file_size - current.position : 0u;
    if (!left) { ape_dmb(); s->in_eof = 1; return 1; }
    unsigned want = left < 4096u ? left : 4096u;
    unsigned idx = wr & APE_BB_IN_MASK;
    unsigned first = APE_BB_IN_BYTES - idx;
    if (first > want) first = want;
    if (!read_exact(s->in_ring + idx, first)) return 0;
    if (want > first && !read_exact(s->in_ring, want - first)) return 0;
    ape_dmb();
    s->in_wr = wr + want;
    return 1;
}

static int ape_header(void)
{
    if (!APE_OV_BYTES || APE_OV_BYTES > APE_BB_CODE_LIMIT) return 0;
    CRU(0xcc) = 0x40004;
    delay_us(5);
    // Stock 78A open (0x0228) resets the accelerator path separately
    // from the BB core. Keep BB held until the overlay and header are ready.
    CRU(0x8c) = 0x02000000;
    CRU(0x90) = 0x08000000;
    delay_us(5);
    CRU(0xcc) = 0x00800080;
    delay_us(5);
    CRU(0xc8) = 0x00080008;
    delay_us(1000);
    CRU(0xcc) = 0x00800000;
    delay_us(5);
    CRU(0xc8) = 0x00080000;
    delay_us(5);
    if (!decoder_resource(APE_OV_OFFSET, (void *)APE_BB_CODE_ADDR, APE_OV_BYTES)) return 0;
    unsigned crc = crc32_bytes((const uint8_t *)APE_BB_CODE_ADDR, APE_OV_BYTES);
    if (crc != APE_OV_CRC) { native_failure(EV_RESOURCE, APE_ID, crc); return 0; }

    ApeBbShared *s = APE_BB;
    memset((void *)s, 0, __builtin_offsetof(ApeBbShared, in_ring));
    ape_slot_off = 0;
    s->file_size = current.size;

    uint8_t h[10];
    if (!read_exact(h, 10)) return 0;
    unsigned junk = 0;
    if (!memcmp(h, "ID3", 3) && h[3] >= 2 && h[3] <= 4) {
        for (unsigned i = 6; i < 10; i++) {
            if (h[i] & 128u) return 0;
            junk = junk * 128u + h[i];
        }
        junk += 10u + ((h[3] == 4 && (h[5] & 16u)) ? 10u : 0u);
    }
    if (junk + 32u > current.size || !music_file_seek(&current, junk)) return 0;
    unsigned hwant = current.size - junk;
    if (hwant > sizeof(s->hdr)) hwant = sizeof(s->hdr);
    if (!read_exact(s->hdr, hwant)) return 0;
    s->hdr_len = hwant;
    s->junk = junk;

    __asm__ volatile("dsb" ::: "memory");
    CRU(0xcc) = 0x40000;
    unsigned t0 = native_ticks24();
    while (s->magic != APE_BB_MAGIC) {
        kick();
        if (native_ticks24() - t0 > 50u * 24000u) return 0;
    }
    if (!ape_bb_send(APE_BB_CMD_PARSE)) return 0;
    if (s->state != APE_BB_ST_READY || s->err || !s->out_rate || !s->out_bits) return 0;
    unsigned cached = s->out_num_seekpoints;
    if (cached > APE_BB_MAX_SEEK) cached = APE_BB_MAX_SEEK;
    if (cached) {
        if (!music_file_seek(&current, s->out_seektable_pos)) return 0;
        if (!read_exact(s->seektable, cached * 4u)) return 0;
    }
    audio.rate = s->out_rate;
    audio.bits = s->out_bits;
    sw.frames = s->out_total_samples;
    return 1;
}

static int ape_seek_prepare(unsigned target_frame)
{
    ApeBbShared *s = APE_BB;
    if (!ape_bb_send(APE_BB_CMD_STOP)) return 0;
    unsigned fi = target_frame / s->out_blocksperframe;
    unsigned fpos = s->out_firstframe;
    if (fi < s->out_num_seekpoints) {
        if (fi < APE_BB_MAX_SEEK) fpos = s->seektable[fi];
        else if (!music_file_seek(&current, s->out_seektable_pos + fi * 4u) ||
                 !read_exact(&fpos, sizeof(fpos))) return 0;
        fpos += s->junk;
    } else if (fi) return 0;
    /* Entropy words are anchored at the first audio frame, after any tags. */
    unsigned offset = (fpos - s->out_firstframe) & 3u;
    if (fpos < s->out_firstframe || !music_file_seek(&current, fpos - offset)) return 0;
    s->in_wr = s->in_rd = s->in_eof = s->pcm_wr = s->pcm_rd = ape_slot_off = 0;
    ape_last_chunk = s->bb_chunks;
    s->start_frame = fi;
    s->skip_samples = target_frame % s->out_blocksperframe;
    s->start_firstbyte = 3u - offset;
    return ape_pump_input() && ape_pump_input() && ape_bb_send(APE_BB_CMD_RUN);
}

static void ape_pcm_out(uint32_t *dst, unsigned frames)
{
    ApeBbShared *s = APE_BB;
    unsigned idx = s->pcm_rd & APE_BB_PCM_MASK;
    memcpy(dst, s->pcm_slot[idx] + ape_slot_off * 2u, frames * 8u);
    ape_slot_off += frames;
    if (ape_slot_off >= s->pcm_count[idx]) {
        ape_slot_off = 0;
        ape_dmb();
        s->pcm_rd++;
    }
}
