/* Bare-metal Cortex-M3 #1 (BB/CAL) runtime for Rockbox libalac ALAC decoder
   using the RKnanoD hardware HIFIACC accelerator (0x01060000, mode 3 = 0x60000000)
   + BB DMAC (0x01070000). Register sequence, 4088-word LLI split and reversed
   coefficient order verified bit-exact against Stock 77A and libalac on hardware. */
#include <stddef.h>
#include <stdint.h>
#include "codeclib.h"
#include "libalac/decomp.h"
#include "bb_alac.h"
#include "../../core/bb_load.h"

#define HW_REG(a) (*(volatile uint32_t *)(uintptr_t)(a))

enum {
    HIFI_BASE       = 0x01060000u,
    HIFI_CTRL       = HIFI_BASE + 0x00u,
    HIFI_CFG1       = HIFI_BASE + 0x04u,
    HIFI_STAT       = HIFI_BASE + 0x08u,
    HIFI_LEN        = HIFI_BASE + 0x0cu,
    HIFI_RST        = HIFI_BASE + 0x10u,
    HIFI_ALAC_CFG   = HIFI_BASE + 0x28u,
    HIFI_FIFO_IN    = HIFI_BASE + 0x40u,
    HIFI_FIFO_OUT   = HIFI_BASE + 0xa0u,
    HIFI_COEFS      = HIFI_BASE + 0x9000u,
    HIFI_MODE_ALAC  = 0x60000000u,

    BB_DMAC_BASE    = 0x01070000u,
    BB_DMAC_MASKTFR = BB_DMAC_BASE + 0x310u,
    BB_DMAC_CLRTFR  = BB_DMAC_BASE + 0x338u,
    BB_DMAC_CFG     = BB_DMAC_BASE + 0x398u,
    BB_DMAC_CHEN    = BB_DMAC_BASE + 0x3a0u,
};

static inline void dmb(void) { __asm__ volatile("dmb" ::: "memory"); }

static void bb_dmac_abort_ch(unsigned ch)
{
    uint32_t mask = 1u << ch;
    if (!(HW_REG(BB_DMAC_CHEN) & mask)) return;
    volatile uint32_t *r = (volatile uint32_t *)(uintptr_t)(BB_DMAC_BASE + ch * 0x58u);
    r[16] |= 0x100u; /* CH_SUSP */
    for (unsigned t = 0; t < 2000u; t++) {
        if (r[16] & 0x200u) break; /* FIFO_EMPTY */
    }
    HW_REG(BB_DMAC_CHEN) = (mask << 8);
}

static void bb_dmac_start_ch(unsigned ch, uint32_t sar, uint32_t dar, uint32_t count,
                             uint32_t ctl_l, uint32_t cfg_l, uint32_t cfg_h,
                             uint32_t lli[2][6])
{
    volatile uint32_t *r = (volatile uint32_t *)(uintptr_t)(BB_DMAC_BASE + ch * 0x58u);
    enum { MAX_TS = 4088u, LLP_EN = 0x18000000u };
    r[0]  = sar;
    r[1]  = 0u;
    r[2]  = dar;
    r[3]  = 0u;
    r[16] = cfg_l;
    r[17] = cfg_h;
    if (count <= MAX_TS) {
        r[4] = 0u;
        r[5] = 0u;
        r[6] = ctl_l;
        r[7] = count;
    } else {
        uint32_t rem = count - MAX_TS;
        uint32_t sar1 = (ch == 1u) ? (sar + MAX_TS * 4u) : sar;
        uint32_t dar1 = (ch == 0u) ? (dar + MAX_TS * 4u) : dar;
        lli[0][0] = sar;
        lli[0][1] = dar;
        lli[0][2] = (uint32_t)(uintptr_t)lli[1];
        lli[0][3] = ctl_l | LLP_EN;
        lli[0][4] = MAX_TS;
        lli[0][5] = 0u;
        lli[1][0] = sar1;
        lli[1][1] = dar1;
        lli[1][2] = 0u;
        lli[1][3] = ctl_l | LLP_EN;
        lli[1][4] = rem;
        lli[1][5] = 0u;
        r[4] = (uint32_t)(uintptr_t)lli[0];
        r[5] = 0u;
        r[6] = ctl_l | LLP_EN;
        r[7] = 0u;
    }
}

