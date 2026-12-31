/* Bare-metal Cortex-M3 #1 (BB/CAL) runtime for libdemac APE decoder
   using the RKnanoD hardware APE NNFilter accelerator (0x01060000) + BB DMAC (0x01070000).
   Runs autonomously on BB while SYS handles I2S DMA, SD I/O and Bluetooth. */
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "libdemac/demac.h"
#include "libdemac/entropy.h"
#include "libdemac/filter.h"
#include "libdemac/predictor.h"
#include "bb_ape.h"
#include "../../core/bb_load.h"

#define HW_REG(a) (*(volatile uint32_t *)(uintptr_t)(a))

enum {
    APE_HW_BASE     = 0x01060000u,
    APE_HW_CTRL     = APE_HW_BASE + 0x00u,
    APE_HW_CFG1     = APE_HW_BASE + 0x04u,
    APE_HW_LEN      = APE_HW_BASE + 0x0cu,
    APE_HW_RST      = APE_HW_BASE + 0x10u,
    APE_HW_MODE     = APE_HW_BASE + 0x20u,
    APE_HW_FIFO_IN  = APE_HW_BASE + 0x40u,
    APE_HW_FIFO_OUT = APE_HW_BASE + 0xa0u,

    BB_DMAC_BASE    = 0x01070000u,
    BB_DMAC_RAWTFR  = BB_DMAC_BASE + 0x2c0u,
    BB_DMAC_MASKTFR = BB_DMAC_BASE + 0x310u,
    BB_DMAC_CLRTFR  = BB_DMAC_BASE + 0x338u,
    BB_DMAC_CFG     = BB_DMAC_BASE + 0x398u,
    BB_DMAC_CHEN    = BB_DMAC_BASE + 0x3a0u,
};

static inline void dmb(void) { __asm__ volatile("dmb" ::: "memory"); }

static uint32_t ape_hw_mode_word(int ver, unsigned comp)
{
    uint32_t m = (ver >= 3980) ? 0x80000000u : 0u;
    switch (comp) {
        case 2000: m |= 0x040b0000u; break;
        case 3000: m |= 0x100b0000u; break;
        case 4000: m |= 0x280ad000u; break;
        case 5000: m |= 0x440bdf00u; break;
        default:   break;
    }
    return m;
}

static void ape_hw_frame_init(int ver, unsigned comp)
{
    if (comp <= 1000u) return;
    HW_REG(APE_HW_LEN)  = (0x1000u << 15);
    HW_REG(APE_HW_MODE) = ape_hw_mode_word(ver, comp);
    HW_REG(APE_HW_MODE) |= 0x200000u;   /* reset NNFilter history & coeffs */
    HW_REG(APE_HW_RST)  = 3u;
    HW_REG(APE_HW_CTRL) = 0x01080108u;
    HW_REG(APE_HW_CFG1) = 0x00830083u;
    HW_REG(APE_HW_LEN)  = (0x1000u << 15) | 3u;
}

