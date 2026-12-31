/* ARM side of Stock SYS 0307C0DA, 03077158 and DMA channel 5.
   Only touch the dedicated output registers. The BB owns decoder memory. */
#pragma once
#include "../sys/timer0.h"
#define CRU(off) REG(0x40180000u+(off))
#define DAC(off) REG(0x40090000u+(off))
#define I2S(off) REG(0x40030000u+(off))
#define DMA(off) REG(0x60000000u+(off))


static int output_busy(void) { return DMA(0x3a0)&32; }

static void dma_disable(void)
{
    REG(0xe000e180)=1u<<6;
    __asm__ volatile("dsb\n isb" ::: "memory");
    DMA(0x310)=0x2000;
    DMA(0x3a0)=0x2000;
    DMA(0x338)=32;
    REG(0xe000e280)=1u<<6;
    __asm__ volatile("dsb" ::: "memory");
}

static void output_snapshot(void)
{
    native_log(EV_I2S_REG,0,CRU(0x20));
    native_log(EV_I2S_REG,1,CRU(0x84));
    native_log(EV_I2S_REG,2,CRU(0xc0));
    native_log(EV_I2S_REG,3,DAC(0x200));
    native_log(EV_I2S_REG,4,DAC(0x214));
    native_log(EV_I2S_REG,5,I2S(8));
    native_log(EV_I2S_REG,6,I2S(0x10));
    native_log(EV_I2S_REG,7,I2S(0x1c));
    native_log(EV_I2S_REG,8,DMA(0x3a0));
}

static void output_stop(void)
{
    I2S(0x10)=0;
    dma_disable();
    I2S(0x1c)=0;
    I2S(0x20)=1;
    native_log(EV_I2S,0,0);
}

static void i2s_pins(void)
{
    // Port 2 on bank 1, pins 0,2,4,1,3. Write masks preserve the SD pins.
    REG(0x50010020)=0x00030001;
    REG(0x50010020)=0x00300010;
    REG(0x50010020)=0x03000100;
    REG(0x50010020)=0x000c0004;
    REG(0x50010020)=0x00c00040;
}

void bluetooth_stop(void)
{
    // Stock BtAudioStop. Stop the transfer before gating the I2S clocks.
    I2S(0x1c)=0;
    CRU(0xc0)=0x100010;
    CRU(0x84)=0x10001;
    CRU(0x84)=0x40004;
    CRU(0x84)=0x80008;
    CRU(0xa0)=0x40004;
    i2s_pins();
    native_log(EV_I2S,0,0);
}

static void output_pll(const uint8_t *p)
{
    DAC(0x200)&=~4u;
    DAC(0x214)|=4;
    DAC(0x200)=(DAC(0x200)&~24u)|16;
    DAC(0x204)=p[0];
    DAC(0x208)=p[1];
    DAC(0x20c)=p[2];
    DAC(0x210)=(DAC(0x210)&~240u)|(p[3]<<4);
    DAC(0x214)&=~1u;
    DAC(0x214)&=~4u;
    delay_us(7000);
    DAC(0x200)|=4;
}

