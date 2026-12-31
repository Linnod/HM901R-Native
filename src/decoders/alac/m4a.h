/* Compact, bounded MP4/M4A container parser for ALAC tracks.
 * Reads sample metadata directly from the file stream without loading the whole file.
 * Supports stco (32-bit) and co64 (64-bit, truncated to 32-bit file size <= 4 GiB),
 * stsz (constant or variable frame byte sizes), stsc (sample-to-chunk runs),
 * stts (time-to-sample runs) and alac magic cookie (inside stsd/alac or wave/alac). */
#pragma once
#include <stdint.h>
#include <string.h>

typedef int (*M4aReadFn)(void *ctx, uint64_t pos, void *dst, uint32_t len);

typedef struct {
    uint32_t offset;       /* file offset of box payload */
    uint32_t size;         /* payload size in bytes */
    uint32_t tag;          /* big-endian 4CC */
} M4aBox;

typedef struct {
    /* ALAC magic cookie (24 bytes starting after version/flags of inner 'alac' atom) */
    uint8_t  cookie[24];
    uint32_t max_samples_per_frame;
    uint32_t sample_rate;
    uint8_t  bits;
    uint8_t  channels;
    uint64_t total_samples;
#ifdef M4A_MODE_AAC
    uint32_t first_pcm, edit_frames;
#endif

    /* Sample table file offsets & entry counts */
    uint32_t stsz_pos, stsz_count, stsz_fixed;
    uint32_t stco_pos, stco_count, stco_is64;
    uint32_t stsc_pos, stsc_count;
    uint32_t stts_pos, stts_count;
    uint32_t mdhd_timescale;
    uint64_t mdhd_duration;

    /* Streaming cursor state for O(1) sequential frame reads */
    uint32_t cur_sample;
    uint32_t cur_chunk;         /* 1-based chunk index */
    uint32_t cur_chunk_pos;     /* file offset of cur_chunk start */
    uint32_t cur_in_chunk;      /* 0-based sample index inside cur_chunk */
    uint32_t cur_offset;        /* file offset of cur_sample */
    uint32_t cur_stsc_idx;      /* 0-based index into stsc */
    uint32_t cur_spc;           /* samples per chunk for cur_stsc_idx */
    uint32_t next_first_chunk;  /* first_chunk of stsc[cur_stsc_idx+1], or 0xFFFFFFFF */
} M4aTrack;

static inline uint32_t m4a_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static inline uint64_t m4a_be64(const uint8_t *p)
{
    return ((uint64_t)m4a_be32(p) << 32) | (uint64_t)m4a_be32(p + 4);
}

#define M4A_TAG(a, b, c, d) (((uint32_t)(a) << 24) | ((uint32_t)(b) << 16) | ((uint32_t)(c) << 8) | (uint32_t)(d))

static int m4a_read_box(M4aReadFn read, void *ctx, uint64_t pos, uint64_t end, M4aBox *out)
{
    if (pos + 8u > end) return 0;
    uint8_t h[16];
    if (!read(ctx, pos, h, 8u)) return 0;
    uint64_t sz = m4a_be32(h);
    uint32_t tag = m4a_be32(h + 4);
    uint32_t hdr = 8u;
    if (sz == 1u) {
        if (pos + 16u > end || !read(ctx, pos + 8u, h + 8, 8u)) return 0;
        sz = m4a_be64(h + 8);
        hdr = 16u;
    } else if (sz == 0u) {
        sz = end - pos;
    }
    if (sz < hdr || pos + sz > end) return 0;
    if (pos + hdr > 0xFFFFFFFFu || sz - hdr > 0xFFFFFFFFu) return 0;
    out->offset = (uint32_t)(pos + hdr);
    out->size = (uint32_t)(sz - hdr);
    out->tag = tag;
    return 1;
}

