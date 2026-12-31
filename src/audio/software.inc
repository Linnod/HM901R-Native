/* Foreground PCM producer, including codecs with a BB worker. */
#pragma once

static uint8_t *const pcm_input=staging+C_RING;
_Static_assert(C_RING+512*8<=RING_BYTES,"PCM input overlaps SD cache");
static struct {
    unsigned data, frames, at, stride, group, offset, prime, aiff_le;
} sw;

static inline unsigned be16(const uint8_t *p)
{
    return ((unsigned)p[0]<<8)|p[1];
}

static __attribute__((noinline)) int read_exact(void *dst,unsigned bytes)
{
    unsigned got, start=TIME_LEFT;
    int ok=music_file_read(&current,dst,bytes,&got);
    unsigned elapsed=start-TIME_LEFT;
    audio.file_ticks+=elapsed;
    audio.file_bytes+=got;
    if (elapsed>audio.max_read) audio.max_read=elapsed;
    return ok && got==bytes;
}

static unsigned frame_ms(unsigned frame)
{
    return frame/audio.rate*1000+(frame%audio.rate)*1000/audio.rate;
}

static __attribute__((noinline)) int skip_chunk(unsigned start, unsigned n, unsigned end)
{
    if ((n&1) && n==end-start) return 0;
    return music_file_seek(&current,start+n+(n&1));
}

#include "../decoders/wav.h"
#include "../decoders/aiff.h"
#include "../decoders/bb_stream.h"
#include "../decoders/aac/bb_aac.h"

static int stream_format(void)
{
    return software==MP3_SW || software==DSF_ID || software==DFF_ID;
}

// One command at a time. Once PCM has been copied to the SYS ring,
// the BB slot is free to fill again while SYS handles DMA and controls.
static void stream_post(unsigned command)
{
    unsigned seq=stream->seq+1;
    stream->command=command;
    stream_barrier();
    stream->seq=seq;
}

static int stream_read(unsigned addr,unsigned bytes)
{
    return addr>=STREAM_STATE && addr<STREAM_STACK && bytes<=STREAM_STACK-addr &&
           read_exact((void *)addr,bytes);
}

static int stream_next(void)
{
    StreamRead read=stream->ahead;
    stream_post(STREAM_NEXT);
    return !read.bytes || stream_read(read.dst,read.bytes);
}

// Both the shared output and the PCM ring are word-aligned. Copy one
// stereo pair at a time instead of using the byte-wise FatFs memcpy.
static void stream_pcm_out(uint32_t *dst,unsigned frames)
{
    const uint32_t *src=stream->pcm;
    while (frames--) {
        *dst++=*src++;
        *dst++=*src++;
    }
}

static int stream_wait(void)
{
    // Foreground clock_service cannot advance native_ms() while we wait.
    unsigned seq=stream->seq, began=native_ticks24();
    while (stream->ack!=seq) {
        unsigned req=stream->request;
        if (req!=stream->reply) {
            stream_barrier();
            unsigned arg=stream->arg, value=stream->value;
            int ok=0;
            if (stream->op==STREAM_READ) ok=stream_read(arg,value);
            else if (stream->op==STREAM_POSITION) ok=music_file_seek(&current,arg);
            else if (stream->op==STREAM_TRACE) {
                native_log(EV_SEEK,arg,value);
                ok=1;
            }
            stream->position=current.position;
            stream->success=ok;
            stream_barrier();
            stream->reply=req;
        }
        kick();
        if (native_ticks24()-began>=500u*24000u) {
            native_failure(EV_RESOURCE,stream->format,stream->command);
            return 0;
        }
    }
    stream_barrier();
    return stream->ok;
}

static int stream_open(void)
{
    _Static_assert(STREAM_OV_BYTES && STREAM_OV_BYTES<=STREAM_MAILBOX-STREAM_CODE,"BB stream image size");
    _Static_assert(STREAM_MP3==MP3_ID && STREAM_DFF==DFF_ID && STREAM_DSF==DSF_ID,"stream ids");
    void *code=(void *)STREAM_CODE;
    if (!decoder_resource(STREAM_OV_OFFSET,code,STREAM_OV_BYTES)) return 0;
    unsigned crc=crc32_bytes(code,STREAM_OV_BYTES);
    if (crc!=STREAM_OV_CRC) {
        native_failure(EV_RESOURCE,software,crc);
        return 0;
    }
    memset(stream,0,__builtin_offsetof(BbStream,pcm));
    stream->format=software==MP3_SW ? MP3_ID : software;
    stream->size=current.size;
    stream->position=current.position;
    __asm__ volatile("dsb" ::: "memory");
    CRU(0xcc)=0x40000;
    unsigned began=native_ticks24();
    while (stream->magic!=STREAM_MAGIC) {
        kick();
        if (native_ticks24()-began>=50u*24000u) {
            native_failure(EV_RESOURCE,stream->format,0);
            return 0;
        }
    }
    stream_post(STREAM_OPEN);
    if (!stream_wait()) return 0;
    audio.rate=stream->rate;
    audio.bits=stream->bits;
    sw.frames=stream->frames;
    sw.stride=stream->stride;
    if (software!=MP3_SW && sw.stride!=4 && sw.stride!=8) return 0;
    return audio.rate && sw.frames;
}

