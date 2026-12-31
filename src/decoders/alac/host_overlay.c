/* Bare-metal ARM Cortex-M3 #0 overlay for ALAC M4A parsing and double-buffered BB IPC.
 * Runs at 0x03014000 (above the 80 KiB PCM queue). Zero .bss. */
#include <stddef.h>
#include <stdint.h>
#include "../host.h"
#include "m4a.h"
#include "bb_alac.h"

typedef struct {
    M4aTrack trk;
    uint32_t skip_pcm;      /* frames preceding the seek target in its packet */
    uint32_t pcm_start;     /* first frame exposed in the active slot */
    uint32_t active_slot;   /* slot currently being consumed by SYS PCM output (0/1) */
    uint32_t inflight;      /* 1 if BB is currently decoding inflight_slot */
    uint32_t inflight_slot;
    uint32_t inflight_seq;
} AlacHostState;

static AlacHostState host __attribute__((section(".host_state")));
#define ALAC_HOST_STATE (&host)

void *memcpy(void *d, const void *s, size_t n)
{
    uint8_t *a = d;
    const uint8_t *b = s;
    while (n--) *a++ = *b++;
    return d;
}

void *memset(void *d, int c, size_t n)
{
    uint8_t *a = d;
    while (n--) *a++ = (uint8_t)c;
    return d;
}

static int ov_read(void *ctx, uint64_t pos, void *dst, uint32_t len)
{
    const HostServices *svc = (const HostServices *)ctx;
    if (pos + len > svc->size()) return 0;
    if (svc->pos() != (unsigned)pos) {
        if (!svc->seek((unsigned)pos)) return 0;
    }
    return svc->read(dst, len);
}

static void ov_bb_post(unsigned cmd, unsigned slot)
{
    AlacBbShared *s = ALAC_BB;
    s->decode_slot = slot;
    s->cmd = cmd;
    host_barrier();
    s->cmd_seq = s->cmd_seq + 1u;
}

static int ov_bb_wait(const HostServices *svc, unsigned seq)
{
    AlacBbShared *s = ALAC_BB;
    return host_wait(svc, &s->ack_seq, seq, 50, ALAC_ID, s->cmd, 0);
}

static int ov_bb_send(const HostServices *svc, unsigned cmd)
{
    ov_bb_post(cmd, 0u);
    return ov_bb_wait(svc, ALAC_BB->cmd_seq);
}

static int ov_prefetch(const HostServices *svc, uint32_t slot)
{
    AlacHostState *st = ALAC_HOST_STATE;
    if (st->trk.cur_sample >= st->trk.stsz_count) return 2; /* EOF */
    uint32_t off = 0, sz = 0;
    if (!m4a_next_packet(ov_read, (void *)svc, &st->trk, &off, &sz)) return 0;
    if (!sz || sz > ALAC_BB_PKT_MAX) return 0;
    AlacBbShared *s = ALAC_BB;
    if (!ov_read((void *)svc, off, s->pkt_buf[slot], sz)) return 0;
    memset(s->pkt_buf[slot] + sz, 0, ALAC_BB_PKT_PAD);
    s->pkt_len[slot] = sz;
    ov_bb_post(ALAC_BB_CMD_DECODE, slot);
    st->inflight = 1u;
    st->inflight_slot = slot;
    st->inflight_seq = s->cmd_seq;
    return 1;
}

static int ov_open(const HostServices *svc, unsigned *rate, unsigned *bits, unsigned *frames)
{
    AlacHostState *st = ALAC_HOST_STATE;
    memset(st, 0, sizeof(*st));
    if (!m4a_open(ov_read, (void *)svc, svc->size(), &st->trk)) return 0;
    if (!st->trk.sample_rate || !st->trk.bits || !st->trk.max_samples_per_frame) return 0;

    AlacBbShared *s = ALAC_BB;
    memset((void *)s, 0, __builtin_offsetof(AlacBbShared, shift_buffer));
    memcpy((void *)s->cookie, st->trk.cookie, 24u);
    s->bits = st->trk.bits;
    s->channels = st->trk.channels;

    if (!host_start(svc, &s->magic, ALAC_BB_MAGIC, 50, ALAC_ID)) return 0;
    if (!ov_bb_send(svc, ALAC_BB_CMD_INIT)) return 0;
    if (s->state != ALAC_BB_ST_READY || s->err) return 0;

    *rate = st->trk.sample_rate;
    *bits = st->trk.bits;
    *frames = st->trk.total_samples > 0xFFFFFFFFu
        ? 0xFFFFFFFFu : (unsigned)st->trk.total_samples;
    return *frames > 0;
}