static int m4a_parse_alac_cookie(M4aReadFn read, void *ctx, uint32_t pos, uint32_t len, M4aTrack *t)
{
    if (len < 28u) return 0;
    uint8_t buf[28];
    if (!read(ctx, pos, buf, 28u)) return 0;
    /* buf[0..3] = version + flags (0), buf[4..27] = 24-byte ALACSpecificConfig */
    memcpy(t->cookie, buf + 4, 24u);
    t->max_samples_per_frame = m4a_be32(t->cookie + 0);
    t->bits = t->cookie[5];
    t->channels = t->cookie[9];
    t->sample_rate = m4a_be32(t->cookie + 20);
    return t->max_samples_per_frame > 0 && t->max_samples_per_frame <= 4096u &&
           (t->bits == 16u || t->bits == 24u) &&
           (t->channels == 1u || t->channels == 2u) &&
           t->sample_rate >= 8000u && t->sample_rate <= 192000u;
}

#ifdef M4A_MODE_AAC
static const uint32_t m4a_aac_rates[12] = {
    96000, 88200, 64000, 48000, 44100, 32000,
    24000, 22050, 16000, 12000, 11025, 8000
};

static int m4a_child(M4aReadFn read, void *ctx, const M4aBox *parent, uint32_t tag, M4aBox *box)
{
    uint64_t pos = parent->offset, end = pos + parent->size;
    while (m4a_read_box(read, ctx, pos, end, box)) {
        if (box->tag == tag) return 1;
        pos = (uint64_t)box->offset + box->size;
    }
    return 0;
}

/* AAC encoders commonly describe priming and padding with one normal-speed
 * edit. Its start is in media ticks, but its duration is in movie ticks.
 * Leave the packet timeline intact for absent or more complex edit lists. */
static void m4a_aac_edit(M4aReadFn read, void *ctx, const M4aBox *moov,
                         const M4aBox *trak, M4aTrack *t)
{
    M4aBox edts, elst, mvhd;
    uint8_t e[28], h[24];
    if (t->mdhd_timescale != t->sample_rate || t->total_samples > UINT32_MAX ||
        !m4a_child(read, ctx, trak, M4A_TAG('e','d','t','s'), &edts) ||
        !m4a_child(read, ctx, &edts, M4A_TAG('e','l','s','t'), &elst) ||
        elst.size < 20u || !read(ctx, elst.offset, e, elst.size >= 28u ? 28u : 20u) ||
        e[0] > 1 || (e[0] && elst.size < 28u) || m4a_be32(e + 4) != 1u ||
        m4a_be32(e + (e[0] ? 24 : 16)) != 0x10000u) return;
    uint64_t duration = e[0] ? m4a_be64(e + 8) : m4a_be32(e + 8);
    uint64_t start = e[0] ? m4a_be64(e + 16) : m4a_be32(e + 12);
    if (!duration || duration > UINT32_MAX || start >= t->total_samples ||
        (!e[0] && start > INT32_MAX) ||
        !m4a_child(read, ctx, moov, M4A_TAG('m','v','h','d'), &mvhd) ||
        mvhd.size < sizeof(h) || !read(ctx, mvhd.offset, h, sizeof(h)) || h[0] > 1) return;
    uint32_t scale = m4a_be32(h + (h[0] ? 20 : 12));
    if (!scale) return;
    uint64_t length = (duration * t->sample_rate + scale / 2u) / scale;
    if (!length) return;
    if (length > t->total_samples - start) length = t->total_samples - start;
    t->first_pcm = (uint32_t)start;
    t->edit_frames = (uint32_t)length;
}

static uint32_t m4a_read_desc_len(const uint8_t *buf, uint32_t len, uint32_t *pos)
{
    uint32_t val = 0;
    for (int i = 0; i < 4 && *pos < len; i++) {
        uint8_t b = buf[(*pos)++];
        val = (val << 7) | (b & 0x7Fu);
        if (!(b & 0x80u)) return val;
    }
    return 0;
}

