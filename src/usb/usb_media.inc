// Synchronous USB data path, resident only while the decoder is stopped.
// DW-MMC word offsets and masks match ../sys/recovery_mmc.h.
#define REG(a) (*(volatile u32 *)(a))
#include "../sys/watchdog.h"
typedef volatile u32 *Host;
#define SD ((Host)0x60020000u)
#define MMC ((Host)0x60030000u)
#define MMC_A REG(0x50010000u)
#define MMC_B REG(0x50010004u)
enum { WIDTH=6, LENGTH=7, BYTES=8, ARG=10, RESP=12, RAW=17, HOST_STATUS=18, FIFO=128,
       R1=0x140, DATA=512, SEND_DATA=1024, AUTO_STOP=4096, STOP_DONE=16384,
       ERRORS=0xbfc2, BUSY=512 };

static int issue(Host h,u32 cmd,u32 arg)
{
    return d.api->command(h,cmd|R1,arg) && !(h[RESP]&CARD_ERRORS);
}

// Data completion and DAT0 are both required. In particular, do not report
// a successful WRITE while the device is still programming the last block.
static int finished(Host h,u32 need)
{
    u32 start=d.api->ticks();
    for (;;) {
        for (u32 n=0;n<1024;n++) {
            pipe_rx();
            u32 irq=h[RAW];
            if (irq&ERRORS) return 0;
            if ((irq&need)==need && !(h[HOST_STATUS]&BUSY)) return !(h[RAW]&ERRORS);
        }
        kick();
        if (d.api->ticks()-start>=48000000u) return 0;
    }
}

static int ready(Host h)
{
    u32 rca=h==SD ? d.api->sd->rca : 1u<<16;
    u32 start=d.api->ticks();
    do {
        if (!issue(h,13,rca)) return 0;
        if ((h[RESP]&0x1f00)==0x900) return 1;
    } while (d.api->ticks()-start<24000000u);
    return 0;
}

// Interleave one 64-byte FIFO burst with the next media read. Do not wait
// for the host: a NAK simply leaves more packets for the normal IN path.
static void pipe_tx(void)
{
    if (!d.part) {
        if (!d.grouped || (R(0x14)&(RESET|ENUM|RX))) return;
        if (d.tx) {
            if (!(R(IN(1)+8)&XFRC)) return;
            R(IN(1)+8)=XFRC;
            d.tx=0;
        }
        if ((R(IN(1))&STALL) ||
            (R(d.dedicated ? IN(1)+24 : 0x2c)&65535)<128) return;
        begin_in(512);
    }
    const Word *p=(const Word *)(bank_ptr(d.bank)+d.index*512+d.part);
    #pragma clang loop unroll(full)
    for (u32 j=0;j<16;j++) R(0x2000)=p[j];
    d.part+=64;
    if (d.part==512) {
        d.part=0;
        d.tx=(--d.in_packets==0);
        d.residue-=512;
        ++d.index;
        --d.grouped;
        ++d.lba;
        --d.left;
    }
}

// Stock 0A 030749D0, 030677FA and the four records at 0308223C.
// Channel 0 is polled, channel 5 belongs to audio. Match both MSIZE
// fields to the 16-word FIFO thresholds (TRM table 8-1). The card still
// sees one CMD18/CMD25 when 4096 words require two 12-bit DMA blocks.
#define DM(off) REG(0x60000000u+(off))
// TRM 8.3.1. STATUS_TFR (2e8) and STATUS_ERR (308) are masked.
// Poll the raw bits while keeping NVIC delivery disabled.
enum { DMA_NEW, DMA_OK, DMA_OFF, RAW_TFR=0x2c0, RAW_ERR=0x2e0 };
static void dma_block(Host h,int write,Word *p,u32 words)
{
    u32 fifo=(u32)&h[FIFO];
    DM(0x338)=1;
    DM(0x358)=1;
    DM(0)=write ? (u32)p : fifo;
    DM(4)=0;
    DM(8)=write ? fifo : (u32)p;
    DM(12)=0;
    DM(0x10)=0;
    DM(0x14)=0;
    DM(0x40)=write ? 0x800 : 0x400;
    u32 request=h==MMC ? 13 : 12;
    DM(0x44)=7|(request<<(write ? 11 : 7));
    DM(0x18)=(write ? 0x02100124 : 0x00a00424)|(3<<14)|(3<<11)|1;
    DM(0x1c)=words;
    __asm__ volatile("dsb" ::: "memory");
    DM(0x3a0)=0x101;
}

