/* Fixed-address ARM Cortex-M3 #0 overlay for dual-core BB FAAD2 AAC-LC decoder.
 * Supports MP4/M4A (mp4a + esds AudioSpecificConfig) and ADTS (.aac, optional ID3v2).
 * Zero ARM .bss; the loader leaves .host_state uninitialized. */
#include <stdint.h>
#include <stddef.h>
#define M4A_MODE_AAC 1
#include "../host.h"
#include "bb_aac.h"
#include "../alac/m4a.h"

enum { ADTS_ANCHORS = 512, ADTS_WINDOWS = 16 };

typedef struct {
    uint32_t is_mp4;
    uint32_t file_size;
    uint32_t buf_len;       /* valid bytes in AAC_BB->in_buf (ADTS mode) */
    uint32_t skip_pcm;      /* offset within first packet after seek */
    uint32_t pcm_start;     /* offset used by pcm_out for current packet */
    uint32_t total_frames;  /* total PCM frames (samples per channel) */
    uint32_t rate;
    uint32_t channels;
    uint32_t *published_frames;
    uint32_t packet;
    uint32_t stride, last;
    uint32_t anchor[ADTS_ANCHORS];
    M4aTrack track;
} AacHostState;

static AacHostState host __attribute__((section(".host_state")));
#define AAC_ST (&host)


void *memset(void *dst, int c, size_t n) {
    uint8_t *p = (uint8_t *)dst;
    uint8_t v = (uint8_t)c;
    while (n--) *p++ = v;
    return dst;
}

void *memcpy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    while (n--) *d++ = *s++;
    return dst;
}

void *memmove(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    if (d < s) {
        while (n--) *d++ = *s++;
    } else if (d > s) {
        d += n; s += n;
        while (n--) *--d = *--s;
    }
    return dst;
}

static int aac_m4a_read(void *ctx, uint64_t pos, void *dst, uint32_t len) {
    const HostServices *svc = (const HostServices *)ctx;
    if (pos > 0xFFFFFFFFu) return 0;
    if (svc->pos() != (unsigned)pos && !svc->seek((unsigned)pos)) return 0;
    return svc->read(dst, len);
}

static int aac_bb_call(const HostServices *svc, uint32_t cmd, unsigned timeout_ms) {
    AacBbShared *s = AAC_BB;
    uint32_t next = s->cmd_seq + 1u;
    s->cmd = cmd;
    host_barrier();
    s->cmd_seq = next;
    host_barrier();
    if (!host_wait(svc, &s->ack_seq, next, timeout_ms, AAC_ID, cmd, 0)) return 0;
    if (s->state != AAC_BB_ST_READY) {
        svc->failure(EV_RESOURCE, AAC_ID, s->err);
        return 0;
    }
    return 1;
}

static int aac_adts_refill(const HostServices *svc, AacHostState *st) {
    unsigned cur = svc->pos();
    if (cur > st->file_size) return 0;
    unsigned space = AAC_BB_IN_BYTES - st->buf_len;
    unsigned avail = st->file_size - cur;
    unsigned want = space < avail ? space : avail;
    if (want && !svc->read(AAC_BB->in_buf + st->buf_len, want)) return 0;
    st->buf_len += want;
    return 1;
}

static void aac_adts_drop(AacHostState *st, unsigned bytes) {
    st->buf_len -= bytes;
    memmove(AAC_BB->in_buf, AAC_BB->in_buf + bytes, st->buf_len);
}

/* Once opened, every frame must match the configuration sent to BB. */
static unsigned aac_adts_length(const uint8_t *p, const AacHostState *st) {
    if (p[0] != 0xFFu || (p[1] & 0xF6u) != 0xF0u) return 0; /* sync + layer==0 */
    uint32_t profile = (p[2] >> 6) & 3u;
    uint32_t sf_idx = (p[2] >> 2) & 0x0Fu;
    uint32_t ch_cfg = (((uint32_t)p[2] & 1u) << 2) | (p[3] >> 6);
    uint32_t frame_len = (((uint32_t)p[3] & 3u) << 11) | ((uint32_t)p[4] << 3) | (p[5] >> 5);
    unsigned header = (p[1] & 1u) ? 7u : 9u;
    if (profile != 1u || sf_idx >= 12u || (ch_cfg != 1u && ch_cfg != 2u) ||
        frame_len <= header || frame_len > AAC_BB_IN_BYTES || (p[6] & 3u)) return 0;
    if (st->rate && (st->rate != m4a_aac_rates[sf_idx] || st->channels != ch_cfg)) return 0;
    return frame_len;
}