static int m4a_parse_esds(M4aReadFn read, void *ctx, uint32_t pos, uint32_t len, M4aTrack *t)
{
    if (len < 16u) return 0;
    if (len > 256u) len = 256u;
    uint8_t buf[256];
    if (!read(ctx, pos, buf, len)) return 0;
    uint32_t p = 4u; /* skip FullBox version + flags */
    if (p >= len || buf[p++] != 0x03u) return 0;
    uint32_t es_len = m4a_read_desc_len(buf, len, &p);
    if (es_len < 3u || p + 3u > len) return 0;
    uint32_t es_end = p + es_len;
    if (es_end > len) return 0;
    p += 2u; /* ES_ID */
    uint8_t flags = buf[p++];
    if (flags & 0x80u) p += 2u; /* streamDependenceFlag */
    if (flags & 0x40u) {        /* URL_Flag */
        if (p >= es_end) return 0;
        p += 1u + buf[p];
    }
    if (flags & 0x20u) p += 2u; /* OCRstreamFlag */
    if (p >= es_end || buf[p++] != 0x04u) return 0;
    uint32_t dc_len = m4a_read_desc_len(buf, es_end, &p);
    if (dc_len < 13u || p + 13u > es_end) return 0;
    uint32_t dc_end = p + dc_len;
    if (dc_end > es_end) return 0;
    uint8_t oti = buf[p];
    if (oti != 0x40u && oti != 0x67u) return 0; /* MPEG-4 Audio or MPEG-2 AAC-LC */
    p += 13u; /* objectTypeIndication(1) + streamType(1) + bufferSizeDB(3) + maxBitrate(4) + avgBitrate(4) */
    if (p >= dc_end || buf[p++] != 0x05u) return 0;
    uint32_t asc_len = m4a_read_desc_len(buf, dc_end, &p);
    if (asc_len < 2u || p + asc_len > dc_end) return 0;

    uint8_t b0 = buf[p], b1 = buf[p + 1u];
    uint32_t aot = b0 >> 3;
    uint32_t sf_idx = ((uint32_t)(b0 & 7u) << 1) | (b1 >> 7);
    uint32_t ch_cfg = (b1 >> 3) & 0x0Fu;
    uint32_t sr = 0;
    if (sf_idx < 12u) {
        sr = m4a_aac_rates[sf_idx];
    } else if (sf_idx == 15u && asc_len >= 5u) {
        sr = ((uint32_t)(b1 & 0x7Fu) << 17) | ((uint32_t)buf[p + 2u] << 9) |
             ((uint32_t)buf[p + 3u] << 1) | (buf[p + 4u] >> 7);
        for (sf_idx = 0; sf_idx < 12u && m4a_aac_rates[sf_idx] != sr; ++sf_idx) {}
        if (sf_idx == 12u) return 0;
        p += 3u;
        asc_len -= 3u;
        ch_cfg = (buf[p + 1u] >> 3) & 0x0Fu;
    } else {
        return 0;
    }
    /* GASpecificConfig must describe independent 1024-sample LC frames.
       Allow the common sync extension with sbrPresentFlag cleared. */
    if (aot != 2u || (ch_cfg != 1u && ch_cfg != 2u) || (buf[p + 1u] & 7u))
        return 0;
    if (asc_len >= 4u && buf[p + 2u] == 0x56u && (buf[p + 3u] >> 5) == 7u &&
        (buf[p + 3u] != 0xe5u || asc_len < 5u || (buf[p + 4u] & 0x80u))) return 0;
    t->sample_rate = sr;
    t->channels = (uint8_t)ch_cfg;
    t->bits = 16u;
    t->max_samples_per_frame = 1024u;
    t->cookie[0] = (uint8_t)aot;
    t->cookie[1] = (uint8_t)sf_idx;
    t->cookie[2] = (uint8_t)ch_cfg;
    return 1;
}
#endif

