#pragma once
#include <stdint.h>

// Both Hi-Res fixtures use eight taps for almost all samples. Straight
// line products let Thumb-2 use SMLAL without a branch per coefficient.
static __attribute__((noinline)) void fl_lpc8(int32_t *restrict d,unsigned n,const int32_t *restrict c,unsigned shift)
{
    unsigned s=shift&15;
    for (unsigned i=8;i<n;i++) {
        int64_t v=(int64_t)d[i-1]*c[0]+(int64_t)d[i-2]*c[1]
                 +(int64_t)d[i-3]*c[2]+(int64_t)d[i-4]*c[3]
                 +(int64_t)d[i-5]*c[4]+(int64_t)d[i-6]*c[5]
                 +(int64_t)d[i-7]*c[6]+(int64_t)d[i-8]*c[7];
        d[i]=(uint32_t)d[i]+(uint32_t)(v>>s);
    }
}
