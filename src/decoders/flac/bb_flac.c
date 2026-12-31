/* Freestanding BB decoder. File and playback services stay on SYS. */
#include "frame.h"
#include "../../core/bb_load.h"
#include "hifiacc.h"

enum { FL_WINDOW=8192 };
typedef struct {
    unsigned base, len, bit, error, crc, mark, count;
    uint16_t lut[4][256], checked[26][33];
    uint8_t bytes[FL_WINDOW+24];
} FlReader;
_Static_assert(FL_WORK+sizeof(FlReader)<=FL_PLANES,"FLAC bit reader");
static FlReader *const fl=(FlReader *)FL_WORK;

static unsigned fl_crc(unsigned end)
{
    unsigned crc=fl->crc;
    unsigned i=fl->mark;
    // Advance the same CRC16 polynomial four bytes per iteration.
    for (;i+4<=end;i+=4) {
        const uint8_t *p=fl->bytes+i;
        crc=fl->lut[3][(crc>>8)^p[0]]^fl->lut[2][(crc&255)^p[1]]
            ^fl->lut[1][p[2]]^fl->lut[0][p[3]];
    }
    for (;i<end;i++)
        crc=((crc<<8)&65535)^fl->lut[0][(crc>>8)^fl->bytes[i]];
    fl->mark=end;
    return fl->crc=crc;
}

// Refill only at a bit-reader boundary. Flush consumed bytes through CRC
// first. SYS may overwrite the corresponding ring range after rd advances.
static __attribute__((noinline)) int fl_fill(void)
{
    FlShared *s=FL_BB;
    unsigned used=fl->bit>>3;
    if (fl->error || used>fl->len || s->cancel) return 0;
    fl_crc(used);
    fl->len-=used;
    fl->base+=used;
    fl->bit&=7;
    fl->mark=0;
    for (unsigned i=0;i<fl->len;i++) fl->bytes[i]=fl->bytes[used+i];
    do {
        if (s->cancel) return 0;
        unsigned rd=s->rd, available=s->wr-rd;
        if (!available) {
            if (!s->eof) {
                bb_end();
                while (s->wr==rd && !s->eof && !s->cancel) {}
                bb_begin();
                continue;
            }
            fl_barrier();
            if (s->wr==rd) break;
            continue;
        }
        fl_barrier();
        unsigned at=rd%FL_RING_BYTES, n=FL_RING_BYTES-at;
        if (n>available) n=available;
        if (n>FL_WINDOW-fl->len) n=FL_WINDOW-fl->len;
        const uint8_t *p=s->input+at;
        uint8_t *q=fl->bytes+fl->len;
        unsigned i=0;
        for (;i+4<=n;i+=4) __builtin_memcpy(q+i,p+i,4);
        for (;i<n;i++) q[i]=p[i];
        fl->len+=n;
        fl_barrier();
        s->rd=rd+n;
    } while (fl->len<16);
    for (unsigned i=0;i<24;i++) fl->bytes[fl->len+i]=0;
    return 1;
}

static inline unsigned fl_top(unsigned bit)
{
    const uint8_t *p=fl->bytes+(bit>>3);
    uint32_t v;
    __builtin_memcpy(&v,p,4);
    return __builtin_bswap32(v)<<(bit&7);
}

static __attribute__((noinline)) unsigned fl_get(unsigned n)
{
    if (!n) return 0;
    if (fl->error || n>32) { fl->error=1; return 0; }
    if (fl->bit+n>fl->len*8 && (!fl_fill() || fl->bit+n>fl->len*8)) {
        fl->error=1;
        return 0;
    }
    unsigned a=fl->bit;
    fl->bit+=n;
    unsigned v=fl_top(a);
    if ((a&7)+n>32) v|=fl->bytes[(a>>3)+4]>>(8-(a&7));
    return v>>(32-n);
}

static int fl_signed(unsigned bits)
{
    return bits ? (int32_t)(fl_get(bits)<<(32-bits))>>(32-bits) : 0;
}

