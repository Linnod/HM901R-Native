#include "overlay.h"
#include <string.h>

#include "../bb_memory.inc"

void mp3_reset(Mp3Decoder *d)
{
    // BB synthesizes each frame before decoding the next. Both subband
    // pointers therefore refer to one bank, including during frame_init.
    d->frame.sbsample=d->frame.sbsample_prev=&d->subband;
    d->frame.overlap=&d->overlap;
    d->input.main_data=&d->reservoir;
    mad_stream_init(&d->input);
    mad_frame_init(&d->frame);
    mad_synth_init(&d->synth);
}

enum mad_error mp3_decode(Mp3Decoder *d, const uint8_t *data, unsigned size)
{
    // Layer III reads main_data_begin in the following frame to retain
    // its bit reservoir. The caller pads only at the end of the stream.
    mad_stream_buffer(&d->input,data,size+MAD_BUFFER_GUARD);
    if (mad_frame_decode(&d->frame,&d->input)) return d->input.error;
    if (d->input.next_frame!=data+size) return MAD_ERROR_BADFRAMELEN;
    mad_synth_frame(&d->synth,&d->frame);
    return MAD_ERROR_NONE;
}

static uint32_t mp3_q31(mad_fixed_t sample)
{
    // Clip at unity in Q28 before alignment. Shift unsigned for negative PCM.
    if (sample>=MAD_F_ONE) sample=MAD_F_ONE-1;
    if (sample< -MAD_F_ONE) sample= -MAD_F_ONE;
    return (uint32_t)sample<<(31-MAD_F_FRACBITS);
}

void mp3_pcm_out(uint32_t *dst, unsigned frames)
{
    Mp3Arena *a=MP3_ARENA;
    const struct mad_pcm *pcm=&a->decoder.synth.pcm;
    const mad_fixed_t *left=pcm->samples[0]+a->pcm_off;
    const mad_fixed_t *right=pcm->samples[pcm->channels-1]+a->pcm_off;
    for (unsigned i=0;i<frames;i++) {
        *dst++=mp3_q31(left[i]);
        *dst++=mp3_q31(right[i]);
    }
    a->pcm_off+=frames;
}
