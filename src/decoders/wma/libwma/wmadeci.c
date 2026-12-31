/* Modified for HM901R on 2026-12-31. Update fixed-point arithmetic, VLC lookup and windowing. */
/* Modified for HM901R on 2026-12-26. Scale noise samples without changing the table. */
/*
 * WMA compatible decoder
 * Copyright (c) 2002 The FFmpeg Project.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA  02111-1307  USA
 */

/**
 * @file wmadec.c
 * WMA compatible decoder.
 */

#include <codecs.h>
#include <codecs/lib/codeclib.h>
#include <codecs/libasf/asf.h>
#include "wmadec.h"
#include "wmafixed.h"
#include "wmadata.h"

static void wma_lsp_to_curve_init(WMADecodeContext *s, int frame_len);

/*declarations of statically allocated variables used to remove malloc calls*/

static fixed32 coefsarray[MAX_CHANNELS][BLOCK_MAX_SIZE] IBSS_ATTR MEM_ALIGN_ATTR;
/*decode and window into IRAM on targets with at least 80KB of codec IRAM*/
static fixed32 frame_out_buf[MAX_CHANNELS][BLOCK_MAX_SIZE * 2] IBSS_ATTR_WMA_LARGE_IRAM MEM_ALIGN_ATTR;

/*MDCT reconstruction windows*/
static fixed32 stat0[2048] IBSS_ATTR_WMA_XL_IRAM MEM_ALIGN_ATTR;
static fixed32 stat1[1024] IBSS_ATTR_WMA_XL_IRAM MEM_ALIGN_ATTR;
static fixed32 stat2[ 512] IBSS_ATTR_WMA_XL_IRAM MEM_ALIGN_ATTR;
static fixed32 stat3[ 256] IBSS_ATTR_WMA_XL_IRAM MEM_ALIGN_ATTR;
static fixed32 stat4[ 128] IBSS_ATTR_WMA_XL_IRAM MEM_ALIGN_ATTR;

/*VLC lookup tables*/
static uint16_t *runtabarray[2];
static uint16_t *levtabarray[2];

static uint16_t runtab_big[1336]   MEM_ALIGN_ATTR;
static uint16_t runtab_small[1072] MEM_ALIGN_ATTR;
static uint16_t levtab_big[1336]   MEM_ALIGN_ATTR;
static uint16_t levtab_small[1072] MEM_ALIGN_ATTR;

#define VLCBUF1SIZE 4598
#define VLCBUF2SIZE 3574
#define VLCBUF3SIZE 360
#define VLCBUF4SIZE 540

/*putting these in IRAM actually makes PP slower*/

static VLC_TYPE vlcbuf1[VLCBUF1SIZE][2] IBSS_ATTR_WMA_XL_IRAM MEM_ALIGN_ATTR;
static VLC_TYPE vlcbuf2[VLCBUF2SIZE][2] MEM_ALIGN_ATTR;
static VLC_TYPE vlcbuf3[VLCBUF3SIZE][2] MEM_ALIGN_ATTR;
static VLC_TYPE vlcbuf4[VLCBUF4SIZE][2] MEM_ALIGN_ATTR;




/* The Q31 product uses bit 31 of the low word as the low result bit.
 * LSLS transfers it to carry, ADC doubles the high word and includes carry. */
static inline void window_add(fixed32 *dst, const fixed32 *prior, const fixed32 *in,
                              const fixed32 *w, int len)
{
    __asm__ volatile (
        "1: ldmia %[in]!, {r0-r3}\n"
        "ldmia %[w]!, {r4-r6, r8}\n"
        "smull r4, r0, r0, r4\n"
        "lsls r4, #1\n"
        "adcs r0, r0\n"
        "smull r5, r1, r1, r5\n"
        "lsls r5, #1\n"
        "adcs r1, r1\n"
        "smull r6, r2, r2, r6\n"
        "lsls r6, #1\n"
        "adcs r2, r2\n"
        "smull r8, r3, r3, r8\n"
        "lsls.w r8, r8, #1\n"
        "adcs r3, r3\n"
        "ldmia %[prior]!, {r4-r6, r8}\n"
        "add r0, r4\n"
        "add r1, r5\n"
        "add r2, r6\n"
        "add r3, r8\n"
        "stmia %[dst]!, {r0-r3}\n"
        "subs %[len], #4\n"
        "bne 1b\n"
        : [dst] "+&r" (dst), [prior] "+&r" (prior), [in] "+&r" (in),
          [w] "+&r" (w), [len] "+&r" (len)
        : : "r0", "r1", "r2", "r3", "r4", "r5", "r6", "r8", "memory", "cc");
}

static inline void window_reverse(fixed32 *dst, const fixed32 *in, const fixed32 *w, int len)
{
    w += len;
    __asm__ volatile (
        "1: ldmia %[in]!, {r0-r3}\n"
        "ldmdb %[w]!, {r4-r6, r8}\n"
        "smull r8, r0, r0, r8\n"
        "lsls.w r8, r8, #1\n"
        "adcs r0, r0\n"
        "smull r6, r1, r1, r6\n"
        "lsls r6, #1\n"
        "adcs r1, r1\n"
        "smull r5, r2, r2, r5\n"
        "lsls r5, #1\n"
        "adcs r2, r2\n"
        "smull r4, r3, r3, r4\n"
        "lsls r4, #1\n"
        "adcs r3, r3\n"
        "stmia %[dst]!, {r0-r3}\n"
        "subs %[len], #4\n"
        "bne 1b\n"
        : [dst] "+&r" (dst), [in] "+&r" (in), [w] "+&r" (w), [len] "+&r" (len)
        : : "r0", "r1", "r2", "r3", "r4", "r5", "r6", "r8", "memory", "cc");
}

/* Each half of a WMA synthesis window has at least 128 samples.
 * Adjacent unequal blocks overlap for the length of the shorter block. */
