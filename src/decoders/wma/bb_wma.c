/* Bare-metal Cortex-M3 #1 (BB/CAL) runtime for Rockbox libwma
   (WMAv1 0x0160 / WMAv2 0x0161 fixed-point decoder). */
#include <stddef.h>
#include <stdint.h>
#include "libwma/wmadec.h"
#include "bb_wma.h"
#include "../../core/bb_load.h"

extern uint32_t __bss_start;
extern uint32_t __bss_end;

static WMADecodeContext g_wma;

void *memset(void *dst, int c, size_t n) {
    uint8_t *p = (uint8_t *)dst;
    uint8_t v = (uint8_t)c;
    if (((uintptr_t)p & 3u) == 0u && n >= 16u) {
        uint32_t w = (uint32_t)v | ((uint32_t)v << 8) | ((uint32_t)v << 16) | ((uint32_t)v << 24);
        uint32_t *wp = (uint32_t *)p;
        while (n >= 4u) { *wp++ = w; n -= 4u; }
        p = (uint8_t *)wp;
    }
    while (n--) *p++ = v;
    return dst;
}

void *memcpy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    if ((((uintptr_t)d | (uintptr_t)s) & 3u) == 0u && n >= 16u) {
        uint32_t *wd = (uint32_t *)d;
        const uint32_t *ws = (const uint32_t *)s;
        while (n >= 4u) { *wd++ = *ws++; n -= 4u; }
        d = (uint8_t *)wd;
        s = (const uint8_t *)ws;
    }
    while (n--) *d++ = *s++;
    return dst;
}

void *memmove(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    if (d == s || n == 0u) return dst;
    if (d < s) return memcpy(dst, src, n);
    d += n;
    s += n;
    while (n--) *--d = *--s;
    return dst;
}

int memcmp(const void *a, const void *b, size_t n) {
    const uint8_t *pa = (const uint8_t *)a;
    const uint8_t *pb = (const uint8_t *)b;
    while (n--) {
        if (*pa != *pb) return (int)*pa - (int)*pb;
        pa++; pb++;
    }
    return 0;
}

static inline void dmb(void) { __asm__ volatile("dmb" ::: "memory"); }

static inline uint32_t q29_to_q31_inv(int32_t v) {
    /* The inner saturation makes -INT32_MIN safe. Both thresholds
     * lie outside the Q29 output range, so no in-range value changes. */
    return (uint32_t)__builtin_arm_ssat(-__builtin_arm_ssat(v, 31), 30) << 2;
}

static void wma_flush_state(void) {
    g_wma.last_superframe_len = 0;
    g_wma.last_bitoffset = 0;
    g_wma.reset_block_lengths = 1;
    g_wma.noise_index = 0;
    g_wma.current_frame = g_wma.nb_frames = g_wma.bit_offset = 0;
    g_wma.ms_stereo = g_wma.channel_coded[0] = g_wma.channel_coded[1] = 0;
    memset(g_wma.exponents_bsize, 0, sizeof(g_wma.exponents_bsize));
    memset(g_wma.max_exponent, 0, sizeof(g_wma.max_exponent));
    memset(g_wma.exponents, 0, sizeof(g_wma.exponents));
    if (g_wma.frame_out) {
        memset(*g_wma.frame_out, 0, sizeof(*g_wma.frame_out));
    }
}

void __attribute__((noreturn)) bb_fault(void) {
    WmaBbShared *s = WMA_BB;
    s->state = WMA_BB_ST_ERR;
    s->err = 0xdead0001u;
    dmb();
    for (;;) __asm__ volatile("wfi");
}

