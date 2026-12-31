/* Native USB device, loaded over the stopped decoder. Single foreground
   owner, polled storage DMA, no host-provided pointer or write-back cache. */
#include "usb.h"
typedef unsigned char u8;
typedef unsigned int u32;
#define R(offset) (*(volatile u32 *)(0x60080000u+(offset)))
#define IN(ep) (0x900+32*(ep))
#define OUT(ep) (0xb00+32*(ep))
enum { ENABLE=1u<<31, CNAK=1u<<26, NAK=1u<<27, ACTIVE=1u<<15,
       STALL=1u<<21, DATA0=1u<<28, BULK=2u<<18, ONE=1u<<19,
       RESET=1u<<12, ENUM=1u<<13, RX=1u<<4, XFRC=1, SETUP=8 };
enum { CBW, SEND, READ, WRITE, STATUS, FAILED, HALTED, FORMAT };
typedef struct {
    u32 samples, rx_us, feed_us, finish_us, total_us;
} WriteProfile;

typedef struct {
    const UsbServices *api;
    u32 milestones[(USB_STAGE_COUNT+31)/32], max_pending;
    u8 serial[12];
    u32 packet, configured, dedicated, armed, tx, ep0, setup_valid;
    u32 phase, tag, residue, lun, lba, left, offset, result, size;
    u32 eject, prevent, sense[2], sectors, blank, format, touched;
    u8 request[8], control[64], command[32], csw[16];
    _Alignas(4) u8 block[512], scratch[512], rx[512];
    u32 sd_started, grouped, index, large, loaded, opened;
    u32 mmc_hs, dma[2], out_bytes, restore_gate;
    u32 bank, pending, part, no_pipe, in_packets;
    u32 out_end, out_tick, out_progress, window_end, out_limit, in_limit;
    u32 hwcfg, retry, traced;
    u32 no_hint, rx_start, feed_end;
    u32 sd_trial, sd_stream_us, sd_buffer_us, sd_buffered;
    u32 queued, stream_tick, stream_begin, stream_control, stream_threshold;
    WriteProfile profile[2];
    u32 mmc_started, mmc_width, pin_a, pin_b, offline;
    _Alignas(32) u8 group[32*512];
} Device;
#define d (*(Device *)USB_DEVICE)
enum { USB_READ_BANK=0x03010000u, USB_DEVICE=0x03014000u };
_Static_assert(USB_READ_BANK+sizeof(d.group)<=USB_DEVICE,"USB bank overlaps state");
_Static_assert(USB_DEVICE+sizeof(Device)<=0x0301dc00u,"USB state outside staging");

static void mark_once(u32 stage)
{
    u32 *bits=&d.milestones[stage>>5], bit=1u<<(stage&31);
    if (!(*bits&bit)) {
        *bits|=bit;
        d.api->mark(stage);
    }
}

static void zero(void *ptr,u32 n)
{
    u8 *p=ptr;
    while (n--) *p++=0;
}
static void copy(u8 *p,const u8 *s,u32 n)
{
    while (n--) *p++=*s++;
}
static u32 le(const u8 *p) { return p[0]|p[1]<<8; }
static u32 le32(const u8 *p) { return le(p)|(le(p+2)<<16); }
static void put(u8 *p,u32 x)
{
    for (u32 i=0;i<4;i++,x>>=8) p[i]=x;
}
static void big(u8 *p,u32 x) { put(p,__builtin_bswap32(x)); }
static u32 min(u32 a,u32 b) { return a<b ? a : b; }

// FAT32 superfloppy, 32 KiB clusters. Do not initialize a nonblank boot
// sector. An empty medium is presented virtually until the first WRITE.
// Write both FATs and the root before publishing the primary boot sector.
enum { RESERVED=32, FAT=1024, ROOT=RESERVED+2*FAT, END=ROOT+64 };
static void initial_sector(u32 lba,u8 *p)
{
    zero(p,512);
    if (!lba || lba==6) {
        copy(p,(const u8 *)"\xeb\x58\x90" "MSDOS5.0",11);
        p[12]=2; p[13]=64; p[14]=RESERVED; p[16]=2; p[21]=0xf8;
        p[24]=63; p[26]=255;
        put(p+32,USB_SECTORS); put(p+36,FAT); put(p+44,2);
        p[48]=1; p[50]=6; p[64]=0x80; p[66]=0x29;
        put(p+67,0x90140004);
        copy(p+71,(const u8 *)"HM901R INT FAT32   ",19);
        p[90]=0xeb; p[91]=0xfe; p[510]=85; p[511]=170;
    } else if (lba==1 || lba==7) {
        put(p,0x41615252); put(p+484,0x61417272);
        put(p+488,~0u); put(p+492,3); put(p+508,0xaa550000);
    } else if (lba==RESERVED || lba==RESERVED+FAT) {
        put(p,0x0ffffff8); put(p+4,0xffffffff); put(p+8,0x0fffffff);
    } else if (lba==ROOT) {
        copy(p,(const u8 *)"HM901R INT ",11);
        p[11]=8;
    }
}