static void ape_hw_start(int ver, unsigned comp, uint32_t ch_flag,
                         int32_t *buf, unsigned count)
{
    HW_REG(APE_HW_LEN)  = (count << 15) | ch_flag;
    HW_REG(APE_HW_MODE) = ape_hw_mode_word(ver, comp);
    HW_REG(APE_HW_LEN)  = (count << 15) | ch_flag | 3u;

    /* Ensure BB DMAC is enabled and clear/mask TFR for ch0 & ch1 (exact match to 78A.bin 0xdaa) */
    HW_REG(BB_DMAC_CLRTFR)       = 0x03u;
    HW_REG(BB_DMAC_CLRTFR + 4u)  = 0u;
    HW_REG(BB_DMAC_MASKTFR)      = 0x0300u; /* mask IRQs (write-enable bits 8..9 = 1, mask bits 0..1 = 0) */
    HW_REG(BB_DMAC_MASKTFR + 4u) = 0u;

    /* Channel 1 (0x01070058): MEM -> APE_HW_FIFO_IN (matches 78A.bin 0x4f22..0x4f3a) */
    volatile uint32_t *c1 = (volatile uint32_t *)(uintptr_t)(BB_DMAC_BASE + 0x58u);
    c1[0]  = (uint32_t)(uintptr_t)buf; /* SAR */
    c1[1]  = 0u;
    c1[2]  = APE_HW_FIFO_IN;           /* DAR */
    c1[3]  = 0u;
    c1[4]  = 0u;                       /* LLP */
    c1[5]  = 0u;
    c1[6]  = 0x02109124u;              /* CTL_L (INT_EN = 0, polling) */
    c1[7]  = count;                    /* CTL_H (words) */
    c1[16] = 0x00000800u;              /* CFG_L */
    c1[17] = 0x00000807u;              /* CFG_H */

    /* Channel 0 (0x01070000): APE_HW_FIFO_OUT -> MEM (matches 78A.bin 0x4f3e..0x4f54) */
    volatile uint32_t *c0 = (volatile uint32_t *)(uintptr_t)(BB_DMAC_BASE + 0x00u);
    c0[0]  = APE_HW_FIFO_OUT;          /* SAR */
    c0[1]  = 0u;
    c0[2]  = (uint32_t)(uintptr_t)buf; /* DAR */
    c0[3]  = 0u;
    c0[4]  = 0u;                       /* LLP */
    c0[5]  = 0u;
    c0[6]  = 0x00a09424u;              /* CTL_L (INT_EN = 0, polling) */
    c0[7]  = count;                    /* CTL_H (words) */
    c0[16] = 0x00000400u;              /* CFG_L */
    c0[17] = 0x00000007u;              /* CFG_H */

    dmb();
    HW_REG(BB_DMAC_CFG)      = 1u;
    HW_REG(BB_DMAC_CFG + 4u) = 0u;
    HW_REG(BB_DMAC_CHEN)      = (HW_REG(BB_DMAC_CHEN) | 0x0202u);
    HW_REG(BB_DMAC_CHEN + 4u) = 0u;
    HW_REG(BB_DMAC_CHEN)      = (HW_REG(BB_DMAC_CHEN) | 0x0101u);
    HW_REG(BB_DMAC_CHEN + 4u) = 0u;

}

static int ape_hw_wait(void)
{
    /* Bounded wait for both DMA channels to auto-clear in ChEnReg */
    for (unsigned t = 0; t < 2000000u; t++) {
        if (!(HW_REG(BB_DMAC_CHEN) & 0x03u)) {
            HW_REG(BB_DMAC_CLRTFR) = 0x03u;
            dmb();
            return 1;
        }
    }
    dmb();
    return 0;
}

// The DMA completion bits cannot validate the NNFilter state. On the first
// ExtraHigh block after RUN, compare both stages with a fresh software
// decoder before prediction or publication. The seek pipeline has not
// started yet, so its spare plane is available for the reference.
static int checked_filter(struct ape_ctx_t *c, uint32_t channel, int32_t *data,
                          unsigned count, int verify)
{
    if (c->compressiontype <= 1000u || !count) return 1;
    int32_t *reference = APE_BB->ahead[0];
    if (verify) {
        struct demac_state_t *st = c->state;
        memcpy(reference, data, count * sizeof(*data));
        init_filter_32_10(st->f32, st->filterbuf64);
        init_filter_256_13(st->f256, st->filterbuf256);
        apply_filter_32_10(c->fileversion, st->f32, reference, count);
        apply_filter_256_13(c->fileversion, st->f256, reference, count);
    }
    ape_hw_start(c->fileversion, c->compressiontype, channel, data, count);
    if (!ape_hw_wait()) return 0;
    if (verify) {
        for (unsigned i = 0; i < count; ++i)
            if (reference[i] != data[i]) {
                APE_BB->err = 4;
                return 0;
            }
    }
    return 1;
}