static __attribute__((noinline)) void wma_window(WMADecodeContext *s,
                                                const fixed32 *in, fixed32 *out)
{
    int len = s->block_len;
    int bits = s->block_len_bits;
    int left = bits < s->prev_block_len_bits ? bits : s->prev_block_len_bits;
    int right = bits < s->next_block_len_bits ? bits : s->next_block_len_bits;
    int n = (len - (1 << left)) / 2;
    /* Fixed-length frames can consume the previous tail in place.
     * With subblocks the prefix was moved before the first block. */
    const fixed32 *prior = s->use_variable_block_len ? out : out + len;
    window_add(out + n, prior + n, in + n, s->windows[s->frame_len_bits - left], 1 << left);
    if (n)
        memcpy(out + len - n, in + len - n, n * sizeof(*out));

    out += len;
    in += len;
    n = (len - (1 << right)) / 2;
    if (n) {
        memcpy(out, in, n * sizeof(*out));
        memset(out + len - n, 0, n * sizeof(*out));
    }
    window_reverse(out + n, in + n, s->windows[s->frame_len_bits - right], 1 << right);
}

/* XXX: use same run/length optimization as mpeg decoders */
static void init_coef_vlc(VLC *vlc,
                          uint16_t **prun_table, uint16_t **plevel_table,
                          const CoefVLCTable *vlc_table, int tab)
{
    int n = vlc_table->n;
    const uint8_t *table_bits = vlc_table->huffbits;
    const uint32_t *table_codes = vlc_table->huffcodes;
    const uint16_t *levels_table = vlc_table->levels;
    uint16_t *run_table, *level_table;
    const uint16_t *p;
    int i, l, j, level;


    init_vlc(vlc, VLCBITS, n, table_bits, 1, 1, table_codes, 4, 4, INIT_VLC_USE_NEW_STATIC);

    run_table = runtabarray[tab];
    level_table= levtabarray[tab];

    p = levels_table;
    i = 2;
    level = 1;
    while (i < n)
    {
        l = *p++;
        for(j=0;j<l;++j)
        {
            run_table[i] = j;
            level_table[i] = level;
            ++i;
        }
        ++level;
    }
    *prun_table = run_table;
    *plevel_table = level_table;
}