// DW-DMA BLOCK_TS has 12 bits. Use full sectors and preserve the
// existing two equal halves for 16 KiB reads and internal writes.
static u32 dma_words(u32 left)
{
    return left==4096 ? 2048 : min(left,31*128);
}

static void dma_begin(Host h,u32 control)
{
    DM(0x398)=1;
    DM(0x310)=0x100;
    DM(0x330)=0x100;
    h[19]=0x300f0010;
    h[0]=control|32;
}

static void dma_end(Host h,u32 control,u32 threshold)
{
    DM(0x3a0)=0x100;
    // Do not release decoder SRAM to another owner while the channel
    // can still access it. The watchdog covers a wedged DMA controller.
    while (DM(0x3a0)&1) {}
    __asm__ volatile("dsb" ::: "memory");
    DM(0x338)=1;
    DM(0x358)=1;
    h[0]=control;
    h[19]=threshold;
}

static int dma_io(Host h,u32 cmd,u32 address,u32 count,Word *p)
{
    int write=!!(cmd&SEND_DATA), ok=0;
    u32 control=h[0], threshold=h[19], start=d.api->ticks();
    dma_begin(h,control);
    u32 left=count*128, words=dma_words(left);
    dma_block(h,write,p,words);
    if (!issue(h,cmd|DATA,address)) goto stop;
    for (u32 wait=256;;) {
        if ((h[RAW]&ERRORS) || (DM(RAW_ERR)&1)) goto stop;
        if (!(DM(0x3a0)&1) && (DM(RAW_TFR)&1)) {
            if (DM(RAW_ERR)&1) goto stop;
            left-=words;
            if (!left) break;
            p+=words;
            words=dma_words(left);
            dma_block(h,write,p,words);
        }
        if (write) pipe_rx();
        else if (d.grouped) pipe_tx();
        if (!--wait) {
            kick();
            if (!(DM(0x3a0)&1) && !(DM(RAW_TFR)&1)) goto stop;
            if (d.api->ticks()-start>=48000000u) goto stop;
            wait=256;
        }
    }
    // DMA completion only releases the RAM block. Leave the host in
    // DMA mode until it has drained the FIFO and completed auto-stop.
    if (write && d.rx_start) d.feed_end=d.api->ticks();
    ok=finished(h,8|((cmd&AUTO_STOP) ? STOP_DONE : 0));
stop:
    dma_end(h,control,threshold);
    if (!ok) {
        d.dma[h==MMC]=DMA_OFF;
        mark_once(USB_SD_DMA_FAIL+(h==MMC));
    }
    return ok;
}