static int m4a_parse_stsd(M4aReadFn read, void *ctx, uint32_t pos, uint32_t size, M4aTrack *t)
{
    if (size < 8u) return 0;
    uint8_t h[8];
    if (!read(ctx, pos, h, 8u)) return 0;
    uint32_t entries = m4a_be32(h + 4);
    uint64_t cur = (uint64_t)pos + 8u, end = (uint64_t)pos + size;
    for (uint32_t i = 0; i < entries && cur + 8u <= end; i++) {
        M4aBox e;
        if (!m4a_read_box(read, ctx, cur, end, &e)) return 0;
#ifdef M4A_MODE_AAC
        if (e.tag == M4A_TAG('m','p','4','a') && e.size >= 28u) {
            uint64_t cpos = (uint64_t)e.offset + 28u;
            uint64_t cend = (uint64_t)e.offset + e.size;
            /* Skip QuickTime sound sample entry v1/v2 extension if present */
            uint8_t vh[2];
            if (read(ctx, (uint64_t)e.offset + 8u, vh, 2u)) {
                uint32_t ver = ((uint32_t)vh[0] << 8) | vh[1];
                if (ver == 1u) cpos += 16u;
                else if (ver == 2u) cpos += 36u;
            }
            while (cpos + 8u <= cend) {
                M4aBox child;
                if (!m4a_read_box(read, ctx, cpos, cend, &child)) break;
                if (child.tag == M4A_TAG('e','s','d','s')) {
                    if (m4a_parse_esds(read, ctx, child.offset, child.size, t)) return 1;
                } else if (child.tag == M4A_TAG('w','a','v','e')) {
                    uint64_t wpos = child.offset, wend = (uint64_t)child.offset + child.size;
                    while (wpos + 8u <= wend) {
                        M4aBox wb;
                        if (!m4a_read_box(read, ctx, wpos, wend, &wb)) break;
                        if (wb.tag == M4A_TAG('e','s','d','s')) {
                            if (m4a_parse_esds(read, ctx, wb.offset, wb.size, t)) return 1;
                        }
                        wpos = (uint64_t)wb.offset + wb.size;
                    }
                }
                cpos = (uint64_t)child.offset + child.size;
            }
        }
#else
        if (e.tag == M4A_TAG('a','l','a','c') && e.size >= 28u) {
            /* AudioSampleEntry header is 28 bytes (reserved[6], data_ref[2], ver/rev/vendor[8],
             * ch[2], bits[2], predef[4], rate[4]). After that come child boxes. */
            uint64_t cpos = (uint64_t)e.offset + 28u;
            uint64_t cend = (uint64_t)e.offset + e.size;
            while (cpos + 8u <= cend) {
                M4aBox child;
                if (!m4a_read_box(read, ctx, cpos, cend, &child)) break;
                if (child.tag == M4A_TAG('a','l','a','c')) {
                    if (m4a_parse_alac_cookie(read, ctx, child.offset, child.size, t)) return 1;
                } else if (child.tag == M4A_TAG('w','a','v','e')) {
                    uint64_t wpos = child.offset, wend = (uint64_t)child.offset + child.size;
                    while (wpos + 8u <= wend) {
                        M4aBox wb;
                        if (!m4a_read_box(read, ctx, wpos, wend, &wb)) break;
                        if (wb.tag == M4A_TAG('a','l','a','c')) {
                            if (m4a_parse_alac_cookie(read, ctx, wb.offset, wb.size, t)) return 1;
                        }
                        wpos = (uint64_t)wb.offset + wb.size;
                    }
                }
                cpos = (uint64_t)child.offset + child.size;
            }
        }
#endif
        cur = (uint64_t)e.offset + e.size;
    }
    return 0;
}