static int hw_decode_chunk(struct ape_ctx_t *c, unsigned char *inbuf, int *firstbyte,
                           int *bytesconsumed, int32_t *d0, int32_t *d1, int count, unsigned discard, int verify)
{
    if ((c->channels == 1) || ((c->frameflags
        & (APE_FRAMECODE_PSEUDO_STEREO | APE_FRAMECODE_STEREO_SILENCE))
        == APE_FRAMECODE_PSEUDO_STEREO)) {
        entropy_decode(c, inbuf, firstbyte, bytesconsumed, d0, NULL, count);
        if (c->state->rc.error) return 0;
        if (c->frameflags & APE_FRAMECODE_MONO_SILENCE) return 1;
        if (!checked_filter(c, 0u, d0, count, verify)) return 0;
        predictor_decode_mono(&c->predictor, d0, count);
        if (c->channels == 2) {
            for (unsigned i = discard; i < (unsigned)count; i++) d1[i] = d0[i];
        }
    } else {
        entropy_decode(c, inbuf, firstbyte, bytesconsumed, d0, d1, count);
        if (c->state->rc.error) return 0;
        if ((c->frameflags & APE_FRAMECODE_STEREO_SILENCE)
            == APE_FRAMECODE_STEREO_SILENCE) return 1;
        if (!checked_filter(c, 0u, d0, count, verify)) return 0;
        if (!checked_filter(c, 0x20000000u, d1, count, verify)) return 0;
        predictor_decode_stereo(&c->predictor, d0, d1, count);
        // Preserve the filter and predictor history, but only reconstruct
        // stereo samples the host will actually play.
        for (unsigned i = discard; i < (unsigned)count; i++) {
            int32_t left = d1[i] - (d0[i] / 2);
            int32_t right = left + d0[i];
            d0[i] = left;
            d1[i] = right;
        }
    }
    return 1;
}

void *memcpy(void *d, const void *s, size_t n)
{
    uint8_t *a = d;
    const uint8_t *b = s;
    if (!(((uintptr_t)a | (uintptr_t)b) & 3u)) {
        uint32_t *wa = (uint32_t *)a;
        const uint32_t *wb = (const uint32_t *)b;
        while (n >= 4u) { *wa++ = *wb++; n -= 4u; }
        a = (uint8_t *)wa;
        b = (const uint8_t *)wb;
    }
    while (n--) *a++ = *b++;
    return d;
}

void *memset(void *d, int c, size_t n)
{
    uint8_t *a = d;
    uint8_t v = (uint8_t)c;
    if (!((uintptr_t)a & 3u)) {
        uint32_t w = (uint32_t)v * 0x01010101u;
        uint32_t *wa = (uint32_t *)a;
        while (n >= 4u) { *wa++ = w; n -= 4u; }
        a = (uint8_t *)wa;
    }
    while (n--) *a++ = v;
    return d;
}

void *memmove(void *d, const void *s, size_t n)
{
    uint8_t *a = d;
    const uint8_t *b = s;
    if (a < b) {
        while (n--) *a++ = *b++;
    } else if (a > b) {
        a += n;
        b += n;
        while (n--) *--a = *--b;
    }
    return d;
}

static unsigned le16(const uint8_t *p)
{
    return (unsigned)p[0] | ((unsigned)p[1] << 8);
}

static unsigned le32(const uint8_t *p)
{
    return (unsigned)p[0] | ((unsigned)p[1] << 8) |
           ((unsigned)p[2] << 16) | ((unsigned)p[3] << 24);
}

