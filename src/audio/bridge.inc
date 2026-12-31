// Local PCM only. I2C1 belongs to the foreground. IRQ6 can repeat
// silence, but cannot release a gated prime or touch bridge registers.
#include "../hardware/i2c.h"

static struct {
    // fast is the post-release delay in ms, zero for an ordinary prime.
    // guard is the resulting target in frames, ~0u while falling back.
    unsigned mode, dirty, fast, start, poll, muted, guard, failed;
} bridge;

int bridge_fault(void) { return bridge.failed; }

static int bridge_failure(void)
{
    bridge.failed=1;
    native_failure(EV_I2S,4,0);
    return 0;
}

static unsigned bridge_read(unsigned reg)
{
    unsigned v;
    return i2c1_blocked() || i2c1_transfer(0x20,reg,0,&v,0) ? 256 : v&255;
}

static int bridge_set(unsigned reg,unsigned value)
{
    return !i2c1_blocked() && !i2c1_transfer(0x20,reg,value,NULL,0) &&
           bridge_read(reg)==value;
}

// Keep dirty set after a lost ACK. A subsequent source must not inherit
// a temporary PLL setting, bypass or a disabled extra mute timer.
int bridge_restore(void)
{
    if (bridge.dirty) {
        int ok=bridge_set(0x4e,0x72);
        ok&=bridge_set(0x49,0x28);
        ok&=bridge_set(5,12);
        ok&=bridge_set(4,0x36);
        if (!ok) return bridge_failure();
    }
    bridge=(typeof(bridge)){0};
    return 1;
}

static unsigned bridge_code(unsigned rate)
{
    switch (rate) {
    case 44100: return 2;
    case 48000: return 3;
    case 96000: return 6;
    case 176400: return 8;
    case 192000: return 9;
    default: return 0;
    }
}

static int dsd_stream(void) { return software==DSF_ID || software==DFF_ID; }

static unsigned bridge_mode(void)
{
    if (dsd_stream()) return DAC_OS;
    unsigned mode=dac_mode();
    return mode==DAC_SRC && !bridge_code(audio.rate) ? DAC_OS : mode;
}

static int bridge_configure(unsigned previous)
{
    unsigned mode=bridge_mode(), code=bridge_code(audio.rate), prior=bridge_code(previous);
    // A cold PLAY and a live retune have different analog settling times.
    // Keep fast zero on unknown rates, seeks, reopens and DSD.
    unsigned guard_ms=0;
    if (code && !dsd_stream()) {
        if (!previous && playback_from_stop()) guard_ms=mode==DAC_OS ? 40 : 115;
        else if (prior && prior!=code && bridge.mode==mode) {
            if (mode==DAC_SRC) guard_ms=115;
            else if (prior<=6 && code<=6)
                guard_ms=mode==DAC_OS ? 9 : code==2 ? 81 : code==3 ? 74 : 38;
        }
    }
    if (bridge.mode!=mode && !bridge_restore()) return 0;
    bridge.fast=bridge.muted=bridge.guard=0;
    if (!guard_ms && mode==DAC_OS) return bridge_restore();

    // Never switch gain (09=24 would raise level by about 2 dB).
    unsigned selector=mode==DAC_NOS ? 0x66 : mode==DAC_SRC && code>=6 ? 0x46 : 0x36;
    unsigned freq=mode==DAC_SRC ? code : 12;
    if (bridge_read(0x91)!=0x10 || bridge_read(6)!=0x48 ||
        bridge_read(9)!=0x28 || bridge_read(0x4a)!=0x41 ||
        bridge_read(0x4b)!=0xb0 || bridge_read(0x4e)!=0x72 ||
        bridge_read(0x49)!=(bridge.dirty ? 0x20 : 0x28))
        return !mode && bridge_restore();
    unsigned old_selector=bridge_read(4), old_freq=bridge_read(5);
    if ((old_selector|old_freq)>255 ||
        (!bridge.dirty && (old_selector!=0x36 || old_freq!=12)))
        return !mode && bridge_restore();

    if (!bridge.dirty) {
        bridge.dirty=1;
        if (!bridge_set(0x49,0x20)) return !mode && bridge_restore();
    }
    if (old_freq!=freq && !bridge_set(5,freq)) return 0;
    if (old_selector!=selector && !bridge_set(4,selector)) return 0;
    bridge.mode=mode;
    if (guard_ms) {
        if (!bridge_set(0x4e,0x40)) return bridge_set(0x4e,0x72);
        bridge.fast=guard_ms;
    }
    return 1;
}

