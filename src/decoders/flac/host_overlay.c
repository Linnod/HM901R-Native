/* SYS owns the file cursor, incremental seek and PCM queue. */
#include "host_overlay.h"
#include "frame.h"

enum { FL_CHUNK=8192, FL_INPUT=2*FL_CHUNK, FL_HEADER=16 };
_Static_assert(FL_RING_BYTES%FL_CHUNK==0 && FL_INPUT+FL_HEADER<=FL_RING_BYTES,"FLAC refill");
typedef struct {
    const HostServices *svc;
    unsigned first, table, points, size, base, len, cursor;
    unsigned seek_state, seek_lo, seek_hi, seek_lo_num, seek_hi_num, seek_pass;
    unsigned offset, ready, stereo;
    unsigned anchor, max_frame, backed_up, direct;
    unsigned check_at, check_next, check_bytes;
    uint8_t bytes[FL_INPUT+FL_HEADER];
} FlHost;
static FlHost host __attribute__((section(".host_state")));
static FlHost *const fl=&host;

static int fl_open(const HostServices *svc,unsigned *rate,unsigned *bits,unsigned *frames)
{
    FlShared *s=FL_BB;
    for (unsigned i=0;i<__builtin_offsetof(FlShared,input);i++) ((uint8_t *)s)[i]=0;
    for (unsigned i=0;i<__builtin_offsetof(FlHost,bytes);i++) ((uint8_t *)fl)[i]=0;
    fl->svc=svc;
    fl->size=svc->size();
    uint8_t h[38];
    if (!svc->read(h,10)) return 0;
    unsigned pos=0;
    if (fl_be(h,3)==0x494433) {
        pos=10+(h[3]==4 && (h[5]&16) ? 10 : 0);
        unsigned len=0;
        for (unsigned i=6;i<10;i++) {
            if (h[i]&128) return 0;
            len=len*128+h[i];
        }
        pos+=len;
    }
    if (!svc->seek(pos) || !svc->read(h,4) || fl_be(h,4)!=0x664c6143) return 0;
    if (!svc->read(h,38) || (fl_be(h,4)&0x7fffffff)!=34) return 0;
    s->fmt.block=fl_be(h+6,2);
    // A scan budget cannot replace a missing or larger frame bound.
    // Use the sequence check for both, with a trusted anchor as fallback.
    fl->max_frame=fl_be(h+11,3);
    if (fl->max_frame>262144) fl->max_frame=0;
    *rate=s->fmt.rate=fl_be(h+14,3)>>4;
    *bits=s->fmt.bits=((fl_be(h+16,2)>>4)&31)+1;
    *frames=s->fmt.frames=fl_be(h+18,4);
    if ((h[17]&15) || !*frames || (h[16]&14)!=2 || !s->fmt.block || s->fmt.block>FL_CAP ||
        (*bits!=16 && *bits!=24) || *rate<8000 || *rate>192000) return 0;
    for (unsigned i=0;!(h[0]&128);i++) {
        if (i>=256 || !svc->read(h,4)) return 0;
        unsigned size=fl_be(h+1,3);
        if ((h[0]&127)==3 && !(size%18)) {
            fl->table=svc->pos();
            fl->points=size/18;
        }
        if (size>fl->size-svc->pos() || !svc->seek(svc->pos()+size)) return 0;
        svc->kick();
    }
    fl->first=svc->pos();
    if (fl->first>=fl->size) return 0;
    return host_start(svc,&s->magic,FL_MAGIC,100,FLAC_ID);
}

// Do not reuse input or planes until BB has left its DMA and decode loops.
static int fl_stop(void)
{
    FlShared *s=FL_BB;
    s->cancel=1;
    fl_barrier();
    // A failed seek is followed by decoder_halt. Do not wait twice
    // for the same hung worker before the resident asserts reset.
    if (!fl->svc) return 0;
    if (!host_wait(fl->svc,&s->done,s->request,500,FLAC_ID,1,0)) {
        fl->svc=0;
        return 0;
    }
    fl->seek_state=0;
    return 1;
}

static int fl_pump(void)
{
    FlShared *s=FL_BB;
    unsigned wr=s->wr, room=FL_RING_BYTES-(wr-s->rd);
    if (s->eof || room<FL_CHUNK || s->done==s->request) return 1;
    fl_barrier();
    unsigned at=wr%FL_RING_BYTES, n=FL_CHUNK;
    unsigned left=fl->size-fl->svc->pos();
    if (n>left) n=left;
    if (n && !fl->svc->read(s->input+at,n)) return 0;
    fl_barrier();
    s->wr=wr+n;
    if (n==left) {
        fl_barrier();
        s->eof=1;
    }
    return 1;
}