int wma_decode_init(WMADecodeContext* s, asf_waveformatex_t *wfx)
{
    
    int i, flags2;
    fixed32 *window;
    uint8_t *extradata;
    fixed64 bps1;
    fixed32 high_freq;
    fixed64 bps;
    int sample_rate1;
    int coef_vlc_table;
    //    int filehandle;
    #ifdef CPU_COLDFIRE
    coldfire_set_macsr(EMAC_FRACTIONAL | EMAC_SATURATE);
    #endif

    /*clear stereo setting to avoid glitches when switching stereo->mono*/
    s->channel_coded[0]=0;
    s->channel_coded[1]=0;
    s->ms_stereo=0;

    s->sample_rate = wfx->rate;
    s->nb_channels = wfx->channels;
    s->bit_rate = wfx->bitrate;
    s->block_align = wfx->blockalign;

    s->coefs = &coefsarray;
    s->frame_out = &frame_out_buf;

    if (wfx->codec_id == ASF_CODEC_ID_WMAV1) {
        s->version = 1;
    } else if (wfx->codec_id == ASF_CODEC_ID_WMAV2 ) {
        s->version = 2;
    } else {
        /*one of those other wma flavors that don't have GPLed decoders */
        return -1;
    }

    /* extract flag infos */
    flags2 = 0;
    extradata = wfx->data;
    if (s->version == 1 && wfx->datalen >= 4) {
        flags2 = extradata[2] | (extradata[3] << 8);
    }else if (s->version == 2 && wfx->datalen >= 6){
        flags2 = extradata[4] | (extradata[5] << 8);
    }
    s->use_exp_vlc = flags2 & 0x0001;
    s->use_bit_reservoir = flags2 & 0x0002;
    s->use_variable_block_len = flags2 & 0x0004;

    /* compute MDCT block size */
    if (s->sample_rate <= 16000){
        s->frame_len_bits = 9;
    }else if (s->sample_rate <= 22050 ||
             (s->sample_rate <= 32000 && s->version == 1)){
        s->frame_len_bits = 10;
    }else{
        s->frame_len_bits = 11;
    }
    s->frame_len = 1 << s->frame_len_bits;
    if (s-> use_variable_block_len)
    {
        int nb_max, nb;
        nb = ((flags2 >> 3) & 3) + 1;
        if ((s->bit_rate / s->nb_channels) >= 32000)
        {
            nb += 2;
        }
        nb_max = s->frame_len_bits - BLOCK_MIN_BITS;        //max is 11-7
        if (nb > nb_max)
            nb = nb_max;
        s->nb_block_sizes = nb + 1;
    }
    else
    {
        s->nb_block_sizes = 1;
    }

    /* init rate dependant parameters */
    s->use_noise_coding = 1;
    /* Fraction of Nyquist in Q16. Keeping it dimensionless avoids
       overflowing a signed Q16 frequency at 48 kHz. */
    high_freq = 1 << 16;


    /* if version 2, then the rates are normalized */
    sample_rate1 = s->sample_rate;
    if (s->version == 2)
    {
        if (sample_rate1 >= 44100)
            sample_rate1 = 44100;
        else if (sample_rate1 >= 22050)
            sample_rate1 = 22050;
        else if (sample_rate1 >= 16000)
            sample_rate1 = 16000;
        else if (sample_rate1 >= 11025)
            sample_rate1 = 11025;
        else if (sample_rate1 >= 8000)
            sample_rate1 = 8000;
    }

    fixed64 tmp = itofix64(s->bit_rate);
    fixed64 tmp2 = itofix64(s->nb_channels * s->sample_rate);
    bps = fixdiv64(tmp, tmp2);
    fixed64 tim = bps * s->frame_len;
    fixed64 tmpi = fixdiv64(tim,itofix64(8));
    s->byte_offset_bits = av_log2(fixtoi64(tmpi+0x8000)) + 2;

    /* compute high frequency value and choose if noise coding should
       be activated */
    bps1 = bps;
    if (s->nb_channels == 2)
        bps1 = fixmul32(bps,0x1999a);
    if (sample_rate1 == 44100)
    {
        if (bps1 >= 0x9c29)
            s->use_noise_coding = 0;
        else
            high_freq = fixmul32(high_freq,0x6666);
    }
    else if (sample_rate1 == 22050)
    {
        if (bps1 >= 0x128f6)
            s->use_noise_coding = 0;
        else if (bps1 >= 0xb852)
            high_freq = fixmul32(high_freq,0xb333);
        else
            high_freq = fixmul32(high_freq,0x999a);
    }
    else if (sample_rate1 == 16000)
    {
        if (bps > 0x8000)
            high_freq = fixmul32(high_freq,0x8000);
        else
            high_freq = fixmul32(high_freq,0x4ccd);
    }
    else if (sample_rate1 == 11025)
    {
        high_freq = fixmul32(high_freq,0xb333);
    }
    else if (sample_rate1 == 8000)
    {
        if (bps <= 0xa000)
        {
           high_freq = fixmul32(high_freq,0x8000);
        }
        else if (bps > 0xc000)
        {
            s->use_noise_coding = 0;
        }
        else
        {
            high_freq = fixmul32(high_freq,0xa666);
        }
    }
    else
    {
        if (bps >= 0xcccd)
        {
            high_freq = fixmul32(high_freq,0xc000);
        }
        else if (bps >= 0x999a)
        {
            high_freq = fixmul32(high_freq,0x999a);
        }
        else
        {
            high_freq = fixmul32(high_freq,0x8000);
        }
    }

    /* compute the scale factor band sizes for each MDCT block size */
    {
        int a, b, pos, lpos, k, block_len, i, j, n;
        const uint8_t *table;

        if (s->version == 1)
        {
            s->coefs_start = 3;
        }
        else
        {
            s->coefs_start = 0;
        }
        for(k = 0; k < s->nb_block_sizes; ++k)
        {
            block_len = s->frame_len >> k;

            if (s->version == 1)
            {
                lpos = 0;
                for(i=0;i<25;++i)
                {
                    a = wma_critical_freqs[i];
                    b = s->sample_rate;
                    pos = ((block_len * 2 * a)  + (b >> 1)) / b;
                    if (pos > block_len)
                        pos = block_len;
                    s->exponent_bands[k][i] = pos - lpos;
                    if (pos >= block_len)
                    {
                        ++i;
                        break;
                    }
                    lpos = pos;
                }
                s->exponent_sizes[k] = i;
            }
            else
            {
                /* hardcoded tables */
                table = NULL;
                a = s->frame_len_bits - BLOCK_MIN_BITS - k;
                if (a < 3)
                {
                    if (s->sample_rate >= 44100)
                        table = exponent_band_44100[a];
                    else if (s->sample_rate >= 32000)
                        table = exponent_band_32000[a];
                    else if (s->sample_rate >= 22050)
                        table = exponent_band_22050[a];
                }
                if (table)
                {
                    n = *table++;
                    for(i=0;i<n;++i)
                        s->exponent_bands[k][i] = table[i];
                    s->exponent_sizes[k] = n;
                }
                else
                {
                    j = 0;
                    lpos = 0;
                    for(i=0;i<25;++i)
                    {
                        a = wma_critical_freqs[i];
                        b = s->sample_rate;
                        pos = ((block_len * 2 * a)  + (b << 1)) / (4 * b);
                        pos <<= 2;
                        if (pos > block_len)
                            pos = block_len;
                        if (pos > lpos)
                            s->exponent_bands[k][j++] = pos - lpos;
                        if (pos >= block_len)
                            break;
                        lpos = pos;
                    }
                    s->exponent_sizes[k] = j;
                }
            }

            /* max number of coefs */
            s->coefs_end[k] = (s->frame_len - ((s->frame_len * 9) / 100)) >> k;
            /* high freq computation */

            s->high_band_start[k] = (block_len * high_freq + 0x8000) >> 16;
            n = s->exponent_sizes[k];
            j = 0;
            pos = 0;
            for(i=0;i<n;++i)
            {
                int start, end;
                start = pos;
                pos += s->exponent_bands[k][i];
                end = pos;
                if (start < s->high_band_start[k])
                    start = s->high_band_start[k];
                if (end > s->coefs_end[k])
                    end = s->coefs_end[k];
                if (end > start) {
                    if (j >= HIGH_BAND_MAX_SIZE)
                        return -1;
                    s->exponent_high_bands[k][j++] = end - start;
                }
            }
            s->exponent_high_sizes[k] = j;
        }
    }

    /* ffmpeg uses malloc to only allocate as many window sizes as needed.  
    *  However, we're really only interested in the worst case memory usage.
    *  In the worst case you can have 5 window sizes, 128 doubling up 2048
    *  Smaller windows are handled differently.
    *  Since we don't have malloc, just statically allocate this
    */
    fixed32 *temp[5];
    temp[0] = stat0;
    temp[1] = stat1;
    temp[2] = stat2;
    temp[3] = stat3;
    temp[4] = stat4;

    /* init MDCT windows : simple sinus window */
    for(i = 0; i < s->nb_block_sizes; i++)
    {
        int n, j;
        fixed32 alpha;
        n = 1 << (s->frame_len_bits - i);
        window = temp[i];
         
         /* this calculates 0.5/(2*n) */
        alpha = (1<<15)>>(s->frame_len_bits - i+1);  
        for(j=0;j<n;++j)
        {
            fixed32 j2 = itofix32(j) + 0x8000;
            /*alpha between 0 and pi/2*/
            window[j] = fsincos(fixmul32(j2,alpha)<<16, 0); 
        }
        s->windows[i] = window;

    }

    s->reset_block_lengths = 1;

    if (s->use_noise_coding) /* init the noise generator */
    {
        /* Both paths use the same Q20 table. LSP doubles the samples
         * and the matching standard deviation used for noise bands. */
        s->noise_shift = s->use_exp_vlc ? 0 : 1;
        s->noise_mult = 1311 << s->noise_shift;
        s->noise_table = noisetable_exp;

         s->hgain_vlc.table = vlcbuf4;
         s->hgain_vlc.table_allocated = VLCBUF4SIZE;
         init_vlc(&s->hgain_vlc, HGAINVLCBITS, sizeof(hgain_huffbits),
                  hgain_huffbits, 1, 1,
                  hgain_huffcodes, 2, 2, INIT_VLC_USE_NEW_STATIC);
    }

    if (s->use_exp_vlc)
    {

        s->exp_vlc.table = vlcbuf3;
        s->exp_vlc.table_allocated = VLCBUF3SIZE;

         init_vlc(&s->exp_vlc, EXPVLCBITS, sizeof(scale_huffbits),
                  scale_huffbits, 1, 1,
                  scale_huffcodes, 4, 4, INIT_VLC_USE_NEW_STATIC);
    }
    else
    {
        wma_lsp_to_curve_init(s, s->frame_len);
    }

    /* choose the VLC tables for the coefficients */
    coef_vlc_table = 2;
    if (s->sample_rate >= 32000)
    {
        if (bps1 < 0xb852)
            coef_vlc_table = 0;
        else if (bps1 < 0x128f6)
            coef_vlc_table = 1;
    }

    /* since the coef2 table is the biggest and that has index 2 in coef_vlcs
       it's safe to always assign like this */
    runtabarray[0] = runtab_big; runtabarray[1] = runtab_small;
    levtabarray[0] = levtab_big; levtabarray[1] = levtab_small;

    s->coef_vlc[0].table = vlcbuf1;
    s->coef_vlc[0].table_allocated = VLCBUF1SIZE;
    s->coef_vlc[1].table = vlcbuf2;
    s->coef_vlc[1].table_allocated = VLCBUF2SIZE;


    init_coef_vlc(&s->coef_vlc[0], &s->run_table[0], &s->level_table[0],
                  &coef_vlcs[coef_vlc_table * 2], 0);
    init_coef_vlc(&s->coef_vlc[1], &s->run_table[1], &s->level_table[1],
                  &coef_vlcs[coef_vlc_table * 2 + 1], 1);

    s->last_superframe_len = 0;
    s->last_bitoffset = 0;

    return 0;
}