static int m4a_parse_stbl(M4aReadFn read, void *ctx, uint32_t pos, uint32_t size, M4aTrack *t)
{
    uint64_t cur = pos, end = (uint64_t)pos + size;
    uint8_t h[12];
    int got_alac = 0;
    while (cur + 8u <= end) {
        M4aBox b;
        if (!m4a_read_box(read, ctx, cur, end, &b)) return 0;
        if (b.tag == M4A_TAG('s','t','s','d')) {
            if (m4a_parse_stsd(read, ctx, b.offset, b.size, t)) got_alac = 1;
        } else if (b.tag == M4A_TAG('s','t','s','z') && b.size >= 12u) {
            if (!read(ctx, b.offset, h, 12u)) return 0;
            t->stsz_fixed = m4a_be32(h + 4);
            t->stsz_count = m4a_be32(h + 8);
            t->stsz_pos = b.offset + 12u;
            if (!t->stsz_fixed && (uint64_t)t->stsz_count * 4u > (uint64_t)b.size - 12u) return 0;
        } else if (b.tag == M4A_TAG('s','t','c','o') && b.size >= 8u) {
            if (!read(ctx, b.offset, h, 8u)) return 0;
            t->stco_count = m4a_be32(h + 4);
            t->stco_pos = b.offset + 8u;
            t->stco_is64 = 0u;
            if ((uint64_t)t->stco_count * 4u > (uint64_t)b.size - 8u) return 0;
        } else if (b.tag == M4A_TAG('c','o','6','4') && b.size >= 8u) {
            if (!read(ctx, b.offset, h, 8u)) return 0;
            t->stco_count = m4a_be32(h + 4);
            t->stco_pos = b.offset + 8u;
            t->stco_is64 = 1u;
            if ((uint64_t)t->stco_count * 8u > (uint64_t)b.size - 8u) return 0;
        } else if (b.tag == M4A_TAG('s','t','s','c') && b.size >= 8u) {
            if (!read(ctx, b.offset, h, 8u)) return 0;
            t->stsc_count = m4a_be32(h + 4);
            t->stsc_pos = b.offset + 8u;
            if ((uint64_t)t->stsc_count * 12u > (uint64_t)b.size - 8u) return 0;
        } else if (b.tag == M4A_TAG('s','t','t','s') && b.size >= 8u) {
            if (!read(ctx, b.offset, h, 8u)) return 0;
            t->stts_count = m4a_be32(h + 4);
            t->stts_pos = b.offset + 8u;
            if ((uint64_t)t->stts_count * 8u > (uint64_t)b.size - 8u) return 0;
        }
        cur = (uint64_t)b.offset + b.size;
    }
    return got_alac && t->stsz_count && t->stco_count && t->stsc_count;
}

static int m4a_parse_trak(M4aReadFn read, void *ctx, uint32_t pos, uint32_t size, M4aTrack *t)
{
    M4aTrack tmp;
    memset(&tmp, 0, sizeof(tmp));
    uint64_t cur = pos, end = (uint64_t)pos + size;
    while (cur + 8u <= end) {
        M4aBox b;
        if (!m4a_read_box(read, ctx, cur, end, &b)) return 0;
        if (b.tag == M4A_TAG('m','d','i','a')) {
            uint64_t mcur = b.offset, mend = (uint64_t)b.offset + b.size;
            while (mcur + 8u <= mend) {
                M4aBox mb;
                if (!m4a_read_box(read, ctx, mcur, mend, &mb)) return 0;
                if (mb.tag == M4A_TAG('m','d','h','d') && mb.size >= 24u) {
                    uint8_t h[32];
                    uint32_t want = mb.size >= 32u ? 32u : 24u;
                    if (!read(ctx, mb.offset, h, want)) return 0;
                    if (h[0] == 0u) {
                        tmp.mdhd_timescale = m4a_be32(h + 12);
                        tmp.mdhd_duration = m4a_be32(h + 16);
                    } else if (h[0] == 1u && want >= 32u) {
                        tmp.mdhd_timescale = m4a_be32(h + 20);
                        tmp.mdhd_duration = m4a_be64(h + 24);
                    }
                } else if (mb.tag == M4A_TAG('m','i','n','f')) {
                    uint64_t icur = mb.offset, iend = (uint64_t)mb.offset + mb.size;
                    while (icur + 8u <= iend) {
                        M4aBox ib;
                        if (!m4a_read_box(read, ctx, icur, iend, &ib)) return 0;
                        if (ib.tag == M4A_TAG('s','t','b','l')) {
                            if (m4a_parse_stbl(read, ctx, ib.offset, ib.size, &tmp)) {
                                *t = tmp;
                                return 1;
                            }
                        }
                        icur = (uint64_t)ib.offset + ib.size;
                    }
                }
                mcur = (uint64_t)mb.offset + mb.size;
            }
        }
        cur = (uint64_t)b.offset + b.size;
    }
    return 0;
}