static int parse_header(ApeBbShared *s)
{
    const uint8_t *h = s->hdr;
    unsigned hlen = s->hdr_len;
    unsigned junk = s->junk;
    if (hlen < 32u || h[0] != 'M' || h[1] != 'A' || h[2] != 'C' || h[3] != ' ')
        return 0;
    struct ape_ctx_t *c = &s->ctx;
    memset(c, 0, sizeof(*c));
    c->state = &s->dec_state;
    c->seektable = s->seektable;
    c->maxseekpoints = APE_BB_MAX_SEEK;
    c->junklength = junk;
    c->fileversion = (int16_t)le16(h + 4);
    if (c->fileversion < 3970 || c->fileversion > 4150) return 0;

    if (c->fileversion >= 3980) {
        if (hlen < 52u) return 0;
        c->descriptorlength     = le32(h + 8);
        c->headerlength         = le32(h + 12);
        c->seektablelength      = le32(h + 16);
        c->wavheaderlength      = le32(h + 20);
        c->audiodatalength      = le32(h + 24);
        c->audiodatalength_high = le32(h + 28);
        c->wavtaillength        = le32(h + 32);
        if (c->descriptorlength < 52u || c->headerlength < 24u) return 0;
        if (c->descriptorlength + 24u > hlen) return 0;
        const uint8_t *hb = h + c->descriptorlength;
        c->compressiontype  = (uint16_t)le16(hb + 0);
        c->formatflags      = (uint16_t)le16(hb + 2);
        c->blocksperframe   = le32(hb + 4);
        c->finalframeblocks = le32(hb + 8);
        c->totalframes      = le32(hb + 12);
        c->bps              = (uint16_t)le16(hb + 16);
        c->channels         = (uint16_t)le16(hb + 18);
        c->samplerate       = le32(hb + 20);
        c->seektablefilepos = (int)(junk + c->descriptorlength + c->headerlength);
        c->firstframe       = (uint32_t)c->seektablefilepos + c->seektablelength + c->wavheaderlength;
        c->numseekpoints    = c->seektablelength / 4u;
    } else {
        const uint8_t *hb = h + 6;
        c->compressiontype  = (uint16_t)le16(hb + 0);
        c->formatflags      = (uint16_t)le16(hb + 2);
        c->channels         = (uint16_t)le16(hb + 4);
        c->samplerate       = le32(hb + 6);
        c->wavheaderlength  = le32(hb + 10);
        c->wavtaillength    = le32(hb + 14);
        c->totalframes      = le32(hb + 18);
        c->finalframeblocks = le32(hb + 22);
        c->bps = (c->formatflags & MAC_FORMAT_FLAG_8_BIT) ? 8u :
                 (c->formatflags & MAC_FORMAT_FLAG_24_BIT) ? 24u : 16u;
        /* The supported pre-3980 format uses four 73728-block groups. */
        c->blocksperframe = 73728u * 4u;
        unsigned off = 32u;
        if (c->formatflags & MAC_FORMAT_FLAG_HAS_PEAK_LEVEL) off += 4u;
        if (c->formatflags & MAC_FORMAT_FLAG_HAS_SEEK_ELEMENTS) {
            if (off + 4u > hlen) return 0;
            c->numseekpoints = le32(h + off);
            off += 4u;
        } else {
            c->numseekpoints = c->totalframes;
        }
        /* In the old layout a stored WAV header precedes the seek table. */
        if (!(c->formatflags & MAC_FORMAT_FLAG_CREATE_WAV_HEADER)) off += c->wavheaderlength;
        c->seektablefilepos = (int)(junk + off);
        c->seektablelength  = c->numseekpoints * 4u;
        c->firstframe       = (uint32_t)c->seektablefilepos + c->seektablelength;
    }

    if (!c->totalframes || !c->blocksperframe) return 0;
    if (c->channels != 1 && c->channels != 2) return 0;
    if (c->bps != 8 && c->bps != 16 && c->bps != 24) return 0;
    if (c->samplerate < 8000 || c->samplerate > 192000) return 0;
    if (c->compressiontype != 1000 && c->compressiontype != 2000 &&
        c->compressiontype != 3000 && c->compressiontype != 4000 &&
        c->compressiontype != 5000) return 0;
    if ((uint32_t)c->seektablefilepos > s->file_size ||
        c->numseekpoints > (s->file_size - (uint32_t)c->seektablefilepos) / 4u) return 0;
    uint64_t total = (uint64_t)(c->totalframes - 1u) * c->blocksperframe + c->finalframeblocks;
    if (!total || total > 0x7fffffffu) return 0;
    c->totalsamples = (uint32_t)total;

    s->out_rate           = c->samplerate;
    s->out_bits           = c->bps;
    s->out_channels       = c->channels;
    s->out_total_samples  = c->totalsamples;
    s->out_seektable_pos  = (uint32_t)c->seektablefilepos;
    s->out_num_seekpoints = c->numseekpoints;
    s->out_firstframe     = c->firstframe;
    s->out_blocksperframe = c->blocksperframe;
    return 1;
}

