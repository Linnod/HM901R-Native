/* ARM Cortex-M3 #0 host overlay for dual-core BB libwma WMAv1/WMAv2 decoder.
 * Zero ARM .bss: explicitly initialize the shared host slot.
 * SYS reads ASF packets, BB receives complete audio media objects. */
#include <stdint.h>
#include <stddef.h>
#include "../host.h"
#include "bb_wma.h"

static void wma_zero(void *dst, unsigned n) {
    uint8_t *p = (uint8_t *)dst;
    while (n--) *p++ = 0u;
}
static void wma_copy(void *dst, const void *src, unsigned n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    while (n--) *d++ = *s++;
}
static int wma_eq(const void *a, const void *b, unsigned n) {
    const uint8_t *pa = (const uint8_t *)a;
    const uint8_t *pb = (const uint8_t *)b;
    for (unsigned i = 0; i < n; i++) if (pa[i] != pb[i]) return 0;
    return 1;
}

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t rd64(const uint8_t *p) { return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32); }

typedef struct {
    const uint8_t *p;
    unsigned left;
} AsfBytes;

static const uint8_t *take(AsfBytes *b, unsigned n) {
    if (n > b->left) return NULL;
    const uint8_t *p = b->p;
    b->p += n;
    b->left -= n;
    return p;
}

/* ASF variable-length fields use zero, one, two or four bytes. */
static int field(AsfBytes *b, unsigned type, unsigned *out) {
    unsigned n = (1u << (type & 3u)) >> 1;
    const uint8_t *p = take(b, n);
    if (!p) return 0;
    *out = n == 4 ? rd32(p) : n == 2 ? rd16(p) : n == 1 ? *p : 0;
    return 1;
}

typedef struct {
    uint32_t data_off;
    uint32_t packet_size;
    uint32_t duration_ms;
    uint32_t preroll_ms;
    uint32_t total_packets;
    uint32_t cur_packet;
    uint32_t rate;
    uint32_t blockalign;
    unsigned audiostream;

    AsfBytes payloads, compressed;
    unsigned payloads_left, property, length_type;
    unsigned object_id, object_size, filled;
    unsigned pay_off, pay_len, sf_step, frames_left;
    unsigned drain, errcount;
    unsigned pts, origin, have_origin, independent;
    unsigned skip, trim;
    /* Packet remains valid while the worker consumes the assembled object. */
    uint8_t packet[WMA_BB_PKT_MAX];
} WmaHostState;

static WmaHostState host __attribute__((section(".host_state")));
#define HST (&host)


static int wma_bb_send(const HostServices *svc, unsigned cmd, unsigned timeout_ms) {
    WmaBbShared *s = WMA_BB;
    s->cmd = cmd;
    host_barrier();
    unsigned seq = s->cmd_seq + 1u;
    s->cmd_seq = seq;
    return host_wait(svc, &s->ack_seq, seq, timeout_ms, WMA_ID, cmd, 0);
}

