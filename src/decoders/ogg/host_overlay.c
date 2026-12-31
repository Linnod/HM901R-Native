/* Fixed-address ARM Cortex-M3 #0 overlay for dual-core BB libtremor Ogg Vorbis.
 * Zero .bss; all buffers live in BB SRAM (OggBbShared at 0x01020000). */
#include <stdint.h>
#include "../host.h"
#include "bb_ogg.h"

static void ogg_copy_u32(uint32_t *dst, const uint32_t *src, unsigned words) {
    while (words--) *dst++ = *src++;
}

static void ogg_service_io(const HostServices *svc) {
    OggBbShared *s = OGG_BB;
    uint32_t req = s->io_req_seq;
    if (req == s->io_ack_seq) return;
    host_barrier();
    uint32_t op = s->io_op;
    if (op == OGG_BB_IO_READ) {
        unsigned want = (unsigned)s->io_arg;
        if (want > OGG_BB_IO_BYTES) want = OGG_BB_IO_BYTES;
        unsigned cur = svc->pos();
        unsigned sz = svc->size();
        unsigned avail = (cur < sz) ? (sz - cur) : 0u;
        if (want > avail) want = avail;
        if (!want) s->io_ret = 0;
        else if (svc->read((void *)s->io_buf, want)) s->io_ret = (int32_t)want;
        else s->io_ret = -1;
    } else if (op == OGG_BB_IO_SEEK) {
        int32_t off = s->io_arg;
        int32_t whence = s->io_whence;
        int64_t target = off;
        unsigned cur = svc->pos();
        unsigned sz = svc->size();
        if (whence == 1) target = (int64_t)cur + off;
        else if (whence == 2) target = (int64_t)sz + off;
        if (target < 0 || target > (int64_t)sz) s->io_ret = -1;
        else s->io_ret = svc->seek((unsigned)target) ? 0 : -1;
    } else if (op == OGG_BB_IO_TELL) {
        s->io_ret = (int32_t)svc->pos();
    } else {
        s->io_ret = -1;
    }
    host_barrier();
    s->io_ack_seq = req;
    host_barrier();
}

static int ogg_bb_call(const HostServices *svc, uint32_t cmd, unsigned timeout_ms) {
    OggBbShared *s = OGG_BB;
    uint32_t next = s->cmd_seq + 1u;
    s->cmd = cmd;
    host_barrier();
    s->cmd_seq = next;
    host_barrier();
    if (!host_wait(svc, &s->ack_seq, next, timeout_ms, OGG_ID, cmd, ogg_service_io)) return 0;
    if (s->state != OGG_BB_ST_READY) {
        svc->failure(EV_RESOURCE, OGG_ID, s->err);
        return 0;
    }
    return 1;
}

static int ogg_host_open(const HostServices *svc, unsigned *rate, unsigned *bits, unsigned *frames) {
    OggBbShared *s = OGG_BB;
    s->magic = 0u;
    s->cmd = OGG_BB_CMD_IDLE;
    s->cmd_seq = 0u;
    s->ack_seq = 0u;
    s->io_req_seq = 0u;
    s->io_ack_seq = 0u;
    s->state = OGG_BB_ST_BOOT;
    s->err = 0u;
    s->file_size = svc->size();
    if (!host_start(svc, &s->magic, OGG_BB_MAGIC, 500, OGG_ID)) return 0;
    if (!svc->seek(0u)) return 0;
    if (!ogg_bb_call(svc, OGG_BB_CMD_OPEN, 5000u)) return 0;
    *rate = s->rate;
    *bits = 24u;
    *frames = s->total_frames ? s->total_frames : 1u;
    return 1;
}

static int ogg_host_seek(const HostServices *svc, unsigned target_frame) {
    OggBbShared *s = OGG_BB;
    s->seek_target = target_frame;
    return ogg_bb_call(svc, OGG_BB_CMD_SEEK, 5000u);
}

static int ogg_host_decode_next(const HostServices *svc, unsigned *ready, int *eof) {
    OggBbShared *s = OGG_BB;
    if (!ogg_bb_call(svc, OGG_BB_CMD_DECODE, 5000u)) return 0;
    *ready = s->out_frames;
    *eof = (s->eof && !s->out_frames) ? 1 : 0;
    return 1;
}

static void ogg_host_pcm_out(uint32_t *dst, unsigned off, unsigned frames) {
    OggBbShared *s = OGG_BB;
    ogg_copy_u32(dst, (const uint32_t *)s->out_pcm[off], frames * 2u);
}

__attribute__((section(".entry"), used))
const HostApi ogg_host_api = {
    ogg_host_open,
    ogg_host_seek,
    ogg_host_decode_next,
    ogg_host_pcm_out,
};
