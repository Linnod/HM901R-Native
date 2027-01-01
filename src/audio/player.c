/* The foreground owns one open file. The PCM ring may outlive that file.
   Reset BB before reusing host scratch. Stop DMA before entering USB MSC. */
#include "../core/board.h"
#include "../core/bb_load.h"
#include "../usb/usb.h"
#include "../media/music_file.h"
#include "../media/bytes.h"
#include "../decoders/host.h"
#include "string.h"
#define REG(a) (*(volatile unsigned *)(a))
#include "../sys/watchdog.h"
#include "resources.h"
#include "../core/crc32.h"

enum { RING_BYTES=115*1024, C_RING=80*1024, MP3_SW=16 };
static unsigned software, open_started;
static uint8_t staging[RING_BYTES+4096] __attribute__((section(".decoder"),aligned(4)));
_Static_assert(C_RING==0x14000 && RING_BYTES>=0x1bc00,"host overlay and SD cache");
static MusicFile current;

static unsigned resource_crc(const uint8_t *data,unsigned size)
{
    unsigned crc=~0u;
    while (size) {
        kick();
        unsigned n=size>1024 ? 1024 : size;
        crc=ieee_crc32_update(crc,data,n);
        data+=n;
        size-=n;
    }
    return ~crc;
}

static void preload_cancel(void);

// Only after native_close. Ownership returns to the decoder on MSC_CLOSE.
int msc_run(unsigned op)
{
    if (op==MSC_OPEN) {
        preload_cancel();
        _Static_assert(USB_BYTES<=sizeof staging,"USB overlaps stack");
        if (!native_resource_read(USB_OFFSET,staging,USB_BYTES) ||
            resource_crc(staging,USB_BYTES)!=USB_CRC) return 0;
        __asm__ volatile("dsb\n isb" ::: "memory");
    }
    return ((UsbEntry)((uintptr_t)staging|1))(op,&usb_services);
}

unsigned native_prepare(unsigned folder, unsigned slot)
{
    open_started=native_ticks24();
    if (current.open) native_close();
    uint8_t extension[3];
    // IRQ6 may still be reading the old PCM ring. Borrow only host scratch
    // after BB reset and before loading the next decoder or playback cache.
    _Static_assert(C_RING+HOST_CODE_BYTES+OPEN_SECTORS*512<=RING_BYTES,"FAT window overlaps code");
    sd_open_begin(staging+RING_BYTES-OPEN_SECTORS*512);
    unsigned begin=native_ticks24();
    unsigned result=music_open(folder,slot,&current,extension);
    native_log(EV_AUDIO_TIME,5,native_ticks24()-begin);
    sd_open_report();
    if (result!=0) {
        native_failure(EV_FILE,3,result);
        return 255;
    }
    native_log(EV_FILE,1,current.size);
    begin=native_ticks24();
    unsigned id=music_probe(&current,extension);
    native_log(EV_AUDIO_TIME,8,native_ticks24()-begin);
    if (id>AIFF_ID) {
        native_close();
        return 255;
    }
    software=id==MP3_ID ? MP3_SW : id;
    // KEY1 has three dedicated native slots. All other formats use
    // their codec slot, never the previous track's slot.
    unsigned key=id==WAV_ID ? 11 : id==DSF_ID ? 12 : id==FLAC_ID ? 13 : id;
    native_log(EV_FILE,2,key);
    return id;
}

// Preserve the diagnostic phase numbers used in existing journals.
#include "output.inc"
enum { OFF, OPEN_WAIT=3, STREAM=4 };
static struct {
    unsigned phase, since, duration, position, rate, bits, paused, end;
    unsigned codec, sent, report, max_read, max_copy;
    unsigned began, blocks, frames, file_bytes, file_ticks;
    unsigned convert, low, high, seek_time, priming, warm;
    unsigned cut_seek, fade_in;
} audio;
enum { SLOTS=32, START_PREROLL_MS=600, SEEK_PRIME_FRAMES=64 };

static void bb_ram_enable(void)
{
    REG(0x5002000c)&=~2u;
    CRU(0x90)=0x1f0f0000;
    CRU(0x80)=0x40000;
    CRU(0x8c)=0x1ff0000;
    CRU(0xa4)=0x40000;
    CRU(0xcc)=0x400000;
    CRU(0xc8)=0x70000;
    CRU(0xc4)=0x40000000;
    CRU(0xcc)=0x40004;
    delay_us(5);
}