static unsigned refill_local(ApeBbShared *s, unsigned *len, unsigned *pos, unsigned need, unsigned expect_seq)
{
    unsigned shift = (*pos) & ~3u;
    if (shift) {
        unsigned rem = *len > shift ? *len - shift : 0u;
        if (rem) memmove(s->local_in, s->local_in + shift, rem);
        *len = rem;
        *pos -= shift;
    }
    while (*len < need) {
        if (s->cmd_seq != expect_seq) return 0;
        uint32_t rd = s->in_rd;
        uint32_t eof = s->in_eof;
        dmb();
        uint32_t wr = s->in_wr;
        dmb();
        uint32_t avail = wr - rd;
        if (!avail) {
            if (eof) break;
            bb_end();
            while (s->in_wr == rd && !s->in_eof && s->cmd_seq == expect_seq)
                s->bb_starves++;
            bb_begin();
            continue;
        }
        uint32_t room = APE_BB_LOCAL_IN - *len;
        if (!room) break;
        uint32_t take = avail < room ? avail : room;
        uint32_t idx = rd & APE_BB_IN_MASK;
        uint32_t first = APE_BB_IN_BYTES - idx;
        if (first > take) first = take;
        memcpy(s->local_in + *len, s->in_ring + idx, first);
        if (take > first) memcpy(s->local_in + *len + first, s->in_ring, take - first);
        dmb();
        s->in_rd = rd + take;
        *len += take;
    }
    s->dec_state.rc.end = s->local_in + (*len & ~3u);
    return 1;
}

// Only complete discarded stereo chunks enter this pipeline. Each iteration
// owns one pair of planes for DMA. While channel 0 runs, finish prediction
// for the previous pair. While channel 1 runs, unpack the next pair.
// No DMA is outstanding at a refill, a command boundary or the final drain.
static int skip_stereo(ApeBbShared *s, unsigned seq, unsigned chunks,
                       unsigned *len, unsigned *pos, int *firstbyte)
{
    struct ape_ctx_t *c = &s->ctx;
    int32_t *left = s->decoded0, *right = s->decoded1;
    int32_t *other_l = s->ahead[0], *other_r = s->ahead[1];
    int consumed = 0;
    if (c->compressiontype == 4000) {
        // Check the first discarded pair too. Subsequent pairs can overlap.
        if (*len - *pos < 4096u && !refill_local(s, len, pos, 8192u, seq)) return 0;
        if (!hw_decode_chunk(c, s->local_in + *pos, firstbyte, &consumed,
                             left, right, APE_BB_CHUNK, APE_BB_CHUNK, 1)) return -1;
        *pos += (unsigned)consumed;
        s->bb_chunks++;
        bb_checkpoint();
        --chunks;
        left = s->ahead[0]; right = s->ahead[1];
        other_l = s->decoded0; other_r = s->decoded1;
    }
    if (*len - (*pos & ~3u) < 4096u &&
        !refill_local(s, len, pos, 8192u, seq)) return 0;
    entropy_decode(c, s->local_in + (*pos & ~3u), firstbyte, &consumed,
                   left, right, APE_BB_CHUNK);
    if (c->state->rc.error) return -1;
    *pos = (*pos & ~3u) + (unsigned)consumed;

    for (unsigned i = 0; i < chunks; ++i) {
        if (s->cmd_seq != seq) return 0;
        ape_hw_start(c->fileversion, c->compressiontype, 0, left, APE_BB_CHUNK);
        if (i) predictor_decode_stereo(&c->predictor, other_l, other_r, APE_BB_CHUNK);
        if (!ape_hw_wait()) return -1;

        int more = i + 1u < chunks;
        if (more && *len - (*pos & ~3u) < 4096u &&
            !refill_local(s, len, pos, 8192u, seq)) return 0;
        ape_hw_start(c->fileversion, c->compressiontype, 0x20000000u, right, APE_BB_CHUNK);
        if (more) {
            unsigned base = *pos & ~3u;
            entropy_decode(c, s->local_in + base, firstbyte, &consumed,
                           other_l, other_r, APE_BB_CHUNK);
            *pos = base + (unsigned)consumed;
        }
        if (!ape_hw_wait() || c->state->rc.error) return -1;
        s->bb_chunks++;
        bb_checkpoint();
        int32_t *tmp = left; left = other_l; other_l = tmp;
        tmp = right; right = other_r; other_r = tmp;
    }
    predictor_decode_stereo(&c->predictor, other_l, other_r, APE_BB_CHUNK);
    return 1;
}