static void fl_start(unsigned target,unsigned first_sample,unsigned guard)
{
    FlShared *s=FL_BB;
    // The scan stops on a chunk boundary or at EOF. End the buffered
    // suffix at the ring boundary so every refill can use a whole chunk.
    unsigned pos=fl->svc->pos(), n=fl->len-fl->cursor;
    unsigned rd=FL_RING_BYTES-n;
    const uint8_t *p=fl->bytes+fl->cursor;
    unsigned i=0;
    for (;i+4<=n;i+=4) __builtin_memcpy(s->input+rd+i,p+i,4);
    for (;i<n;i++) s->input[rd+i]=p[i];
    s->rd=rd;
    s->wr=FL_RING_BYTES;
    s->eof=pos==fl->size;
    s->start=fl->base+fl->cursor;
    s->target=target;
    s->first_sample=first_sample;
    s->guard=guard;
    s->put=s->take=s->error=s->cancel=0;
    fl->seek_state=0;
    fl_barrier();
    s->request++;
}

static int fl_refill(void)
{
    // Retain a split header ahead of the next aligned transfer. At most
    // 15 bytes survive, so even with word padding they fit the extra space.
    unsigned pos=fl->svc->pos();
    if (pos==fl->size) return 1;
    unsigned keep=fl->len-fl->cursor, pad=(-keep)&3;
    for (unsigned i=0;i<keep;i++) fl->bytes[pad+i]=fl->bytes[fl->cursor+i];
    keep+=pad;
    unsigned n=fl->size-pos;
    fl->base=pos-keep;
    fl->cursor=pad;
    if (n>FL_INPUT) n=FL_INPUT;
    if (n && !fl->svc->read(fl->bytes+keep,n)) return 0;
    fl->len=keep+n;
    fl->svc->kick();
    return 1;
}

static int fl_scan(unsigned pos)
{
    // Align both the probe and all later reads, including ring wraps.
    // The aligned prefix is outside the search interval.
    fl->base=pos&~(FL_CHUNK-1u);
    if (!fl->svc->seek(fl->base)) return 0;
    fl->len=fl->cursor=0;
    if (!fl_refill()) return 0;
    fl->cursor=pos-fl->base;
    return fl->cursor<=fl->len;
}

// A CRC8-valid header can be a complete nested frame inside verbatim PCM.
// Rewind by one encoded frame before a tentative hit. BB parses this short
// prefix in sequence, checks frame CRCs and only publishes the target.
// An exact start or SEEKTABLE point already provides a trusted boundary.
static int fl_probe(unsigned target,unsigned pos,unsigned guard)
{
    FlFrame frame;
restart:
    if (!fl_scan(pos)) return 0;
    for (;;) {
        if (fl->cursor+FL_HEADER>fl->len && !fl_refill()) return 0;
        if (guard && fl->base+fl->cursor>guard) return 0;
        if (fl_sync(&FL_BB->fmt,&frame,fl->bytes+fl->cursor,fl->len-fl->cursor)) {
            // A probe beyond the target contradicts the tentative hit. It
            // may precede an entire chain of nested frames. Never scan past
            // this header for another match inside its payload.
            if (frame.number>target) {
                if (!guard) return 0;
                pos=fl->anchor;
                guard=0;
                goto restart;
            }
            fl_start(target,frame.number,guard);
            return 1;
        }
        if (fl->cursor>=fl->len || fl->base+fl->cursor-pos>=fl->max_frame) return 0;
        do ++fl->cursor; while (fl->cursor<fl->len && fl->bytes[fl->cursor]!=255);
    }
}

static int fl_confirm(unsigned target,unsigned at)
{
    if (!fl->max_frame || at-fl->anchor<=fl->max_frame) return fl_probe(target,fl->anchor,0) ? 1 : -1;
    return fl_probe(target,at-fl->max_frame,at) ? 1 : -1;
}

