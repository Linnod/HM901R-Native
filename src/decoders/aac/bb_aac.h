/* Dual-core shared-memory contract between SYS (Cortex-M3 #0) and BB (Cortex-M3 #1)
   for Rockbox FAAD2 (fixed-point AAC-LC decoder, no SBR).
   Code + .rodata loads at 0x01000000 (<= 128 KiB, executed at 0x00000000).
   AacBbShared lives at 0x01020000 (<= 20 KiB).
   BB .bss includes the private bit buffer and the synthesis state. */
#pragma once
#include <stdint.h>

enum {
    AAC_BB_MAGIC        = 0x31434141u, /* "AAC1" */
    AAC_BB_CODE_ADDR    = 0x01000000u,
    AAC_BB_CODE_LIMIT   = 131072u,     /* 128 KiB code SRAM */
    AAC_BB_SHARED_ADDR  = 0x01020000u,
    AAC_BB_STACK_TOP    = 0x0105ff80u,

    AAC_BB_IN_BYTES     = 8192u,
    AAC_BB_OUT_FRAMES   = 1024u,

    AAC_BB_CMD_IDLE     = 0u,
    AAC_BB_CMD_OPEN     = 1u,
    AAC_BB_CMD_DECODE   = 2u,
    AAC_BB_CMD_FLUSH    = 3u,
    AAC_BB_CMD_STOP     = 4u,

    AAC_BB_ST_BOOT      = 0u,
    AAC_BB_ST_READY     = 1u,
    AAC_BB_ST_BUSY      = 2u,
    AAC_BB_ST_ERR       = 3u,
};

typedef struct {
    volatile uint32_t magic;
    volatile uint32_t cmd;
    volatile uint32_t cmd_seq;
    volatile uint32_t ack_seq;
    volatile uint32_t state;
    volatile uint32_t err;

    /* Open parameters (set by SYS before CMD_OPEN) */
    uint32_t raw_mode;      /* 1 = MP4 access unit, 0 = single ADTS frame */
    uint32_t rate;          /* input/output sample rate in Hz */
    uint32_t channels;      /* 1 or 2 */
    uint32_t profile;       /* ADTS profile 1 = MPEG-4 audio object type 2 */

    /* Decode parameters / results */
    uint32_t in_bytes;      /* valid bytes in in_buf[0..in_bytes-1] */
    uint32_t consumed;      /* bytes consumed from in_buf by last DECODE */
    uint32_t out_frames;    /* stereo frames written to out_pcm */
    uint32_t dec_err;       /* FAAD2 error or packet validation error (0 = OK) */

    /* Input frame/stream buffer */
    uint8_t  in_buf[AAC_BB_IN_BYTES];

    /* Interleaved stereo Q31 PCM (ready for pcm_reserve memcpy) */
    uint32_t out_pcm[AAC_BB_OUT_FRAMES][2];
    uint32_t estimated;    /* SYS host and player share ADTS duration validity */
} AacBbShared;
_Static_assert(AAC_BB_SHARED_ADDR + sizeof(AacBbShared) <= 0x01025000u,
               "BB mailbox overlaps worker .bss");

#define AAC_BB ((AacBbShared *)(uintptr_t)AAC_BB_SHARED_ADDR)
