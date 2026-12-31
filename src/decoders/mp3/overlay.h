/* Layer III decoder and input storage on BB. */
#pragma once
#include "mad.h"

enum {
    MP3_ARENA_BASE    = 0x01020000u,
    MP3_INBUF_BYTES   = 16384u,
    MP3_MAX_FRAME     = 2048u,
    MP3_INDEX_SIZE    = 256u
};

typedef struct {
    struct mad_stream input;
    struct mad_frame frame;
    struct mad_synth synth;
    mad_fixed_t overlap[2][32][18];
    mad_fixed_t subband[2][36][32];
    uint8_t reservoir[MAD_BUFFER_MDLEN];
} Mp3Decoder;

typedef struct {
    uint32_t base;        /* file offset of first audio byte (after ID3v2) */
    uint32_t end_pos;     /* file offset of end of audio (before ID3v1) */
    uint32_t buf_len;     /* valid bytes in inbuf */
    uint32_t buf_pos;     /* read cursor inside inbuf */
    uint32_t pcm_off;     /* consumed stereo frames inside pcm */
    uint32_t pcm_ready;   /* available stereo frames inside pcm */
    uint32_t total_frames;/* estimated or Xing total PCM frames */
    uint32_t total_mp3_frames;
    uint32_t audio_bytes;
    uint32_t spf;
    uint32_t cursor;      /* PCM frame at the next Layer III header */
    uint32_t target;
    uint32_t index_step;  /* distance in PCM frames */
    uint32_t indexed;     /* last contiguous index slot */
    uint32_t counted;     /* contiguous PCM prefix reached from a known anchor */
    uint32_t tag_size;    /* raw Xing/Info frame, which can use a different bitrate */
    uint32_t cbr;         /* candidate bytes per frame times sample rate */
    uint32_t mean_q12;    /* bounded VBR sample, on demand */
    uint32_t prefix_frames, prefix_bytes; /* estimated end of an initial CBR run */
    uint8_t toc[100];
    uint8_t has_toc;
    uint8_t approximate;  /* never publish this cursor as a counted position */
    uint8_t eof;
    uint8_t seeking;
    uint32_t sync_start;
    uint32_t rejected;
    enum mad_error last_error;
    uint32_t offsets[MP3_INDEX_SIZE];
    uint8_t inbuf[MP3_INBUF_BYTES+MAD_BUFFER_GUARD];
    Mp3Decoder decoder;
} Mp3Arena;

#define MP3_ARENA ((Mp3Arena *)MP3_ARENA_BASE)

void mp3_reset(Mp3Decoder *decoder);
enum mad_error mp3_decode(Mp3Decoder *decoder, const uint8_t *data, unsigned size);
void mp3_pcm_out(uint32_t *dst, unsigned frames);