static int fl_check_sequence(unsigned target,unsigned bound)
{
    FlFrame frame;
    const HostServices *svc=fl->svc;
    // With no encoded size bound, find at least one real boundary on
    // each side of the hit. Between real headers a nested header would
    // steal the next sample number and break continuous numbering.
    // Count only nonzero bytes and yield after each input window.
    unsigned at=fl->check_at, nz=fl->check_bytes, next=fl->check_next;
    if (fl->cursor+FL_HEADER>fl->len && !fl_refill()) return -1;
    // At EOF even a six-byte header is complete enough to try fl_sync.
    // Otherwise keep the partial header for the next window.
    int eof=svc->pos()==fl->size;
    unsigned required=eof ? 6 : FL_HEADER;
    unsigned i=fl->cursor;
    while (i+required<=fl->len) {
        const uint8_t *p=fl->bytes+i;
        uint32_t x;
        __builtin_memcpy(&x,p,4);
        if (!(x & ~(x+0x01010101u) & 0x80808080u)) {
            // No 0xff byte. Form four nonzero flags without carries,
            // then sum the four lanes in the high product byte.
            unsigned m=(((x&0x7f7f7f7fu)+0x7f7f7f7fu)|x)&0x80808080u;
            nz+=((m>>7)*0x01010101u)>>24;
            i+=4;
            continue;
        }
        if (*p==255 && fl_sync(&FL_BB->fmt,&frame,p,fl->len-i)) {
            unsigned here=fl->base+i;
            if (next && frame.number!=next) break;
            if (here==at) {
                if (!next || nz<=bound) break;
                nz=0;
            } else if (here>at && nz>bound) {
                fl->direct=1;
                return fl_probe(target,at,0) ? 1 : -1;
            }
            next=frame.number+frame.count;
        }
        nz+=*p!=0;
        ++i;
    }
    if (i+required<=fl->len) return fl_confirm(target,at);
    // A complete sequence ending at the declared sample count also
    // establishes the right boundary when the remaining tail is short.
    if (eof && fl->base+i>at && next==FL_BB->fmt.frames) {
        fl->direct=1;
        return fl_probe(target,at,0) ? 1 : -1;
    }
    if (!eof && (fl->base+i<at || fl->base+i-at<2*bound+FL_CHUNK)) {
        fl->cursor=i;
        fl->check_bytes=nz;
        fl->check_next=next;
        return 0;
    }
    return fl_confirm(target,at);
}

// One interpolation pass per foreground turn, with or without a SEEKTABLE.
static int fl_seek_step(unsigned target)
{
    FlFrame frame;
    const HostServices *svc=fl->svc;
    // A Rice unary prefix can be arbitrarily long, but only its terminator
    // and up to 30 low bits contribute nonzero bytes. Even adding the next
    // partition parameter and escape width gives at most 41 bits, touching
    // six bytes at any alignment. Raw, warm-up and escaped samples fit too.
    // The remaining 256 bytes cover headers, LPC coefficients and CRCs.
    unsigned bound=12*FL_BB->fmt.block+256;
    if (fl->seek_state==2) return fl_check_sequence(target,bound);
    if (!fl->seek_state) {
        fl->seek_lo=fl->first;
        fl->seek_hi=fl->size;
        fl->seek_lo_num=0;
        fl->seek_hi_num=FL_BB->fmt.frames;
        fl->seek_pass=0;
        unsigned a=0,b=fl->points;
        while (target && a<b) {
            svc->kick();
            unsigned mid=(a+b)/2;
            uint8_t s[18];
            if (!svc->seek(fl->table+18*mid) || !svc->read(s,18)) {
                return -1;
            }
            unsigned offset=fl_be(s+12,4);
            unsigned sample=fl_be(s+4,4);
            if (fl_be(s,4) || fl_be(s+8,4) || offset>=fl->size-fl->first) { b=mid; continue; }
            if (sample<=target) {
                fl->seek_lo=fl->first+offset;
                fl->seek_lo_num=sample;
                a=mid+1;
            } else {
                fl->seek_hi=fl->first+offset;
                fl->seek_hi_num=sample;
                b=mid;
            }
        }
        fl->anchor=fl->seek_lo;
        fl->backed_up=0;
        fl->direct=0;
        fl->seek_state=1;
    }
    // Variable compression can bias interpolation for many passes. Switch
    // to bisection, then let BB finish from the lower estimate if needed.
    if (fl->seek_pass++>=32) return fl_confirm(target,fl->seek_lo);
    svc->kick();
    unsigned lo=fl->seek_lo, hi=fl->seek_hi;
    // The target or a nearby predecessor is already indexed. No scan
    // inside its payload is needed, even for an oversized verbatim frame.
    if (lo==fl->anchor && (target-fl->seek_lo_num<2*FL_BB->fmt.block ||
                           hi-lo<=fl->max_frame)) return fl_confirm(target,lo);
    unsigned pos=lo;
    if (target/FL_BB->fmt.block>=2 && hi>lo && hi-lo>65536) {
        unsigned span_b=hi-lo;
        unsigned lo_n=fl->seek_lo_num, hi_n=fl->seek_hi_num;
        if (fl->seek_pass<=8 && hi_n>lo_n && target>lo_n && target<hi_n) {
            unsigned off=(unsigned)((uint64_t)(target-lo_n)*span_b/(hi_n-lo_n));
            unsigned pad=span_b>65536 ? 32768 : span_b/4;
            if (off<pad) off=pad;
            if (off>span_b-pad) off=span_b-pad;
            pos=lo+off;
        } else {
            pos=lo+span_b/2;
        }
    }
    if (!fl_scan(pos)) {
        fl->seek_state=0;
        return -1;
    }
    unsigned previous=0, next=0, ordered=1, span=fl->max_frame;
    for (;;) {
        if (fl->cursor+FL_HEADER>fl->len && !fl_refill()) return -1;
        if (fl_sync(&FL_BB->fmt,&frame,fl->bytes+fl->cursor,fl->len-fl->cursor)) {
            unsigned at=fl->base+fl->cursor;
            if (frame.number>target) {
                if (frame.number<fl->seek_hi_num) fl->seek_hi_num=frame.number;
                break;
            }
            if (previous && (frame.number!=next || (span && at-previous>span))) ordered=0;
            if (target-frame.number<frame.count) {
                if (!ordered) return fl_confirm(target,at);
                if (!span) {
                    unsigned left=bound+FL_CHUNK;
                    if (at-fl->anchor<=left)
                        return fl_confirm(target,at);
                    if (!fl_scan(at-left)) return -1;
                    fl->check_at=at;
                    fl->check_next=fl->check_bytes=0;
                    fl->seek_state=2;
                    return 0;
                }
                if (at-pos<span) return fl_confirm(target,at);
                // Every possible enclosing header in the advertised window
                // has been visited. A nested target cannot finish beyond the
                // latest such frame. BB checks the end before publishing.
                unsigned guard=0;
                if (previous && at-previous<span) {
                    if (span>fl->size-previous) return fl_confirm(target,at);
                    guard=previous+span-1;
                }
                fl->direct=1;
                fl_start(target,frame.number,guard);
                return 1;
            }
            previous=at;
            next=frame.number+frame.count;
            lo=at;
            fl->seek_lo=at;
            fl->seek_lo_num=frame.number;
            if (pos!=lo && target/FL_BB->fmt.block>=2 && hi>lo && hi-lo>65536) break;
        }
        unsigned cursor=fl->base+fl->cursor;
        if (fl->cursor>=fl->len || cursor>=hi || cursor-pos>262144) break;
        // Skip runs without a sync byte without parsing each offset.
        unsigned i=fl->cursor+1;
        while (i<fl->len && fl->bytes[i]!=255) ++i;
        if (i>=fl->len && svc->pos()==fl->size) break;
        fl->cursor=i;
    }
    if (lo<pos) fl->seek_hi=pos;
    else if (lo==pos) {
        // An apparent upper bound can itself be payload. Resume from
        // before the last lower estimate using the sequential BB parser.
        return fl_confirm(target,lo);
    }
    return 0;
}

