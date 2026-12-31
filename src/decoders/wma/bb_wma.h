/* Dual-core shared-memory contract between SYS (Cortex-M3 #0) and BB (Cortex-M3 #1)
   for Rockbox libwma (WMAv1 0x0160 / WMAv2 0x0161 fixed-point decoder).
   Code loads to 0x01000000 (up to 128 KiB, executed at 0x00000000).
   WmaBbShared lives at 0x01020000; BB .bss sits at 0x01029000..0x0105c000. */
#pragma once
#include <stdint.h>
#include <codecs/libasf/asf.h>

enum {
    WMA_BB_MAGIC        = 0x31414D57u, /* "WMA1" */
    WMA_BB_CODE_ADDR    = 0x01000000u,
    WMA_BB_CODE_LIMIT   = 131072u,     /* 128 KiB code SRAM */
    WMA_BB_SHARED_ADDR  = 0x01020000u,
    WMA_BB_STACK_TOP    = 0x0105ff80u,

    WMA_BB_PKT_MAX      = 16384u,
    WMA_BB_MAX_FRAME    = 2048u,

    WMA_BB_CMD_IDLE     = 0u,
    WMA_BB_CMD_INIT     = 1u,
    WMA_BB_CMD_FLUSH    = 2u,
    WMA_BB_CMD_SF_INIT  = 3u,
    WMA_BB_CMD_SF_FRAME = 4u,
    WMA_BB_CMD_DRAIN    = 5u,

    WMA_BB_ST_BOOT      = 0u,
    WMA_BB_ST_READY     = 1u,
    WMA_BB_ST_BUSY      = 2u,
    WMA_BB_ST_ERR       = 3u,
};

typedef struct {
    volatile uint32_t magic;
    volatile uint32_t cmd;
    volatile uint32_t cmd_seq;
    volatile uint32_t ack_seq;
    volatile uint32_t state;
    volatile uint32_t err;

    /* Format metadata written by SYS before CMD_INIT */
    asf_waveformatex_t wfx;

    /* Superframe input (written by SYS) */
    uint32_t sf_off;
    uint32_t sf_len;
    volatile uint32_t nb_frames;
    volatile uint32_t cur_frame;
    volatile uint32_t decoded_frames;
    volatile uint32_t total_frames;
    volatile uint32_t frame_len;

    /* One complete audio media object, with padding for bit-reader lookahead. */
    uint8_t  asf_pkt[WMA_BB_PKT_MAX + 8];

    /* Decoded interleaved stereo Q31 PCM (ready for pcm_reserve memcpy) */
    uint32_t out_pcm[WMA_BB_MAX_FRAME][2];
} WmaBbShared;
_Static_assert(WMA_BB_SHARED_ADDR + sizeof(WmaBbShared) <= 0x01029000u,
               "BB mailbox overlaps worker .bss");

#define WMA_BB ((WmaBbShared *)(uintptr_t)WMA_BB_SHARED_ADDR)