static int vacant(const u8 *p)
{
    if (*p && *p!=255) return 0;
    for (u32 i=1;i<512;i++) if (p[i]!=p[0]) return 0;
    return 1;
}

// Resume an interrupted initial layout only when every sector that
// would be changed is blank or already matches that exact layout.
static int eligible(u32 lba)
{
    if (d.api->sector(1,lba,0,d.scratch)) return 0;
    if (vacant(d.scratch)) return 1;
    initial_sector(lba,d.block);
    for (u32 i=0;i<512;i++) if (d.scratch[i]!=d.block[i]) return 0;
    return 1;
}

static u32 capacity(u32 lun)
{
    if (d.eject&(1u<<lun)) return 0;
    if (lun) return d.offline ? 0 : USB_SECTORS;
    if (!d.api->card()) d.sectors=0;
    return d.sectors;
}

// OUT always targets the USB-owned bank, even during a storage write.
static u8 *bank_ptr(u32 bank)
{
    if (d.phase==WRITE && !d.lun) return d.api->write_bank[bank];
    return bank ? (u8 *)USB_READ_BANK : d.group;
}

typedef u32 Word __attribute__((may_alias));
static void take_packet(void)
{
    Word *dst=__builtin_assume_aligned(bank_ptr(d.bank)+d.offset,4);
    for (u32 i=0;i<d.packet/4;i+=16) {
        #pragma clang loop unroll(full)
        for (u32 j=0;j<16;j++) dst[i+j]=R(0x1000);
    }
    if (d.retry==1) {
        d.retry=2;
        mark_once(USB_OUT_RESUMED);
    }
    d.offset+=d.packet;
    if (d.offset==d.window_end) d.armed=2;
}

// GRXSTSP is destructive. Decode the popped status once, including
// during storage waits. GRXSTSR and GRXSTSP need not be bit-identical.
static void drain(void);
static int stop_out(void);
static void pipe_rx(void);

// On a dedicated high-speed FIFO, program one transfer per verified
// group. DTXFSTS gates each refill. Only the last packet needs XFRC.
static void begin_in(u32 n)
{
    if (d.in_packets) return;
    u32 count=d.dedicated && d.phase==READ && d.grouped && n==512 ? min(d.grouped,d.in_limit) : 1;
    d.in_packets=count;
    R(IN(1)+16)=(count<<19)|(count*n);
    R(IN(1))|=CNAK|ENABLE;
}

#include "usb_media.inc"

static int wait_clear(u32 mask)
{
    for (u32 i=0;i<100000;i++) if (!(R(0x10)&mask)) return 1;
    return 0;
}
static int flush(void)
{
    R(0x10)=0x420;
    if (!wait_clear(32)) return 0;
    R(0x10)=16;
    return wait_clear(16);
}

// Hardware counter widths are independent of FIFO capacity. A 16 KiB
// bank or 32 packets can truncate to zero on a narrower DWC2 instance.
static void endpoint_limits(void)
{
    u32 bytes=(1u<<(11+(d.hwcfg&15)))-1;
    u32 packets=(1u<<(4+((d.hwcfg>>4)&7)))-1;
    d.in_limit=min(packets,bytes/d.packet);
    d.out_limit=min(8,d.in_limit);
}

static void arm_window(void)
{
    u32 packets=min(d.out_limit,(d.out_bytes-d.offset)/d.packet);
    for (;;) {
        u32 bytes=packets*d.packet, size=(packets<<19)|bytes;
        R(OUT(1)+16)=size;
        if ((R(OUT(1)+16)&0x1fffffff)==size) {
            d.window_end=d.offset+bytes;
            break;
        }
        // Never start a transfer whose counter was truncated. A single
        // packet fits even the minimum supported hardware configuration.
        if (packets==1) {
            d.armed=0;
            cancel_stream();
            d.phase=HALTED;
            R(OUT(1))=ACTIVE|BULK|NAK|STALL|d.packet;
            return;
        }
        mark_once(USB_OUT_SINGLE);
        packets=d.out_limit=1;
    }
    d.armed=1;
    d.out_end=0;
    R(OUT(1))=ACTIVE|BULK|d.packet|ENABLE|CNAK;
}

static void arm(u32 ep,u32 sectors)
{
    if (ep) {
        d.out_end=d.out_tick=d.out_progress=d.retry=0;
        d.window_end=0;
        d.out_bytes=sectors*512;
        if (sectors) { arm_window(); return; }
        d.armed=1;
    }
    R(OUT(ep)+16)=ONE|(ep ? d.packet : (3u<<29)|64);
    R(OUT(ep))|=ENABLE|CNAK;
}