static unsigned fl_unary(void)
{
    unsigned q=0;
    for (;;) {
        if (fl->error || q>0xffffff) { fl->error=1; return 0; }
        if (fl->bit+24>fl->len*8 && !fl_fill()) { fl->error=1; return 0; }
        unsigned v=fl_top(fl->bit);
        unsigned n=v ? __builtin_clz(v) : 24;
        if (fl->bit+n+!!v>fl->len*8) { fl->error=1; return 0; }
        fl->bit+=n+!!v;
        q+=n;
        if (v) return q;
    }
}

// Keep the bit cursor and partition constants in registers. Return to
// the checked reader at window boundaries and for long unary quotients.
static __attribute__((noinline)) unsigned fl_rice(int32_t *dst,unsigned n,unsigned k)
{
    unsigned b=fl->bit, end=fl->len*8, mask=(1u<<k)-1;
    unsigned i=0;
    // At most 25 bits per fast code. Amortize the window guard over
    // a batch, shrinking it as the final bytes approach.
    while (i<n && b+25<=end) {
        unsigned batch=(end-b)/25;
        unsigned stop=batch<n-i ? i+batch : n;
        do {
            unsigned v=fl_top(b);
            unsigned q=v ? __builtin_clz(v) : 32;
            unsigned len=q+1+k;
            if (len>25) goto done;
            unsigned u=(q<<k)|((v>>(32-len))&mask);
            dst[i]=(int32_t)((u>>1)^-(u&1));
            b+=len;
        } while (++i<stop);
    }
done:
    fl->bit=b;
    return i;
}

static int fl_residual(int32_t *dst,unsigned order)
{
    unsigned method=fl_get(2), partitions=1u<<fl_get(4);
    unsigned size=fl->count/partitions;
    if (fl->error || method>1 || size<order || size*partitions!=fl->count) return 0;
    dst+=order;
    for (unsigned p=0;p<partitions;p++) {
        unsigned n=size-(p ? 0 : order), k=fl_get(4+method);
        if (k==(15u<<method)+method) {
            unsigned bits=fl_get(5);
            while (n--) *dst++=fl_signed(bits);
        } else while (n) {
            unsigned fast=fl_rice(dst,n,k);
            dst+=fast;
            n-=fast;
            if (!n) break;
            unsigned q=fl_unary();
            if (fl->error || q>(0xffffffffu>>k)) return 0;
            unsigned u=(q<<k)|fl_get(k);
            *dst++=(int32_t)((u>>1)^-(u&1));
            --n;
        }
        if (fl->error || FL_BB->cancel) return 0;
    }
    return 1;
}

static int fl_channel(int32_t *dst,unsigned depth,int skip)
{
    unsigned h=fl_get(8), kind=h>>1;
    unsigned waste=(h&1) ? fl_unary()+1 : 0;
    if (fl->error || waste>=depth || kind>=64) return 0;
    depth-=waste;
    unsigned n=fl->count;
    if (kind<=1) {
        if (skip) {
            unsigned bits=depth*(kind ? n : 1);
            while (bits>fl->len*8-fl->bit) {
                bits-=fl->len*8-fl->bit;
                fl->bit=fl->len*8;
                if (!fl_fill() || !fl->len) return 0;
            }
            fl->bit+=bits;
            return 1;
        }
        int32_t sample=fl_signed(depth);
        dst[0]=sample;
        for (unsigned i=1;i<n;i++) dst[i]=kind ? fl_signed(depth) : sample;
    } else {
        static const int8_t fixed[5][4]={{0},{1},{2,-1},{3,-3,1},{4,-6,4,-1}};
        int32_t coef[32];
        unsigned order=kind>=32 ? kind-31 : kind-8;
        if ((kind<32 && order>4) || order>n) return 0;
        for (unsigned i=0;i<order;i++) dst[i]=fl_signed(depth);
        unsigned shift=0;
        if (kind>=32) {
            unsigned prec=fl_get(4)+1;
            shift=fl_get(5);
            if (prec==16 || shift>15) return 0;
            for (unsigned i=0;i<order;i++) coef[i]=fl_signed(prec);
        } else for (unsigned i=0;i<order;i++) coef[i]=fixed[order][i];
        if (!fl_residual(dst,order)) return 0;
        if (FL_BB->cancel) return 0;
        if (skip) return 1;
        if (kind<32 && order<=4) {
            if (order==1) for (unsigned i=1;i<n;i++) dst[i]=(uint32_t)dst[i]+(uint32_t)dst[i-1];
            else if (order==2) for (unsigned i=2;i<n;i++) dst[i]=(uint32_t)dst[i]+(uint32_t)(2u*dst[i-1]-dst[i-2]);
            else if (order==3) for (unsigned i=3;i<n;i++) dst[i]=(uint32_t)dst[i]+(uint32_t)(3u*dst[i-1]-3u*dst[i-2]+dst[i-3]);
            else if (order==4) for (unsigned i=4;i<n;i++) dst[i]=(uint32_t)dst[i]+(uint32_t)(4u*dst[i-1]-6u*dst[i-2]+4u*dst[i-3]-dst[i-4]);
        } else if (!fl_lpc(dst,n,coef,order,shift,depth,fl->checked)) return 0;
    }
    if (waste) for (unsigned i=0;i<n;i++) dst[i]=(uint32_t)dst[i]<<waste;
    return !fl->error;
}


