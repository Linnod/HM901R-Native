#pragma once
// Single producer in foreground. IRQ6 retires a slot only after its
// last transfer completes. No file, BB or journal calls inside the ISR.
static volatile struct {
    unsigned measure, first_tick, repeat_frames;
    unsigned join_rate, boundary, ready, filling, padding;
    unsigned words[SLOTS], start[SLOTS], position[SLOTS], put, take, offset, active, paused, error;
    unsigned writer, reader, playing, cursor, end[SLOTS];
    unsigned start_tick, completed, frames, empty_at, gaps, longest, irqs, recovered;
    unsigned started, fading, fade_slot;
    uint8_t gated, early, replacing;
    unsigned cut_words;
} pcm;

// Monotonic byte counters include any skipped tail. Always reserve room
// for the largest allowed block before acknowledging a descriptor.
static int pcm_full(void)
{
    unsigned used=pcm.writer-pcm.reader;
    unsigned size=C_RING;
    unsigned reserve=4096;
    unsigned tail=size-pcm.cursor;
    return pcm.put-pcm.take>=SLOTS ||
           used+reserve+(tail<reserve ? tail : 0)>size;
}

// Only publish a complete slot. Physical offsets wrap independently of
// the unsigned byte counters, including when those counters pass 4 GiB.
static uint32_t *pcm_reserve(unsigned frames)
{
    unsigned tail=C_RING-pcm.cursor;
    if (tail<frames*8) {
        pcm.writer+=tail;
        pcm.cursor=0;
    }
    return (uint32_t *)(staging+pcm.cursor);
}

static void pcm_commit(unsigned frames,unsigned position,int count_audio)
{
    unsigned slot=pcm.put%SLOTS;
    pcm.words[slot]=frames*2;
    pcm.start[slot]=pcm.cursor;
    pcm.position[slot]=position;
    pcm.cursor+=frames*8;
    pcm.writer+=frames*8;
    pcm.end[slot]=pcm.writer;
    if (count_audio) {
        ++audio.blocks;
        audio.frames+=frames;
    }
    __asm__ volatile("dmb" ::: "memory");
    ++pcm.put;
}

static unsigned dma_lock(void)
{
    unsigned mask;
    __asm__ volatile("mrs %0,primask\n cpsid i" : "=r"(mask) :: "memory");
    return mask;
}

static void dma_unlock(unsigned mask)
{
    __asm__ volatile("msr primask,%0" :: "r"(mask) : "memory");
}

static void dma_next(void)
{
    if (pcm.active || (pcm.paused && !pcm.cut_words) || pcm.error) return;
    if (pcm.join_rate && pcm.take==pcm.boundary) {
        if (!pcm.ready || pcm.take==pcm.put) {
            // A late open must not replay old PCM or shut down the DAC.
            static const uint32_t silence[512] __attribute__((aligned(32)))={0};
            if (!pcm.empty_at) pcm.empty_at=TIME_LEFT;
            pcm.filling=1;
            pcm.padding+=256;
            pcm.start_tick=TIME_LEFT;
            pcm.active=512;
            if (!output_submit(silence,512)) pcm.error=1;
            return;
        }
        pcm.join_rate=0;
        pcm.measure=2;
        pcm.first_tick=TIME_LEFT;
    }
    if (pcm.take==pcm.put || (pcm.fading && pcm.take==pcm.fade_slot)) return;
    unsigned slot=pcm.take%SLOTS, offset=pcm.offset;
    unsigned n=pcm.words[slot]-offset;
    if (pcm.cut_words) {
        n=pcm.cut_words;
        pcm.cut_words=0;
    }
    // Balance the chunks instead of leaving a four-word tail on FLAC.
    if (n>4094) {
        unsigned parts=(n+4093)/4094;
        n=((n+parts-1)/parts+1)&~1u;
    }
    if (pcm.empty_at) {
        unsigned gap=pcm.empty_at-TIME_LEFT;
        if (gap>pcm.longest) pcm.longest=gap;
        ++pcm.gaps;
        pcm.empty_at=0;
    }
    // The scheduler clock can still predate a synchronous output switch.
    pcm.start_tick=TIME_LEFT;
    pcm.active=n;
    pcm.playing=pcm.position[slot];
    if (!output_submit(staging+pcm.start[slot]+4*offset,n)) pcm.error=1;
    // Slot zero is the cold/seek preroll. A gapless join retains the old
    // queue until the boundary above. Only the foreground sends events.
    else if (!pcm.join_rate && pcm.take && !pcm.started) {
        pcm.early=0;
        pcm.started=1;
        if (pcm.measure==1) {
            pcm.first_tick=TIME_LEFT;
            pcm.measure=2;
        }
    }
}