// A hardware transfer can end in the middle of a storage bank. Only
// release the bank after its last window, including during DMA overlap.
static void window_done(u32 status)
{
    if (status&XFRC) d.out_end=1;
    if (d.armed!=2 || (R(OUT(1))&ENABLE)) return;
    if (!d.out_end && (R(OUT(1)+16)&0x7ffff)) return;
    if (d.phase==WRITE && d.offset<d.out_bytes) arm_window();
    else d.armed=0;
}

static void pipe_rx(void)
{
    if (d.phase!=WRITE || !d.armed || d.setup_valid) return;
    u32 flags=R(0x14);
    if (flags&(RESET|ENUM)) return;
    if (flags&RX) { drain(); return; }
    if (d.armed==2 && d.offset<d.out_bytes) {
        u32 status=R(OUT(1)+8);
        if (status&XFRC) R(OUT(1)+8)=XFRC;
        window_done(status);
    }
}

// Control packets stay independent. FIFO 1 is the EP1 push address
// even on cores that share the non-periodic TX FIFO with EP0.
static int push(u32 ep,const u8 *p,u32 n)
{
    u32 words=(n+3)/4;
    if (words>(R(ep && d.dedicated ? IN(1)+24 : 0x2c)&65535)) return 0;
    if (ep) begin_in(n);
    else {
        R(IN(0)+16)=ONE|n;
        R(IN(0))|=CNAK|ENABLE;
    }
    // Aligned block payloads already have the FIFO's byte order.
    if (ep && (n==512 || n==64)) {
        const Word *src=__builtin_assume_aligned(p,4);
        // Avoid a branch per word on a large Windows volume scan.
        for (u32 i=0;i<words;i+=16) {
            #pragma clang loop unroll(full)
            for (u32 j=0;j<16;j++) R(0x2000)=src[i+j];
        }
        return 1;
    }
    for (u32 i=0;i<n;i+=4) {
        u32 value=0;
        for (u32 j=0;j<4 && i+j<n;j++) value|=(u32)p[i+j]<<(8*j);
        R(0x1000+ep*0x1000)=value;
    }
    return 1;
}

static void transport_reset(void)
{
    cancel_stream();
    d.out_bytes=d.window_end=d.out_end=d.retry=0;
    d.phase=CBW; d.in_packets=d.tx=d.armed=d.offset=d.left=d.size=0;
    R(IN(1))=ACTIVE|NAK|BULK|DATA0|d.packet|(d.dedicated ? 1u<<22 : 0);
    R(OUT(1))=ACTIVE|NAK|BULK|DATA0|d.packet;
    R(IN(1)+8)=R(OUT(1)+8)=~0u;
}

static void halt(void)
{
    cancel_stream();
    d.phase=HALTED;
    R(IN(1))|=STALL;
    R(OUT(1))|=STALL;
}

static const u8 device[]={18,1,0,2,0,0,0,64,0x1b,7,3,0x32,5,2,1,2,3,1};
static const u8 config[]={9,2,32,0,1,1,0,0x80,200,9,4,0,0,2,8,6,0x50,0,
                          7,5,129,2,0,2,0,7,5,1,2,0,2,0};
static int descriptor(u32 value)
{
    u8 *p=d.control;
    switch (value>>8) {
    case 1: copy(p,device,18); if (!*d.api->cid) p[16]=0; return 18;
    case 6: copy(p,device,10); p[0]=10; p[1]=6; p[8]=1; p[9]=0; return 10;
    case 2: case 7:
        copy(p,config,32);
        p[1]=value>>8;
        if ((d.packet==64) != (p[1]==7)) {
            p[22]=p[29]=64; p[23]=p[30]=0;
        }
        return 32;
    case 3:
        p[1]=3;
        if (!(value&255)) { p[0]=4; p[2]=9; p[3]=4; return 4; }
        if ((value&255)==3 && *d.api->cid) {
            for (u32 j=0;j<12;j++) p[2+2*j]=d.serial[j];
            p[0]=26;
            return 26;
        }
        if ((value&255)>2) return -1;
        const char *s=(value&255)==1 ? "HiFiMAN" : "HM901R Storage";
        p[0]=2;
        while (*s) { p[p[0]]= *s++; p[0]+=2; }
        return p[0];
    }
    return -1;
}