static int asf_open(const HostServices *svc, WmaHostState *h, asf_waveformatex_t *wfx) {
    static const uint8_t G_HDR[16]    = {0x30,0x26,0xb2,0x75,0x8e,0x66,0xcf,0x11,0xa6,0xd9,0x00,0xaa,0x00,0x62,0xce,0x6c};
    static const uint8_t G_FILE[16]   = {0xa1,0xdc,0xab,0x8c,0x47,0xa9,0xcf,0x11,0x8e,0xe4,0x00,0xc0,0x0c,0x20,0x53,0x65};
    static const uint8_t G_STRM[16]   = {0x91,0x07,0xdc,0xb7,0xb7,0xa9,0xcf,0x11,0x8e,0xe6,0x00,0xc0,0x0c,0x20,0x53,0x65};
    static const uint8_t G_AUDIO[16]  = {0x40,0x9e,0x69,0xf8,0x4d,0x5b,0xcf,0x11,0xa8,0xfd,0x00,0x80,0x5f,0x5c,0x44,0x2b};
    static const uint8_t G_DATA[16]   = {0x36,0x26,0xb2,0x75,0x8e,0x66,0xcf,0x11,0xa6,0xd9,0x00,0xaa,0x00,0x62,0xce,0x6c};

    wma_zero(h, offsetof(WmaHostState, packet));
    wma_zero(wfx, sizeof(*wfx));
    uint8_t hdr[30];
    if (!svc->seek(0) || !svc->read(hdr, 30) || !wma_eq(hdr, G_HDR, 16)) return 0;
    uint64_t hdr_size = rd64(hdr + 16);
    uint32_t num_objs = rd32(hdr + 24);
    uint32_t fsize = svc->size();
    if (hdr_size < 30 || hdr_size > fsize || fsize - hdr_size < 50) return 0;
    uint64_t pos = 30;
    for (uint32_t i = 0; i < num_objs && i < 64u && pos + 24 <= hdr_size; i++) {
        uint8_t oh[24];
        if (!svc->seek((unsigned)pos) || !svc->read(oh, 24)) return 0;
        uint64_t osz = rd64(oh + 16);
        if (osz < 24 || osz > hdr_size - pos) return 0;
        if (wma_eq(oh, G_FILE, 16) && osz >= 104) {
            uint8_t fp[80];
            if (!svc->read(fp, 80)) return 0;
            h->total_packets = (uint32_t)rd64(fp + 32);
            uint64_t play_dur_ms = rd64(fp + 40) / 10000ULL;
            h->preroll_ms = (uint32_t)rd64(fp + 56);
            h->duration_ms = play_dur_ms > h->preroll_ms ? (uint32_t)(play_dur_ms - h->preroll_ms) : 0u;
            uint32_t min_pkt = rd32(fp + 68);
            uint32_t max_pkt = rd32(fp + 72);
            h->packet_size = max_pkt ? max_pkt : min_pkt;
            wfx->packet_size = h->packet_size;
            wfx->numpackets = h->total_packets;
        } else if (wma_eq(oh, G_STRM, 16) && osz >= 78) {
            uint8_t sp[54];
            if (!svc->read(sp, sizeof(sp))) return 0;
            if (wma_eq(sp, G_AUDIO, 16)) {
                uint32_t tlen = rd32(sp + 40);
                int stream_num = rd16(sp + 48) & 0x7f;
                if (tlen >= 18 && tlen <= 64 && tlen <= osz - 78) {
                    uint8_t wf[64];
                    if (!svc->read(wf, tlen)) return 0;
                    wfx->audiostream = stream_num;
                    wfx->codec_id = rd16(wf);
                    wfx->channels = rd16(wf + 2);
                    wfx->rate = rd32(wf + 4);
                    wfx->bitrate = rd32(wf + 8) * 8u;
                    wfx->blockalign = rd16(wf + 12);
                    wfx->bitspersample = rd16(wf + 14);
                    uint16_t cb = rd16(wf + 16);
                    if (cb > sizeof(wfx->data)) cb = sizeof(wfx->data);
                    wfx->datalen = cb;
                    if (cb && 18u + cb <= tlen) wma_copy(wfx->data, wf + 18, cb);
                    /* flags2 bits 1 and 2 enable reservoir and variable blocks. */
                    unsigned flags = wfx->codec_id == ASF_CODEC_ID_WMAV1 ? 2 : 4;
                    h->independent = cb < flags + 2 || !(wfx->data[flags] & 6);
                    h->audiostream = stream_num;
                    h->rate = wfx->rate;
                    h->blockalign = wfx->blockalign;
                }
            }
        }
        pos += osz;
    }
    uint8_t dh[50];
    if (!svc->seek((unsigned)hdr_size) || !svc->read(dh, 50) || !wma_eq(dh, G_DATA, 16)) return 0;
    if (!h->total_packets) h->total_packets = (uint32_t)rd64(dh + 40);
    h->data_off = (uint32_t)(hdr_size + 50);
    if (!h->total_packets && h->packet_size && fsize > h->data_off)
        h->total_packets = (fsize - h->data_off) / h->packet_size;
    if ((wfx->codec_id != 0x0160u && wfx->codec_id != 0x0161u) ||
        wfx->channels < 1 || wfx->channels > 2 ||
        wfx->rate < 8000u || wfx->rate > 48000u ||
        !h->packet_size || h->packet_size > WMA_BB_PKT_MAX ||
        !h->duration_ms || !h->total_packets ||
        h->total_packets > (fsize - h->data_off) / h->packet_size)
        return 0;
    if (!svc->seek(h->data_off)) return 0;
    return 1;
}

