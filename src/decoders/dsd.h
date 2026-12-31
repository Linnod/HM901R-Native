/* DSF / DFF parsers and DSD64/DSD128-to-PCM transposed FIR decimator. */
#pragma once
#include "dsd_taps.h"

// Transposed FIR: one input byte contributes to six successive frames.
// Each word stores low + high*65536 modulo 2^32, both lanes signed.
// The build checks that every partial sum fits a signed 16-bit lane.
static void build_table(unsigned msb)
{
    const int16_t *tap=sw.stride==4 ? taps32 : taps64;
    unsigned ratio=sw.stride*8;
    for (unsigned i=0;i<sw.stride;i++) {
        for (unsigned lane=0;lane<3;lane++) {
            uint32_t (*row)[3]=work_area->table[i];
            row[0][lane]=0;
            for (unsigned bit=0;bit<8;bit++) {
                unsigned k=(4-2*lane)*ratio+i*8+(msb ? 7-bit : bit);
                uint32_t c=((uint32_t)tap[k]<<16)+tap[k+ratio];
                for (unsigned j=0;j<(1u<<bit);j++) {
                    row[j+(1u<<bit)][lane]=row[j][lane]+c;
                    row[j][lane]-=c;
                }
            }
        }
    }
}

static int dsf_header(void)
{
    uint8_t h[DSF_HEADER];
    if (!read_exact(h,sizeof h) || le32(h)!=FOUR('D','S','D',' ') ||
        le32(h+4)!=28 || le32(h+8) || le32(h+12)!=stream->size || le32(h+16) ||
        le32(h+24) || le32(h+28)!=FOUR('f','m','t',' ') || le32(h+32)!=52 ||
        le32(h+36) || le32(h+40)!=1 || le32(h+44) || le32(h+48)!=2 ||
        le32(h+52)!=2 || le32(h+72)!=PLANE || le32(h+80)!=FOUR('d','a','t','a') ||
        le32(h+88)) return 0;
    unsigned rate=le32(h+56), order=le32(h+60), lo=le32(h+64), hi=le32(h+68);
    unsigned n=le32(h+84), meta=le32(h+20);
    if ((rate!=2822400 && rate!=5644800) || (order!=1 && order!=8) || hi>3 ||
        n<12 || n>stream->size-80 || (meta && (meta<80+n || meta>stream->size))) return 0;
    unsigned groups=(hi<<17)+(lo>>15)+!!(lo&32767);
    if (!groups || groups>(n-12)/(2*PLANE)) return 0;
    unsigned shift=rate==2822400 ? 5 : 6;
    sw.frames=(hi<<(32-shift))+(lo>>shift);
    if (!sw.frames) return 0;
    sw.data=sizeof h;
    // Keep the pre-roll in chronological 01010101 order in either packing.
    sw.dsf_silence=order==1 ? 0xaa : 0x55;
    sw.stride=1u<<(shift-3);
    sw.group=PLANE/sw.stride;
    stream->rate=88200;
    stream->bits=32;
    build_table(order==8);
    return 1;
}

