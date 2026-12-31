/* WAV (PCM / WAVE_FORMAT_EXTENSIBLE) header parser for Native software path. */
#pragma once

static int wav_header(void)
{
    uint8_t h[40];
    if (!read_exact(h,12) || le32(h)!=FOUR('R','I','F','F') ||
        le32(h+8)!=FOUR('W','A','V','E')) return 0;
    unsigned size=le32(h+4);
    if (size<4 || size>current.size-8) return 0;
    unsigned end=size+8;
    for (unsigned i=0;i<128 && end-current.position>=8;i++) {
        if (!read_exact(h,8)) return 0;
        unsigned tag=le32(h), n=le32(h+4), start=current.position;
        if (n>end-start) return 0;
        if (tag==FOUR('f','m','t',' ')) {
            if (n<16 || sw.stride || !read_exact(h,n>=40 ? 40 : 16)) return 0;
            unsigned type=h[0]+256u*h[1], bits=h[14]+256u*h[15];
            // KSDATAFORMAT_SUBTYPE_PCM, with two interleaved speakers.
            static const uint8_t pcm_guid[16]={1,0,0,0,0,0,16,0,128,0,0,170,0,56,155,113};
            if (type==0xfffe) {
                if (n<40 || h[16]!=22 || h[17] || h[18]>bits || h[19] ||
                    (le32(h+20) && le32(h+20)!=3) || memcmp(h+24,pcm_guid,16)) return 0;
            } else if (type!=1) return 0;
            if (h[2]!=2 || h[3] || (bits!=16 && bits!=24 && bits!=32)) return 0;
            audio.bits=bits;
            audio.rate=le32(h+4);
            sw.stride=bits/4;
            if (audio.rate<8000 || audio.rate>192000 || h[12]!=sw.stride || h[13] ||
                le32(h+8)!=audio.rate*sw.stride) return 0;
        } else if (tag==FOUR('d','a','t','a')) {
            if (!sw.stride || !n || n%sw.stride) return 0;
            sw.data=start;
            sw.frames=n/sw.stride;
            return 1;
        }
        if ((n&1) && n==end-start) return 0;
        if (!music_file_seek(&current,start+n+(n&1))) return 0;
        kick();
    }
    return 0;
}