static void bb_reset_worker(void)
{
    CRU(0xcc)=0x40004;
    delay_us(5);
    bb_load_stop();
    clock_retry();
}

#include "pcm_queue.inc"
#include "preload.inc"
#include "bridge.inc"
#include "software.inc"
#include "clock.inc"

static void phase(unsigned next)
{
    if (audio.phase!=next) native_log(EV_BB_PHASE,next,audio.codec);
    audio.phase=next;
    audio.since=native_ms();
}

static void stop_output(void)
{
    output_stop();
    pcm=(typeof(pcm)){0};
    DAC(0x160)=1;
}

// A natural transition releases the decoder and file, but DMA retains
// ownership of the published slots up to the exact end of the old track.
static void finish_file(int continuing)
{
    if (!continuing) preload_cancel();
    decoder_clock_close(continuing);
    if (audio.phase) {
        REG(0xe000e180)=3u<<26;
        REG(0xe000e280)=3u<<26;
        native_log(EV_BB_PHASE,OFF,audio.codec);
        if (software==FLAC_ID && audio.rate) FL_HOST->stop();
        if (audio.sent) dma_report();
        sd_cache(0);
        bb_reset_worker();
    }
    if (!continuing && (audio.rate || pcm.join_rate)) stop_output();
    if (!continuing) bridge_restore();
    audio=(typeof(audio)){0};
    software=0;
    music_file_close(&current);
}

void native_close(void) { finish_file(0); }

int audio_quiet(void)
{
    return !current.open && !audio.phase && !software && !pcm.join_rate &&
           !pcm.active && !bb_load_active();
}

void native_continue(int replacing)
{
    unsigned mask=dma_lock();
    pcm.replacing=replacing;
    pcm.boundary=pcm.put;
    pcm.started=0;
    pcm.ready=0;
    pcm.join_rate=audio.rate;
    dma_next();
    dma_unlock(mask);
    finish_file(1);
}

int decoder_started(void) { return pcm.started && !pcm.error; }
int audio_history_ready(void) { return decoder_started() && pcm_full(); }

unsigned decoder_position(void)
{
    return audio.phase==STREAM && !pcm.join_rate ? pcm.playing : audio.position;
}
// Only an exact duration can reject a seek. Keep the display estimate in decoder_format.
unsigned decoder_duration(void) { return estimated_duration() ? 0 : audio.duration; }

int decoder_format(NativeFormat *out)
{
    if (audio.phase!=STREAM) return 0;
    unsigned rate=(software==DSF_ID || software==DFF_ID) ? audio.rate*sw.stride*8 : audio.rate;
    *out=(NativeFormat){audio.codec,rate,audio.bits,audio.duration,software};
    return 1;
}

int decoder_begin(unsigned codec)
{
    if (clock_fault() || audio.phase || !current.open || !software ||
        (software==MP3_SW ? MP3_ID : software)!=codec) return 0;
    pcm.measure=1;
    bb_ram_enable();
    decoder_clock_open(codec);
    if (clock_fault()) return 0;
    bb_load_start();
    if (!codec) {
        CRU(0x98)=0x40000000;
        CRU(0x9c)=(CRU(0x9c)&~0x4000u)|0xffff0000u;
        CRU(0xc0)=0xc0000000;
        CRU(0xcc)=0x40004;
        delay_us(5);
    }
    sd_playback_cache(staging+RING_BYTES);
    clock_report();
    audio.codec=codec;
    audio.began=TIME_LEFT;
    audio.phase=OPEN_WAIT;
    if (!software_open()) return 0;
    preload=(typeof(preload)){.retire=1};
    audio.priming=1;
    phase(STREAM);
    return 1;
}