/* Q19 inverse fourth root of a Q44 spectral envelope. Split the binary
 * exponent into groups of four and interpolate the mantissa in Q30.
 * This avoids a software float conversion for every LSP bin. */
static fixed32 pow_m1_4(uint64_t x)
{
    static const uint32_t quarter[4] = {1073741824, 902905651, 759250125, 638450708};
    if (!x)
        x = 1;
    int bit = 63 - __builtin_clzll(x);
    uint32_t m = bit >= 23 ? x >> (bit - 23) : x << (23 - bit);
    unsigned i = (m >> 16) - 128;
    uint32_t a = lsp_inv_root[i], b = lsp_inv_root[i + 1];
    a -= ((uint64_t)(a - b) * (m & 65535) + 32768) >> 16;
    int shift = 41 + ((bit - 44) >> 2);
    return ((uint64_t)a * quarter[bit & 3] + (1ULL << (shift - 1))) >> shift;
}

static void wma_lsp_to_curve_init(WMADecodeContext *s, int frame_len)
{
    for (int i = 0; i < frame_len; ++i) {
        fixed32 c;
        fsincos((uint32_t)i << (31 - s->frame_len_bits), &c);
        s->lsp_cos_table[i] = c >> 3;  /* 2*cos(pi*i/frame_len), Q27 */
    }
}

static void decode_exp_lsp(WMADecodeContext *s, int ch)
{
    fixed32 lsp[NB_LSP_COEFS];
    for (int j = 0; j < NB_LSP_COEFS; ++j) {
        int bits = j == 0 || j >= 8 ? 3 : 4;
        lsp[j] = lsp_codebook[j][get_bits(&s->gb, bits)] * 2048;
    }

    fixed32 *weights = s->exponents[ch];
    fixed32 peak = 0;
    for (int i = 0; i < s->block_len; ++i) {
        /* Start at the far end of the codebook to multiply the smallest
         * differences last. Q23 retains precision near sharp peaks. */
        fixed32 p = 1 << 22, q = 1 << 22;
        fixed32 w = s->lsp_cos_table[i];
        for (int j = 0; j < NB_LSP_COEFS; j += 2) {
            int k = w > 0 ? NB_LSP_COEFS - 2 - j : j;
            q = ((fixed64)q * (w - lsp[k]) + (1 << 26)) >> 27;
            p = ((fixed64)p * (w - lsp[k+1]) + (1 << 26)) >> 27;
        }
        fixed32 pw = ((fixed64)p * (0x10000000 - w) + (1 << 28)) >> 29;
        fixed32 qw = ((fixed64)q * (0x10000000 + w) + (1 << 28)) >> 29;
        weights[i] = pow_m1_4((fixed64)p * pw + (fixed64)q * qw);
        if (weights[i] > peak)
            peak = weights[i];
    }

    /* Normalize once when these exponents are transmitted. Short blocks
     * can reuse them with a different bin stride. */
    uint64_t scale = (1ULL << 60) / peak;
    for (int i = 0; i < s->block_len; ++i)
        weights[i] = (weights[i] * scale + (1 << 29)) >> 30;
    s->max_exponent[ch] = 1 << 30;
}

static int decode_exp_vlc(WMADecodeContext *s, int ch)
{
    int bsize = s->frame_len_bits - s->block_len_bits;
    int bands = s->exponent_sizes[bsize];
    const uint16_t *width = s->exponent_bands[bsize];
    int8_t exponent[25];
    int last = 36, peak = -60;

    for (int j = 0; j < bands; ++j) {
        if (j == 0 && s->version == 1) {
            last = get_bits(&s->gb, 5) + 10;
        } else {
            int code = get_vlc2(&s->gb, s->exp_vlc.table, EXPVLCBITS, EXPMAX);
            if (code < 0)
                return -1;
            last += code - 60;
            if (last < -60 || last > 95)
                return -1;
        }
        exponent[j] = last;
        if (last > peak)
            peak = last;
    }

    /* 10^(exp/16) / 10^(peak/16) fits Q30 over the entire VLC range.
     * Absolute Q16 values cannot represent large positive exponents. */
    fixed32 *out = s->exponents[ch];
    for (int j = 0; j < bands; ++j) {
        fixed32 scale = exponent_ratio[peak - exponent[j]];
        for (unsigned i = 0; i < width[j]; ++i)
            *out++ = scale;
    }
    s->max_exponent[ch] = 1 << 30;
    return out == s->exponents[ch] + s->block_len ? 0 : -1;
}