// FIFOTH=000F0010 requests 16 words at a time. RX can finish below
// the watermark. TX must never advance on a full FIFO.
static int data_io(Host h,u32 cmd,u32 address,u32 count,void *buffer)
{
    int write=!!(cmd&SEND_DATA);
    h[LENGTH]=512;
    h[BYTES]=count*512;
    if ((cmd&63)>=17 && d.dma[h==MMC]==DMA_OK && !(DM(0x3a0)&1)) {
        if (!dma_io(h,cmd,address,count,buffer)) return 0;
        goto complete;
    }
    if (!issue(h,cmd|DATA,address)) return 0;
    Word *p=buffer;
    int pipeline=(cmd&63)==18 && d.grouped;
    u32 start=d.api->ticks();
    for (u32 left=count*128,wait=1024;left;) {
        if (pipeline) pipe_tx();
        else if (write && !(h[RAW]&16)) pipe_rx();
        u32 irq=h[RAW];
        if (irq&ERRORS) return 0;
        if (write && (irq&16) && left>=16 && ((h[HOST_STATUS]>>17)&8191)<=16) {
            #pragma clang loop unroll(full)
            for (u32 i=0;i<16;i++) h[FIFO]=*p++;
            h[RAW]=16;
            left-=16;
        } else if (!write && (irq&32) && left>=16) {
            #pragma clang loop unroll(full)
            for (u32 i=0;i<16;i++) *p++=h[FIFO];
            h[RAW]=32;
            left-=16;
        } else if (write && !(h[HOST_STATUS]&8)) {
            h[FIFO]=*p++;
            --left;
        } else if (!write && (irq&8) && !(h[HOST_STATUS]&4)) {
            *p++=h[FIFO];
            --left;
        } else if (!--wait) {
            // Cards can pause mid-write for flash housekeeping. Poll
            // against TIMER0 rather than timing out by CPU loop count.
            kick();
            if (d.api->ticks()-start>=48000000u) return 0;
            wait=1024;
        }
    }
    if (write && d.rx_start) d.feed_end=d.api->ticks();
    if (!finished(h,8|((cmd&AUTO_STOP) ? STOP_DONE : 0))) return 0;
complete:
    if ((cmd&AUTO_STOP) && (h[RESP+1]&CARD_ERRORS)) return 0;
    return !write || ready(h);
}

// Read the first in-range sector through both paths before using DMA
// for writes. Poison the destination so even a zero page tests the copy.
static int probe_dma(Host h,u32 address)
{
    u32 *state=&d.dma[h==MMC];
    if (*state!=DMA_NEW) return 1;
    if (REG(0x4018009c)&0x2000) {
        REG(0x4018009c)=0x20000000;
        if (REG(0x4018009c)&0x2000) return 1;
        d.restore_gate=1;
    }
    if (DM(0x3a0)&1) return 1;
    *state=DMA_OFF;
    if (!data_io(h,17,address,1,d.block)) return 0;
    for (u32 i=0;i<512;i++) d.scratch[i]=~d.block[i];
    *state=DMA_OK;
    if (!data_io(h,17,address,1,d.scratch)) { *state=DMA_OFF; return 0; }
    for (u32 i=0;i<512;i++) if (d.block[i]!=d.scratch[i]) {
        *state=DMA_OFF;
        mark_once(USB_SD_DMA_FAIL+(h==MMC));
        return 1;
    }
    mark_once(h==MMC ? USB_MMC_DMA : USB_SD_DMA);
    return 1;
}

static int reset_sd(void)
{
    d.sd_started=0;
    if (d.api->start_sd() && d.api->card()==d.sectors) return 1;
    d.sectors=0;
    return 0;
}

static int fallback_sd(void)
{
    if (!reset_sd()) return 0;
    mark_once(USB_SD_NARROW);
    d.sd_started=1;
    return 1;
}

// USB owns the request range and recovery policy. Only read probes may
// run before the first write. A clock fault gets one four-line retry.
static int prepare_sd(SdMode target)
{
    if (d.sd_started) return 1;
    SdProbeResult result=d.api->probe_sd(d.lba,d.scratch,target);
    if (result==SD_CLOCK_FAILED) {
        if (!reset_sd()) return 0;
        result=d.api->probe_sd(d.lba,d.scratch,SD_4BIT_24);
    }
    if (result==SD_READ_FAILED) return 0;
    if (result==SD_WIDTH_FAILED) return fallback_sd();
    mark_once(USB_SD_WIDE);
    mark_once(d.api->sd->mode==SD_4BIT_48 ? USB_SD_HS : USB_SD_NORMAL);
    d.sd_started=1;
    return 1;
}

static int trial_mmc_clock(u32 address,u32 divisor)
{
    if (!data_io(MMC,17,address,1,d.block) || !d.api->source(MMC,divisor) ||
        !data_io(MMC,17,address,1,d.scratch)) return 0;
    for (u32 i=0;i<512;i++) if (d.block[i]!=d.scratch[i]) return 0;
    return 1;
}