static void setup(void)
{
    const u8 *s=d.request;
    u32 value=le(s+2), index=le(s+4), count=le(s+6);
    int n=0;
    // A SETUP supersedes the previous control transfer, including a
    // stalled string request. Never carry its STALL into GET_MAX_LUN.
    R(IN(0))=ACTIVE;
    R(OUT(0))=ACTIVE;
    d.max_pending=0;
    zero(d.control,64);
    switch (le(s)) {
    case 0x0680: n=descriptor(value); break;
    case 0x0500:
        if (value>127) goto bad;
        R(0x800)=(R(0x800)&~0x7f0u)|(value<<4);
        break;
    case 0x0900:
        if (value>1) goto bad;
        if (value) mark_once(USB_CONFIG);
        d.configured=value;
        transport_reset();
        R(0x81c)=value ? 0x30003 : 0x10001;
        break;
    case 0x0880: d.control[0]=d.configured; n=1; break;
    case 0x0a81: n=1; break;
    case 0x0b01: if (value || index) goto bad; break;
    case 0x0080: case 0x0081: case 0x0082:
        if (s[0]==0x82) {
            if (index&~0x81u) goto bad;
            d.control[0]=!!(R((index&128) ? IN(index&1) : OUT(index&1))&STALL);
        }
        n=2; break;
    case 0x0102: case 0x0302: {
        if (value || (index!=1 && index!=129)) goto bad;
        u32 reg=index==1 ? OUT(1) : IN(1);
        if (s[1]==3) R(reg)|=STALL;
        else R(reg)=(R(reg)&~STALL)|DATA0;
        break;
    }
    case 0xfea1:
        mark_once(USB_MAX_REQUEST);
        if (value || index || !count) { d.api->mark(USB_REJECT); goto bad; }
        // Return exactly one byte, even with a larger host buffer.
        d.max_pending=1;
        d.control[0]=1; n=1; break;
    case 0xff21:
        if (value || index || count) goto bad;
        if (!flush()) goto bad;
        transport_reset(); break;
    default: goto bad;
    }
    if (n<0 || (!(s[0]&128) && count)) goto bad;
    d.ep0=min(n,count)+1;
    return;
bad:
    d.ep0=0;
    R(IN(0))|=STALL;
    R(OUT(0))|=STALL;
    arm(0,0);
}

static void fail(u32 sense)
{
    d.sense[d.lun]=sense;
    d.result=1;
    d.phase=STATUS;
    if (d.residue) {
        if (d.command[12]&128) d.phase=FAILED; // terminate IN with a short packet
        else R(OUT(1))|=STALL;
    }
}

static void reply(u32 n)
{
    if (d.residue && !(d.command[12]&128)) { halt(); return; }
    d.size=min(n,d.residue);
    d.phase=d.residue ? SEND : STATUS;
}

// SPC device identification. The USB serial identifies the physical
// reader. VPD identifiers must differ between the two logical units.
static void inquiry(const u8 *c,u8 *p,u32 lun)
{
    u32 allocation=((u32)c[3]<<8)|c[4];
    if (c[1]&1) {
        p[1]=c[2];
        if (!c[2]) {
            p[3]=3; p[4]=0; p[5]=0x80; p[6]=0x83;
        } else if (c[2]==0x80 || c[2]==0x83) {
            u32 at=4;
            if (c[2]==0x83) {
                p[4]=2; p[5]=1; p[7]=21;
                copy(p+8,(const u8 *)"HiFiMAN ",8);
                at=16;
            }
            copy(p+at,d.serial,12);
            p[at+12]='0'+lun;
            p[3]=at+13-4;
        } else { fail(0x052400); return; }
        reply(min(allocation,4+p[3]));
        return;
    }
    p[1]=128; p[2]=5; p[3]=2; p[4]=31;
    copy(p+8,(const u8 *)"HiFiMAN ",8);
    copy(p+16,(const u8 *)(lun ? "HM901R INTERNAL " : "HM901R SD       "),16);
    copy(p+32,(const u8 *)"0004",4);
    reply(min(allocation,36));
}