/* A positive coefficient gain is mantissa * 2^(-shift). Keep 30 useful
 * bits through normalization, then use a pair of wide products per bin.
 * No 64-bit divisions or square roots in the coefficient loop. */
typedef struct {
    uint32_t mantissa;
    int shift;
} WmaGain;

static WmaGain pack_gain(uint64_t v, int shift)
{
    if (v >= (1U << 30)) {
        int drop = 34 - __builtin_clzll(v);
        v = (v + (1ULL << (drop - 1))) >> drop;
        shift -= drop;
    }
    return (WmaGain){ (uint32_t)v, shift };
}

static WmaGain block_gain(int gain, uint32_t norm)
{
    /* The Q16 gain table needs two fewer fractional bits for the
     * unnormalized IMDCT. The MDCT normalization is Q30. */
    WmaGain a = pack_gain(pow_table[gain + 20], 2);
    return pack_gain((uint64_t)a.mantissa * norm, a.shift + 30);
}

static WmaGain noise_band_gain(uint64_t power, uint64_t last_power,
                               int value, uint32_t norm, int noise_mult)
{
    if (!power || !last_power)
        return (WmaGain){0, 0};

    WmaGain a = block_gain(value, norm);
    if (power != last_power) {
        /* Move the numerator up only into its available headroom. Reduce
         * the divisor to at least 21 bits of precision. Even shifts let
         * us restore the exact binary scale after taking the root. */
        int up = __builtin_clzll(power) & ~1;
        int down = 43 - __builtin_clzll(last_power);
        down = down > 0 ? down & ~1 : 0;
        uint64_t ratio = (power << up) / (last_power >> down);
        uint64_t root = 0;
        for (uint64_t bit = 1ULL << 62; bit; bit >>= 2) {
            if (ratio >= root + bit) {
                ratio -= root + bit;
                root = (root >> 1) + bit;
            } else {
                root >>= 1;
            }
        }
        a = pack_gain(root * a.mantissa, a.shift + (up + down) / 2);
    }
    return pack_gain(((uint64_t)a.mantissa << 16) / noise_mult, a.shift);
}

/* Both Q30 inputs are nonnegative and at most unity. */
static inline fixed32 gain_factor(fixed32 weight, WmaGain gain)
{
    return ((uint64_t)gain.mantissa * (uint32_t)weight + (1 << 29)) >> 30;
}

static inline fixed32 apply_gain(fixed64 level, fixed32 weight, WmaGain gain)
{
    fixed32 factor = gain_factor(weight, gain);
    fixed64 v = level * factor;
    if (gain.shift > 0) {
        if (gain.shift >= 63)
            return 0;
        v = (v + (1LL << (gain.shift - 1))) >> gain.shift;
    } else if (gain.shift < 0 && v) {
        int left = -gain.shift;
        if (left >= 31 || v > (INT32_MAX >> left) || v < (INT32_MIN >> left))
            return v < 0 ? INT32_MIN : INT32_MAX;
        return (uint32_t)v << left;
    }
    /* If sign extension loses bits, saturate according to the original sign. */
    return (fixed32)v == v ? (fixed32)v : (fixed32)(INT32_MAX ^ (v >> 63));
}

static inline int32_t next_noise(WMADecodeContext *s)
{
    fixed32 v = s->noise_table[s->noise_index];
    s->noise_index = (s->noise_index + 1) & (NOISE_TAB_SIZE - 1);
    return v * (1 << s->noise_shift);
}

/* Ordinary noise-coded bins use the block gain. The noise-only bands
 * have independent gains and keep the general scaling path. */
static __attribute__((noinline)) void mix_noise(WMADecodeContext *s,
        fixed32 *restrict out, const int16_t *levels, const fixed32 *weights,
        int pos, int count, int bsize, int esize, WmaGain gain, int coef_nb_bits)
{
    const fixed32 *table = s->noise_table;
    unsigned cursor = s->noise_index;
    int noise_shift = s->noise_shift;
    unsigned shift = gain.shift;
    if (coef_nb_bits == 9 && shift >= 29 && shift < 63 && bsize == esize) {
        /* Escape levels have 9 bits and the largest VLC level is 340.
         * Even with doubled noise the mixed magnitude is below 2^29.
         * A Q30 factor and a shift of at least 29 cannot clip. */
        fixed64 round = 1LL << (shift - 1);
        #pragma clang loop unroll(disable)
        for (int i = 0; i < count; ++i) {
            fixed32 noise = table[cursor] * (1 << noise_shift);
            cursor = (cursor + 1) & (NOISE_TAB_SIZE - 1);
            fixed32 level = levels[i] * (1 << 20) + noise;
            fixed32 factor = gain_factor(weights[pos + i], gain);
            out[pos + i] = ((fixed64)level * factor + round) >> shift;
        }
    } else {
        #pragma clang loop unroll(disable)
        for (int i = 0; i < count; ++i) {
            fixed32 noise = table[cursor] * (1 << noise_shift);
            cursor = (cursor + 1) & (NOISE_TAB_SIZE - 1);
            fixed64 level = (fixed64)levels[i] * (1 << 20) + noise;
            out[pos + i] = apply_gain(level, weights[(pos + i) << bsize >> esize], gain);
        }
    }
    s->noise_index = cursor;
}