static int mmc_width(u32 value)
{
    if (!issue(MMC,6,0x03b70000u|(value<<8)) || !finished(MMC,4)) return 0;
    MMC[WIDTH]=value==2 ? 65536 : value;
    return ready(MMC);
}

static void restore_pins(void)
{
    MMC_A=0xff000000u|d.pin_a;
    MMC_B=0x003f0000u|d.pin_b;
}

static int reset_mmc(void)
{
    restore_pins();
    d.mmc_width=d.mmc_hs=0;
    if (d.api->reset_mmc()) return 1;
    d.offline=1;
    return 0;
}

// Only volatile SDR timing and width. Never change PARTITION_CONFIG.
static int timing(u32 hs)
{
    return issue(MMC,6,0x03b90000u|(hs<<8)) && finished(MMC,4) && ready(MMC);
}

static int geometry(u32 hs)
{
    u8 *ext=d.scratch;
    return data_io(MMC,8,0,1,ext) && le32(ext+212)==STORAGE_CAPACITY &&
           !(ext[179]&7) && !ext[33] && !ext[61] && (ext[185]&15)==hs;
}

// Stock 03075C82..03075CEC. Verify the same EXT_CSD geometry and
// user-area/cache settings as start_card before issuing any fast write.
static int try_width(u32 width)
{
    if (width==2) {
        MMC_A=0xff005500;
        MMC_B=0x003f0015;
    } else MMC_A=0x3f001500;
    return mmc_width(width) && d.api->clock(MMC,0) && geometry(0);
}

static int fast_mmc(void)
{
    if (d.offline) return 0;
    if (d.mmc_started) return 1;
    d.mmc_started=1;
    d.pin_a=MMC_A&0xff00;
    d.pin_b=MMC_B&63;
    for (u32 width=2;width;--width) {
        if (try_width(width)) {
            u32 divisor=d.api->divisor();
            if (divisor && (d.scratch[196]&2)) {
                if (timing(1) && geometry(1) && trial_mmc_clock(usb_mmc_lba(d.lba),divisor) &&
                    geometry(1)) {
                    d.mmc_hs=1;
                    mark_once(USB_MMC_HS);
                } else {
                    // Retry at OSC with the same width before trying fewer lines.
                    if (!reset_mmc()) return 0;
                    if (!try_width(width)) {
                        if (!reset_mmc()) return 0;
                        continue;
                    }
                }
            }
            d.mmc_width=width;
            mark_once(width==2 ? USB_MMC8 : USB_MMC4);
            return 1;
        }
        if (!reset_mmc()) return 0;
    }
    mark_once(USB_MMC1);
    return 1;
}

static void stop_media(void)
{
    if (d.restore_gate) REG(0x4018009c)=0x20002000;
    if (d.sd_started && !d.api->narrow_sd(SD_1BIT_6)) reset_sd();
    if (d.mmc_width) {
        if ((d.mmc_hs && (!d.api->source(MMC,CARD_OSC) || !timing(0))) ||
            !d.api->clock(MMC,2) || !mmc_width(0)) reset_mmc();
        else restore_pins();
    }
}

static int mmc_contiguous(u32 lba,u32 n)
{
    return lba>=USB_SPLIT || n<=USB_SPLIT-lba;
}

static u32 chunk_at(u32 lba,u32 left)
{
    u32 n=min(!d.lun && d.phase==WRITE ? USB_WRITE_SECTORS : 32,left);
    if (d.lun && lba<USB_SPLIT) n=min(n,USB_SPLIT-lba);
    return n;
}

static u32 chunk(void) { return chunk_at(d.lba,d.left); }

// Hint only the received, range-checked prefix of a CMD25. An unsupported
// hint can be skipped. On a transport error reselect the same card before
// issuing the first write. Never retry a submitted data command.
static int sd_preerase(u32 count)
{
    if (d.no_hint || count<16) return 1;
    if (d.api->sd_app(23,count)) {
        mark_once(USB_SD_PREERASE);
        return 1;
    }
    d.no_hint=1;
    mark_once(USB_SD_NO_HINT);
    return reset_sd() && prepare_sd(SD_4BIT_48);
}