static int ov_seek(const HostServices *svc, unsigned target_frame)
{
    AlacHostState *st = ALAC_HOST_STATE;
    if (st->inflight) {
        if (!ov_bb_wait(svc, st->inflight_seq)) return 0;
        st->inflight = 0u;
    }
    M4aTrack *trk = &st->trk;
    if (target_frame >= trk->total_samples) return 0;

    /* stts can include short packets before the final packet. Locate the
     * run containing the target, then retain its intra-packet offset. */
    unsigned pkt_idx = 0, spf = trk->max_samples_per_frame;
    for (unsigned i = 0; i < trk->stts_count; ++i) {
        uint8_t run[8];
        if (!ov_read((void *)svc, trk->stts_pos + (uint64_t)i * 8u, run, sizeof(run))) return 0;
        unsigned count = m4a_be32(run);
        spf = m4a_be32(run + 4);
        if (!spf || count > trk->stsz_count - pkt_idx) return 0;
        if (target_frame / spf < count) break;
        target_frame -= count * spf;
        pkt_idx += count;
    }
    pkt_idx += target_frame / spf;
    if (!m4a_seek_sample(ov_read, (void *)svc, trk, pkt_idx)) return 0;
    st->skip_pcm = target_frame % spf;
    return 1;
}

static int ov_decode_next(const HostServices *svc, unsigned *ready, int *eof)
{
    AlacHostState *st = ALAC_HOST_STATE;
    AlacBbShared *s = ALAC_BB;
    if (!st->inflight) {
        int r = ov_prefetch(svc, 0u);
        if (r == 2) { *eof = 1; return 1; }
        if (!r) return 0;
    }
    /* Wait for the in-flight packet to finish on BB. */
    uint32_t slot = st->inflight_slot;
    if (!ov_bb_wait(svc, st->inflight_seq)) return 0;
    st->inflight = 0u;
    if (s->state != ALAC_BB_ST_READY || s->err || !s->decoded_frames[slot]) {
        svc->failure(EV_RESOURCE, ALAC_ID, (s->err << 16) | (s->total_pkts & 0xffffu));
        return 0;
    }
    st->active_slot = slot;
    if (st->skip_pcm >= s->decoded_frames[slot]) return 0;
    st->pcm_start = st->skip_pcm;
    st->skip_pcm = 0;
    *ready = s->decoded_frames[slot] - st->pcm_start;

    /* Immediately read & kick off the next packet into the opposite slot so BB runs
     * in parallel while SYS feeds I2S DMA from active_slot. */
    uint32_t next_slot = slot ^ 1u;
    if (st->trk.cur_sample < st->trk.stsz_count) {
        if (!ov_prefetch(svc, next_slot)) return 0;
    }
    return 1;
}

static void ov_pcm_out(uint32_t *dst, unsigned off, unsigned frames)
{
    AlacHostState *st = ALAC_HOST_STATE;
    AlacBbShared *s = ALAC_BB;
    uint32_t slot = st->active_slot;
    off += st->pcm_start;
    const int32_t *l = s->out_pcm[slot][0] + off;
    const int32_t *r = (st->trk.channels == 2u) ? (s->out_pcm[slot][1] + off) : l;
    for (unsigned i = 0; i < frames; i++) {
        dst[i * 2u]      = (uint32_t)l[i] << 3;
        dst[i * 2u + 1u] = (uint32_t)r[i] << 3;
    }
}

__attribute__((section(".entry"), used))
const HostApi alac_host_api = {
    .open = ov_open,
    .seek = ov_seek,
    .decode_next = ov_decode_next,
    .pcm_out = ov_pcm_out,
};