// Split the last two transfers evenly to avoid a short IRQ deadline.
static unsigned prime_chunk(unsigned frames)
{
    return frames<=512 ? frames : frames>=1024 ? 512 : (frames+1)/2;
}

static void dma_complete(void)
{
    DMA(0x338)=32;
    if (!pcm.active) return;
    if (pcm.filling) {
        pcm.filling=pcm.active=0;
        dma_next();
        return;
    }
    pcm.frames+=pcm.active/2;
    pcm.offset+=pcm.active;
    pcm.active=0;
    ++pcm.completed;
    if (pcm.offset==pcm.words[pcm.take%SLOTS]) {
        pcm.offset=0;
        // Reuse the zero-filled first slot while it is still owned by DMA.
        // Keep the music queued and latch first_tick only after the last zero.
        if (pcm.repeat_frames) {
            unsigned n=prime_chunk(pcm.repeat_frames);
            pcm.words[0]=2*n;
            pcm.repeat_frames-=n;
        } else if (!pcm.gated) {
            pcm.reader=pcm.end[pcm.take%SLOTS];
            ++pcm.take;
            if (pcm.take==pcm.put && !pcm.paused && !pcm.join_rate) pcm.empty_at=TIME_LEFT;
        }
    }
    dma_next();
}

// Called with interrupts masked, including when a paused tail resumes.
static void dma_service(void)
{
    if (pcm.active && !output_busy() && (DMA(0x2e8)&32)) {
        ++pcm.recovered;
        dma_complete();
    }
    dma_next();
}

void dma_irq(void)
{
    if (DMA(0x2e8)&32) {
        ++pcm.irqs;
        dma_complete();
    }
    __asm__ volatile("dsb" ::: "memory");
}

static void fade_frame(uint32_t *p,unsigned i,unsigned n)
{
    unsigned g=(i<<15)/(n-1), h=(g*g)>>15;
    int gain=(int)((h*(98304-2*g))>>15);
    for (unsigned c=0;c<2;c++)
        p[c]=(uint32_t)(((long long)(int32_t)p[c]*gain)>>15);
}

// Split the next descriptor at 1 ms. The active transfer is immutable.
// While paused only the shaped prefix may run. DMA accounts for it in
// offset, so RESUME starts at the very next frame of the same descriptor.
static int manual_cut(int resume)
{
    if (!audio.sent || audio.priming || !pcm.started || pcm.join_rate ||
        software==DSF_ID || software==DFF_ID || audio.rate>192000) return 0;
    unsigned n=(audio.rate+999)/1000, mask=dma_lock();
    unsigned next=(pcm.take+1)%SLOTS;
    if (n<2 || pcm.error || !pcm.active || pcm.cut_words || pcm.put-pcm.take<2 ||
        pcm.offset+pcm.active!=pcm.words[pcm.take%SLOTS] ||
        pcm.words[next]<4*n || pcm.words[next]>1024) {
        dma_unlock(mask);
        return 0;
    }
    pcm.paused=1;
    dma_unlock(mask);
    uint32_t *p=(uint32_t *)(staging+pcm.start[next]);
    for (unsigned i=0;i<n;i++) {
        fade_frame(p+2*i,n-1-i,n);
        if (resume) fade_frame(p+2*(n+i),i,n);
    }
    mask=dma_lock();
    __asm__ volatile("dmb" ::: "memory");
    pcm.cut_words=2*n;
    dma_service();
    dma_unlock(mask);
    return 1;
}