int decoder_pause(int pause)
{
    if (audio.phase!=STREAM || audio.paused==pause) return 0;
    if (pause && !bridge_suspend()) return 0;
    audio.paused=pause;
    unsigned mask=dma_lock();
    pcm.paused=pause || audio.cut_seek;
    // A qualified handoff may still be playing its last silent block.
    // Recheck the bridge on resume and return to the full frame budget.
    if (pause && pcm.early && bridge.guard) {
        pcm.gated=1;
        bridge.fast=115; // Longest measured guard if lock returns late.
        bridge.guard=~0u;
    }
    pcm.empty_at=0;
    // Let decoder_step resume DMA after controls applies any deferred seek.
    dma_unlock(mask);
    if (!pause) audio.since=native_ms();
    return 1;
}

int decoder_manual_pause(void)
{
    if (!decoder_pause(1)) return 0;
    if (!audio.cut_seek) manual_cut(1);
    return 1;
}

int decoder_seek_done(void)
{
    return audio.phase==STREAM && !audio.cut_seek && !sw.prime;
}

static int seek_allowed(unsigned ms)
{
    return audio.phase==STREAM && (ms<audio.duration ||
        (estimated_duration() && ms<=frame_ms(0x7fffffffu)));
}

int decoder_seek(unsigned ms)
{
    if (!seek_allowed(ms)) return 0;
    power_clock.ape_seek=0;
    if (!audio.paused && !pcm.paused) {
        if (audio.codec==APE_ID) power_clock.ape_seek=1;
        else decoder_clock_raise();
    }
    if (software_seek(ms)) return 1;
    power_clock.ape_seek=0;
    return 0;
}

int decoder_live_seek(unsigned ms)
{
    if (!seek_allowed(ms)) return 0;
    // Keep restarts and paused seeks sample-exact. A repeated scrub
    // during the outgoing ramp replaces only the pending destination.
    if (ms && !audio.paused && (audio.cut_seek || manual_cut(0))) {
        audio.cut_seek=ms;
        return 1;
    }
    audio.cut_seek=audio.fade_in=0;
    return decoder_seek(ms);
}