static void scsi(void)
{
    u8 *c=d.command+15,*p=d.block;
    u32 lun=d.lun, bit=1u<<lun, cap=capacity(lun);
    u32 op=c[0], n=(u32)c[7]*256+c[8];
    mark_once(USB_LUN0+lun);
    u32 length=d.command[14];
    d.result=d.offset=d.grouped=d.index=d.large=d.loaded=0;
    d.pending=d.bank=d.part=d.out_bytes=0;
    d.rx_start=0;
    d.phase=STATUS;
    if (length<(op<32 ? 6 : op<0x80 ? 10 : op<0xa0 ? 16 : 12)) {
        fail(0x052400); return;
    }
    if (op!=0x28 && op!=0x2a && op!=0x88 && op!=0x8a) zero(p,512);
    switch (op) {
    case 0x12: inquiry(c,p,lun); return;
    case 3: // REQUEST SENSE
        p[0]=0x70; p[2]=d.sense[lun]>>16; p[7]=10;
        p[12]=d.sense[lun]>>8; p[13]=d.sense[lun];
        d.sense[lun]=0; reply(min(c[4],18)); return;
    case 0xa0: // REPORT LUNS
        p[3]=16; p[17]=1; reply(min(24,__builtin_bswap32(le32(c+6)))); return;
    case 0x1b: // START STOP UNIT
        if (d.residue) { halt(); return; }
        if (c[4]&1) d.eject&=~bit;
        else if (c[4]&2) {
            if (d.prevent&bit) { fail(0x055302); return; }
            d.eject|=bit;
        }
        return;
    case 0x1e:
        if (d.residue) { halt(); return; }
        d.prevent=(d.prevent&~bit)|((c[4]&1) ? bit : 0); return;
    }
    if (!cap) { fail(0x023a00); return; }
    switch (op) {
    case 0: case 0x35: // Writes are synchronous, including readback.
        if (d.residue) halt();
        return;
    case 0x1a: case 0x5a: {
        u32 sz=op==0x1a ? 4 : 8;
        if ((c[2]&63)==8 || (c[2]&63)==63) {
            p[sz]=8; p[sz+1]=18; sz+=20;
        }
        p[op==0x1a ? 0 : 1]=sz-1;
        reply(min(sz,op==0x1a ? c[4] : n)); return;
    }
    case 0x23:
        p[3]=8; big(p+4,cap); p[8]=2; p[10]=2;
        reply(min(12,n)); return;
    case 0x25:
        big(p,cap-1); big(p+4,512); reply(8); return;
    case 0x9e: // SERVICE ACTION IN(16), READ CAPACITY(16)
        if ((c[1]&31)!=16) { fail(0x052400); return; }
        big(p+4,cap-1); big(p+8,512);
        reply(min(32,__builtin_bswap32(le32(c+10)))); return;
    case 0x88: case 0x8a:
        // A 64-bit LBA must fit before conversion to the native sector API.
        n=__builtin_bswap32(le32(c+10));
        if (le32(c+2) || n>0x7fffff) { fail(0x052100); return; }
        d.lba=__builtin_bswap32(le32(c+6));
        op-=0x60;
        goto blocks;
    case 0x28: case 0x2a: case 0x2f:
        d.lba=__builtin_bswap32(le32(c+2));
blocks:
        if (n && (d.lba>=cap || n>cap-d.lba)) { fail(0x052100); return; }
        if (op==0x2f) {
            if ((c[1]&2) || d.residue) fail(0x052400);
            return;
        }
        if (d.residue!=n*512 || (n && (d.command[12]==128)!=(op==0x28))) {
            halt(); return;
        }
        if (!n) return;
        d.left=n;
        // Profile ordinary 64 KiB writes independently of bank size.
        // Exclude first-use formatting and the split across the eMMC gap.
        if (op==0x2a && n==USB_WRITE_SECTORS && (!lun ||
                (!d.blank && d.packet==512 && d.dma[1]==DMA_OK &&
                 d.mmc_hs && d.mmc_width==2 && mmc_contiguous(d.lba,n))))
            d.rx_start=d.api->ticks();
        if (op==0x28) {
            d.phase=READ;
            if (n>=64) {
                mark_once(USB_LONG_SD+lun);
                d.large=1;
            }
        }
        else if (lun && d.blank) {
            d.api->mark(USB_FORMAT_BEGIN);
            d.format=2*END;
            d.phase=FORMAT;
        } else d.phase=WRITE;
        return;
    default: fail(0x052000);
    }
}

static void receive(u32 bytes)
{
    if (d.phase==CBW) {
        u8 *c=d.command;
        if (bytes!=31) { halt(); return; }
        copy(c,d.rx,31);
        if (le32(c)!=0x43425355 || c[13]>1 || (c[12]&127) || !c[14] || c[14]>16) {
            halt(); return;
        }
        d.tag=le32(c+4); d.residue=le32(c+8); d.lun=c[13];
        scsi();
    } else halt();
}

// Both units retain dispatch-to-completion timings. Only SD runs trials.
// On eMMC the feed interval includes the first three group completions.
static void sample_write(u32 begin,int streamed)
{
    WriteProfile *p=&d.profile[d.lun];
    u32 bias=d.lun ? USB_MMC_RX_US-USB_SD_RX_US : 0;
    u32 end=d.api->ticks(), us=(end-d.rx_start)/24;
    if (!d.lun && !d.sd_buffered && d.sd_trial<64 && !d.retry && us<100000 &&
        sd_stream_ready() && streamed==want_sd_stream()) {
        if (streamed) d.sd_stream_us+=us;
        else d.sd_buffer_us+=us;
        if (++d.sd_trial==64) {
            d.sd_buffered=d.sd_stream_us>=d.sd_buffer_us;
            d.api->trace(USB_SD_STREAM_US,d.sd_stream_us/32);
            d.api->trace(USB_SD_BUFFER_US,(d.sd_buffered<<31)|(d.sd_buffer_us/32));
        }
    }
    if (p->samples>=256) return;
    p->total_us+=us;
    p->rx_us+=(begin-d.rx_start)/24;
    p->feed_us+=(d.feed_end-begin)/24;
    p->finish_us+=(end-d.feed_end)/24;
    u32 n=++p->samples;
    if (n==1 || n==16 || n==256) {
        d.api->trace(USB_SD_RX_US+bias,p->rx_us/n);
        d.api->trace(USB_SD_FEED_US+bias,p->feed_us/n);
        d.api->trace(USB_SD_FINISH_US+bias,p->finish_us/n);
        d.api->trace(USB_SD_SAMPLES+bias,n);
        if (d.lun) d.api->trace(USB_MMC_BUFFER_US,(1u<<31)|(p->total_us/n));
    }
}

