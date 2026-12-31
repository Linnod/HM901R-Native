/* Dual-core shared-memory contract between SYS (Cortex-M3 #0) and BB (Cortex-M3 #1)
   for the custom C libdemac APE decoder.
   BB code is copied by SYS to 0x01000000 (executed by BB at 0x00000000).
   Both cores access ApeBbShared directly at 0x01010000. */
#pragma once
#include <stdint.h>
#include "libdemac/parser.h"

enum {
    APE_BB_MAGIC       = 0x31455041u, /* "APE1" */
    APE_BB_CODE_ADDR   = 0x01000000u,
    APE_BB_CODE_LIMIT  = 65536u,
    APE_BB_SHARED_ADDR = 0x01010000u,
    APE_BB_STACK_TOP   = 0x01049f80u,

    APE_BB_IN_BYTES    = 65536u,      /* power of 2 */
    APE_BB_IN_MASK     = APE_BB_IN_BYTES - 1u,
    APE_BB_PCM_SLOTS   = 16u,         /* power of 2: 16 * 512 * 8 = 64 KiB */
    APE_BB_PCM_MASK    = APE_BB_PCM_SLOTS - 1u,
    APE_BB_CHUNK       = 512u,
    APE_BB_LOCAL_IN    = 16384u,
    APE_BB_MAX_SEEK    = 2800u,

    APE_BB_CMD_IDLE    = 0u,
    APE_BB_CMD_PARSE   = 1u,
    APE_BB_CMD_RUN     = 2u,
    APE_BB_CMD_STOP    = 3u,

    APE_BB_ST_BOOT     = 0u,
    APE_BB_ST_READY    = 1u,
    APE_BB_ST_RUN      = 2u,
    APE_BB_ST_EOF      = 3u,
    APE_BB_ST_ERR      = 4u,
};

typedef struct {
    volatile uint32_t magic;
    volatile uint32_t cmd;
    volatile uint32_t cmd_seq;
    volatile uint32_t ack_seq;
    volatile uint32_t state;
    volatile uint32_t err;

    /* Compressed input ring (SYS writes in_wr, BB writes in_rd) */
    volatile uint32_t in_wr;
    volatile uint32_t in_rd;
    volatile uint32_t in_eof;

    /* Decoded PCM slot ring (BB writes pcm_wr, SYS writes pcm_rd) */
    volatile uint32_t pcm_wr;
    volatile uint32_t pcm_rd;

    /* Open / parse / seek params (written by SYS before incrementing cmd_seq) */
    uint32_t file_size;
    uint32_t hdr_len;
    uint32_t junk;
    uint32_t start_frame;
    uint32_t skip_samples;
    uint32_t start_firstbyte;

    /* Results written by BB on PARSE */
    uint32_t out_rate;
    uint32_t out_bits;
    uint32_t out_channels;
    uint32_t out_total_samples;
    uint32_t out_seektable_pos;
    uint32_t out_num_seekpoints;
    uint32_t out_firstframe;
    uint32_t out_blocksperframe;

    /* Diagnostics */
    volatile uint32_t bb_chunks;
    volatile uint32_t bb_starves;

    /* Large buffers */
    uint8_t  hdr[128];
    struct ape_ctx_t ctx;
    struct demac_state_t dec_state;
    uint32_t seektable[APE_BB_MAX_SEEK];
    uint32_t pcm_count[APE_BB_PCM_SLOTS];
    int32_t  decoded0[APE_BB_CHUNK];
    int32_t  decoded1[APE_BB_CHUNK];
    uint8_t  local_in[APE_BB_LOCAL_IN + 16u];
    uint8_t  in_ring[APE_BB_IN_BYTES];
    uint32_t pcm_slot[APE_BB_PCM_SLOTS][APE_BB_CHUNK * 2u];
    int32_t  ahead[2][APE_BB_CHUNK];
} ApeBbShared;

_Static_assert(APE_BB_SHARED_ADDR + sizeof(ApeBbShared) <= APE_BB_STACK_TOP - 8192u,
               "ApeBbShared overlaps BB stack");

#define APE_BB ((ApeBbShared *)APE_BB_SHARED_ADDR)
