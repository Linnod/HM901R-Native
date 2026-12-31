/* Stock 76A FLAC interface. Unlike ALAC, mode 5 uses fixed coefficients
   at +0xb000 and order/shift at +0x2c. Keep the original residuals until
   DMA has stopped and the result has passed the startup comparison. */
#pragma once
#include "shared.h"
#include "lpc.h"

#define FL_REG(address) (*(volatile uint32_t *)(uintptr_t)(address))
#define FL_ACC(offset) FL_REG(0x01060000u+(offset))
#define FL_DMA(offset) FL_REG(0x01070000u+(offset))
enum { FL_MODE=0xa0000000u, FL_CHUNK=4088 };
_Static_assert(FL_SCRATCH+FL_CHUNK*4+8192<=FL_STACK,"FLAC DMA vs stack");

static void fl_dma(unsigned ch,unsigned src,unsigned dst,unsigned n)
{
    volatile unsigned *r=&FL_DMA(ch*0x58);
    r[0]=src;
    r[1]=0;
    r[2]=dst;
    r[3]=r[4]=r[5]=0;
    r[6]=ch ? 0x02109124 : 0x00a09424;
    r[7]=n;
    r[16]=ch ? 0x800 : 0x400;
    r[17]=ch ? 0x807 : 7;
}

static int fl_acc_run(const int32_t *src,unsigned n,const int32_t *coef,unsigned order,unsigned shift)
{
    if (FL_DMA(0x3a0)&3) return 0;
    if (!FL_BB->hw_calls) {
        FL_ACC(12)=FL_MODE;
        FL_ACC(16)=3;
        FL_ACC(0)=0x01080108;
        FL_ACC(4)=0x00830083;
    }
    FL_ACC(12)=FL_MODE|(n<<15);
    FL_ACC(4)|=0x8000;
    FL_ACC(0x2c)=(order<<16)|(shift<<8);
    for (unsigned i=0;i<order;i++) FL_ACC(0xb000+4*i)=coef[order-1-i];
    FL_ACC(12)=FL_MODE|(n<<15)|3;

    FL_DMA(0x338)=3;
    FL_DMA(0x33c)=0;
    FL_DMA(0x310)=0x300;
    FL_DMA(0x314)=0;
    fl_dma(1,(uintptr_t)src,0x01060040,n);
    fl_dma(0,0x010600a0,FL_SCRATCH,n);
    fl_barrier();
    FL_DMA(0x398)=1;
    FL_DMA(0x39c)=0;
    FL_DMA(0x3a0)=0x202;
    FL_DMA(0x3a4)=0;
    FL_DMA(0x3a0)=0x101;
    FL_DMA(0x3a4)=0;
    for (unsigned t=0;t<200000;t++) {
        if (!(FL_DMA(0x3a0)&3) && (FL_ACC(8)&0x8000)) {
            FL_DMA(0x338)=3;
            FL_ACC(4)&=~0x8000u;
            fl_barrier();
            return 1;
        }
    }
    for (unsigned ch=0;ch<2;ch++) {
        if (!(FL_DMA(0x3a0)&(1u<<ch))) continue;
        volatile unsigned *cfg=&FL_DMA(ch*0x58+0x40);
        *cfg|=0x100;
        for (unsigned i=0;i<2000 && !(*cfg&0x200);i++) {}
        FL_DMA(0x3a0)=0x100u<<ch;
    }
    FL_ACC(4)&=~0x8000u;
    FL_ACC(16)=3;
    FL_DMA(0x338)=3;
    fl_barrier();
    return 0;
}

static inline int32_t fl_predict(const int32_t *p,int32_t residual,const int32_t *coef,
                                 unsigned order,unsigned shift)
{
    int64_t sum=0;
    for (unsigned j=0;j<order;j++) sum+=(int64_t)coef[j]*p[-1-(int)j];
    return (uint32_t)residual+(uint32_t)(sum>>shift);
}

static void fl_software(int32_t *d,unsigned n,const int32_t *coef,unsigned order,unsigned shift)
{
    FL_BB->sw_calls++;
    if (order==8) fl_lpc8(d,n,coef,shift);
    else for (unsigned i=order;i<n;i++) d[i]=fl_predict(d+i,d[i],coef,order,shift);
}

// Each chunk starts with the previous 'order' reconstructed samples.
// Compare the first chunk of every depth/order/shift combination in full.
// Later chunks retain the boundary checks. A fault disables DMA until open.
static int fl_lpc(int32_t *d,unsigned n,const int32_t *coef,unsigned order,unsigned shift,
                  unsigned depth,uint16_t checked[26][33])
{
    FlShared *s=FL_BB;
    const int32_t *out=(const int32_t *)FL_SCRATCH;
    while (order>=3 && n>=128 && !s->hw_fault) {
        if (s->cancel) return 0;
        unsigned count=n<FL_CHUNK ? n : FL_CHUNK;
        if (!fl_acc_run(d,count,coef,order,shift)) {
            s->hw_fault=1;
            break;
        }
        unsigned bit=1u<<shift;
        if (!(checked[depth][order]&bit)) {
            fl_software(d,count,coef,order,shift);
            for (unsigned i=0;i<count;i++) if (out[i]!=d[i]) { s->hw_fault=2; break; }
            checked[depth][order]|=bit;
        } else {
            for (unsigned i=0;i<order;i++) if (out[i]!=d[i]) s->hw_fault=2;
            if (out[order]!=fl_predict(d+order,d[order],coef,order,shift) ||
                out[count-1]!=fl_predict(out+count-1,d[count-1],coef,order,shift)) s->hw_fault=2;
            if (s->hw_fault) break;
            for (unsigned i=order;i<count;i++) d[i]=out[i];
        }
        if (!s->hw_fault) s->hw_calls++;
        d+=count-order;
        n-=count-order;
    }
    if (n>order) fl_software(d,n,coef,order,shift);
    return !s->cancel;
}