static void write_failed(int all_received)
{
    mark_once(USB_WR_ERROR);
    if (d.phase==HALTED) return;
    if (d.armed) stop_out();
    d.armed=0;
    if (all_received) {
        d.sense[d.lun]=0x030c02;
        d.result=1;
        d.phase=STATUS;
    } else fail(0x030c02);
    d.offset=0;
}

// XFRC has released the current bank. Accept at most the next group of
// this command while storage owns the full bank. Commit LBAs only on success.
static void commit_group(int streamed)
{
    u32 n=chunk(), next=chunk_at(d.lba+n,d.left-n);
    u8 *src=bank_ptr(d.bank);
    if (!streamed && d.rx_start && d.left==USB_WRITE_SECTORS)
        d.stream_begin=d.api->ticks();
    d.bank=!d.bank;
    d.offset=0;
    mark_once(USB_SD_WRITE+d.lun);
    if (next) arm(1,next);
    if (d.phase==HALTED) return;
    if (!streamed) {
        d.feed_end=0;
        if (!transfer_group(1,n,src)) {
            write_failed(d.residue==n*512+d.offset);
            return;
        }
    }
    d.touched|=1u<<d.lun;
    if (!next && d.rx_start && d.feed_end)
        sample_write(d.stream_begin,streamed);
    mark_once(USB_SD_WRITTEN+d.lun);
    if (d.phase==HALTED) return;
    d.residue-=n*512;
    d.lba+=n;
    d.left-=n;
    if (!d.left) d.phase=STATUS;
}

static void bulk(void)
{
    if (!d.configured || d.phase==HALTED) return;
    int stream=BUFFERED;
    if (d.phase==WRITE && !d.lun && d.rx_start) {
        stream=poll_sd_stream();
        if (stream==STREAM_WAIT) return;
        if (stream==STREAM_ERROR) {
            write_failed(d.offset==d.residue);
            return;
        }
    }
    if (d.armed) return;
    if (d.phase==WRITE && d.offset) {
        if (d.offset!=chunk()*512) { halt(); return; }
        commit_group(stream==STREAM_OK);
        if (d.armed || d.phase==HALTED) return;
    }
    // Once pushed, the FIFO owns the complete packet. Fill the next
    // block while the host collects it, but wait for XFRC before reuse
    // of EP1. Never cross a SCSI command boundary.
    if (d.phase==READ && !d.offset && !d.loaded) {
        if (!d.grouped) {
            if (d.pending) {
                d.bank=!d.bank;
                d.grouped=d.pending;
                d.pending=d.index=0;
            } else if (d.lun && d.blank) {
                if (d.lba<END) initial_sector(d.lba,d.block);
                else if (d.api->sector(1,d.lba,0,d.block)) { fail(0x031100); return; }
            } else {
                d.bank=0;
                u32 n=chunk();
                if (!transfer_group(0,n,d.group)) { fail(0x031100); return; }
                d.grouped=n;
                d.index=0;
            }
        }
        mark_once(USB_READ0+d.lun);
        if (d.large && !d.pending && d.grouped) {
            prefetch();
            if (!d.grouped) return;
        }
        d.loaded=1;
        d.size=512;
    }
    if (d.tx) return;
    if (d.phase==FORMAT) {
        // Publish sector zero last. A reset before that leaves a blank
        // primary sector and the next attempt restarts initialization.
        if (d.format>END) {
            if (!eligible(--d.format-END)) fail(0x030c02);
            return;
        }
        initial_sector(--d.format,d.scratch);
        if (d.api->sector(1,d.format,1,d.scratch)) { fail(0x030c02); return; }
        if (!d.format) { d.api->mark(USB_FORMAT_END); d.blank=0; d.phase=WRITE; }
        return;
    }
    if (d.phase==CBW || d.phase==WRITE) {
        if (!(R(OUT(1))&STALL)) arm(1,d.phase==WRITE ? chunk() : 0);
        return;
    }
    if (R(IN(1))&STALL) return;
    if (d.phase==STATUS) {
        put(d.csw,0x53425355); put(d.csw+4,d.tag);
        put(d.csw+8,d.residue); d.csw[12]=d.result;
        if (push(1,d.csw,13)) { d.tx=(--d.in_packets==0); d.phase=CBW; }
        return;
    }
    u32 n=d.phase==FAILED ? 0 : min(d.packet,d.size-d.offset);
    u8 *payload=d.grouped ? bank_ptr(d.bank)+d.index*512 : d.block;
    if (!push(1,payload+d.offset,n)) return;
    d.tx=(--d.in_packets==0); d.offset+=n; d.residue-=n;
    if (d.phase==FAILED) d.phase=STATUS;
    else if (d.offset==d.size) {
        d.offset=0;
        if (d.phase==READ) {
            d.loaded=0;
            if (d.grouped) { --d.grouped; ++d.index; }
            ++d.lba;
            if (--d.left) return;
            if (d.large) {
                mark_once(USB_DONE_SD+d.lun);
                if (d.opened) {
                    d.api->mark(USB_LAST_SD+d.lun);
                    if (!d.lun && !(d.milestones[0]&(1u<<USB_LONG_MMC)))
                        d.api->mark(USB_SD_BEFORE_MMC);
                }
            }
        }
        d.phase=(n==d.packet && d.residue) ? FAILED : STATUS;
    }
}