/* ASF packet padding is separate from the optional per-payload length. */
static int read_packet(const HostServices *svc, WmaHostState *h) {
    if (!svc->read(h->packet, h->packet_size)) return 0;
    h->cur_packet++;
    AsfBytes b = {h->packet, h->packet_size};
    if ((*b.p & 0x80) && !take(&b, 1 + (*b.p & 15))) return 0;
    const uint8_t *f = take(&b, 2);
    unsigned size, seq, pad;
    if (!f || !field(&b, f[0] >> 5, &size) || !field(&b, f[0] >> 1, &seq) ||
        !field(&b, f[0] >> 3, &pad) || !take(&b, 6)) return 0;
    if (!size) size = h->packet_size;
    if (size > h->packet_size || pad > b.left || h->packet_size - size > b.left - pad)
        return 0;
    b.left -= pad + (h->packet_size - size);
    h->property = f[1];
    if (f[0] & 1) {
        const uint8_t *pf = take(&b, 1);
        if (!pf || !(*pf & 63) || !(*pf >> 6)) return 0;
        h->payloads_left = *pf & 63;
        h->length_type = *pf >> 6;
    } else {
        h->payloads_left = 1;
        h->length_type = 0;
    }
    h->payloads = b;
    return 1;
}

/* Return 1 for a complete media object, 0 at clean EOF, -1 on failure. */
static int asf_next_object(const HostServices *svc, WmaHostState *h) {
    uint8_t *dst = WMA_BB->asf_pkt;
    for (unsigned guard = 0; guard < 256; ++guard) {
        unsigned len;
        const uint8_t *data;
        if (h->compressed.left) {
            len = *take(&h->compressed, 1);
            data = take(&h->compressed, len);
            if (!len || !data) return -1;
            wma_copy(dst, data, len);
        } else {
            if (!h->payloads_left) {
                if (h->cur_packet == h->total_packets) return h->filled ? -1 : 0;
                if (!read_packet(svc, h)) return -1;
            }
            AsfBytes *b = &h->payloads;
            const uint8_t *stream = take(b, 1);
            unsigned id, off, rlen;
            if (!stream || !field(b, h->property >> 4, &id) ||
                !field(b, h->property >> 2, &off) || !field(b, h->property, &rlen))
                return -1;
            const uint8_t *rep = take(b, rlen);
            len = b->left;
            if (!rep || (h->length_type && !field(b, h->length_type, &len))) return -1;
            data = take(b, len);
            if (!data || !len) return -1;
            h->payloads_left--;
            if ((*stream & 0x7f) != h->audiostream) continue;
            if (rlen == 1) {
                /* Compressed payloads contain length-prefixed objects. */
                if (h->filled) return -1;
                h->pts = off;
                h->compressed = (AsfBytes){data, len};
                continue;
            }
            if (rlen && rlen < 8) return -1;
            if (!off) {
                if (h->filled) return -1;
                h->object_id = id;
                h->pts = rlen ? rd32(rep + 4) : UINT32_MAX;
                h->object_size = rlen ? rd32(rep) :
                                 (len < h->blockalign ? h->blockalign : len);
                if (h->object_size > WMA_BB_PKT_MAX) return -1;
            } else if (!h->filled) {
                /* A packet seek can land inside the preceding object. */
                continue;
            }
            if (h->object_id != id || off != h->filled ||
                (rlen && rd32(rep) != h->object_size) || len > h->object_size - off)
                return -1;
            wma_copy(dst + off, data, len);
            h->filled += len;
            if (h->filled != h->object_size) continue;
            len = h->object_size;
            h->filled = 0;
        }
        /* The bit reader can look ahead across the last partial word. */
        wma_zero(dst + len, 8);
        h->pay_off = 0;
        h->pay_len = len;
        h->sf_step = (h->blockalign && !(len % h->blockalign)) ? h->blockalign : len;
        if (!h->have_origin) {
            h->origin = h->pts;
            h->have_origin = 1;
        }
        return 1;
    }
    return -1;
}