static void noise_coefficients(WMADecodeContext *s, int ch, int bsize,
                               int esize, int coef_nb_bits, WmaGain gain, uint32_t norm)
{
    const fixed32 *weights = s->exponents[ch];
    const int16_t *levels = s->coefs1[ch];
    fixed32 *out = (*s->coefs)[ch];
    int bands = s->exponent_high_sizes[bsize];
    int high = s->high_band_start[bsize];
    int end = s->coefs_end[bsize];
    uint64_t power[HIGH_BAND_MAX_SIZE];
    uint64_t last = 0;
    int pos = high;
    for (int j = 0; j < bands; ++j) {
        int n = s->exponent_high_bands[bsize][j];
        if (s->high_band_coded[ch][j]) {
            uint64_t sum = 0;
            for (int i = 0; i < n; ++i) {
                /* Sum of at most 2048 Q26 squares fits uint64_t. */
                uint32_t v = weights[(pos + i) << bsize >> esize] >> 4;
                sum += (uint64_t)v * v;
            }
            power[j] = last = sum / n;
        }
        pos += n;
    }

    gain.shift += 20;  /* Noise table and mixed levels are Q20. */
    for (int i = 0; i < s->coefs_start; ++i)
        out[i] = apply_gain(next_noise(s), weights[i << bsize >> esize], gain);
    pos = s->coefs_start;
    for (int j = -1; j < bands; ++j) {
        int n = j < 0 ? high - pos : s->exponent_high_bands[bsize][j];
        if (j >= 0 && s->high_band_coded[ch][j]) {
            WmaGain band = noise_band_gain(power[j], last, s->high_band_values[ch][j],
                                           norm, s->noise_mult);
            band.shift += 20;
            for (int i = 0; i < n; ++i, ++pos)
                out[pos] = apply_gain(next_noise(s), weights[pos << bsize >> esize], band);
        } else {
            mix_noise(s, out, levels, weights, pos, n, bsize, esize, gain, coef_nb_bits);
            levels += n;
            pos += n;
        }
    }

    fixed32 top = weights[(end - 1) << bsize >> esize];
    for (int i = end; i < s->block_len; ++i)
        out[i] = apply_gain(next_noise(s), top, gain);
}


/* return 0 if OK. return 1 if last block of frame. return -1 if
   unrecorrable error. */