#include "../decoders/ape.h"
#include "../decoders/dual.h"
#include "../decoders/flac.h"

static int dual_format(void)
{
    return software==ALAC_ID || software==WMA_ID || software==OGG_ID || software==AAC_ID;
}

static int software_open(void)
{
    sw=(typeof(sw)){0};
    int ok=0;
    if (software==WAV_ID) ok=wav_header();
    else if (software==AIFF_ID) ok=aiff_header();
    else if (software==FLAC_ID) ok=fl_header();
    else if (stream_format()) ok=stream_open();
    else if (software==APE_ID) ok=ape_header();
    else if (dual_format()) ok=dual_header();
    if (!ok) {
        audio.rate=0;
        return 0;
    }
    audio.duration=frame_ms(sw.frames-1)+1;
    native_log(EV_FORMAT,audio.bits,audio.rate);
    // A replacement PLAY used to close before probing the destination.
    // Keep its DSD prime even when PCM and DSD share the I2S rate.
    audio.warm=pcm.join_rate==audio.rate && bridge.mode==bridge_mode() &&
               !(pcm.replacing && dsd_stream());
    if (!pcm.join_rate && (!bridge_setup(0) || !output_start(audio.rate,0))) return 0;
    sw.prime=1;
    audio.report=native_ms();
    return 1;
}

static void stop_output(void);

static int retune(void)
{
    unsigned previous=pcm.active || audio.paused ? 0 : pcm.join_rate;
    stop_output();
    pcm.measure=1;
    pcm.paused=audio.paused;
    audio.since=native_ms();
    return bridge_setup(previous) && output_start(audio.rate,0);
}

static int estimated_duration(void)
{
    return (software==MP3_SW && sw.stride) || (software==AAC_ID && AAC_BB->estimated);
}

static int software_seek(unsigned ms)
{
    if (estimated_duration() && ms>frame_ms(0x7fffffffu)) return 0;
    unsigned frame=ms/1000*audio.rate+(ms%1000)*audio.rate/1000;
    if (frame>=sw.frames && !estimated_duration()) return 0;
    // Defer file I/O to the next foreground turn. A failed seek terminates
    // this stream instead of continuing from a mismatched file cursor.
    if (pcm.join_rate && !audio.warm && !retune()) return 0;
    if (bridge.fast || pcm.early || pcm.repeat_frames) {
        if (bridge.fast && (!bridge_restore() || !bridge_setup(0))) return 0;
        bridge.guard=0;
        audio.sent=0;
    }
    if (audio.warm) audio.sent=1;
    audio.warm=0;
    dma_disable();
    pcm=(typeof(pcm)){0};
    pcm.paused=audio.paused;
    pcm.playing=audio.position=ms;
    sw.at=frame;
    sw.offset=0;
    sw.prime=1;
    if (software==FLAC_ID) {
        if (!FL_HOST->stop()) return 0;
        sw.group=0;
    }
    audio.end=0;
    audio.priming=1;
    audio.since=native_ms();
    if (software==APE_ID) audio.seek_time=TIME_LEFT;
    native_log(EV_SEEK,0,ms);
    return 1;
}

static void decoder_clock_published(void);