static int wma_host_open(const HostServices *svc, unsigned *rate, unsigned *bits, unsigned *frames) {
    WmaHostState *h = HST;
    WmaBbShared *s = WMA_BB;
    asf_waveformatex_t wfx;
    if (!asf_open(svc, h, &wfx)) return 0;

    s->magic = 0u;
    s->cmd = WMA_BB_CMD_IDLE;
    s->cmd_seq = 0u;
    s->ack_seq = 0u;
    s->state = WMA_BB_ST_BOOT;
    s->err = 0u;
    s->total_frames = 0u;
    wma_copy(&s->wfx, &wfx, sizeof(wfx));

    if (!host_start(svc, &s->magic, WMA_BB_MAGIC, 500, WMA_ID)) return 0;
    if (!wma_bb_send(svc, WMA_BB_CMD_INIT, 500u)) return 0;
    if (s->state != WMA_BB_ST_READY || s->err) return 0;

    *rate = h->rate;
    *bits = 16u;
    uint64_t total = ((uint64_t)h->duration_ms * h->rate) / 1000ULL;
    *frames = total ? (unsigned)total : h->rate;
    return 1;
}

static int seek_packet(const HostServices *svc, WmaHostState *h, unsigned pkt) {
    h->payloads_left = 0;
    h->compressed.left = h->filled = 0;
    h->pay_off = h->pay_len = 0;
    h->frames_left = h->drain = 0;
    h->errcount = 0;
    h->cur_packet = pkt;
    return svc->seek(h->data_off + pkt * h->packet_size);
}

static int wma_host_seek(const HostServices *svc, unsigned target) {
    WmaHostState *h = HST;
    if (!wma_bb_send(svc, WMA_BB_CMD_FLUSH, 200u)) return 0;
    h->trim = h->skip = 0;
    unsigned block = WMA_BB->frame_len;
    if (!block) return 0;
    /* Rebuild at least one overlap. Align the warm-up to the 8192-entry
     * noise cycle for streams with a constant coded channel count. */
    unsigned start = target > block ? (target - block) & ~8191u : 0;
    /* A variable-size block can borrow lengths and exponents from its
     * predecessor. For nearby seeks keep the entire initial history,
     * bounded by the same 16 blocks as the smallest fixed frame size. */
    if (!start || (!h->independent && target <= 16 * block)) {
        h->skip = target;
        return seek_packet(svc, h, 0);
    }
    /* A saved position can arrive before the first decode. Use the first
     * audio timestamp as the origin, including any ASF preroll offset. */
    if (!h->have_origin && (!seek_packet(svc, h, 0) || asf_next_object(svc, h) != 1))
        return 0;
    unsigned total = (uint64_t)h->duration_ms * h->rate / 1000;
    if (!total) return 0;
    unsigned lo = 0, hi = h->total_packets;
    unsigned pkt = start >= total ? hi - 1 : (uint64_t)start * hi / total;
    for (;;) {
        if (!seek_packet(svc, h, pkt)) return 0;
        int status = asf_next_object(svc, h);
        if (status < 0) return 0;
        unsigned at = 0;
        if (pkt && status) {
            if (h->pts == UINT32_MAX || h->origin == UINT32_MAX || h->pts < h->origin)
                break;
            /* Millisecond timestamps describe whole codec frames. Snap
             * to the sample grid before subtracting the exact target. */
            uint64_t samples = (uint64_t)(h->pts - h->origin) * h->rate / 1000;
            if (samples > UINT32_MAX - block) break;
            at = ((unsigned)samples + block / 2) & ~(block - 1);
        }
        if (!status || at > start) {
            if (!pkt) return 0;
            /* The last packet is often only partly full. Try the
             * preceding packet once before bisecting the file. */
            if (hi == h->total_packets && !lo) {
                hi = pkt;
                --pkt;
                continue;
            }
            hi = pkt;
        } else if (start - at > 32 * block && pkt + 1 < hi) {
            lo = pkt;
        } else {
            if (start - at > 64 * block) break;
            /* Only fixed blocks without a reservoir can be skipped
             * without feeding their compressed data to the decoder. */
            if (h->independent) {
                while (at < start) {
                    if (h->pay_off == h->pay_len && asf_next_object(svc, h) != 1)
                        return 0;
                    h->pay_off += h->sf_step;
                    at += block;
                }
            }
            h->skip = target - at;
            return 1;
        }
        pkt = lo + (hi - lo) / 2;
    }
    /* No usable timeline. Retain packet seeking without an unbounded
     * scan of the preceding audio. */
    pkt = target >= total ? h->total_packets - 1 : (uint64_t)target * h->total_packets / total;
    return seek_packet(svc, h, pkt);
}