// Bound both foreground and lookahead before translating the address.
static int media_group(int write,u32 lba,u32 count,u8 *buffer)
{
    u32 cap=capacity(d.lun);
    if (!count || lba>=cap || count>cap-lba || count>chunk_at(lba,count)) return 0;
    Host h=d.lun ? MMC : SD;
    u32 addr=d.lun ? usb_mmc_lba(lba) : lba;
    u32 cmd=write ? 24|SEND_DATA : 17;
    if (count>1) {
        ++cmd;
        if (!d.lun) {
            if (write && !sd_preerase(count)) return 0;
            cmd|=AUTO_STOP;
        }
        else if (!issue(MMC,23,count)) return 0;
    }
    return data_io(h,cmd,addr,count,buffer);
}

static int recover_media(void)
{
    d.dma[d.lun]=DMA_OFF;
    if (!d.lun) {
        if (d.api->sd->mode!=SD_4BIT_48) return fallback_sd();
        return reset_sd() && prepare_sd(SD_4BIT_24);
    }
    if (!reset_mmc()) return 0;
    mark_once(USB_MMC1);
    return 1;
}

static int prepare_media(void)
{
    return d.lun ? fast_mmc() : prepare_sd(SD_4BIT_48);
}

static int transfer_group(int write,u32 count,u8 *buffer)
{
    u32 cap=capacity(d.lun);
    if (!count || count>chunk() || d.lba>=cap || count>cap-d.lba) return 0;
    if (!prepare_media()) return 0;
    if (!probe_dma(d.lun ? MMC : SD,d.lun ? usb_mmc_lba(d.lba) : d.lba)) {
        // Failure of the read-only DMA probe says nothing about the
        // medium clock. Recheck it using PIO before allowing a write.
        mark_once(USB_SD_DMA_FAIL+d.lun);
        if (d.lun) {
            if (!reset_mmc()) return 0;
            d.mmc_started=0;
        } else if (!reset_sd()) return 0;
        if (!prepare_media()) return 0;
        if (d.lun ? d.mmc_hs : d.api->sd->mode==SD_4BIT_48) mark_once(USB_SD_HS_RESTORED+d.lun);
    }
    if (media_group(write,d.lba,count,buffer)) return 1;
    // Never replay an ambiguous write. Retry reads from their first sector.
    if (!recover_media() || write) return 0;
    for (u32 i=0;i<count;i++)
        if (d.api->sector(d.lun,d.lba+i,0,buffer+i*512)) return 0;
    return 1;
}

// Only the verified bank is visible to IN. The command can progress
// while DMA fills the other bank, so snapshot the range before starting.
static void prefetch(void)
{
    u32 wide=d.lun ? d.mmc_width : d.api->sd->mode>=SD_4BIT_24;
    if (!wide || d.packet!=512 || d.pending || d.no_pipe || !d.grouped ||
        d.left<d.grouped+2) return;
    u32 start=d.lba+d.grouped;
    u32 n=chunk_at(start,d.left-d.grouped);
    u32 previous=d.grouped;
    int ok=media_group(0,start,n,bank_ptr(!d.bank));
    while (d.part) pipe_tx();
    if (!d.lun && d.grouped!=previous) mark_once(USB_OVERLAP);
    if (ok) d.pending=n;
    else {
        d.no_pipe=1;
        recover_media();
    }
}

// A 64 KiB Windows WRITE fits one bank. Keep the same bank and one CMD25
// open while EP1 fills its suffix. queued is the exclusive end of the last
// submitted DMA block, never a promise that later bytes will arrive.
enum { STREAM_BYTES=8192, STREAM_TOTAL=USB_WRITE_SECTORS*512 };
_Static_assert(STREAM_TOTAL%STREAM_BYTES==0 && STREAM_BYTES/4<4096,"DMA block");