static void run_decode(ApeBbShared *s, unsigned expect_seq)
{
    struct ape_ctx_t *c = &s->ctx;
    unsigned frame_idx = s->start_frame;
    unsigned skip = s->skip_samples;
    int firstbyte = (int)s->start_firstbyte;
    unsigned local_len = 0, local_pos = 0;
    unsigned shift = 32u - c->bps;

    int verify = c->compressiontype == 4000;
    s->state = APE_BB_ST_RUN;
    while (frame_idx < c->totalframes) {
        if (s->cmd_seq != expect_seq) return;
        if (!refill_local(s, &local_len, &local_pos, 4096u, expect_seq)) return;
        unsigned align_pos = local_pos & ~3u;
        unsigned remaining = local_len - align_pos;
        /* CRC, range startup and normalization take 9 bytes, or 13 with
           frame flags. Either size rounds to whole words at any firstbyte. */
        if (remaining < 12u || (remaining < 16u && (s->local_in[align_pos + firstbyte] & 0x80u))) {
            s->err = 2;
            goto failed;
        }
        c->currentframeblocks = (frame_idx == c->totalframes - 1u)
            ? (int)c->finalframeblocks : (int)c->blocksperframe;
        int consumed = 0;
        init_entropy_decoder(c, s->local_in + align_pos, &firstbyte, &consumed);
        init_predictor_decoder(&c->predictor);
        ape_hw_frame_init(c->fileversion, c->compressiontype);
        local_pos = align_pos + (unsigned)consumed;
        unsigned rem = (uint32_t)c->currentframeblocks;

        if (skip >= 2u * APE_BB_CHUNK && skip < rem && c->channels == 2 &&
            c->compressiontype > 1000 && !c->frameflags) {
            unsigned chunks = skip / APE_BB_CHUNK;
            int rc = skip_stereo(s, expect_seq, chunks, &local_len, &local_pos, &firstbyte);
            if (rc < 0) goto failed;
            if (!rc) return;
            verify = 0;
            rem -= chunks * APE_BB_CHUNK;
            skip -= chunks * APE_BB_CHUNK;
        }
        while (rem > 0) {
            if (s->cmd_seq != expect_seq) return;
            if (local_len - (local_pos & ~3u) < 4096u) {
                if (!refill_local(s, &local_len, &local_pos, 8192u, expect_seq)) return;
            }
            unsigned chunk = rem < APE_BB_CHUNK ? rem : APE_BB_CHUNK;
            align_pos = local_pos & ~3u;
            consumed = 0;
            if (!hw_decode_chunk(c, s->local_in + align_pos, &firstbyte, &consumed,
                                 s->decoded0, s->decoded1, (int)chunk, skip, verify))
                goto failed;
            verify = 0;
            local_pos = align_pos + (unsigned)consumed;
            rem -= chunk;
            s->bb_chunks++;  // Includes discarded seek prefix, even before PCM is ready.

            if (skip >= chunk) {
                bb_checkpoint();
                skip -= chunk;
                continue;
            }
            unsigned off = skip;
            skip = 0;
            unsigned n = chunk - off;

            bb_end();
            while ((s->pcm_wr - s->pcm_rd) >= APE_BB_PCM_SLOTS && s->cmd_seq == expect_seq) {}
            bb_begin();
            if (s->cmd_seq != expect_seq) return;
            uint32_t slot_idx = s->pcm_wr & APE_BB_PCM_MASK;
            uint32_t *dst = s->pcm_slot[slot_idx];
            if (c->channels == 2) {
                for (unsigned i = 0; i < n; i++) {
                    dst[2u * i]      = (uint32_t)s->decoded0[off + i] << shift;
                    dst[2u * i + 1u] = (uint32_t)s->decoded1[off + i] << shift;
                }
            } else {
                for (unsigned i = 0; i < n; i++) {
                    uint32_t v = (uint32_t)s->decoded0[off + i] << shift;
                    dst[2u * i]      = v;
                    dst[2u * i + 1u] = v;
                }
            }
            s->pcm_count[slot_idx] = n;
            dmb();
            s->pcm_wr++;
        }
        frame_idx++;
    }
    s->state = APE_BB_ST_EOF;
    return;
failed:
    if (!s->err) s->err = c->state->rc.error ? 5 : 3;
    dmb();
    s->state = APE_BB_ST_ERR;
}