static void publish_frame(WmaHostState *h, unsigned n, unsigned *ready) {
    /* Discard at most one decoded block per foreground turn. */
    h->trim = h->skip < n ? h->skip : n;
    h->skip -= h->trim;
    *ready = n - h->trim;
}

static int wma_host_decode_next(const HostServices *svc, unsigned *ready, int *eof) {
    WmaHostState *h = HST;
    WmaBbShared *s = WMA_BB;
    *ready = 0u;
    *eof = 0;

    for (int guard = 0; guard < 32; guard++) {
        if (!h->frames_left) {
            if (h->pay_off >= h->pay_len) {
                int status = asf_next_object(svc, h);
                if (status < 0) return 0;
                if (!status) {
                    if (h->drain) {
                        if (!wma_bb_send(svc, WMA_BB_CMD_DRAIN, 300u) ||
                            s->err || !s->decoded_frames) return 0;
                        h->drain = 0;
                        publish_frame(h, s->decoded_frames, ready);
                        return 1;
                    }
                    *eof = 1;
                    return 1;
                }
            }
            s->sf_off = (uint32_t)h->pay_off;
            s->sf_len = (uint32_t)h->sf_step;
            h->pay_off += h->sf_step;
            if (!wma_bb_send(svc, WMA_BB_CMD_SF_INIT, 200u)) return 0;
            if (s->err) {
                if (++h->errcount > 8) return 0;
                continue;
            }
            h->frames_left = s->nb_frames;
            if (!h->frames_left) continue;
        }

        if (!wma_bb_send(svc, WMA_BB_CMD_SF_FRAME, 300u)) return 0;
        h->frames_left--;
        if (s->err || !s->decoded_frames) {
            if (++h->errcount > 8) return 0;
            continue;
        }
        h->errcount = 0;
        h->drain = 1;
        publish_frame(h, s->decoded_frames, ready);
        return 1;
    }
    return 0;
}

static void wma_host_pcm_out(uint32_t *dst, unsigned off, unsigned frames) {
    WmaBbShared *s = WMA_BB;
    const uint32_t *src = &s->out_pcm[HST->trim + off][0];
    unsigned words = frames * 2u;
    for (unsigned i = 0; i < words; i++) dst[i] = src[i];
}

__attribute__((section(".entry"), used))
const HostApi wma_host_api = {
    wma_host_open,
    wma_host_seek,
    wma_host_decode_next,
    wma_host_pcm_out,
};