int decoder_step(int successor)
{
    if (audio.phase!=STREAM) return 0;
    if (audio.cut_seek) {
        unsigned mask=dma_lock();
        dma_service();
        unsigned active=pcm.active, age=active ? pcm.start_tick-TIME_LEFT : 0;
        dma_unlock(mask);
        if (pcm.error || age>1000*MS) {
            native_failure(EV_DMA_ERROR,pcm.error ? 2 : 1,age/MS);
            return -1;
        }
        if (active) return 0;
        unsigned ms=audio.cut_seek;
        pcm.paused=audio.paused;
        if (!decoder_seek(ms)) return -1;
        audio.cut_seek=0;
        audio.fade_in=1;
    }
    if (audio.sent && preload.retire) {
        music_plan_drop();
        preload.retire=0;
    }
    // A rate change needs the old clock until its last slot retires.
    if (pcm.join_rate && !audio.warm) {
        if (audio.paused) return 2;
        unsigned mask=dma_lock();
        dma_service();
        dma_unlock(mask);
        if (pcm.take!=pcm.boundary) {
            if (!pcm.error && native_ms()-audio.since<=1000) return 0;
            native_failure(EV_DMA_ERROR,pcm.error ? 2 : 1,native_ms()-audio.since);
            return -1;
        }
        if (pcm.error) return -1;
        if (bridge_drain()) return 0;
        if (!retune()) return -1;
    }
    // Keep compressed input flowing even when the PCM queue is full.
    unsigned budget=software==FLAC_ID ? 2 : 1;
    int ok=software!=FLAC_ID || audio.paused || audio.end || sw.prime || FL_HOST->pump();
    // A paused seek must validate the file cursor before replying.
    // The silent prime stays queued until RESUME enables DMA.
    while (ok && (!audio.paused || sw.prime) && !audio.end && !pcm_full() && budget--) {
        ok=software_step();
        if (software==FLAC_ID && (sw.prime || !sw.group)) break;
    }
    if (!ok) {
        if (software==FLAC_ID) native_log(EV_FLAC,1,FL_BB->error);
        native_failure(EV_PLAY_ERROR,6,current.position);
        return -1;
    }
    unsigned now=native_ms();
    if (audio.priming && !audio.end && !pcm_full()) {
        // PLAY and seek reset the queue. The next clock service can
        // include the whole file open, so elapsed time cannot prove
        // readiness. Exclude the silent prime from the 32 ms target.
        unsigned target=(audio.rate*32+999)/1000;
        // IRQ6 can shorten words[0] for the last repeat. Its allocation
        // in the ring stays fixed even during a slow foreground fill.
        unsigned buffered=audio.warm ? audio.frames : (pcm.writer-pcm.end[0])/8;
        unsigned slots=audio.warm ? audio.blocks : (pcm.put ? pcm.put-1 : 0);
        if (buffered<target || (software!=FLAC_ID && slots<9)) {
            if (audio.paused) return 2;
            // Overlap settling with the rest of the fill once the first
            // source block exists. Keep the original watermark and silence.
            if (slots && !audio.warm && !audio.sent && !pcm.gated && !dsd_stream() &&
                !bridge_prime()) return -1;
            if (pcm.gated && bridge.fast && !bridge_poll()) return -1;
            if (now-audio.since<=2000) return 0;
            native_failure(EV_BB_TIMEOUT,audio.phase,now-audio.since);
            return -1;
        }
    }
    if (audio.priming && software==APE_ID && audio.sent) {
        native_log(EV_SEEK,10,APE_BB->skip_samples);
        native_log(EV_SEEK,11,audio.seek_time-TIME_LEFT);
    }
    audio.priming=0;
    int primed=pcm.gated;
    if (primed && !audio.paused && !bridge_poll()) return -1;
    unsigned mask=dma_lock();
    if (audio.warm) pcm.ready=1;
    dma_service();
    unsigned active=pcm.active, age=active ? pcm.start_tick-TIME_LEFT : 0;
    if (active) REG(0xe000e100)=1u<<6;
    dma_unlock(mask);
    if (pcm.measure==2) {
        unsigned tick=pcm.first_tick;
        pcm.measure=0;
        native_log(EV_AUDIO_TIME,11,audio.began-tick);
        native_log(EV_AUDIO_TIME,12,(~tick)-open_started);
    }
    if (pcm.error || age>1000*MS) {
        native_log(EV_I2S_CLEAR,6,I2S(0x20));
        output_snapshot();
        native_failure(EV_DMA_ERROR,pcm.error ? 2 : 1,age/MS);
        return -1;
    }
    if (audio.paused) return 2;
    if (pcm.join_rate) {
        if (now-audio.since<=2000) return 0;
        native_failure(EV_BB_TIMEOUT,audio.phase,now-audio.since);
        return -1;
    }
    if (!audio.sent && active) {
        native_log(EV_DMA,5,active);
        if (!audio.warm && !primed && !output_primed()) {
            native_failure(EV_I2S,3,audio.rate);
            return -1;
        }
        audio.sent=1;
        if (!primed) native_log(EV_AUDIO_TIME,4,audio.began-TIME_LEFT);
    }
    if (audio.sent) {
        unsigned used=pcm.writer-pcm.reader;
        // Encode zero as one to distinguish an empty queue from no sample.
        if (!audio.low || used+1<audio.low) audio.low=used+1;
        if (used>audio.high) audio.high=used;
        if (now-audio.report>=5000) dma_report();
    }
    // Bound how early the queue reports the next track. Do not retain
    // the reusable silent slot from a cold start or seek.
    if (successor && audio.sent && audio.end && !pcm.repeat_frames && !pcm.gated &&
        pcm.writer-pcm.reader<=8*((audio.rate*150+999)/1000)) return 3;
    // A brief underrun is recoverable even late in a long track.
    // Measure the stream timeout from the last observed DMA activity.
    if (active) {
        audio.since=now;
        decoder_clock_step();
        if (audio.sent && !pcm.repeat_frames && !pcm.gated && !pcm.paused && decoder_started()) {
            if (!audio.end) preload_step(now,successor);
            // At CD rates the 80 KiB ring can cover up to 232 ms of open
            // latency. Hand the entire remaining tail to the existing DMA.
            else if (successor && (audio.rate==44100 || audio.rate==48000) &&
                     pcm.writer-pcm.reader<=C_RING) return 3;
        }
        return 1;
    }
    if (audio.end && pcm.put==pcm.take) return 3;
    if (now-audio.since>2000) {
        native_failure(EV_BB_TIMEOUT,audio.phase,now-audio.since);
        return -1;
    }
    return audio.sent ? 1 : 0;
}