static int dff_header(void)
{
    uint8_t h[16];
    if (!read_exact(h,16) || le32(h)!=FOUR('F','R','M','8') ||
        be32(h+4) || le32(h+12)!=FOUR('D','S','D',' ')) return 0;
    unsigned size=be32(h+8), end=size+12, rate=0, channels=0, comp=0;
    if (size<4 || size>stream->size-12) return 0;
    for (unsigned i=0;i<64 && end-stream->position>=12;i++) {
        if (!read_exact(h,12)) return 0;
        unsigned tag=le32(h), n=be32(h+8), start=stream->position;
        if (be32(h+4) || n>end-start) return 0;
        if (tag==FOUR('P','R','O','P')) {
            if (n<4 || !read_exact(h,4) || le32(h)!=FOUR('S','N','D',' ')) return 0;
            for (unsigned j=0, pend=start+n;j<64 && pend-stream->position>=12;j++) {
                if (!read_exact(h,12)) return 0;
                unsigned stag=le32(h), sn=be32(h+8), sstart=stream->position;
                if (be32(h+4) || sn>pend-sstart) return 0;
                if (stag==FOUR('F','S',' ',' ') && sn==4 && read_exact(h,4)) rate=be32(h);
                else if (stag==FOUR('C','H','N','L') && sn>=2 && read_exact(h,2)) channels=be16(h);
                else if (stag==FOUR('C','M','P','R') && sn>=4 && read_exact(h,4)) comp=le32(h);
                if (!skip_chunk(sstart,sn,pend)) return 0;
            }
        } else if (tag==FOUR('D','S','D',' ')) {
            if ((rate!=2822400 && rate!=5644800) || channels!=2 ||
                comp!=FOUR('D','S','D',' ')) return 0;
            sw.data=start;
            sw.stride=rate==2822400 ? 4 : 8;
            sw.group=PLANE/sw.stride;
            sw.frames=(n/2)/sw.stride;
            if (!sw.frames) return 0;
            stream->rate=88200;
            stream->bits=32;
            build_table(1);
            return 1;
        }
        if (!skip_chunk(start,n,end)) return 0;
    }
    return 0;
}

static unsigned next_bank(unsigned bank) { return (bank+1)%DSD_BANKS; }
static unsigned previous_bank(unsigned bank) { return (bank+DSD_BANKS-1)%DSD_BANKS; }

// Each DSF plane takes one turn. Plan against the group NEXT will filter,
// including the first slice after a bank switch. The retiring bank must
// remain readable until BB has carried its history and partial sector.
static void plan_dsd_read(void)
{
    stream->ahead.bytes=0;
    unsigned remaining=sw.group-sw.offset;
    unsigned active=sw.bank;
    if (!remaining) {
        remaining=sw.group;
        active=next_bank(active);
    }
    if (remaining>2*SLICE || sw.frames-sw.at<=remaining) return;
    DsdBank *next=&work_area->bank[next_bank(active)];
    unsigned frames=sw.frames-sw.at-remaining;
    if (stream->format==STREAM_DFF) {
        if (remaining>SLICE) return;
        // Keep DFF's contiguous sector burst and carried final prefix.
        unsigned lead=(-sw.data)&511;
        unsigned left=frames*2*sw.stride;
        if (left>lead) {
            uint8_t *dst=next->dff+(sw.data&3)+2*HISTORY+lead;
            unsigned bytes=left-lead;
            stream->ahead=(StreamRead){(uintptr_t)dst,bytes>2*PLANE ? 2*PLANE : bytes};
        }
    } else {
        unsigned ch=remaining<=SLICE;
        uint8_t *dst=next->plane[ch]+HISTORY+LEAD;
        unsigned bytes=ch && frames<=sw.group ? PLANE-LEAD : PLANE;
        stream->ahead=(StreamRead){(uintptr_t)dst,bytes};
    }
}

static int load_planes(void)
{
    DsdBank *bank=&work_area->bank[sw.bank];
    DsdBank *prev_bank=&work_area->bank[previous_bank(sw.bank)];
    unsigned block=sw.at/sw.group;
    unsigned start=sw.data+block*(2*PLANE);
    sw.offset=sw.at%sw.group;
    for (unsigned ch=0;ch<2;ch++) {
        uint8_t *base=bank->plane[ch];
        if (!block) memset(base,sw.dsf_silence,HISTORY);
        else if (sw.prime) {
            unsigned prev=start-2*PLANE+(ch+1)*PLANE-HISTORY;
            if (!file_seek(prev) || !read_exact(base,HISTORY)) return 0;
        } else memcpy(base,prev_bank->plane[ch]+PLANE,HISTORY);
    }
    // DSF starts 92 bytes into a sector. Carry the remaining 420 bytes
    // of each boundary sector into the next plane. FatFs can now deliver
    // full aligned 4 KiB reads directly to the decoder between boundaries.
    if (sw.prime && stream->position!=start && !file_seek(start)) return 0;
    for (unsigned ch=0;ch<2;ch++) {
        uint8_t *dst=bank->plane[ch]+HISTORY;
        if (!ch && sw.prime) {
            if (!read_exact(dst,LEAD)) return 0;
        } else {
            memcpy(dst,(ch ? bank : prev_bank)->plane[1-ch]+HISTORY+PLANE,LEAD);
        }
        // Do not consume a tag or ask for another plane after the last group.
        unsigned last=ch && sw.frames-sw.at<=sw.group-sw.offset;
        if (sw.prime && !read_exact(dst+LEAD,last ? PLANE-LEAD : PLANE)) return 0;
    }
    // A seek into the last slice skipped the turn for the next left
    // plane. Read it here so NEXT can still fetch just the right plane.
    unsigned remaining=sw.group-sw.offset;
    if (sw.prime && remaining<=SLICE && sw.frames-sw.at>remaining) {
        DsdBank *next=&work_area->bank[next_bank(sw.bank)];
        return read_exact(next->plane[0]+HISTORY+LEAD,PLANE);
    }
    return 1;
}

