/* Bare-metal Cortex-M3 #1 (BB/CAL) Rockbox FAAD2 AAC-LC decoder.
 * Code + .rodata loads at 0x01000000 (executed at 0x00000000).
 * AacBbShared lives at 0x01020000. Zero malloc, zero .data. */
#include <stdint.h>
#include <stddef.h>
#include "bb_aac.h"
#include "../../core/bb_load.h"
#include "common.h"
#include "structs.h"
#include "decoder.h"
#include "syntax.h"
#include "../bb_memory.inc"

extern uint8_t __bss_start[];
extern uint8_t __bss_end[];

int memcmp(const void *a, const void *b, size_t n) {
    const uint8_t *p = (const uint8_t *)a;
    const uint8_t *q = (const uint8_t *)b;
    while (n--) {
        if (*p != *q) return (int)*p - (int)*q;
        p++; q++;
    }
    return 0;
}

static inline void dmb(void) { __asm__ volatile("dmb" ::: "memory"); }

static NeAACDecHandle decoder;

_Static_assert(REAL_BITS == 14 && FRAME_LEN == AAC_BB_OUT_FRAMES,
               "FAAD2 sample scale or frame size changed");

/* The host validates both containers and supplies the same AAC-LC
 * configuration for each. Reopening on FLUSH also clears the overlap,
 * previous window shape and noise generator, even after a failed frame. */
static int aac_open(AacBbShared *s) {
    uint8_t index = get_sr_index(s->rate);
    uint8_t channels;
    uint32_t rate;
    decoder = NULL;
    s->consumed = s->out_frames = s->dec_err = 0;
    s->err = 0x1001u;
    if (s->raw_mode > 1 || s->profile != 1 || get_sample_rate(index) != s->rate ||
        s->channels < 1 || s->channels > 2) return 0;
    uint8_t asc[2] = { (LC << 3) | (index >> 1), (index << 7) | (s->channels << 3) };
    NeAACDecHandle handle = NeAACDecOpen();
    if (!handle || NeAACDecInit2(handle, asc, sizeof(asc), &rate, &channels) != 0 ||
        rate != s->rate || channels != s->channels) return 0;
    decoder = handle;
    s->err = 0;
    return 1;
}

/* Signed 16-bit sample scale with 14 fractional bits, aligned to Q31.
 * Saturate before the unsigned shift, including overshoots at both ends. */
static inline uint32_t aac_pcm(real_t sample) {
    if (sample > 0x1fffffff) sample = 0x1fffffff;
    if (sample < -0x20000000) sample = -0x20000000;
    return (uint32_t)sample << 2;
}

static int aac_decode_one(AacBbShared *s) {
    unsigned n = s->in_bytes;
    s->out_frames = s->consumed = 0;
    s->dec_err = 14; /* invalid or short input */
    if (!decoder || !n || n > AAC_BB_IN_BYTES) return 1;
    // SYS has already checked ADTS profile, length and channel configuration.
    // The following packet may be buffered immediately after this one.
    unsigned header = s->raw_mode ? 0 : (s->in_buf[1] & 1) ? 7 : 9;
    if (n <= header) return 1;
    NeAACDecFrameInfo info;
    if (!NeAACDecDecode(decoder, &info, s->in_buf + header, n - header) || info.error) {
        if (info.error) s->dec_err = info.error;
        return 1;
    }
    if (info.channels != s->channels || info.samplerate != s->rate ||
        info.object_type != LC || !info.bytesconsumed || info.bytesconsumed > n - header)
        return 1;

    // FAAD2 marks the first synthesized block as priming (samples == 0).
    // Both time buffers are valid. Keep the container's full packet timeline.
    const real_t *left = decoder->time_out[0];
    const real_t *right = decoder->time_out[info.channels - 1];
    for (unsigned i = 0; i < AAC_BB_OUT_FRAMES; ++i) {
        s->out_pcm[i][0] = aac_pcm(left[i]);
        s->out_pcm[i][1] = aac_pcm(right[i]);
    }
    s->consumed = n;
    s->dec_err = 0;
    s->out_frames = AAC_BB_OUT_FRAMES;
    return 1;
}

static void bb_main(void) {
    for (uint8_t *p = __bss_start; p < __bss_end; p++) *p = 0u;
    AacBbShared *s = AAC_BB;
    s->state = AAC_BB_ST_READY;
    s->err = 0u;
    s->ack_seq = s->cmd_seq;
    dmb();
    bb_clock_init();
    s->magic = AAC_BB_MAGIC;
    dmb();

    for (;;) {
        uint32_t seq = s->cmd_seq;
        if (seq == s->ack_seq) continue;
        dmb();
        bb_begin();
        uint32_t cmd = s->cmd;
        s->state = AAC_BB_ST_BUSY;
        dmb();

        int ok = 1;
        if (cmd == AAC_BB_CMD_OPEN || cmd == AAC_BB_CMD_FLUSH) {
            ok = aac_open(s);
        } else if (cmd == AAC_BB_CMD_DECODE) {
            ok = aac_decode_one(s);
        } else if (cmd == AAC_BB_CMD_STOP) {
            decoder = NULL;
        } else {
            s->err = 0x3001u;
            ok = 0;
        }

        s->state = ok ? AAC_BB_ST_READY : AAC_BB_ST_ERR;
        bb_end();
        dmb();
        s->ack_seq = seq;
        dmb();
    }
}

void bb_reset(void) __attribute__((noreturn));
void bb_reset(void) {
    bb_main();
    for (;;) {}
}

__attribute__((section(".vectors"), used))
const uint32_t bb_vectors[16] = {
    AAC_BB_STACK_TOP,
    (uint32_t)(uintptr_t)bb_reset,
};