static int wma_decode_block(WMADecodeContext *s)
{
    int n, v, a, ch, code, bsize;
    int coef_nb_bits, total_gain;
    int nb_coefs[MAX_CHANNELS];
    fixed32 mdct_norm;

    /*DEBUGF("***decode_block: %d  (%d samples of %d in frame)\n",  s->block_num, s->block_len, s->frame_len);*/

   /* compute current block length */
    if (s->use_variable_block_len)
    {
        n = av_log2(s->nb_block_sizes - 1) + 1;

        if (s->reset_block_lengths)
        {
            s->reset_block_lengths = 0;
            v = get_bits(&s->gb, n);
            if (v >= s->nb_block_sizes)
            {
                return -2;
            }
            s->prev_block_len_bits = s->frame_len_bits - v;
            v = get_bits(&s->gb, n);
            if (v >= s->nb_block_sizes)
            {
                return -3;
            }
            s->block_len_bits = s->frame_len_bits - v;
        }
        else
        {
            /* update block lengths */
            s->prev_block_len_bits = s->block_len_bits;
            s->block_len_bits = s->next_block_len_bits;
        }
        v = get_bits(&s->gb, n);

        if (v >= s->nb_block_sizes)
        {
         // rb->splash(HZ*4, "v was %d", v);        //5, 7
            return -4;        //this is it
        }
        else{
              //rb->splash(HZ, "passed v block (%d)!", v);
      }
        s->next_block_len_bits = s->frame_len_bits - v;
    }
    else
    {
        /* fixed block len */
        s->next_block_len_bits = s->frame_len_bits;
        s->prev_block_len_bits = s->frame_len_bits;
        s->block_len_bits = s->frame_len_bits;
    }
    /* now check if the block length is coherent with the frame length */
    s->block_len = 1 << s->block_len_bits;

    if ((s->block_pos + s->block_len) > s->frame_len)
    {
        return -5;  //oddly 32k sample from tracker fails here
    }

    if (s->nb_channels == 2)
    {
        s->ms_stereo = get_bits1(&s->gb);
    }
    v = 0;
    for (ch = 0; ch < s->nb_channels; ++ch)
    {
        a = get_bits1(&s->gb);
        s->channel_coded[ch] = a;
        v |= a;
    }
    if (get_bits_left(&s->gb) < 0)
        return -5;
    bsize = s->frame_len_bits - s->block_len_bits;
    if (!v)
        goto synthesis;

    /* read total gain and extract corresponding number of bits for
       coef escape coding */
    total_gain = 1;
    for(;;)
    {
        a = get_bits(&s->gb, 7);
        total_gain += a;
        if ((unsigned)(total_gain + 20) >= sizeof(pow_table) / sizeof(pow_table[0]))
            return -6;
        if (a != 127)
        {
            break;
        }
    }

    if (total_gain < 15)
        coef_nb_bits = 13;
    else if (total_gain < 32)
        coef_nb_bits = 12;
    else if (total_gain < 40)
        coef_nb_bits = 11;
    else if (total_gain < 45)
        coef_nb_bits = 10;
    else
        coef_nb_bits = 9;

    /* compute number of coefficients */
    n = s->coefs_end[bsize] - s->coefs_start;

    for(ch = 0; ch < s->nb_channels; ++ch)
    {
        nb_coefs[ch] = n;
    }
    /* complex coding */
    if (s->use_noise_coding)
    {

        for(ch = 0; ch < s->nb_channels; ++ch)
        {
            if (s->channel_coded[ch])
            {
                int i, n, a;
                n = s->exponent_high_sizes[bsize];
                for(i=0;i<n;++i)
                {
                    a = get_bits1(&s->gb);
                    s->high_band_coded[ch][i] = a;
                    /* if noise coding, the coefficients are not transmitted */
                    if (a)
                        nb_coefs[ch] -= s->exponent_high_bands[bsize][i];
                }
            }
        }
        for(ch = 0; ch < s->nb_channels; ++ch)
        {
            if (s->channel_coded[ch])
            {
                int i, n, val, code;

                n = s->exponent_high_sizes[bsize];
                val = (int)0x80000000;
                for(i=0;i<n;++i)
                {
                    if (s->high_band_coded[ch][i])
                    {
                        if (val == (int)0x80000000)
                        {
                            val = get_bits(&s->gb, 7) - 19;
                        }
                        else
                        {
                            //code = get_vlc(&s->gb, &s->hgain_vlc);
                            code = get_vlc2(&s->gb, s->hgain_vlc.table, HGAINVLCBITS, HGAINMAX);
                            if (code < 0)
                            {
                                return -6;
                            }
                            val += code - 18;
                        }
                        if ((unsigned)(val + 20) >= sizeof(pow_table) / sizeof(pow_table[0]))
                            return -6;
                        s->high_band_values[ch][i] = val;
                    }
                }
            }
        }
    }

    /* exponents can be reused in short blocks. */
    if ((s->block_len_bits == s->frame_len_bits) || get_bits1(&s->gb))
    {
        for(ch = 0; ch < s->nb_channels; ++ch)
        {
            if (s->channel_coded[ch])
            {
                if (s->use_exp_vlc)
                {
                    if (decode_exp_vlc(s, ch) < 0)
                    {
                        return -7;
                    }
                }
                else
                {
                    if (get_bits_left(&s->gb) < 37)
                        return -7;
                    decode_exp_lsp(s, ch);
                }
                s->exponents_bsize[ch] = bsize;
            }
        }
    }

    /* B is the number of input coefficients. WMAv1 uses 1/sqrt(B/2)
     * and WMAv2 uses 2/B. Keep the fractional root in the Q30 factor. */
    static const fixed32 v1_norm[BLOCK_NB_SIZES] = {
        134217728, 94906266, 67108864, 47453133, 33554432
    };
    mdct_norm = s->version == 1 ? v1_norm[s->block_len_bits - BLOCK_MIN_BITS]
                                : 1 << (31 - s->block_len_bits);

    WmaGain gain = block_gain(total_gain, mdct_norm);

    /* Decode runs directly into the zeroed spectrum. Noise coding also
     * needs the gaps and a continuous noise cursor across channels. */
    for(ch = 0; ch < s->nb_channels; ++ch)
    {
        if (s->channel_coded[ch])
        {
            VLC *coef_vlc;
            int level, run, sign, tindex;
            int pos = 0;
            const uint16_t *level_table, *run_table;

            /* special VLC tables are used for ms stereo because
               there is potentially less energy there */
            tindex = (ch == 1 && s->ms_stereo);
            coef_vlc = &s->coef_vlc[tindex];
            run_table = s->run_table[tindex];
            level_table = s->level_table[tindex];

            if (!s->max_exponent[ch])
                return -7;
            int esize = s->exponents_bsize[ch];
            int16_t *levels = s->coefs1[ch];
            fixed32 *out = (*s->coefs)[ch];
            if (s->use_noise_coding)
                memset(levels, 0, s->block_len * sizeof(*levels));
            else
                memset(out, 0, s->block_len * sizeof(*out));

            for(;;)
            {
                code = get_vlc2(&s->gb, coef_vlc->table, VLCBITS, VLCMAX);

                if (code < 0)
                {
                    return -8;
                }
                if (code == 1)
                {
                    /* EOB */
                    break;
                }
                else if (code == 0)
                {
                    /* escape */
                    level = get_bits(&s->gb, coef_nb_bits);
                    /* NOTE: this is rather suboptimal. reading
                       block_len_bits would be better */
                    run = get_bits(&s->gb, s->frame_len_bits);
                }
                else
                {
                    /* normal code */
                    run = run_table[code];
                    level = level_table[code];
                }
                if (get_bits_left(&s->gb) <= 0)
                    return -8;
                sign = get_bits1(&s->gb);
                if (!sign)
                    level = -level;
                pos += run;
                if (pos >= nb_coefs[ch])
                    return -8;
                if (s->use_noise_coding)
                    levels[pos] = level;
                else
                    out[s->coefs_start + pos] =
                        apply_gain(level, s->exponents[ch][pos << bsize >> esize], gain);
                if (++pos >= nb_coefs[ch])
                    break;
            }
        }
        if (s->version == 1 && s->nb_channels >= 2)
        {
            align_get_bits(&s->gb);
        }
    }

    if (get_bits_left(&s->gb) < 0)
        return -8;

    if (s->use_noise_coding) {
        for (ch = 0; ch < s->nb_channels; ++ch)
            if (s->channel_coded[ch])
                noise_coefficients(s, ch, bsize, s->exponents_bsize[ch],
                                   coef_nb_bits, gain, mdct_norm);
    }

    if (s->ms_stereo && s->channel_coded[1])
    {
        fixed32 (*coefs)[MAX_CHANNELS][BLOCK_MAX_SIZE]  = (s->coefs);

        /* nominal case for ms stereo: we do it before mdct */
        /* no need to optimize this case because it should almost
           never happen */
        if (!s->channel_coded[0])
        {
            memset((*(s->coefs))[0], 0, sizeof(fixed32) * s->block_len);
            s->channel_coded[0] = 1;
        }

        fixed32 *mid = (*coefs)[0];
        fixed32 *side = (*coefs)[1];
        int len = s->block_len;
        /* L = M + S, R = L - 2*S, modulo 2^32, in groups of four. */
        __asm__ volatile (
            "1: ldmia.w %[mid], {r0-r3}\n"
            "ldmia.w %[side], {r4-r6, r8}\n"
            "add r0, r4\n"
            "sub.w r4, r0, r4, lsl #1\n"
            "add r1, r5\n"
            "sub.w r5, r1, r5, lsl #1\n"
            "add r2, r6\n"
            "sub.w r6, r2, r6, lsl #1\n"
            "add r3, r8\n"
            "sub.w r8, r3, r8, lsl #1\n"
            "stmia %[mid]!, {r0-r3}\n"
            "stmia %[side]!, {r4-r6, r8}\n"
            "subs %[len], #4\n"
            "bne 1b\n"
            : [mid] "+&r" (mid), [side] "+&r" (side), [len] "+&r" (len)
            : : "r0", "r1", "r2", "r3", "r4", "r5", "r6", "r8", "memory", "cc");
    }

synthesis:
    for (ch = 0; ch < s->nb_channels; ++ch) {
        static fixed32 scratch_buf[BLOCK_MAX_SIZE * 2] IBSS_ATTR MEM_ALIGN_ATTR;
        int index = s->frame_len / 2 + s->block_pos - s->block_len / 2;
        if (s->channel_coded[ch]) {
            ff_imdct_calc(s->block_len_bits + 1, scratch_buf, (*s->coefs)[ch]);
        } else if (!(s->ms_stereo && ch == 1 && s->channel_coded[0])) {
            /* Advance the overlap even on an empty block. Only mid without
             * side reuses the first channel's transform for the second. */
            memset(scratch_buf, 0, 2 * s->block_len * sizeof(*scratch_buf));
        }
        wma_window(s, scratch_buf, &(*s->frame_out)[ch][index]);
    }
    /* update block number */
    ++s->block_num;
    s->block_pos += s->block_len;
    if (s->block_pos >= s->frame_len)
    {
        return 1;
    }
    else
    {
        return 0;
    }
}