static int output_start(unsigned rate,unsigned radio_bits)
{
    // PLL table row 7, ordered by 8/11.025/12 kHz family.
    static const uint8_t pll[][4]={{0,96,50,8},{6,36,25,3},{0,48,25,10}};
    unsigned octave=0;
    while (rate>12000 && !(rate&1) && octave<4) {
        rate>>=1;
        ++octave;
    }
    unsigned family=rate==8000 ? 0 : rate==11025 ? 1 : rate==12000 ? 2 : 3;
    if (family==3) return 0;
    i2s_pins();
    REG(0x500100bc)=0x20000000;
    CRU(0x80)=0x40000000;
    CRU(0xa4)=0x00400000;
    CRU(0x10)=0x00200020;
    CRU(0x20)=0x80008000;
    CRU(0x20)=0x007f0004;
    CRU(0x20)=0x03000000;
    CRU(0x20)=0x10000000;
    CRU(0x84)=0x10000;
    CRU(0x84)=0x40000;
    CRU(0x84)=0x80000;
    CRU(0xa0)=0x40000;
    CRU(0xc0)=0x100000;
    delay_us(5);
    I2S(0x1c)=0;
    native_log(EV_I2S_CLEAR,0,I2S(0x20));
    I2S(0x20)=1;
    // Stock SYS 03060A96..03060AAC falls through to TX/RX and
    // PLL setup even if CLR remains set after 20000 reads.
    unsigned t=TIME_LEFT;
    unsigned clr=0;
    for (unsigned i=0;i<20000;i++) {
        clr=I2S(0x20);
        if (!clr) break;
    }
    native_log(EV_I2S_WAIT,0,t-TIME_LEFT);
    native_log(EV_I2S_CLEAR,1,clr);
    if (clr) output_snapshot();
    // Stock uses 16-bit slots for 16-bit radio audio and padded slots
    // for 24-bit radio audio and the local PCM ring.
    unsigned format=radio_bits==16 ? 15 : 0x401f;
    I2S(0)=format;
    I2S(4)=format;
    if (!radio_bits || family) output_pll(pll[family]);
    native_log(EV_I2S_CLEAR,2,I2S(0x20));
    // Stock SYS 030606EE returns the complete CKR for local playback.
    // 03060AFA writes it to I2S1. The DAC selector alone cannot set LRCK.
    static const unsigned ckr[]={0x3ffff,0x1ffff,0xffff,0x7f7f,0x3f3f};
    I2S(8)=(!family && !octave) ? 0x33f3f : ckr[octave];
    I2S(0x14)=0x01f00100;
    if (radio_bits) {
        // Stock BtAudioStart enables XFER without a local DMA descriptor.
        I2S(0x10)=0x110;
        I2S(0x1c)=1;
        native_log(EV_I2S,radio_bits,rate<<octave);
        return 1;
    }
    DAC(0x240)=(DAC(0x240)&~5u)|5;
    DAC(0x24c)=23;
    DAC(0x248)=0;
    DAC(0x244)=0;
    DAC(0x60)|=3;
    DAC(0x58)|=1;
    DAC(0x250)=2;
    DAC(0x140)=32;
    DAC(0x58)|=2;
    DAC(0x40)=(DAC(0x40)&~0x51u)|17;
    DAC(0x44)=2;
    DAC(0x160)=0;
    DAC(0x148)=255;
    DAC(0x14c)=255;
    DAC(0x160)=1;
    DAC(0x100)=0;
    DAC(0x104)=0;
    DAC(0x108)=0;
    DAC(0x140)=0x70;
    DAC(0x1c4)&=~0x78u;
    DAC(0x1c8)&=~0x78u;
    DAC(0x1cc)&=~31u;
    DAC(0x1cc)=0;
    DAC(0x150)=octave;
    DAC(0xd0)=octave;
    DAC(0x240)=(DAC(0x240)&~240u)|(((16u>>octave)-1)<<4);
    native_log(EV_I2S_CLEAR,3,I2S(0x20));
    native_log(EV_I2S,1,rate<<octave);
    return 1;
}

int bluetooth_start(unsigned code)
{
    static const unsigned rates[]={8000,16000,44100,48000,96000,192000};
    unsigned index=code>=9 ? code-9 : code-2;
    return index<6 && output_start(rates[index],code>=9 ? 24 : 16);
}

// Only the first, zero-filled transfer is allowed while TX clear is
// pending. Sample again with XFER running before accepting playback.
static int output_primed(void)
{
    unsigned t=TIME_LEFT, clr=I2S(0x20);
    native_log(EV_I2S_CLEAR,4,clr);
    while ((clr&1) && t-TIME_LEFT<10*MS) clr=I2S(0x20);
    native_log(EV_I2S_WAIT,1,t-TIME_LEFT);
    native_log(EV_I2S_CLEAR,5,clr);
    output_snapshot();
    return !(clr&1);
}

// Stock writes the low padding byte(s) as zero and preserves L/R order.
static void pcm_align(uint32_t *dst, const uint8_t *src, unsigned words, unsigned bits)
{
    if (bits==32 && !((uintptr_t)src&3)) {
        const uint32_t *p=(const uint32_t *)src;
        while (words>=4) {
            dst[0]=p[0]; dst[1]=p[1]; dst[2]=p[2]; dst[3]=p[3];
            p+=4;
            dst+=4;
            words-=4;
        }
        while (words--) *dst++=*p++;
        return;
    }
    unsigned width=bits/8;
    for (unsigned i=0;i<words;++i) {
        unsigned sample=0;
        for (unsigned j=0;j<width;++j) sample=(sample>>8)|((unsigned)*src++<<24);
        dst[i]=sample;
    }
}

static int output_submit(const void *src,unsigned words)
{
    if (!words || words>4095 || output_busy()) return 0;
    DMA(0x338)=32;
    DMA(0x310)=0x2020; // transfer complete, channel 5 only
    DMA(0x1b8)=(unsigned)src;
    DMA(0x1bc)=0;
    DMA(0x1c0)=0x40030024;
    DMA(0x1c4)=0;
    DMA(0x1f8)=0x840;
    DMA(0x1fc)=0x1007;
    DMA(0x1d0)=0x909125;
    DMA(0x1d4)=words;
    DMA(0x1c8)=0;
    DMA(0x1cc)=0;
    DMA(0x398)=1;
    __asm__ volatile("dsb" ::: "memory");
    DMA(0x3a0)=0x2020;
    if (!(I2S(0x1c)&1)) {
        I2S(0x10)=0x110;
        I2S(0x1c)=1;
    }
    return 1;
}
