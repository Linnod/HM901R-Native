/* Dual-core shared-memory contract between SYS (Cortex-M3 #0) and BB (Cortex-M3 #1)
   for Rockbox libtremor (fixed-point Ogg Vorbis decoder, full 32-bit accuracy).
   Code + .rodata loads at 0x01000000 (<= 128 KiB, executed at 0x00000000).
   OggBbShared lives at 0x01020000 (<= 20 KiB).
   BB .bss (incl. 208 KiB arena) sits at 0x01025000..0x0105c000. */
#pragma once
#include <stdint.h>

enum {
    OGG_BB_MAGIC        = 0x3147474Fu, /* "OGG1" */
    OGG_BB_CODE_ADDR    = 0x01000000u,
    OGG_BB_CODE_LIMIT   = 131072u,     /* 128 KiB code SRAM */
    OGG_BB_SHARED_ADDR  = 0x01020000u,
    OGG_BB_STACK_TOP    = 0x0105ff80u,

    OGG_BB_IO_BYTES     = 8192u,
    OGG_BB_MAX_FRAMES   = 1024u,

    OGG_BB_CMD_IDLE     = 0u,
    OGG_BB_CMD_OPEN     = 1u,
    OGG_BB_CMD_DECODE   = 2u,
    OGG_BB_CMD_SEEK     = 3u,
    OGG_BB_CMD_STOP     = 4u,

    OGG_BB_ST_BOOT      = 0u,
    OGG_BB_ST_READY     = 1u,
    OGG_BB_ST_BUSY      = 2u,
    OGG_BB_ST_ERR       = 3u,

    OGG_BB_IO_NONE      = 0u,
    OGG_BB_IO_READ      = 1u,
    OGG_BB_IO_SEEK      = 2u,
    OGG_BB_IO_TELL      = 3u,
};

typedef struct {
    volatile uint32_t magic;
    volatile uint32_t cmd;
    volatile uint32_t cmd_seq;
    volatile uint32_t ack_seq;
    volatile uint32_t state;
    volatile uint32_t err;

    /* Reverse RPC for file I/O (BB requests, SYS services while polling ack_seq) */
    volatile uint32_t io_req_seq;
    volatile uint32_t io_ack_seq;
    volatile uint32_t io_op;
    volatile int32_t  io_arg;
    volatile int32_t  io_whence;
    volatile int32_t  io_ret;

    /* Track metadata & control */
    uint32_t file_size;
    uint32_t rate;
    uint32_t channels;
    uint32_t total_frames;
    uint32_t seek_target;
    uint32_t out_frames;
    uint32_t eof;

    /* I/O staging buffer */
    uint8_t  io_buf[OGG_BB_IO_BYTES];

    /* Interleaved stereo Q31 PCM (ready for pcm_reserve memcpy) */
    uint32_t out_pcm[OGG_BB_MAX_FRAMES][2];
} OggBbShared;
_Static_assert(OGG_BB_SHARED_ADDR + sizeof(OggBbShared) <= 0x01025000u,
               "BB mailbox overlaps worker .bss");

#define OGG_BB ((OggBbShared *)(uintptr_t)OGG_BB_SHARED_ADDR)