/* decode a frame of frame_len samples */
static int wma_decode_frame(WMADecodeContext *s)
{
    int ret;

    /* read each block */
    s->block_num = 0;
    s->block_pos = 0;


    for(;;)
    {
        ret = wma_decode_block(s);
        if (ret < 0)
        {

            DEBUGF("wma_decode_block failed with code %d\n", ret);
            return -1;
        }
        if (ret)
        {
            break;
        }
    }
    
    return 0;
}

/* Initialise the superframe decoding */

int wma_decode_superframe_init(WMADecodeContext* s,
                                 const uint8_t *buf,  /*input*/
                                 int buf_size)
{
    s->current_frame = 0;
    s->nb_frames = 0;
    s->bit_offset = 0;
    if (buf_size <= 0 || buf_size > MAX_CODED_SUPERFRAME_SIZE)
        goto fail;

    init_get_bits(&s->gb, buf, buf_size * 8);
    if (!s->use_bit_reservoir) {
        s->nb_frames = 1;
        return 1;
    }

    skip_bits(&s->gb, 4);
    int count = get_bits(&s->gb, 4) - (s->last_superframe_len == 0);
    if (count < 0)
        goto fail;
    if (count == 0) {
        /* No complete frame. Retain the continuation after the count byte. */
        int bytes = buf_size - 1;
        if (bytes <= 1 || s->last_superframe_len + bytes > MAX_CODED_SUPERFRAME_SIZE)
            goto fail;
        memcpy(s->last_superframe + s->last_superframe_len, buf + 1, bytes);
        s->last_superframe_len += bytes;
        return 1;
    }

    int bits = s->byte_offset_bits + 3;
    if (bits <= 0 || bits > 25 || bits > get_bits_left(&s->gb))
        goto fail;
    s->bit_offset = get_bits(&s->gb, bits);
    if (s->bit_offset > get_bits_left(&s->gb))
        goto fail;
    s->nb_frames = count;
    return 1;

fail:
    s->last_superframe_len = 0;
    s->last_bitoffset = 0;
    return -1;
}


/* Decode a single frame in the current superframe - return -1 if
   there was a decoding error, or the number of samples decoded.
*/

int wma_decode_superframe_frame(WMADecodeContext* s,
                                const uint8_t *buf,  /*input*/
                                int buf_size)
{
    int pos, len, ch;
    uint8_t *q;
    int done = 0;
    
    if (s->use_variable_block_len) {
        for (ch = 0; ch < s->nb_channels; ++ch) {
            fixed32 *p = (*s->frame_out)[ch];
            memcpy(p, p + s->frame_len, s->frame_len * sizeof(*p));
        }
    }

    if ((s->use_bit_reservoir) && (s->current_frame == 0))
    {
        if (s->last_superframe_len > 0)
        {
            /* add s->bit_offset bits to last frame */
            if ((s->last_superframe_len + ((s->bit_offset + 7) >> 3)) >
                    MAX_CODED_SUPERFRAME_SIZE)
            {
                DEBUGF("superframe size too large error\n");
                goto fail;
            }
            q = s->last_superframe + s->last_superframe_len;
            len = s->bit_offset;
            while (len > 7)
            {
                *q++ = (get_bits)(&s->gb, 8);
                len -= 8;
            }
            if (len > 0)
            {
                *q++ = (get_bits)(&s->gb, len) << (8 - len);
            }

            /* XXX: s->bit_offset bits into last frame */
            memset(q, 0, 4);
            init_get_bits(&s->gb, s->last_superframe, s->last_superframe_len * 8 + s->bit_offset);
            /* skip unused bits */
            if (s->last_bitoffset > 0)
                skip_bits(&s->gb, s->last_bitoffset);

            /* this frame is stored in the last superframe and in the
               current one */
            if (wma_decode_frame(s) < 0)
            {
                goto fail;
            }
            done = 1;
        }

        /* read each frame starting from s->bit_offset */
        pos = s->bit_offset + 4 + 4 + s->byte_offset_bits + 3;
        init_get_bits(&s->gb, buf + (pos >> 3), (buf_size - (pos >> 3))*8);
        len = pos & 7;
        if (len > 0)
            skip_bits(&s->gb, len);

        s->reset_block_lengths = 1;
    }

    /* If we haven't decoded a frame yet, do it now */
    if (!done)
        {
            if (wma_decode_frame(s) < 0)
            {
                goto fail;
            }
        }

    s->current_frame++;

    if ((s->use_bit_reservoir) && (s->current_frame == s->nb_frames))
    {
        /* we copy the end of the frame in the last frame buffer */
        pos = get_bits_count(&s->gb) + ((s->bit_offset + 4 + 4 + s->byte_offset_bits + 3) & ~7);
        s->last_bitoffset = pos & 7;
        pos >>= 3;
        len = buf_size - pos;
        if (len > MAX_CODED_SUPERFRAME_SIZE || len < 0)
        {
            DEBUGF("superframe size too large error after decoding\n");
            goto fail;
        }
        s->last_superframe_len = len;
        memcpy(s->last_superframe, buf + pos, len);
    }

    return s->frame_len;

fail:
    /* when error, we reset the bit reservoir */

    s->last_superframe_len = 0;
    return -1;
}

