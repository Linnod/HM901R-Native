/* Dual-core shared-memory contract between SYS (Cortex-M3 #0) and BB (Cortex-M3 #1)
   for the Rockbox libalac ALAC decoder with RKnanoD HIFIACC (0x01060000, mode 3).
   Double-buffered input packets + output PCM allow SD reads and I2S DMA staging
   to overlap completely with BB decoding (eliminates 24-176.4 / 24-192 underruns). */
#pragma once
#include <stdint.h>
#include "codeclib.h"
#include "libalac/decomp.h"

enum {
    ALAC_BB_MAGIC       = 0x31434C41u, /* "ALC1" */
    ALAC_BB_CODE_ADDR   = 0x01000000u,
    ALAC_BB_CODE_LIMIT  = 65536u,
    ALAC_BB_SHARED_ADDR = 0x01010000u,
    ALAC_BB_STACK_TOP   = 0x01049f80u,

    /* Two raw single-channel elements with explicit lengths and end tag
     * add 2 * 55 + 3 bits. Keep the two packet slots word aligned. */
    ALAC_BB_PKT_MAX     = ALAC_BLOCKSIZE * ALAC_MAX_CHANNELS * 3u + 16u,
    ALAC_BB_PKT_PAD     = 16u,  /* bit reader look-ahead */

    ALAC_BB_CMD_IDLE    = 0u,
    ALAC_BB_CMD_INIT    = 1u,
    ALAC_BB_CMD_DECODE  = 2u,
    ALAC_BB_CMD_STOP    = 3u,

    ALAC_BB_ST_BOOT     = 0u,
    ALAC_BB_ST_READY    = 1u,
    ALAC_BB_ST_BUSY     = 2u,
    ALAC_BB_ST_ERR      = 3u,
};

typedef struct {
    volatile uint32_t magic;
    volatile uint32_t cmd;
    volatile uint32_t cmd_seq;
    volatile uint32_t ack_seq;
    volatile uint32_t state;
    volatile uint32_t err;

    /* Init & active decode slot (written by SYS before incrementing cmd_seq) */
    uint8_t  cookie[24];
    uint32_t bits;
    uint32_t channels;
    uint32_t decode_slot;              /* 0 or 1: pkt_buf[slot] -> out_pcm[slot] */
    uint32_t pkt_len[2];
    uint32_t decoded_frames[2];

    /* Counters */
    volatile uint32_t hw_calls;
    volatile uint32_t sw_calls;
    volatile uint32_t hw_timeouts;
    volatile uint32_t total_pkts;

    /* Zero-.bss state for libalac */
    alac_file alac;
    int16_t   coef_table[32];
    int16_t   coef_table_a[32];
    int16_t   coef_table_b[32];
    uint16_t  shift_buffer[ALAC_MAX_CHANNELS][ALAC_BLOCKSIZE];

    /* Double-buffered compressed packets + decoded 29-bit PCM output */
    uint8_t   pkt_buf[2][ALAC_BB_PKT_MAX + ALAC_BB_PKT_PAD];
    int32_t   out_pcm[2][ALAC_MAX_CHANNELS][ALAC_BLOCKSIZE];

    /* Separate HIFIACC DMA input buffer (matches Stock 77A) + DW_ahb_dmac LLI */
    int32_t   hw_in[ALAC_BLOCKSIZE];
    int32_t   hw_coefs[32];
    uint32_t  lli_in[2][6];
    uint32_t  lli_out[2][6];
} AlacBbShared;

_Static_assert(ALAC_BB_SHARED_ADDR + sizeof(AlacBbShared) <= ALAC_BB_STACK_TOP - 8192u,
               "AlacBbShared overlaps BB stack");

#define ALAC_BB ((AlacBbShared *)ALAC_BB_SHARED_ADDR)