/* Keep exact packet boundaries only. Double the stride when the table
   fills so a long recording needs no allocation or separate index file. */
static void aac_adts_mark(AacHostState *st, unsigned packet, unsigned pos) {
    if (packet & (st->stride - 1u)) return;
    unsigned slot = packet / st->stride;
    if (slot <= st->last) return;
    if (slot == ADTS_ANCHORS) {
        for (unsigned i = 1; i < ADTS_ANCHORS / 2; i++)
            st->anchor[i] = st->anchor[2 * i];
        st->stride *= 2u;
        slot /= 2u;
    }
    st->anchor[slot] = pos;
    st->last = slot;
}

static void aac_adts_finish(AacHostState *st, unsigned packets) {
    AAC_BB->estimated = 0;
    *st->published_frames = st->total_frames = packets * 1024u;
}

/* Walk from a known boundary. Skip payloads in place and carry only
   incomplete packets across buffer refills. UINT32_MAX means count to EOF. */
static int aac_adts_scan(const HostServices *svc, AacHostState *st, unsigned target) {
    unsigned slot = target / st->stride;
    if (slot > st->last) slot = st->last;
    unsigned packet = slot * st->stride, used = 0, pos = st->anchor[slot];
    st->buf_len = 0;
    if (!svc->seek(pos)) return 0;
    while (packet < target) {
        if (st->buf_len - used < 7u) {
            aac_adts_drop(st, used);
            used = 0;
            svc->kick();
            if (!aac_adts_refill(svc, st)) return 0;
            if (!st->buf_len) {
                aac_adts_finish(st, packet);
                return target == UINT32_MAX;
            }
            if (st->buf_len < 7u) return 0;
        }
        unsigned len = aac_adts_length(AAC_BB->in_buf + used, st);
        if (!len || packet >= UINT32_MAX / 1024u) return 0;
        if (len > st->buf_len - used) {
            aac_adts_drop(st, used);
            used = 0;
            svc->kick();
            if (!aac_adts_refill(svc, st) || len > st->buf_len) return 0;
        }
        used += len;
        pos += len;
        aac_adts_mark(st, ++packet, pos);
    }
    aac_adts_drop(st, used);
    st->packet = packet;
    return 1;
}

static int aac_adts_open(const HostServices *svc, AacHostState *st, unsigned pos) {
    if (!svc->seek(pos) || !aac_adts_refill(svc, st)) return 0;
    const uint8_t *p = AAC_BB->in_buf;
    if (st->buf_len < 7u) return 0;
    unsigned first_len = aac_adts_length(p, st);
    if (!first_len || first_len > st->buf_len) return 0;
    st->rate = m4a_aac_rates[(p[2] >> 2) & 15u];
    st->channels = p[3] >> 6;
    st->anchor[0] = pos;
    st->stride = 16u;

    unsigned bytes = st->file_size - pos;
    if (bytes <= ADTS_WINDOWS * AAC_BB_IN_BYTES) {
        /* Leave a damaged tail to the decoder after playing the valid prefix. */
        if (!aac_adts_scan(svc, st, UINT32_MAX)) {
            st->total_frames = (bytes / first_len) * 1024u;
            AAC_BB->estimated = 1;
        }
        st->buf_len = 0;
        return svc->seek(pos);
    }

    /* Estimate packet density in equal byte intervals. These samples
       never supply seek offsets. Require a second matching header. */
    unsigned windows = 0, interval = bytes / ADTS_WINDOWS;
    uint64_t sum = 0;
    for (unsigned i = 0; i < ADTS_WINDOWS; i++) {
        unsigned start = pos + interval * i + (interval - AAC_BB_IN_BYTES) / 2u;
        if (!svc->seek(start) || !svc->read(AAC_BB->in_buf, AAC_BB_IN_BYTES)) return 0;
        unsigned count = 0, span = 0;
        for (unsigned j = 0; j + 7u <= AAC_BB_IN_BYTES;) {
            unsigned n = aac_adts_length(p + j, st);
            if (!n || j + n + 7u > AAC_BB_IN_BYTES || !aac_adts_length(p + j + n, st)) {
                if (count) break;
                j++;
                continue;
            }
            count++;
            span += n;
            j += n;
        }
        if (count) {
            sum += ((uint64_t)bytes * count + span / 2u) / span;
            windows++;
        }
    }
    if (!windows) {
        windows = 1;
        sum = bytes / first_len;
    }
    uint64_t packets = (sum + windows / 2u) / windows;
    if (packets > UINT32_MAX / 1024u) packets = UINT32_MAX / 1024u;
    AAC_BB->estimated = 1;
    st->total_frames = (uint32_t)packets * 1024u;
    st->buf_len = 0;
    return svc->seek(pos);
}