static int bridge_setup(unsigned previous)
{
    if (bridge.failed && !bridge_restore()) return 0;
    return bridge_configure(previous) || bridge_failure();
}

// Wait for the first all-zero transfer after the outgoing boundary.
// Never spin waiting for IRQ6. The ordinary retune remains available
// on a stalled transfer or a seek which interrupts the handoff.
static int bridge_drain(void)
{
    unsigned mask=dma_lock();
    if (pcm.filling && pcm.active && !pcm.paused) {
        pcm.paused=1;
        audio.since=native_ms();
    }
    dma_unlock(mask);
    return pcm.active && native_ms()-audio.since<16;
}

static int bridge_prime(void)
{
    bridge.start=native_ticks24();
    bridge.poll=1;
    unsigned mask=dma_lock();
    pcm.early=pcm.gated=1;
    dma_service();
    if (pcm.active) REG(0xe000e100)=1u<<6;
    dma_unlock(mask);
    if (!pcm.active || pcm.error || !output_primed()) return 0;
    native_log(EV_AUDIO_TIME,4,audio.began-~bridge.start);
    return 1;
}

static int bridge_suspend(void)
{
    if (!bridge.fast || bridge.guard) return 1;
    if (!bridge_set(0x4e,0x72)) return bridge_failure();
    if (pcm.early) bridge.guard=~0u;
    else bridge.fast=0; // PAUSE before the first silent descriptor.
    return 1;
}

static int bridge_poll(void)
{
    if (!bridge.fast) {
        // IRQ6 may finish the full prime only after buffering completes.
        pcm.gated=0;
        return 1;
    }
    unsigned t=(native_ticks24()-bridge.start)/24000;
    // A slow decoder can outlive a previously qualified release. Check
    // lock and mute again before handing a delayed queue to IRQ6.
    int recheck=bridge.guard && bridge.guard!=~0u && !audio.priming;
    if (recheck || ((!bridge.guard || bridge.guard==~0u) && t>=bridge.poll)) {
        bridge.poll=t+2;
        unsigned lock=bridge_read(0x8e), mute=bridge_read(0x8c);
        if (mute<256 && (mute&8)) bridge.muted=1;
        unsigned code=bridge_code(audio.rate);
        int nos=bridge.mode==DAC_NOS;
        int io_error=(lock|mute)>255;
        int ready=!io_error && !(mute&0x88) && (lock&0x66)==6;
        if (ready) {
            unsigned input=bridge_read(0x89), output=bridge_read(0x8a), src=bridge_read(0x8b);
            io_error=(input|output|src)>255;
            unsigned expected_src=nos ? 0 : bridge.mode==DAC_OS ? 0x9c :
                                  code<6 ? 0xcc : code==6 ? 0xbc : 0xac;
            unsigned expected_pll=bridge.mode!=DAC_OS && (code==2 || code==8) ? 0x92 : 0xa3;
            ready=!io_error && (input&0x8f)==(128+code) &&
                output==expected_pll && src==expected_src;
        }
        if (recheck && !ready) bridge.guard=~0u;
        unsigned guard=bridge.fast;
        if (!bridge.guard) {
            if (!(ready && bridge.muted) && t<300 && !io_error) return 1;
            if (!bridge_set(0x4e,0x72)) return bridge_failure();
            // Fall back to the full prime after an I/O error or timeout.
            // Keep gating while lock, rate or mute contradict readiness.
            bridge.guard=ready && bridge.muted && t<300 ?
                (audio.rate*(t+guard)+999)/1000 : ~0u;
        }
        if (bridge.guard==~0u) {
            if (!ready) return t<START_PREROLL_MS || bridge_failure();
            unsigned until=(t>START_PREROLL_MS ? START_PREROLL_MS : t)+guard;
            if (until<START_PREROLL_MS) until=START_PREROLL_MS;
            bridge.guard=(audio.rate*until+999)/1000;
        }
    }
    if (audio.end && pcm.put<2) return 0;
    if (bridge.guard && bridge.guard!=~0u && !audio.priming && pcm.put>=2) {
        unsigned mask=dma_lock();
        // Count only actual silence, including the slot owned by DMA.
        // repeat_frames may already have been shortened before a pause.
        unsigned scheduled=pcm.frames+pcm.words[0]/2;
        unsigned full=(audio.rate*START_PREROLL_MS+999)/1000;
        if (scheduled>full) scheduled=full; // Extra gated repeats precede a late lock.
        unsigned tail=bridge.guard>scheduled ? bridge.guard-scheduled : 0;
        pcm.repeat_frames=tail;
        pcm.gated=0;
        bridge.fast=0;
        dma_unlock(mask);
    }
    return 1;
}