static void alac_hw_init(void)
{
    HW_REG(HIFI_LEN)  = HIFI_MODE_ALAC;
    HW_REG(HIFI_RST)  = 3u;
    HW_REG(HIFI_CTRL) = 0x01080108u;
    HW_REG(HIFI_CFG1) = 0x00830083u;
}

/* Called by predictor_decompress_fir_adapt() in alac.c for hardware offload.
 * Returns 1 if hardware completed the adaptive prediction, 0 to fall back to C. */
int alac_hw_predictor(int32_t *error_buffer, int32_t *buffer_out,
                      int output_size, int readsamplesize,
                      int16_t *coef_table, int order, int quant)
{
    AlacBbShared *s = ALAC_BB;
    if (s->hw_timeouts || order < 3 || order > 30 || quant < 1 || quant >= 12 ||
        output_size <= order + 1 || output_size > ALAC_BLOCKSIZE) {
        s->sw_calls++;
        return 0;
    }

    /* Separate source buffer (hw_in) avoids ch1/ch0 race; output goes straight to buffer_out. */
    memcpy(s->hw_in, error_buffer, (size_t)output_size * 4u);
    for (int i = 0; i <= order; i++)
        s->hw_in[i] = buffer_out[i];

    HW_REG(HIFI_LEN)      = HIFI_MODE_ALAC | ((uint32_t)output_size << 15);
    HW_REG(HIFI_CFG1)     = HW_REG(HIFI_CFG1) | 0x8000u;
    HW_REG(HIFI_ALAC_CFG) = ((uint32_t)readsamplesize << 24) |
                            ((uint32_t)order << 16) |
                            ((uint32_t)quant << 8);

    /* HIFIACC expects coefficients in reversed order (verified bit-exact on HM901R). */
    volatile uint32_t *hw_c = (volatile uint32_t *)(uintptr_t)HIFI_COEFS;
    for (int i = 0; i < order; i++)
        hw_c[i] = (uint32_t)(int32_t)coef_table[order - 1 - i];

    HW_REG(HIFI_LEN) = HIFI_MODE_ALAC | ((uint32_t)output_size << 15) | 3u;

    HW_REG(BB_DMAC_CLRTFR)       = 0x03u;
    HW_REG(BB_DMAC_CLRTFR + 4u)  = 0u;
    HW_REG(BB_DMAC_MASKTFR)      = 0x0300u;
    HW_REG(BB_DMAC_MASKTFR + 4u) = 0u;

    bb_dmac_start_ch(1u, (uint32_t)(uintptr_t)s->hw_in, HIFI_FIFO_IN,
                     (uint32_t)output_size, 0x02109124u, 0x00000800u, 0x00000807u, s->lli_in);
    bb_dmac_start_ch(0u, HIFI_FIFO_OUT, (uint32_t)(uintptr_t)buffer_out,
                     (uint32_t)output_size, 0x00a09424u, 0x00000400u, 0x00000007u, s->lli_out);

    dmb();
    HW_REG(BB_DMAC_CFG)       = 1u;
    HW_REG(BB_DMAC_CFG + 4u)  = 0u;
    HW_REG(BB_DMAC_CHEN)      = (HW_REG(BB_DMAC_CHEN) | 0x0202u);
    HW_REG(BB_DMAC_CHEN + 4u) = 0u;
    HW_REG(BB_DMAC_CHEN)      = (HW_REG(BB_DMAC_CHEN) | 0x0101u);
    HW_REG(BB_DMAC_CHEN + 4u) = 0u;

    int done = 0;
    for (unsigned t = 0; t < 100000u; t++) {
        if (!(HW_REG(BB_DMAC_CHEN) & 0x03u)) {
            done = 1;
            break;
        }
    }
    if (done) {
        for (unsigned t = 0; t < 20000u; t++) {
            if ((HW_REG(HIFI_STAT) & 0x8000u) == 0x8000u) break;
        }
    } else {
        bb_dmac_abort_ch(1u);
        bb_dmac_abort_ch(0u);
    }
    HW_REG(BB_DMAC_CLRTFR) = 0x03u;
    HW_REG(HIFI_CFG1) = HW_REG(HIFI_CFG1) & ~0x8000u;
    dmb();
    if (!done) {
        /* DMA may have overwritten part of the in-place residuals.
         * hw_in still holds the warm-up samples and untouched residuals. */
        memcpy(buffer_out, s->hw_in, (size_t)output_size * 4u);
        s->hw_timeouts++;
        return 0;
    }
    s->hw_calls++;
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

void *memset(void *d, int v, size_t n)
{
    uint8_t *a = d;
    uint8_t byte = (uint8_t)v;
    if (!((uintptr_t)a & 3u)) {
        uint32_t w = (uint32_t)byte * 0x01010101u;
        uint32_t *wa = (uint32_t *)a;
        while (n >= 4u) { *wa++ = w; n -= 4u; }
        a = (uint8_t *)wa;
    }
    while (n--) *a++ = byte;
    return d;
}

static void noop_yield(void) {}

void __attribute__((noreturn)) bb_reset(void)
{
    AlacBbShared *s = ALAC_BB;
    alac_hw_init();
    s->state = ALAC_BB_ST_READY;
    s->err = 0u;
    // The host can post its first command as soon as magic is visible.
    uint32_t seen = s->cmd_seq;
    s->ack_seq = seen;
    dmb();
    bb_clock_init();
    s->magic = ALAC_BB_MAGIC;

    for (;;) {
        uint32_t seq = s->cmd_seq;
        if (seq == seen) continue;
        seen = seq;
        dmb();
        bb_begin();
        uint32_t cmd = s->cmd;
        if (cmd == ALAC_BB_CMD_INIT) {
            alac_hw_init();
            memset(&s->alac, 0, sizeof(s->alac));
            uint8_t wrap[48];
            memset(wrap, 0, sizeof(wrap));
            memcpy(wrap + 24, s->cookie, 24u);
            alac_set_info(&s->alac, (char *)wrap);
            s->err = 0u;
            s->hw_calls = 0u;
            s->sw_calls = 0u;
            s->hw_timeouts = 0u;
            s->total_pkts = 0u;
            s->state = ALAC_BB_ST_READY;
        } else if (cmd == ALAC_BB_CMD_DECODE) {
            uint32_t slot = s->decode_slot & 1u;
            s->state = ALAC_BB_ST_BUSY;
            int frames = alac_decode_frame(&s->alac, s->pkt_buf[slot], s->out_pcm[slot], noop_yield);
            if (frames <= 0 || frames > ALAC_BLOCKSIZE) {
                s->decoded_frames[slot] = 0u;
                s->err = 1u;
                s->state = ALAC_BB_ST_ERR;
            } else {
                s->decoded_frames[slot] = (uint32_t)frames;
                s->total_pkts++;
                s->err = 0u;
                s->state = ALAC_BB_ST_READY;
            }
        } else if (cmd == ALAC_BB_CMD_STOP) {
            s->state = ALAC_BB_ST_READY;
        }
        bb_end();
        dmb();
        s->ack_seq = seq;
    }
}

void bb_fault(void) { for (;;) {} }

__attribute__((section(".vectors"), used))
static const uint32_t bb_vectors[16] = {
    ALAC_BB_STACK_TOP,
    (uint32_t)(uintptr_t)bb_reset,
    (uint32_t)(uintptr_t)bb_fault, (uint32_t)(uintptr_t)bb_fault,
    (uint32_t)(uintptr_t)bb_fault, (uint32_t)(uintptr_t)bb_fault,
    (uint32_t)(uintptr_t)bb_fault, (uint32_t)(uintptr_t)bb_fault,
    (uint32_t)(uintptr_t)bb_fault, (uint32_t)(uintptr_t)bb_fault,
    (uint32_t)(uintptr_t)bb_fault, (uint32_t)(uintptr_t)bb_fault,
    (uint32_t)(uintptr_t)bb_fault, (uint32_t)(uintptr_t)bb_fault,
    (uint32_t)(uintptr_t)bb_fault, (uint32_t)(uintptr_t)bb_fault,
};
