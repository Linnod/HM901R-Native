/* Modified for HM901R on 2026-12-26. Keep filter buffers and state in the decoder context. */
/*

libdemac - A Monkey's Audio decoder


Copyright (C) Dave Chapman 2007

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program; if not, write to the Free Software
Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110, USA

*/

#include <inttypes.h>
#include <string.h>

#include "demac.h"
#include "predictor.h"
#include "entropy.h"
#include "filter.h"
#include "demac_config.h"

/* Filter buffers live in ape_ctx->state (zero .bss in overlay). */

void init_frame_decoder(struct ape_ctx_t* ape_ctx,
                        unsigned char* inbuffer, int* firstbyte,
                        int* bytesconsumed)
{
    struct demac_state_t* st = ape_ctx->state;
    init_entropy_decoder(ape_ctx, inbuffer, firstbyte, bytesconsumed);

    init_predictor_decoder(&ape_ctx->predictor);

    switch (ape_ctx->compressiontype)
    {
        case 2000:
            init_filter_16_11(st->f16, st->filterbuf64);
            break;

        case 3000:
            init_filter_64_11(st->f64, st->filterbuf64);
            break;

        case 4000:
            init_filter_256_13(st->f256, st->filterbuf256);
            init_filter_32_10(st->f32, st->filterbuf64);
            break;

        case 5000:
            init_filter_1280_15(st->f1280, st->filterbuf1280);
            init_filter_256_13(st->f256, st->filterbuf256);
            init_filter_16_11(st->f16, st->filterbuf64);
    }
}

int ICODE_ATTR_DEMAC decode_chunk(struct ape_ctx_t* ape_ctx,
                                  unsigned char* inbuffer, int* firstbyte,
                                  int* bytesconsumed,
                                  int32_t* decoded0, int32_t* decoded1,
                                  int count)
{
    struct demac_state_t* st = ape_ctx->state;
    int32_t left, right;
#ifdef ROCKBOX
    int scale = (APE_OUTPUT_DEPTH - ape_ctx->bps);
    #define SCALE(x) ((x) << scale)
#else
    #define SCALE(x) (x)
#endif
         
    if ((ape_ctx->channels==1) || ((ape_ctx->frameflags
        & (APE_FRAMECODE_PSEUDO_STEREO|APE_FRAMECODE_STEREO_SILENCE))
        == APE_FRAMECODE_PSEUDO_STEREO)) {

        entropy_decode(ape_ctx, inbuffer, firstbyte, bytesconsumed,
                       decoded0, NULL, count);

        if (ape_ctx->frameflags & APE_FRAMECODE_MONO_SILENCE) {
            /* We are pure silence, so we're done. */
            return 0;
        }

        switch (ape_ctx->compressiontype)
        {
            case 2000:
                apply_filter_16_11(ape_ctx->fileversion,&st->f16[0],decoded0,count);
                break;
    
            case 3000:
                apply_filter_64_11(ape_ctx->fileversion,&st->f64[0],decoded0,count);
                break;
    
            case 4000:
                apply_filter_32_10(ape_ctx->fileversion,&st->f32[0],decoded0,count);
                apply_filter_256_13(ape_ctx->fileversion,&st->f256[0],decoded0,count);
                break;
    
            case 5000:
                apply_filter_16_11(ape_ctx->fileversion,&st->f16[0],decoded0,count);
                apply_filter_256_13(ape_ctx->fileversion,&st->f256[0],decoded0,count);
                apply_filter_1280_15(ape_ctx->fileversion,&st->f1280[0],decoded0,count);
        }

        /* Now apply the predictor decoding */
        predictor_decode_mono(&ape_ctx->predictor,decoded0,count);

        if (ape_ctx->channels==2) {
            /* Pseudo-stereo - copy left channel to right channel */
            while (count--)
            {
                left = *decoded0;
                *(decoded1++) = *(decoded0++) = SCALE(left);
            }
        }
#ifdef ROCKBOX
         else {
            /* Scale to output depth */
            while (count--)
            {
                left = *decoded0;
                *(decoded0++) = SCALE(left);
            }
        }
#endif
    } else { /* Stereo */
        entropy_decode(ape_ctx, inbuffer, firstbyte, bytesconsumed,
                       decoded0, decoded1, count);

        if ((ape_ctx->frameflags & APE_FRAMECODE_STEREO_SILENCE)
            == APE_FRAMECODE_STEREO_SILENCE) {
            /* We are pure silence, so we're done. */
            return 0;
        }

        /* Apply filters - compression type 1000 doesn't have any */
        switch (ape_ctx->compressiontype)
        {
            case 2000:
                apply_filter_16_11(ape_ctx->fileversion,&st->f16[0],decoded0,count);
                apply_filter_16_11(ape_ctx->fileversion,&st->f16[1],decoded1,count);
                break;
    
            case 3000:
                apply_filter_64_11(ape_ctx->fileversion,&st->f64[0],decoded0,count);
                apply_filter_64_11(ape_ctx->fileversion,&st->f64[1],decoded1,count);
                break;
    
            case 4000:
                apply_filter_32_10(ape_ctx->fileversion,&st->f32[0],decoded0,count);
                apply_filter_32_10(ape_ctx->fileversion,&st->f32[1],decoded1,count);
                apply_filter_256_13(ape_ctx->fileversion,&st->f256[0],decoded0,count);
                apply_filter_256_13(ape_ctx->fileversion,&st->f256[1],decoded1,count);
                break;
    
            case 5000:
                apply_filter_16_11(ape_ctx->fileversion,&st->f16[0],decoded0,count);
                apply_filter_16_11(ape_ctx->fileversion,&st->f16[1],decoded1,count);
                apply_filter_256_13(ape_ctx->fileversion,&st->f256[0],decoded0,count);
                apply_filter_256_13(ape_ctx->fileversion,&st->f256[1],decoded1,count);
                apply_filter_1280_15(ape_ctx->fileversion,&st->f1280[0],decoded0,count);
                apply_filter_1280_15(ape_ctx->fileversion,&st->f1280[1],decoded1,count);
        }

        /* Now apply the predictor decoding */
        predictor_decode_stereo(&ape_ctx->predictor,decoded0,decoded1,count);

        /* Decorrelate and scale to output depth */
        while (count--)
        {
            left = *decoded1 - (*decoded0 / 2);
            right = left + *decoded0;

            *(decoded0++) = SCALE(left);
            *(decoded1++) = SCALE(right);
        }
    }
    return 0;
}
