// Foreground only. Speculation cannot select a decoder or start a worker.
// The real open still probes the file and verifies the image in its final RAM.
#include "../library/library.h"
#include "../decoders/codec.h"
typedef struct { unsigned off, len, crc; } DecoderSegment;
typedef struct { DecoderSegment bb, host; } DecoderImage;

// TrackInfo codes, distinct from the native IDs returned by music_probe.
#define SEGMENT(name) { name##_OFFSET, name##_BYTES, name##_CRC }
#define PAIR(name) { SEGMENT(name##_OV), SEGMENT(name##_HOST) }
static const DecoderImage images[]={
    [1]=PAIR(FLAC), [3]={SEGMENT(STREAM_OV)}, [5]={SEGMENT(APE_OV)},
    [8]={SEGMENT(STREAM_OV)}, [9]=PAIR(AAC), [10]=PAIR(ALAC),
    [11]=PAIR(OGG), [12]=PAIR(WMA)
};
#undef PAIR
#undef SEGMENT
static const uint8_t dual_codecs[]={10,12,11,9}; // ALAC, WMA, Vorbis, AAC

enum { LOOKUP, FETCH, CACHED, SEALED, SKIPPED, DISPLACED };
static struct {
    unsigned phase, id, codec, done, crc, due, poll, retire, speculative, copied;
} preload;

static void preload_cancel(void)
{
    preload=(typeof(preload)){0};
    music_plan_cancel();
}

// The first 63 mappings, including retries, are always outside the cache.
// Longer requests regain both banks before writing their first index page.
void preload_release(void)
{
    music_plan_drop();
    if (preload.phase!=LOOKUP) {
        preload.phase=DISPLACED;
        preload.due=native_ms()+160;
    }
}

static int high_rate_pcm(void)
{
    return (audio.rate==176400 || audio.rate==192000) &&
           software!=DSF_ID && software!=DFF_ID;
}

void preload_join(unsigned id)
{
    if (!id || !preload_allowed()) { preload_cancel(); return; }
    // A speculative image has no file identity. Only exact resource
    // coordinates selected by the real decoder can consume it.
    if (preload.speculative) music_plan_cancel();
    else if (id==preload.id) music_plan_join();
    else {
        preload_cancel();
        // PLAY or PLAY_INDEX may restart the current file instead of
        // choosing the predicted successor. Never carry its decoder over.
        if (high_rate_pcm() && !library_bulk_reply()) {
            library_preview(id,audio.rate);
            music_plan_join();
        }
        return;
    }
    if (preload.phase==CACHED && !library_bulk_reply()) preload.phase=SEALED;
    else preload.phase=SKIPPED;
}

static void preload_next(void)
{
    preload.id=playback_successor();
    unsigned code=preload.id ? library_preview(preload.id,audio.rate) : 0;
    preload.phase=SKIPPED;
    if (code>=sizeof images/sizeof *images || !images[code].bb.len ||
        images[code].bb.len+images[code].host.len>PRELOAD_BYTES) return;
    // The existing dual loader can verify its resident copy directly.
    if ((code==9 && software==AAC_ID) || (code==10 && software==ALAC_ID) ||
        (code==11 && software==OGG_ID) || (code==12 && software==WMA_ID)) return;
    preload.codec=code;
    preload.phase=FETCH;
    preload.done=0;
    preload.crc=~0u;
}

static void preload_fetch(void)
{
    const DecoderImage *image=images+preload.codec;
    unsigned bb=image->bb.len;
    const DecoderSegment *part=preload.done<bb ? &image->bb : &image->host;
    unsigned at=preload.done<bb ? preload.done : preload.done-bb;
    unsigned off=part->off+at, left=part->len-at;
    unsigned n=8192-(off&8191);
    if (n>left) n=left;
    uint8_t *dst=preload_buffer()+preload.done;
    if (!native_resource_read(off,dst,n)) { preload.phase=SKIPPED; return; }
    preload.crc=ieee_crc32_update(preload.crc,dst,n);
    preload.done+=n;
    if (n==left) {
        if (~preload.crc!=part->crc) { preload.phase=SKIPPED; return; }
        preload.crc=~0u;
        if (preload.done==bb+image->host.len) preload.phase=CACHED;
    }
}

