#include "../core/board.h"
#define REG(a) (*(volatile unsigned *)(a))

// GPIO2 A5 power, GPIO0 C5/C6/D0 and GPIO2 B6 panel buttons.
// Ignore a key held throughout startup until it has first been released.

static unsigned stable, armed, previous, changed, pressed[5];
int keys_quiet(void) { return !stable && !previous; }
enum { EDGE=1u<<18, DIR=1u<<20, HOLD=1u<<12 };
enum { WHEEL_SLOTS=32 };
static volatile unsigned wheel_edges, wheel_sample, wheel_at, wheel_put, wheel_take;
static volatile unsigned wheel_locked, wheel_bounce, wheel_lost;
static volatile signed char steps[WHEEL_SLOTS];
static unsigned wheel_seen;

unsigned hold_active(void) { return !!(REG(0x40160050)&HOLD); }

void keys_start(void)
{
    REG(0x401800a4)=1u<<20;
    REG(0x50010040)=0x0c000000;
    REG(0x50010044)=0x30000000;
    REG(0x50010008)=0x3c000000;
    REG(0x5001000c)=0x00030000;
    REG(0x40160004)&=~((1u<<21)|(1u<<22)|(1u<<24));
    REG(0x50030004)&=~((1u<<5)|(1u<<14));
    // Stock 03079B28: GPIO0 C2 rising edge samples C4. B4 high locks.
    REG(0x50010004)=0x03000000;
    REG(0x50010008)=0x03300000;
    REG(0x40160004)&=~((1u<<12)|(1u<<18)|(1u<<20));
    REG(0x50010014)=0x00100000; // Stock 0307857E HOLD pull setting
    REG(0x40160030)=0;
    REG(0x40160038)|=EDGE;
    REG(0x4016003c)|=EDGE;
    REG(0x4016004c)=EDGE;
    REG(0x40160034)&=~EDGE;
    REG(0x40160030)=EDGE;
    REG(0xe000e284)=1u<<6;
    REG(0xe000e104)=1u<<6;
}

void wheel_irq(void)
{
    if (!(REG(0x40160040)&EDGE)) return;
    unsigned pins=REG(0x40160050);
    REG(0x4016004c)=EDGE;
    unsigned now=native_ticks24();
    wheel_sample=pins;
    ++wheel_edges;
    if ((pins&HOLD) && (hold_mask()&HOLD_WHEEL)) { ++wheel_locked; return; }
    if (now-wheel_at<24000) { ++wheel_bounce; return; }
    wheel_at=now;
    if (wheel_put-wheel_take==WHEEL_SLOTS) { ++wheel_lost; return; }
    steps[wheel_put%WHEEL_SLOTS]=(pins&DIR) ? -1 : 1;
    ++wheel_put;
}

int wheel_poll(unsigned now)
{
    (void)now;
    if (wheel_seen==wheel_edges && wheel_take==wheel_put) return 0;
    unsigned mask;
    __asm__ volatile("mrs %0,primask\n cpsid i" : "=r"(mask) :: "memory");
    unsigned edges=wheel_edges, pins=wheel_sample;
    if (hold_active() && (hold_mask()&HOLD_WHEEL)) wheel_take=wheel_put;
    int step=0;
    if (wheel_take!=wheel_put) {
        step=steps[wheel_take%WHEEL_SLOTS];
        ++wheel_take;
    }
    __asm__ volatile("msr primask,%0" :: "r"(mask) : "memory");
    if (edges!=wheel_seen) {
        native_log(EV_WHEEL_EDGE,edges-wheel_seen,pins);
        native_log(EV_WHEEL_STATS,0,edges);
        native_log(EV_WHEEL_STATS,1,wheel_put);
        if (wheel_locked) native_log(EV_WHEEL_STATS,2,wheel_locked);
        if (wheel_bounce) native_log(EV_WHEEL_STATS,3,wheel_bounce);
        if (wheel_lost) native_log(EV_WHEEL_STATS,4,wheel_lost);
    }
    wheel_seen=edges;
    return step;
}

enum { LONG_PRESS_MS=700 };
static unsigned suppressed;
unsigned seek_elapsed(unsigned now,unsigned key,unsigned released)
{
    if (!released && !(stable & ~suppressed & (1u<<key))) return 0;
    unsigned held=now-pressed[key];
    return held>LONG_PRESS_MS ? held-LONG_PRESS_MS : 0;
}

unsigned keys_poll(unsigned now, unsigned *idle_since)
{
    unsigned a=~REG(0x40160050), b=REG(0x50030050);
    unsigned keys=((a>>21)&3)|((~b>>12)&4)|((a>>21)&8)|((b>>1)&KEY_POWER);
    // A gesture touching HOLD stays suppressed until a stable release.

    if (!(a&HOLD)) suppressed|=(keys|stable)&hold_mask();
    // Like Stock, start shutdown while POWER is still down. The press
    // must have been armed after startup and debounced. Do not wait for
    // release or let another key's bounce delay an established hold.
    if ((stable&keys&KEY_POWER) && now-pressed[4]>=2000u) return KEY_POWER<<8;
    if (previous!=keys) {
        changed=now;
        previous=keys;
    }
    if (now-changed<25) return 0;
    unsigned events=0;
    armed|=~keys&31;
    keys&=armed;
    for (unsigned i=0;i<5;i++) {
        unsigned bit=1u<<i;
        if ((stable^keys)&bit) {
            if (keys&bit) {
                pressed[i]=now;
                if (!(suppressed&bit)) *idle_since=now;
            } else events|=now-pressed[i]>=(bit==KEY_POWER ? 2000u : LONG_PRESS_MS) ? bit<<8 : bit;
        }
    }
    stable=keys;
    events&=~(suppressed | ((suppressed&15)<<8));
    suppressed&=keys;
    return events;
}