static int aac_host_open(const HostServices *svc, unsigned *rate, unsigned *bits, unsigned *frames) {
    AacBbShared *s = AAC_BB;
    AacHostState *st = AAC_ST;
    memset(st, 0, sizeof(*st));
    st->file_size = svc->size();
    st->published_frames = frames;

    s->estimated = 0u;
    s->magic = 0u;
    s->cmd = AAC_BB_CMD_IDLE;
    s->cmd_seq = 0u;
    s->ack_seq = 0u;
    s->state = AAC_BB_ST_BOOT;
    s->err = 0u;
    if (!host_start(svc, &s->magic, AAC_BB_MAGIC, 500, AAC_ID)) return 0;

    uint8_t head[12];
    if (st->file_size < 12u || !svc->seek(0u) || !svc->read(head, 12u)) return 0;

    if (m4a_be32(head + 4) == M4A_TAG('f','t','y','p')) {
        st->is_mp4 = 1u;
        if (!m4a_open(aac_m4a_read, (void *)svc, st->file_size, &st->track)) {
            svc->failure(EV_RESOURCE, AAC_ID, 0x4001u);
            return 0;
        }
        st->rate = st->track.sample_rate;
        st->channels = st->track.channels;
        uint64_t capacity = (uint64_t)st->track.stsz_count * 1024u;
        uint64_t total = st->track.total_samples;
        if (st->track.mdhd_timescale != st->rate) total = capacity;
        if (total <= capacity - 1024u || total > capacity || total > UINT32_MAX) return 0;
        st->total_frames = st->track.edit_frames ? st->track.edit_frames : (uint32_t)total;
    } else {
        /* ADTS (skip optional ID3v2 header) */
        uint32_t skip = 0u;
        if (head[0] == 'I' && head[1] == 'D' && head[2] == '3' && head[4] != 0xFFu &&
            !((head[6] | head[7] | head[8] | head[9]) & 0x80u)) {
            skip = ((uint32_t)head[6] << 21) | ((uint32_t)head[7] << 14) |
                   ((uint32_t)head[8] << 7) | head[9];
            skip += 10u;
            if (head[3] == 4u && (head[5] & 0x10u)) skip += 10u; /* ID3v2.4 footer */
            if (skip >= st->file_size) return 0;
        }
        if (!aac_adts_open(svc, st, skip)) {
            svc->failure(EV_RESOURCE, AAC_ID, 0x4002u);
            return 0;
        }
    }

    s->raw_mode = st->is_mp4;
    s->rate = st->rate;
    s->channels = st->channels;
    s->profile = 1u;
    if (!aac_bb_call(svc, AAC_BB_CMD_OPEN, 500u)) return 0;
    *rate = st->rate;
    *bits = 30u;
    *frames = st->total_frames;
    return 1;
}