static int fl_next(unsigned target,unsigned *available)
{
    FlShared *s=FL_BB;
    unsigned take=s->take;
    *available=0;
    if (take==s->put) {
        if (s->done!=s->request) return 1;
        fl_barrier();
        if (take==s->put) {
            if (!take && fl->direct) {
                fl->direct=0;
                return fl_confirm(target,s->start)>0;
            }
            // The probe itself may have landed inside a chain of nested
            // headers. Back up one full window once. Further trials advance
            // strictly towards the original hit, one per foreground turn.
            unsigned guard=s->guard;
            if (take || !guard || s->start>=guard) return 0;
            if (!fl->backed_up) {
                fl->backed_up=1;
                if (guard-fl->anchor<=2*fl->max_frame) return fl_probe(target,fl->anchor,0);
                return fl_probe(target,guard-2*fl->max_frame,guard);
            }
            return fl_probe(target,s->start+1,guard);
        }
    }
    fl_barrier();
    const FlFrame *f=&s->slot[take%fl_slots()];
    if (target<f->number || target-f->number>=f->count) return 0;
    fl->offset=target-f->number;
    fl->ready=f->count;
    fl->stereo=f->assignment;
    *available=f->count-fl->offset;
    return 1;
}

static void fl_pcm(uint32_t *dst,unsigned n)
{
    unsigned slot=FL_BB->take%fl_slots(), shift=32-FL_BB->fmt.bits;
    const int32_t *a=fl_plane(slot,0)+fl->offset, *b=fl_plane(slot,1)+fl->offset;
    unsigned mode=fl->stereo;
    fl->offset+=n;
    while (n--) {
        unsigned l=*a++,r=*b++;
        if (mode==10) {
            unsigned mid=l-((int32_t)r>>1);
            l=mid+r;
            r=mid;
        } else if (mode==8) r=l-r;
        else if (mode==9) l+=r;
        *dst++=l<<shift;
        *dst++=r<<shift;
    }
    if (fl->offset==fl->ready) {
        fl_barrier();
        FL_BB->take++;
    }
}

__attribute__((section(".entry"),used))
const FlHostApi flac_host_api={fl_open,fl_stop,fl_seek_step,fl_pump,fl_next,fl_pcm};
