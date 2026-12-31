/* AIFF / AIFC (NONE, sowt) header parser and big-endian PCM alignment. */
#pragma once

static unsigned aiff_rate(const uint8_t *p)
{
    unsigned exp=((p[0]&127u)<<8)|p[1];
    if ((p[0]&128u) || exp<16383u || exp>16414u) return 0;
    unsigned s=exp-16383u, m=be32(p+2);
    return s<31 ? (m+(1u<<(30-s)))>>(31-s) : m;
}

static int aiff_header(void)
{
    uint8_t h[24];
    if (!read_exact(h,12) || le32(h)!=FOUR('F','O','R','M')) return 0;
    unsigned form=le32(h+8), aifc=form==FOUR('A','I','F','C');
    unsigned size=be32(h+4), end=size+8, ssnd_data=0, ssnd_bytes=0;
    if ((!aifc && form!=FOUR('A','I','F','F')) || size<4 || size>current.size-8) return 0;
    for (unsigned i=0;i<128 && end-current.position>=8;i++) {
        if (!read_exact(h,8)) return 0;
        unsigned tag=le32(h), n=be32(h+4), start=current.position;
        if (n>end-start) return 0;
        if (tag==FOUR('C','O','M','M')) {
            if (n<18 || sw.stride || !read_exact(h,aifc ? 22 : 18)) return 0;
            if (aifc) {
                unsigned comp=le32(h+18);
                if (n<22 || (comp!=FOUR('N','O','N','E') && comp!=FOUR('s','o','w','t'))) return 0;
                sw.aiff_le=comp==FOUR('s','o','w','t');
            }
            unsigned bits=be16(h+6);
            audio.rate=aiff_rate(h+8);
            sw.frames=be32(h+2);
            if (be16(h)!=2 || !sw.frames || (bits!=16 && bits!=24 && bits!=32) ||
                audio.rate<8000 || audio.rate>192000) return 0;
            audio.bits=bits;
            sw.stride=bits/4;
        } else if (tag==FOUR('S','S','N','D')) {
            if (n<8 || ssnd_data || !read_exact(h,8)) return 0;
            unsigned off=be32(h);
            if (off>n-8) return 0;
            ssnd_data=start+8+off;
            ssnd_bytes=n-8-off;
        }
        if (sw.stride && ssnd_data) {
            if (ssnd_bytes/sw.stride<sw.frames) return 0;
            sw.data=ssnd_data;
            return 1;
        }
        if (!skip_chunk(start,n,end)) return 0;
        kick();
    }
    return 0;
}

static void pcm_align_be(uint32_t *dst, const uint8_t *src, unsigned words, unsigned bits)
{
    unsigned width=bits/8;
    for (unsigned i=0;i<words;++i) {
        unsigned sample=0;
        for (unsigned j=0;j<width;++j) sample=(sample<<8)|*src++;
        dst[i]=sample<<(32-bits);
    }
}