static int m4a_chunk_offset(M4aReadFn read, void *ctx, const M4aTrack *t, uint32_t chunk_1based, uint32_t *out)
{
    if (chunk_1based < 1u || chunk_1based > t->stco_count) return 0;
    uint32_t idx = chunk_1based - 1u;
    uint8_t b[8];
    if (t->stco_is64) {
        if (!read(ctx, (uint64_t)t->stco_pos + (uint64_t)idx * 8u, b, 8u)) return 0;
        uint64_t v = m4a_be64(b);
        if (v > 0xFFFFFFFFu) return 0;
        *out = (uint32_t)v;
    } else {
        if (!read(ctx, (uint64_t)t->stco_pos + (uint64_t)idx * 4u, b, 4u)) return 0;
        *out = m4a_be32(b);
    }
    return 1;
}

static int m4a_sample_size(M4aReadFn read, void *ctx, const M4aTrack *t, uint32_t sample_0based, uint32_t *out)
{
    if (sample_0based >= t->stsz_count) return 0;
    if (t->stsz_fixed) { *out = t->stsz_fixed; return 1; }
    uint8_t b[4];
    if (!read(ctx, (uint64_t)t->stsz_pos + (uint64_t)sample_0based * 4u, b, 4u)) return 0;
    *out = m4a_be32(b);
    return 1;
}

static int m4a_stsc_entry(M4aReadFn read, void *ctx, const M4aTrack *t, uint32_t idx, uint32_t *first_chunk, uint32_t *spc)
{
    if (idx >= t->stsc_count) return 0;
    uint8_t b[12];
    if (!read(ctx, (uint64_t)t->stsc_pos + (uint64_t)idx * 12u, b, 12u)) return 0;
    *first_chunk = m4a_be32(b);
    *spc = m4a_be32(b + 4);
    return *first_chunk >= 1u && *spc >= 1u;
}

static int m4a_seek_sample(M4aReadFn read, void *ctx, M4aTrack *t, uint32_t target_sample)
{
    if (target_sample >= t->stsz_count) return 0;
    uint32_t sample_acc = 0;
    for (uint32_t i = 0; i < t->stsc_count; i++) {
        uint32_t fc = 0, spc = 0, next_fc = t->stco_count + 1u;
        if (!m4a_stsc_entry(read, ctx, t, i, &fc, &spc)) return 0;
        if (i + 1u < t->stsc_count) {
            uint32_t dummy = 0;
            if (!m4a_stsc_entry(read, ctx, t, i + 1u, &next_fc, &dummy)) return 0;
        }
        if (next_fc <= fc || next_fc > t->stco_count + 1u) next_fc = t->stco_count + 1u;
        uint32_t chunks_in_run = next_fc - fc;
        uint64_t run_samples = (uint64_t)chunks_in_run * (uint64_t)spc;
        if ((uint64_t)target_sample < (uint64_t)sample_acc + run_samples) {
            uint32_t rel = target_sample - sample_acc;
            uint32_t chunk = fc + (rel / spc);
            uint32_t in_chunk = rel % spc;
            uint32_t coff = 0;
            if (!m4a_chunk_offset(read, ctx, t, chunk, &coff)) return 0;
            uint32_t cur_off = coff;
            uint32_t first_in_chunk = target_sample - in_chunk;
            for (uint32_t s = first_in_chunk; s < target_sample; s++) {
                uint32_t sz = 0;
                if (!m4a_sample_size(read, ctx, t, s, &sz)) return 0;
                cur_off += sz;
            }
            t->cur_sample = target_sample;
            t->cur_chunk = chunk;
            t->cur_chunk_pos = coff;
            t->cur_in_chunk = in_chunk;
            t->cur_offset = cur_off;
            t->cur_stsc_idx = i;
            t->cur_spc = spc;
            t->next_first_chunk = (i + 1u < t->stsc_count) ? next_fc : 0xFFFFFFFFu;
            return 1;
        }
        sample_acc += (uint32_t)run_samples;
    }
    return 0;
}