// One catalog lookup, one bounded resource read, or one FAT/preview turn.
// Keep 40 ms and at least 44 KiB of already published PCM in reserve.
static void preload_step(unsigned now,int successor)
{
    if (preload.poll && (int32_t)(now-preload.poll)<0) return;
    preload.poll=now+25;
    unsigned pos=decoder_position();
    if (pos>=audio.duration) return;
    unsigned left=audio.duration-pos;
    // At 176.4/192 kHz the entire ring covers only 58/53 ms. A full
    // FAT walk can exceed that even on WAV. Prepare the known successor
    // during playback and keep working after a seek near EOF.
    int high=high_rate_pcm();
    if (left<(high ? 60 : 300)) return;
    if ((!high && left>6500) || !successor) {
        // Stage the complementary stream decoder well before a possible
        // manual skip. Give the real successor priority near EOF.
        if (software!=MP3_SW && software!=AAC_ID) return;
        unsigned used=pcm.writer-pcm.reader;
        if (used<50000 || used>C_RING || used<audio.rate*8/25 ||
            !preload_allowed() || library_bulk_reply() ||
            (preload.due && (int32_t)(now-preload.due)<0)) return;
        if (preload.phase==LOOKUP || preload.phase==DISPLACED) {
            unsigned code=software==MP3_SW ? 9 : 8;
            if (images[code].bb.len+images[code].host.len>PRELOAD_BYTES) return;
            music_plan_cancel();
            preload=(typeof(preload)){.phase=FETCH,.codec=code,.crc=~0u,.speculative=1};
        }
        if (preload.speculative && preload.phase==FETCH) {
            preload_fetch();
            preload.due=native_ms()+45;
        }
        return;
    }
    if (preload.speculative) preload_cancel();
    preload.poll=now+(high ? 1 : 2);
    unsigned used=pcm.writer-pcm.reader;
    if (!audio.rate || audio.rate>192000 || used<45056 || used>C_RING ||
        used<audio.rate*8/25 || library_bulk_reply() || !preload_allowed()) return;
    if ((high || left>=450) && (!preload.due || (int32_t)(now-preload.due)>=0)) {
        if (preload.phase==FETCH || preload.phase==LOOKUP ||
            (preload.phase==DISPLACED && (high || left>=2200))) {
            if (preload.phase==FETCH) preload_fetch();
            else preload_next();
            preload.due=native_ms()+(high ? 5 : 55);
            return;
        }
    }
    uint8_t *preview=NULL;
    if (preload.phase==CACHED) {
        unsigned n=preload.codec==10 ? MUSIC_PLAN_ALAC : preload.codec==1 ? MUSIC_PLAN_PREFIX : 0;
        if (n && preload.done<=PRELOAD_BYTES-n) preview=preload_buffer()+PRELOAD_BYTES-n;
    }
    music_plan_poll(preview);
}

static const uint8_t *preload_part(unsigned off, unsigned dst, unsigned len)
{
    if (preload.phase!=SEALED || !(CRU(0xcc)&4) || library_bulk_reply() || !preload_allowed()) return NULL;
    const DecoderImage *image=images+preload.codec;
    const DecoderSegment *part=dst==BB_CODE_BASE ? &image->bb : dst==HOST_BASE ? &image->host : NULL;
    if (!part || !len || part->off!=off || part->len!=len || (len&3) ||
        preload.done!=image->bb.len+image->host.len || !native_storage_ready()) return NULL;
    return preload_buffer()+(dst==BB_CODE_BASE ? 0 : image->bb.len);
}

// Validate the destination once. A displaced or damaged copy can only
// trigger a normal read of the same installed segment, still under reset.
static unsigned crc32_bytes(const uint8_t *dst,unsigned len)
{
    unsigned actual=resource_crc(dst,len);
    if (preload.phase==SEALED && preload.copied) {
        preload.copied=0;
        const DecoderImage *image=images+preload.codec;
        const DecoderSegment *part=(uintptr_t)dst==BB_CODE_BASE ? &image->bb : &image->host;
        if (actual!=part->crc && preload_part(part->off,(uintptr_t)dst,len)) {
            preload.phase=SKIPPED;
            if (native_resource_read(part->off,(void *)dst,len)) actual=resource_crc(dst,len);
        }
    }
    return actual;
}

static int decoder_resource(unsigned off, void *dst, unsigned len)
{
    const uint8_t *src=preload_part(off,(uintptr_t)dst,len);
    if (!src) return native_resource_read(off,dst,len);
    preload.copied=1;
    typedef uint32_t Word __attribute__((may_alias));
    volatile Word *p=dst;
    const Word *q=(const Word *)src;
    for (unsigned i=0;i<len/4;i++) p[i]=q[i];
    __asm__ volatile("dsb" ::: "memory");
    return 1;
}