static int start(void)
{
    R(0x804)=2;
    u32 t=d.api->ticks();
    while (!(R(0x10)&0x80000000u)) if (d.api->ticks()-t>240000) return 0;
    R(0x10)=1;
    if (!wait_clear(1)) return 0;
    R(0xe00)=15;
    t=d.api->ticks();
    while (d.api->ticks()-t<240) {}
    R(0xe00)=0;
    R(8)=0x80; // slave mode, NVIC line remains disabled
    R(0x800)&=~0x7f3u;
    d.dedicated=(R(0x50)>>25)&1;
    d.hwcfg=R(0x4c);
    d.api->trace(USB_OUT_CAPS,d.hwcfg);
    // Use spare dynamic FIFO RAM for bulk traffic in both directions.
    // Keep 128 words for control and at least 256 for receive.
    // Fixed layouts retain the silicon defaults used by Stock.
    if ((R(0x48)&(1u<<19)) && (R(0x4c)>>16)>=512) {
        u32 total=min(2048,R(0x4c)>>16)&~255u, rx=total/2;
        R(0x24)=rx;
        R(0x28)=rx|((d.dedicated ? 128u : rx)<<16);
        if (d.dedicated) R(0x104)=(rx+128)|((rx-128)<<16);
    }
    if (!flush()) return 0;
    R(0x810)=0x2f; R(0x814)=15;
    R(0x81c)=0x10001;
    R(0x14)=R(4)=~0u;
    R(0x18)=0xc00c3c10;
    t=d.api->ticks();
    while (d.api->ticks()-t<240000) {}
    R(0x804)=0;
    return 1;
}

static void drain(void)
{
    u32 s=R(0x20), ep=s&15, n=(s>>4)&2047, kind=(s>>17)&15;
    if (kind==3 && ep==1 && !n && d.armed) {
        d.out_end=1;
        return;
    }
    if (kind==2 && ep==1 && d.armed==1 && d.phase==WRITE &&
        n==d.packet && d.offset+n<=d.window_end && d.window_end<=d.out_bytes) {
        take_packet();
        return;
    }
    for (u32 i=0;i<n;i+=4) {
        u32 v=R(0x1000);
        if (i<512) put(d.rx+i,v);
    }
    if (kind==6 && !ep && n==8) {
        copy(d.request,d.rx,8);
        d.setup_valid=1;
    } else if (kind==2 && ep==1 && d.armed) {
        if (d.phase==WRITE || n>d.packet || d.armed!=1) { halt(); return; }
        // Save before a following control packet reuses the FIFO buffer.
        receive(n);
        d.armed=2;
    }
}

// Freeze OUT before touching an enabled endpoint. In slave mode the
// global NAK itself has an RX status. Drain already accepted packets,
// then disable only EP1. Preserve the data toggle and the bank offset.
static int stop_out(void)
{
    enum { GLOBAL_NAK=128, SET_GLOBAL=512, CLEAR_GLOBAL=1024, DISABLE=1u<<30 };
    if (!(R(OUT(1))&ENABLE)) return 1;
    int ok=0;
    R(0x804)|=SET_GLOBAL;
    for (u32 wait=8192;wait;--wait) {
        u32 flags=R(0x14);
        if (flags&(RESET|ENUM)) break;
        if (flags&RX) { drain(); continue; }
        if (!(flags&GLOBAL_NAK)) continue;
        if (R(OUT(1))&ENABLE) {
            R(OUT(1))|=DISABLE|NAK;
            for (u32 j=8192;j && (R(OUT(1))&ENABLE);--j) {}
        }
        ok=!(R(OUT(1))&ENABLE);
        if (ok) R(OUT(1)+8)=2|XFRC;
        break;
    }
    R(0x804)=(R(0x804)&~SET_GLOBAL)|CLEAR_GLOBAL;
    return ok;
}