static int m4a_next_packet(M4aReadFn read, void *ctx, M4aTrack *t, uint32_t *out_off, uint32_t *out_size)
{
    if (t->cur_sample >= t->stsz_count) return 0;
    uint32_t sz = 0;
    if (!m4a_sample_size(read, ctx, t, t->cur_sample, &sz)) return 0;
    *out_off = t->cur_offset;
    *out_size = sz;

    t->cur_sample++;
    t->cur_offset += sz;
    t->cur_in_chunk++;
    if (t->cur_sample < t->stsz_count && t->cur_in_chunk >= t->cur_spc) {
        t->cur_chunk++;
        t->cur_in_chunk = 0u;
        if (t->cur_chunk >= t->next_first_chunk && t->cur_stsc_idx + 1u < t->stsc_count) {
            uint32_t fc = 0, spc = 0;
            t->cur_stsc_idx++;
            if (!m4a_stsc_entry(read, ctx, t, t->cur_stsc_idx, &fc, &spc)) return 0;
            t->cur_spc = spc;
            if (t->cur_stsc_idx + 1u < t->stsc_count) {
                uint32_t nfc = 0, dummy = 0;
                if (!m4a_stsc_entry(read, ctx, t, t->cur_stsc_idx + 1u, &nfc, &dummy)) return 0;
                t->next_first_chunk = nfc;
            } else {
                t->next_first_chunk = 0xFFFFFFFFu;
            }
        }
        if (!m4a_chunk_offset(read, ctx, t, t->cur_chunk, &t->cur_chunk_pos)) return 0;
        t->cur_offset = t->cur_chunk_pos;
    }
    return 1;
}

static int m4a_open(M4aReadFn read, void *ctx, uint64_t file_size, M4aTrack *t)
{
    memset(t, 0, sizeof(*t));
    uint64_t cur = 0u;
    int got_ftyp = 0;
    for (uint32_t i = 0; i < 64u && cur + 8u <= file_size; i++) {
        M4aBox b;
        if (!m4a_read_box(read, ctx, cur, file_size, &b)) return 0;
        if (b.tag == M4A_TAG('f','t','y','p')) {
            got_ftyp = 1;
        } else if (b.tag == M4A_TAG('m','o','o','v')) {
            uint64_t mcur = b.offset, mend = (uint64_t)b.offset + b.size;
            while (mcur + 8u <= mend) {
                M4aBox mb;
                if (!m4a_read_box(read, ctx, mcur, mend, &mb)) return 0;
                if (mb.tag == M4A_TAG('t','r','a','k')) {
                    if (m4a_parse_trak(read, ctx, mb.offset, mb.size, t)) {
                        /* Compute total samples from stts if available, else mdhd */
                        uint64_t total = 0;
                        if (t->stts_count) {
                            uint8_t e[8];
                            for (uint32_t k = 0; k < t->stts_count; k++) {
                                if (!read(ctx, (uint64_t)t->stts_pos + (uint64_t)k * 8u, e, 8u)) return 0;
                                total += (uint64_t)m4a_be32(e) * (uint64_t)m4a_be32(e + 4);
                            }
                        } else if (t->mdhd_timescale == t->sample_rate && t->mdhd_duration) {
                            total = t->mdhd_duration;
                        } else {
                            total = (uint64_t)t->stsz_count * (uint64_t)t->max_samples_per_frame;
                        }
                        t->total_samples = total;
#ifdef M4A_MODE_AAC
                        m4a_aac_edit(read, ctx, &b, &mb, t);
#endif
                        return m4a_seek_sample(read, ctx, t, 0u);
                    }
                }
                mcur = (uint64_t)mb.offset + mb.size;
            }
            return 0;
        }
        cur = (uint64_t)b.offset + b.size;
    }
    return got_ftyp && 0;
}
