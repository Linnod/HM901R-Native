#pragma once
#include "shared.h"

static unsigned fl_be(const uint8_t *p,unsigned n)
{
    unsigned v=0;
    while (n--) v=(v<<8)|*p++;
    return v;
}

// Parse only complete CRC8-checked headers. A sync pattern inside a
// residual is not sufficient to establish a seek position.
static unsigned fl_sync(const FlFormat *fmt,FlFrame *frame,const uint8_t *p,unsigned len)
{
    if (len<6 || p[0]!=255 || (p[1]&254)!=248 || (p[3]&1)) return 0;
    unsigned block=p[2]>>4, rate=p[2]&15, ch=p[3]>>4, bits=(p[3]>>1)&7;
    if (!block || rate==15 || (ch!=1 && (ch<8 || ch>10)) ||
        (bits && bits!=(fmt->bits==16 ? 4 : 6))) return 0;
    unsigned i=5, num=p[4];
    if (num&128) {
        unsigned extra=0;
        for (unsigned m=128;m && (num&m);m>>=1) ++extra;
        if (extra<2 || extra>7) return 0;
        num&=127>>extra;
        while (--extra) {
            if (i>=len || (p[i]&192)!=128 || num>0x3ffffff) return 0;
            num=num*64+(p[i++]&63);
        }
    }
    if (!(p[1]&1)) {
        if (num>fmt->frames/fmt->block) return 0;
        num*=fmt->block;
    }
    unsigned n;
    if (block==1) n=192;
    else if (block<=5) n=576u<<(block-2);
    else if (block<=7) { if (i+block-5>=len) return 0; n=fl_be(p+i,block-5)+1; i+=block-5; }
    else n=256u<<(block-8);
    if (n>fmt->block || num>=fmt->frames || n>fmt->frames-num) return 0;
    static const unsigned rates[]={0,88200,176400,192000,8000,16000,22050,24000,32000,44100,48000,96000};
    unsigned hz;
    if (rate>=12 && i+(rate==12 ? 1 : 2)>=len) return 0;
    if (rate<12) hz=rate ? rates[rate] : fmt->rate;
    else if (rate==12) hz=p[i++]*1000;
    else { hz=fl_be(p+i,2)*(rate==14 ? 10 : 1); i+=2; }
    if (hz!=fmt->rate || i>=len) return 0;
    unsigned crc=0;
    for (unsigned j=0;j<i;j++) {
        crc^=p[j];
        for (unsigned k=0;k<8;k++) crc=(crc<<1)^((crc&128)?7:0);
    }
    if ((uint8_t)crc!=p[i]) return 0;
    frame->assignment=ch;
    frame->count=n;
    frame->number=num;
    return i+1;
}
