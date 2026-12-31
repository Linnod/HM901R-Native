/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <stddef.h>
#include <stdint.h>

enum { ASF_CODEC_ID_WMAV1 = 0x0160, ASF_CODEC_ID_WMAV2 = 0x0161 };

/* Native SYS to BB parameters. The stream description begins at byte 8
   and the codec-specific payload follows the 64-bit packet count. */
typedef struct {
    uint32_t packet_size;
    int32_t audiostream;
    uint16_t codec_id, channels;
    uint32_t rate, bitrate;
    uint16_t blockalign, bitspersample, datalen;
    uint64_t numpackets;
    uint8_t data[46];
} asf_waveformatex_t;

_Static_assert(offsetof(asf_waveformatex_t, data) == 40, "WMA payload offset");
_Static_assert(sizeof(asf_waveformatex_t) == 88, "WMA parameter block size");