// Manual navigation edits published PCM. Fence the first affected
// descriptor from IRQ6 during the multiply loop. The headroom normally
// keeps DMA at least two blocks away, even on a slow foreground turn.
int native_manual_tail(void)
{
    if (!audio.sent || audio.paused || audio.priming || audio.rate>192000 ||
        software==DSF_ID || software==DFF_ID || !pcm.started || pcm.paused ||
        pcm.filling || pcm.repeat_frames || pcm.join_rate || pcm.error ||
        !(I2S(0x1c)&1) || (I2S(0x20)&1)) return 0;
    unsigned n=(audio.rate*4+999)/1000, end=pcm.put, first=end, frames=0;
    unsigned count=end-pcm.take;
    if (n<2 || count<2 || count>SLOTS) return 0;
    unsigned checked=0;
    while (checked+1<count && frames<n+1024) {
        ++checked;
        unsigned k=(end-checked)%SLOTS, len=pcm.words[k]/2, off=pcm.start[k];
        if (!len || len>512 || off>C_RING-len*8 || (off&3)) return 0;
        if (frames<n) first=end-checked;
        frames+=len;
    }
    unsigned mask=dma_lock();
    // IRQ6 may have retired an unrelated slot during the scan. The whole
    // checked suffix, including the guard, must still be ahead of DMA.
    if (frames<n+1024 || end-pcm.take<=checked || !pcm.active || pcm.error) {
        dma_unlock(mask);
        return 0;
    }
    pcm.fade_slot=first;
    pcm.fading=1;
    dma_unlock(mask);
    unsigned i=0;
    while (i<n) {
        unsigned k=(--end)%SLOTS;
        uint32_t *p=(uint32_t *)(staging+pcm.start[k]);
        for (unsigned j=pcm.words[k]/2;j && i<n;i++) {
            --j;
            fade_frame(p+2*j,i,n);
        }
    }
    __asm__ volatile("dmb" ::: "memory");
    pcm.fading=0;
    return 1;
}

static void fl_report(void);

static void dma_report(void)
{
    unsigned mask=dma_lock();
    unsigned frames=pcm.frames, padding=pcm.padding;
    pcm.frames=pcm.padding=0;
    dma_unlock(mask);
    sd_report();
    fl_report();
    native_log(EV_DMA_STATS,4,frames);
    native_log(EV_DMA_STATS,0,pcm.completed);
    native_log(EV_DMA_STATS,1,pcm.irqs);
    if (padding) native_log(EV_DMA_STATS,5,padding);
    if (pcm.recovered) native_log(EV_DMA_STATS,2,pcm.recovered);
    if (pcm.gaps) {
        native_log(EV_DMA_STATS,3,pcm.gaps);
        native_log(EV_DMA_STARVE,pcm.put-pcm.take,pcm.longest);
    }
    if (audio.max_read) native_log(EV_AUDIO_TIME,2,audio.max_read);
    if (audio.max_copy) native_log(EV_AUDIO_TIME,3,audio.max_copy);
    native_log(EV_STREAM,0,audio.codec);
    native_log(EV_STREAM,1,audio.blocks);
    native_log(EV_STREAM,2,audio.frames);
    native_log(EV_STREAM,3,audio.file_bytes);
    native_log(EV_STREAM,4,audio.file_ticks);
    native_log(EV_STREAM,5,pcm.writer-pcm.reader);
    native_log(EV_STREAM,6,0); // Reserved historical foreground gap counter
    native_log(EV_STREAM,7,audio.low ? audio.low-1 : 0);
    native_log(EV_STREAM,8,audio.high);
    native_log(EV_STREAM,9,native_ms()-audio.report);
    native_log(EV_STREAM,10,audio.convert);
    audio.convert=0;
    audio.low=audio.high=0;
    audio.blocks=audio.frames=audio.file_bytes=audio.file_ticks=0;
    audio.report=native_ms();
}