void __attribute__((noreturn)) bb_reset(void) {
    for (uint32_t *p = &__bss_start; p < &__bss_end; p++) *p = 0u;

    WmaBbShared *s = WMA_BB;
    s->state = WMA_BB_ST_BOOT;
    s->err = 0u;
    // The host can post its first command as soon as magic is visible.
    uint32_t seen = s->cmd_seq;
    s->ack_seq = seen;
    dmb();
    bb_clock_init();
    s->magic = WMA_BB_MAGIC;
    dmb();

    for (;;) {
        uint32_t seq = s->cmd_seq;
        if (seq == seen) {
            __asm__ volatile("nop");
            continue;
        }
        seen = seq;
        dmb();
        bb_begin();
        uint32_t cmd = s->cmd;
        s->state = WMA_BB_ST_BUSY;
        s->err = 0u;

        if (cmd == WMA_BB_CMD_INIT) {
            memset(&g_wma, 0, sizeof(g_wma));
            asf_waveformatex_t wfx = s->wfx;
            int r = wma_decode_init(&g_wma, &wfx);
            if (r < 0) {
                s->state = WMA_BB_ST_ERR;
                s->err = (uint32_t)(-r);
            } else {
                s->frame_len = (uint32_t)g_wma.frame_len;
                s->state = WMA_BB_ST_READY;
            }
        } else if (cmd == WMA_BB_CMD_FLUSH) {
            wma_flush_state();
            s->nb_frames = 0u;
            s->cur_frame = 0u;
            s->decoded_frames = 0u;
            s->state = WMA_BB_ST_READY;
        } else if (cmd == WMA_BB_CMD_SF_INIT) {
            const uint8_t *pkt = s->asf_pkt + s->sf_off;
            int len = (int)s->sf_len;
            int r = wma_decode_superframe_init(&g_wma, pkt, len);
            if (r < 0 || g_wma.nb_frames < 0 || g_wma.nb_frames > 15) {
                s->nb_frames = 0u;
                s->cur_frame = 0u;
                s->state = WMA_BB_ST_READY;
                s->err = 1u;
            } else {
                s->nb_frames = (uint32_t)g_wma.nb_frames;
                s->cur_frame = 0u;
                s->state = WMA_BB_ST_READY;
            }
        } else if (cmd == WMA_BB_CMD_SF_FRAME || cmd == WMA_BB_CMD_DRAIN) {
            /* With no following frame the second half is the final overlap. */
            int tail = cmd == WMA_BB_CMD_DRAIN;
            int n = tail ? g_wma.frame_len :
                    wma_decode_superframe_frame(&g_wma, s->asf_pkt + s->sf_off, (int)s->sf_len);
            if (n <= 0 || (uint32_t)n > WMA_BB_MAX_FRAME) {
                s->decoded_frames = 0u;
                s->err = 2u;
                s->state = WMA_BB_ST_READY;
            } else {
                int ch = g_wma.nb_channels;
                const int32_t *L = (*g_wma.frame_out)[0] + (tail ? n : 0);
                const int32_t *R = (ch >= 2) ? (*g_wma.frame_out)[1] + (tail ? n : 0) : L;
                for (int i = 0; i < n; i++) {
                    s->out_pcm[i][0] = q29_to_q31_inv(L[i]);
                    s->out_pcm[i][1] = q29_to_q31_inv(R[i]);
                }
                s->decoded_frames = (uint32_t)n;
                s->cur_frame = (uint32_t)g_wma.current_frame;
                s->total_frames += (uint32_t)n;
                s->state = WMA_BB_ST_READY;
            }
        }
        bb_end();
        dmb();
        s->ack_seq = seq;
    }
}

__attribute__((section(".vectors"), used))
const uint32_t bb_vectors[16] = {
    WMA_BB_STACK_TOP,
    (uint32_t)(uintptr_t)bb_reset,
    (uint32_t)(uintptr_t)bb_fault,
    (uint32_t)(uintptr_t)bb_fault,
    (uint32_t)(uintptr_t)bb_fault,
    (uint32_t)(uintptr_t)bb_fault,
    (uint32_t)(uintptr_t)bb_fault,
    0, 0, 0, 0,
    (uint32_t)(uintptr_t)bb_fault,
    (uint32_t)(uintptr_t)bb_fault,
    0,
    (uint32_t)(uintptr_t)bb_fault,
    (uint32_t)(uintptr_t)bb_fault,
};