static void bb_fault(void)
{
    for (;;) __asm__ volatile("wfi");
}

void bb_reset(void)
{
    ApeBbShared *s = APE_BB;
    s->err = 0;
    s->state = APE_BB_ST_READY;
    uint32_t last_seq = s->cmd_seq;
    s->ack_seq = last_seq;
    dmb();
    bb_clock_init();
    s->magic = APE_BB_MAGIC;

    for (;;) {
        uint32_t seq = s->cmd_seq;
        if (seq == last_seq) continue;
        dmb();
        uint32_t cmd = s->cmd;
        last_seq = seq;

        bb_begin();
        if (cmd == APE_BB_CMD_PARSE) {
            if (parse_header(s)) {
                s->err = 0;
                s->state = APE_BB_ST_READY;
            } else {
                s->err = 1;
                s->state = APE_BB_ST_ERR;
            }
            dmb();
            s->ack_seq = seq;
            dmb();
        } else if (cmd == APE_BB_CMD_RUN) {
            s->err = 0;
            s->state = APE_BB_ST_RUN;
            dmb();
            s->ack_seq = seq;
            dmb();
            run_decode(s, seq);
            dmb();
        } else if (cmd == APE_BB_CMD_STOP) {
            s->state = APE_BB_ST_READY;
            dmb();
            s->ack_seq = seq;
            dmb();
        } else {
            s->ack_seq = seq;
            dmb();
        }
        bb_end();
    }
}

__attribute__((section(".vectors"), used))
const uint32_t bb_vectors[16] = {
    APE_BB_STACK_TOP,
    (uint32_t)bb_reset,
    (uint32_t)bb_fault, (uint32_t)bb_fault, (uint32_t)bb_fault, (uint32_t)bb_fault,
    (uint32_t)bb_fault, (uint32_t)bb_fault, (uint32_t)bb_fault, (uint32_t)bb_fault,
    (uint32_t)bb_fault, (uint32_t)bb_fault, (uint32_t)bb_fault, (uint32_t)bb_fault,
    (uint32_t)bb_fault, (uint32_t)bb_fault,
};