static int aac_host_decode_next(const HostServices *svc, unsigned *ready, int *eof) {
    AacHostState *st = AAC_ST;
    AacBbShared *s = AAC_BB;
    unsigned size, frames = 1024u;
    *ready = 0u;
    *eof = 0;
    if (st->is_mp4) {
        unsigned end = st->track.first_pcm + st->total_frames;
        uint64_t pos = (uint64_t)st->track.cur_sample * 1024u;
        if (pos >= end) {
            *eof = 1;
            return 1;
        }
        unsigned left = end - (unsigned)pos;
        if (left < frames) frames = left;
        uint32_t off;
        if (!m4a_next_packet(aac_m4a_read, (void *)svc, &st->track, &off, &size) ||
            !size || size > AAC_BB_IN_BYTES || off > st->file_size ||
            size > st->file_size - off || !aac_m4a_read((void *)svc, off, s->in_buf, size))
            return 0;
    } else {
        if (st->buf_len < 7u && !aac_adts_refill(svc, st)) return 0;
        if (!st->buf_len) {
            aac_adts_finish(st, st->packet);
            *eof = 1;
            return 1;
        }
        if (st->buf_len < 7u) return 0;
        size = aac_adts_length(s->in_buf, st);
        if (!size || (size > st->buf_len &&
            (!aac_adts_refill(svc, st) || size > st->buf_len))) return 0;
    }
    s->in_bytes = size;
    if (!aac_bb_call(svc, AAC_BB_CMD_DECODE, 500u)) return 0;
    if (s->dec_err || s->consumed != size || s->out_frames != 1024u) {
        svc->failure(EV_RESOURCE, AAC_ID, s->dec_err ? s->dec_err : 0x4003u);
        return 0;
    }
    if (!st->is_mp4) {
        if (st->packet >= UINT32_MAX / 1024u) return 0;
        aac_adts_drop(st, size);
        aac_adts_mark(st, ++st->packet, svc->pos() - st->buf_len);
    }
    st->pcm_start = st->skip_pcm;
    st->skip_pcm = 0;
    *ready = frames - st->pcm_start;
    return 1;
}

static int aac_host_seek(const HostServices *svc, unsigned target_frame) {
    AacHostState *st = AAC_ST;
    if (target_frame && AAC_BB->estimated && (target_frame >= st->total_frames ||
        st->total_frames - target_frame <= 10u * st->rate)) {
        if (!aac_adts_scan(svc, st, UINT32_MAX)) return 0;
    }
    if (target_frame >= st->total_frames) return 0;
    if (st->is_mp4) target_frame += st->track.first_pcm;
    unsigned packet = target_frame / 1024u;
    unsigned first = packet ? packet - 1u : 0u;
    if (st->is_mp4) {
        if (!m4a_seek_sample(aac_m4a_read, (void *)svc, &st->track, first)) return 0;
    } else {
        if (!aac_adts_scan(svc, st, first)) return 0;
    }
    if (!aac_bb_call(svc, AAC_BB_CMD_FLUSH, 200u)) return 0;
    st->skip_pcm = 0;
    if (packet) {
        /* Rebuild the overlap buffer without exposing the preroll PCM. */
        unsigned ready;
        int eof;
        if (!aac_host_decode_next(svc, &ready, &eof) || eof) return 0;
    }
    if (!st->is_mp4 && !st->buf_len && svc->pos() == st->file_size) {
        aac_adts_finish(st, st->packet);
        return 0;
    }
    st->skip_pcm = target_frame % 1024u;
    return 1;
}

static void aac_host_pcm_out(uint32_t *dst, unsigned off, unsigned frames) {
    AacBbShared *s = AAC_BB;
    uint32_t *src = &s->out_pcm[AAC_ST->pcm_start + off][0];
    unsigned words = frames * 2u;
    while (words--) *dst++ = *src++;
}

__attribute__((section(".entry"), used))
const HostApi aac_host_api = {
    aac_host_open,
    aac_host_seek,
    aac_host_decode_next,
    aac_host_pcm_out,
};