static int software_step(void)
{
    unsigned n=sw.frames-sw.at;
    if (sw.prime) {
        if ((software==WAV_ID || software==AIFF_ID) && !music_file_seek(&current,sw.data+sw.at*sw.stride)) return 0;
        if (stream_format() && sw.prime==1) {
            // A seek may interrupt read-ahead, including a pending file request.
            if (stream->command==STREAM_NEXT && !stream_wait()) return 0;
            // Direct reads of the inactive bank bypass the request mailbox.
            stream->position=current.position;
            stream->target=sw.at;
            stream_post(STREAM_SEEK);
            if (!stream_wait()) return 0;
            if (software==MP3_SW && sw.at) {
                sw.prime=2;
                sw.data=current.position;
            }
            if (!stream_next()) return 0;
        }
        // A distant MP3 seek can span several bounded header scans. Keep
        // the request pending (even paused) until the target PCM exists.
        if (software==MP3_SW && sw.prime==2) {
            if (!stream_wait() || stream->eof) return 0;
            if (current.position>sw.data) {
                sw.data=current.position;
                audio.since=native_ms();
            }
            if (!stream->count) return stream_next();
        }
        if (software==FLAC_ID) {
            if (sw.prime==1) {
                audio.seek_time=TIME_LEFT;
                sw.prime=2;
            }
            int r=FL_HOST->seek_step(sw.at);
            if (r<0) return 0;
            if (!r) return 1;
            native_log(EV_SEEK,1,(audio.seek_time-TIME_LEFT)/24);
        }
        if (software==APE_ID && !ape_seek_prepare(sw.at)) return 0;
        if (dual_format() && !dual_seek_prepare(sw.at)) return 0;
        if (software==AAC_ID) audio.duration=frame_ms(sw.frames-1)+1;
        sw.prime=0;
        if (audio.warm) return 1;
        // Give the output time to settle with I2S running. A seek before
        // the first DMA transfer still starts the output from cold.
        unsigned ms=dsd_stream() ? 500 : START_PREROLL_MS;
        unsigned frames=audio.sent ? SEEK_PRIME_FRAMES : (audio.rate*ms+999)/1000;
        unsigned first=prime_chunk(frames);
        pcm.repeat_frames=frames-first;
        memset(pcm_reserve(first),0,first*8);
        pcm_commit(first,frame_ms(sw.at),0);
        return !bridge.fast || bridge_prime();
    }
    if (stream_format()) {
        if (!stream_wait()) return 0;
        n=stream->count;
        if (n>STREAM_FRAMES) return 0;
        if (stream->eof) {
            audio.end=1;
            if (software==MP3_SW && stream->frames) {
                sw.stride=0;
                sw.frames=stream->frames;
                audio.duration=frame_ms(sw.frames-1)+1;
            }
        }
        if (!n) return audio.end || stream_next();
    } else if (software==FLAC_ID) {
        if (!sw.group) {
            if (!FL_HOST->next(sw.at,&sw.group)) return 0;
            if (!sw.group) return 1;
        }
        if (n>sw.group) n=sw.group;
        if (n>512) n=512;
    } else if (software==APE_ID) {
        ApeBbShared *ap=APE_BB;
        if (!ape_pump_input()) return 0;
        // APE must decode from the preceding frame boundary. Only a
        // completed chunk extends the startup watchdog, never a busy poll.
        if (audio.priming) {
            unsigned done=ap->bb_chunks;
            if (done!=ape_last_chunk) {
                ape_last_chunk=done;
                audio.since=native_ms();
            }
        }
        if (ap->state==APE_BB_ST_ERR) { native_failure(EV_RESOURCE,APE_ID,(ap->err<<16)|(ap->bb_chunks&0xffffu)); return 0; }
        if (ap->pcm_wr==ap->pcm_rd) {
            if (ap->state==APE_BB_ST_EOF) { audio.end=1; return 1; }
            return 1;
        }
        unsigned avail=ap->pcm_count[ap->pcm_rd & APE_BB_PCM_MASK]-ape_slot_off;
        n=avail<512u ? avail : 512u;
        if (!n) return 1;
    } else if (dual_format()) {
        if (sw.offset==sw.group) {
            if (!dual_decode_next()) return 0;
            if (audio.end) {
                if (software==AAC_ID) audio.duration=frame_ms(sw.frames-1)+1;
                return 1;
            }
        }
        unsigned avail=sw.group-sw.offset;
        n=avail<512u ? avail : 512u;
        if (!n) return 1;
    } else {
        if (n>512) n=512;
        if (!read_exact(pcm_input,n*sw.stride)) return 0;
    }
    unsigned start=TIME_LEFT;
    uint32_t *dst=pcm_reserve(n);
    if (stream_format()) {
        stream_pcm_out(dst,n);
    } else if (software==FLAC_ID) {
        FL_HOST->pcm(dst,n);
        sw.group-=n;
    }
    else if (software==APE_ID) ape_pcm_out(dst,n);
    else if (dual_format()) dual_pcm_out(dst,n);
    else if (software==AIFF_ID && !sw.aiff_le) pcm_align_be(dst,pcm_input,n*2,audio.bits);
    else pcm_align(dst,pcm_input,n*2,audio.bits);
    unsigned elapsed=start-TIME_LEFT;
    audio.convert+=elapsed;
    if (elapsed>audio.max_copy) audio.max_copy=elapsed;
    // Only the return from a live manual cut. Starts, restarts and
    // automatic joins retain every source sample, including quiet intros.
    if (audio.fade_in) {
        unsigned len=(audio.rate+999)/1000;
        if (len>n) len=n;
        if (len>=2)
            for (unsigned i=0;i<len;i++) fade_frame(dst+2*i,i,len);
        audio.fade_in=0;
    }
    pcm_commit(n,frame_ms(sw.at),1);
    decoder_clock_published();
    sw.at+=n;
    // MP3, ADTS and ASF durations can be estimates. Let the host drain
    // WMA overlap and enforce the M4A sample table before signaling EOF.
    if (software==MP3_SW || software==AAC_ID || software==WMA_ID) {
        if (sw.at>sw.frames) sw.frames=sw.at;
    } else if (sw.at==sw.frames) audio.end=1;
    if (stream_format() && !audio.end) return stream_next();
    return 1;
}