// DOEPINT and the RX queue need not report completion together. Give
// an idle endpoint one single-packet restart before failing this command.
static void finish_out(u32 status)
{
    if (!d.armed) return;
    window_done(status);
    if (!d.armed || d.phase!=WRITE) return;
    u32 now=d.api->ticks();
    if (!d.out_tick || d.out_progress!=d.offset) {
        d.out_tick=now;
        d.out_progress=d.offset;
        return;
    }
    u32 elapsed=now-d.out_tick;
    if (elapsed<6000000u) return;
    if (!d.retry) {
        d.retry=1;
        mark_once(USB_OUT_WAIT);
        if (!d.traced) {
            d.traced=1;
            d.api->trace(USB_OUT_SIZE,R(OUT(1)+16));
            d.api->trace(USB_OUT_CTL,R(OUT(1)));
            // Old sizes are multiples of 512. Use spare bit 17 and a
            // sector count for larger banks and keep a 17-bit offset.
            u32 detail=d.out_bytes>16384 ? (1u<<17)|((d.out_bytes>>9)<<18) :
                                          d.out_bytes<<16;
            d.api->trace(USB_OUT_PROGRESS,(d.lun<<31)|detail|d.offset);
        }
        if (stop_out() && d.phase==WRITE && !d.setup_valid && !(R(0x14)&(RESET|ENUM|RX))) {
            d.out_limit=1;
            mark_once(USB_OUT_SINGLE);
            if (d.offset<d.out_bytes) arm_window();
            else if (d.armed==2) d.armed=0;
        }
        return;
    }
    if (elapsed>=72000000u) {
        mark_once(USB_OUT_ABORT);
        cancel_stream();
        stop_out();
        if (d.phase!=WRITE || d.setup_valid || (R(0x14)&RESET)) return;
        d.armed=d.offset=0;
        fail(0x0b4700);
    }
}

static int service(void)
{
    u32 flags=R(0x14);
    if (flags&RESET) {
        cancel_stream();
        R(0x14)=RESET;
        d.max_pending=0;
        mark_once(USB_RESET);
        d.configured=d.ep0=d.setup_valid=d.tx=d.armed=0;
        d.phase=CBW;
        R(0x800)&=~0x7f0u;
        R(0x81c)=0x10001;
        if (!flush()) return 0;
        R(OUT(0))=R(IN(0))=ACTIVE|NAK;
        R(OUT(0)+8)=R(IN(0)+8)=~0u;
        arm(0,0);
        return 1;
    }
    if (flags&ENUM) {
        if (d.queued) halt();
        R(0x14)=ENUM;
        d.packet=(R(0x808)&6) ? 64 : 512;
        endpoint_limits();
        R(IN(0))=ACTIVE;
        R(0x804)|=1u<<8;
    }
    if (flags&RX) { drain(); return 1; }
    u32 i=R(IN(0)+8), o=R(OUT(0)+8);
    if ((i&XFRC) && d.max_pending==2) {
        mark_once(USB_MAX_SENT);
        d.max_pending=0;
    }
    if (i) R(IN(0)+8)=i;
    if (o) R(OUT(0)+8)=o;
    if ((o&SETUP) && d.setup_valid) {
        d.setup_valid=0;
        setup();
    } else if (o&XFRC) arm(0,0);
    if (d.ep0 && push(0,d.control,d.ep0-1)) {
        if (d.max_pending) d.max_pending=2;
        d.ep0=0;
        arm(0,0);
    }
    if (!d.configured) return 1;
    i=R(IN(1)+8); o=R(OUT(1)+8);
    if (i) R(IN(1)+8)=i;
    if (o) R(OUT(1)+8)=o;
    if (i&XFRC) d.tx=0;
    finish_out(o);
    bulk();
    return 1;
}

__attribute__((section(".entry"))) int usb_entry(unsigned op,const UsbServices *api)
{
    if (op==MSC_OPEN) {
        zero(&d,__builtin_offsetof(Device,group));
        d.api=api;
        d.opened=api->ticks()&~1u;
        if (!d.opened) d.opened=1;
        api->mark(USB_LOADED);
        copy(d.serial,(const u8 *)"9014",4);
        for (u32 i=0;i<8;i++) d.serial[11-i]="0123456789ABCDEF"[(*api->cid>>(4*i))&15];
        d.packet=64;
        d.sectors=api->card();
        if (api->sector(1,0,0,d.block)) return 0;
        d.blank=vacant(d.block) && eligible(6) && eligible(RESERVED) &&
                eligible(RESERVED+FAT) && eligible(ROOT);
        api->mark(USB_EMMC);
        if (!start()) return 0;
        api->mark(USB_ATTACH);
        return 1;
    }
    if (op==MSC_IDLE)
        return d.phase==CBW && !d.tx && !d.prevent && !(R(0x14)&RX);
    if (op==MSC_CLOSE) {
        cancel_stream();
        R(0x804)=2; R(0x18)=0;
        flush();
        stop_media();
        return d.touched;
    }
    u32 begin=api->ticks();
    if (d.opened && begin-d.opened>=90u*24000000u) d.opened=0;
    do {
        if (!service()) return 0;
        if (d.phase==CBW && !d.tx && (d.eject&2) && ((d.eject&1) || !d.sectors)) return 0;
        // Keep the bulk endpoints busy in both directions.
        // Return regularly for keys, power and watchdog even on host NAKs.
        // Avoid a foreground yield in the middle of a typical write stream.
        // Keep a finite budget even when the host pauses after the prefix.
    } while (api->ticks()-begin<(d.queued ? 288000u :
                (d.phase==READ || d.phase==WRITE) ? 144000u : 21000u));
    return 1;
}
