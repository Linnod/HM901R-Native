#pragma once

// SYS owns worker lifetime and the one-second reporting window.
void bb_load_start(void);
void bb_load_stop(void);
int bb_load_active(void);
unsigned bb_load_percent(unsigned ms);
unsigned bb_load_mhz(void);
void bb_load_collect(void);
void bb_load_retime(int valid);

// The foreground alone owns the divider pair. Live BB changes require a
// second check of the idle mailbox and cycle counter with interrupts masked.
enum ClockChange {
    CLOCK_OPEN, CLOCK_SPLIT, CLOCK_LOWER_SYS, CLOCK_LOWER_BOTH,
    CLOCK_RAISE_BOTH, CLOCK_RAISE_SYS
};
int decoder_clock_idle(void);
typedef struct { unsigned sys, bb; } ClockDividers;
int clock_change(ClockDividers div,enum ClockChange change,unsigned cycles);

// Two aligned words above every descending BB stack, below HIFIACC.
// SYS clears them only in reset. BB is the sole writer until the next reset.
typedef struct { volatile unsigned cycles, overruns; } BbLoad;
static BbLoad *const bb_load=(BbLoad *)0x0105ff80;

// BB only. SysTick runs from the private core clock without interrupts.
static volatile unsigned *const bb_timer=(volatile unsigned *)0xe000e010;
static inline void bb_clock_init(void)
{
    bb_timer[1]=0xffffff;
    bb_timer[2]=0;
    bb_timer[0]=5;
}

static inline void bb_begin(void)
{
    bb_timer[2]=0; // Writing VAL also clears any COUNTFLAG from idle.
    __asm__ volatile("" ::: "memory");
}

static inline void bb_end(void)
{
    __asm__ volatile("" ::: "memory");
    unsigned cycles=(-bb_timer[2])&0xffffff;
    // COUNTFLAG cannot distinguish one wrap from several.
    if (bb_timer[0]&(1u<<16)) bb_load->overruns++;
    else bb_load->cycles+=cycles;
}

static inline void bb_checkpoint(void)
{
    bb_end();
    bb_begin();
}