// Keep DFF stereo pairs interleaved. Match the payload's word offset so
// the first whole sector lands on an aligned address even after a seek.
static uint8_t *dff_window(unsigned bank)
{
    return work_area->bank[bank].dff+(sw.data&3);
}

static __attribute__((noinline)) int load_dff_block(void)
{
    unsigned block=sw.at/sw.group;
    sw.offset=sw.at%sw.group;
    unsigned start=sw.data+block*(2*PLANE);
    unsigned left=(sw.frames-block*sw.group)*2*sw.stride;
    unsigned lead=(-start)&511;
    if (lead>left) lead=left;
    uint8_t *buf=dff_window(sw.bank);
    if (sw.prime) {
        unsigned history=block ? 2*HISTORY : 0;
        if (!block) memset(buf,0x55,2*HISTORY);
        if (stream->position!=start-history && !file_seek(start-history)) return 0;
        if (history+lead && !read_exact(buf+2*HISTORY-history,history+lead)) return 0;
    } else {
        // The previous read included the next partial sector. Preserve
        // the FIR history immediately preceding it, including at EOF.
        memcpy(buf,dff_window(previous_bank(sw.bank))+2*PLANE,2*HISTORY+lead);
        return 1;
    }
    left-=lead;
    if (left>2*PLANE) left=2*PLANE;
    return !left || read_exact(buf+2*HISTORY+lead,left);
}

// Undo sign extension of the low lane before extracting the high lane.
static inline unsigned upper_lane(unsigned pair)
{
    return (int32_t)(pair+32768)>>16;
}

static __attribute__((always_inline)) inline void filter_dsd(uint32_t *dst,unsigned count,unsigned step,unsigned spacing)
{
    for (unsigned ch=0;ch<2;ch++) {
        const uint8_t *base=spacing==2 ? dff_window(sw.bank)+ch : work_area->bank[sw.bank].plane[ch];
        const uint8_t *src=base+(HISTORY+sw.offset*step-5*step)*spacing;
        unsigned a=0,b=0,c=0;
        // Rebuild five frames of history at each slice, including after seek.
        for (unsigned i=0;i<count+5;i++,src+=step*spacing) {
            #pragma clang loop unroll(full)
            for (unsigned j=0;j<step;j++) {
                const uint32_t *t=work_area->table[j][src[j*spacing]];
                a+=t[0];
                b+=t[1];
                c+=t[2];
                // Keep the three running sums in registers across the unroll.
                __asm__("" : "+r"(a), "+r"(b), "+r"(c));
            }
            // DC gain 26624 * 40330, about 6 dB below full scale.
            if (i>=5) dst[2*(i-5)+ch]=(int16_t)a*40330;
            a=upper_lane(a)+(b<<16);
            b=upper_lane(b)+(c<<16);
            c=upper_lane(c);
        }
    }
}

static __attribute__((noinline)) void decimate(uint32_t *dst,unsigned count)
{
    if (stream->format==STREAM_DFF) {
        if (sw.stride==4) filter_dsd(dst,count,4,2);
        else filter_dsd(dst,count,8,2);
    } else if (sw.stride==4) filter_dsd(dst,count,4,1);
    else filter_dsd(dst,count,8,1);
}