static int sd_stream_ready(void)
{
    return d.packet==512 && d.dma[0]==DMA_OK && d.api->sd->mode==SD_4BIT_48;
}

static int want_sd_stream(void)
{
    return !d.sd_buffered && (d.sd_trial>=64 || !(d.sd_trial&8));
}

static void stream_block(void)
{
    Word *p=(Word *)(bank_ptr(d.bank)+d.queued);
    d.queued+=STREAM_BYTES;
    d.stream_tick=d.api->ticks();
    dma_block(SD,1,p,STREAM_BYTES/4);
}

static void stream_recover(void)
{
    d.sd_buffered=1;
    reset_sd();
}

// Abort incomplete SD CMD25 without waiting for more FIFO data.
static void cancel_stream(void)
{
    if (!d.queued) return;
    d.queued=0;
    dma_end(SD,d.stream_control,d.stream_threshold);
    if (!(SD[RAW]&STOP_DONE)) {
        SD[RAW]=~0u;
        SD[ARG]=0;
        SD[11]=0xa0000000u|(1u<<14)|R1|12;
        u32 start=d.api->ticks();
        for (;;) {
            u32 irq=SD[RAW];
            if ((irq&ERRORS) || ((irq&4) && !(SD[HOST_STATUS]&BUSY))) break;
            kick();
            if (d.api->ticks()-start>=12000000u) break;
        }
    }
    stream_recover();
}

enum { BUFFERED, STREAM_WAIT, STREAM_OK, STREAM_ERROR };
static int poll_sd_stream(void)
{
    if (!d.queued) {
        if (!d.armed || d.offset<STREAM_BYTES || d.offset>=STREAM_TOTAL ||
            !want_sd_stream() || !sd_stream_ready() || d.retry || d.setup_valid ||
            (DM(0x3a0)&1)) return BUFFERED;
        u32 cap=capacity(0);
        if (d.left!=USB_WRITE_SECTORS || d.lba>=cap || d.left>cap-d.lba) return STREAM_ERROR;
        d.stream_begin=d.api->ticks();
        d.feed_end=0;
        // A longer ACMD23 could pre-erase data never received on reset.
        if (!sd_preerase(STREAM_BYTES/512)) return STREAM_ERROR;
        if (d.phase!=WRITE || d.setup_valid || (R(0x14)&(RESET|ENUM)) ||
            !sd_stream_ready()) return BUFFERED;
        mark_once(USB_SD_WRITE);
        d.stream_control=SD[0];
        d.stream_threshold=SD[19];
        SD[LENGTH]=512;
        SD[BYTES]=STREAM_TOTAL;
        dma_begin(SD,d.stream_control);
        stream_block();
        d.touched|=1;
        if (!issue(SD,25|SEND_DATA|DATA|AUTO_STOP,d.lba)) goto error;
        return STREAM_WAIT;
    }
    if ((SD[RAW]&ERRORS) || (DM(RAW_ERR)&1)) goto error;
    if ((DM(0x3a0)&1) || !(DM(RAW_TFR)&1)) {
        if (d.api->ticks()-d.stream_tick>=48000000u) goto error;
        return STREAM_WAIT;
    }
    if (DM(RAW_ERR)&1) goto error;
    if (d.queued<STREAM_TOTAL) {
        if (d.offset>=d.queued+STREAM_BYTES && !d.setup_valid &&
            (d.queued+STREAM_BYTES<STREAM_TOTAL || !d.armed)) stream_block();
        return STREAM_WAIT;
    }
    d.feed_end=d.api->ticks();
    if (!finished(SD,8|STOP_DONE) ||
        (SD[RESP+1]&CARD_ERRORS)) goto error;
    dma_end(SD,d.stream_control,d.stream_threshold);
    d.queued=0;
    if (ready(SD)) return STREAM_OK;
    stream_recover();
    return STREAM_ERROR;
error:
    if (DM(RAW_ERR)&1) {
        d.dma[0]=DMA_OFF;
        mark_once(USB_SD_DMA_FAIL);
    }
    cancel_stream();
    return STREAM_ERROR;
}