static int fl_stream(void)
{
    FlShared *s=FL_BB;
    fl->base=s->start;
    fl->len=fl->bit=fl->error=fl->crc=fl->mark=0;
    unsigned target=s->target, next=s->first_sample;
    while (target<s->fmt.frames) {
        unsigned put=s->put;
        bb_end();
        while (put-s->take>=fl_slots() && !s->cancel) {}
        bb_begin();
        if (s->cancel) return 0;
        fl_barrier();
        unsigned slot=put%fl_slots();
        FlFrame *f=&s->slot[slot];
        if ((fl->bit>>3)+16>fl->len && !fl_fill()) return 0;
        fl->mark=fl->bit>>3;
        fl->crc=0;
        unsigned h=fl_sync(&s->fmt,f,fl->bytes+fl->mark,fl->len-fl->mark);
        if (!h || f->number!=next) return 0;
        next=f->number+f->count;
        int skip=next<=target;
        fl->bit+=h*8;
        fl->count=f->count;
        if (!fl_channel(fl_plane(slot,0),s->fmt.bits+(f->assignment==9),skip) || s->cancel) return 0;
        unsigned side=f->assignment==8 || f->assignment==10;
        if (!fl_channel(fl_plane(slot,1),s->fmt.bits+side,skip) || s->cancel) return 0;
        if (fl_get((-fl->bit)&7) || fl->error) return 0;
        unsigned crc=fl_crc(fl->bit>>3);
        if (fl_get(16)!=crc || fl->error) return 0;
        // A probe may begin inside a verbatim channel. Do not publish a
        // nested chain ending entirely inside the frame that contained it.
        if (skip) continue;
        if (!put && fl->base+(fl->bit>>3)<=s->guard) return 0;
        target=next;
        fl_barrier();
        s->put=put+1;
    }
    return 1;
}

void __attribute__((noreturn)) bb_reset(void)
{
    FlShared *s=FL_BB;
    for (unsigned i=0;i<26;i++) for (unsigned j=0;j<33;j++) fl->checked[i][j]=0;
    for (unsigned i=0;i<256;i++) {
        unsigned v=i<<8;
        for (unsigned j=0;j<8;j++) v=(v<<1)^((v&32768)?0x8005:0);
        fl->lut[0][i]=v;
    }
    for (unsigned j=1;j<4;j++) {
        for (unsigned i=0;i<256;i++) {
            unsigned v=fl->lut[j-1][i];
            fl->lut[j][i]=(v<<8)^fl->lut[0][v>>8];
        }
    }

    fl_barrier();
    bb_clock_init();
    s->magic=FL_MAGIC;
    for (;;) {
        unsigned seq=s->request;
        if (seq==s->done) continue;
        fl_barrier();
        bb_begin();
        if (!fl_stream() && !s->cancel) s->error=fl->base+(fl->bit>>3);
        bb_end();
        fl_barrier();
        s->done=seq;
    }
}

static void bb_fault(void) { for (;;) {} }

__attribute__((section(".vectors"),used))
static const uintptr_t vectors[16]={FL_STACK,(uintptr_t)bb_reset,[2 ... 15]=(uintptr_t)bb_fault};
