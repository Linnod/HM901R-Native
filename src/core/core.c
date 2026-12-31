/* Native application, ABI 2. The preboot loads the image and zeroes the rest of the
   segment. No resident SYS, overlay table, runtime library or S0. */
#include "board.h"
#include "../usb/usb.h"
#include "string.h"
typedef unsigned word;
#define REG(a) (*(volatile word *)(a))
#include "../sys/full_layout.h"
#include "../sys/timer0.h"
#include "bb_load.h"
#include "../sys/watchdog.h"

#define BOOT ((const volatile word *)NATIVE_HANDOFF)
#define VTOR REG(0xe000ed08)
#define SYSTICK REG(0xe000e010)
#define CANARY 0x534b4e4cu
extern word stack_top[], stack_bottom[];
extern volatile word guard[];

#include "journal.h"
typedef void (*Handler)(void);
static void wake(void);
void native_entry(void);
__attribute__((section(".vectors"),used))
static const Handler vectors[64] = {
    (Handler)stack_top, native_entry, [2 ... 14]=trap, wake,
    [16 ... 21]=trap, dma_irq, [23 ... 39]=trap, radio_irq,
    [41 ... 53]=trap, wheel_irq, [55 ... 63]=trap
};

static volatile struct {
    word magic, release, crc, slot, milliseconds, wakes, turns, heartbeat;
} status;

unsigned native_ms(void) { return status.milliseconds; }
unsigned native_ticks24(void) { return ~TIME_LEFT; }

static word initial_mhz, running_mhz, pll_result, active_pll, active_profile;

typedef struct {
    uint16_t pll, cpu, con0, con1, clksel0, clksel1;
} ClockProfile;

// Exact Stock 0307DC9E register values for APLL, CPU/BB dividers and PCLK.
// Profiles 1..3 are boot fallbacks. Profile 4 runs only during scans.
static const ClockProfile clock_profiles[] = {
    {288, 144, 0x1090, 0x1086, 0x1001, 0x0000}, //  0: PLL 288 / CPU 144 / BB 144 / PCLK /1 (default)
    {240, 120, 0x1078, 0x1086, 0x4001, 0x0000}, //  1: PLL 240 / CPU 120 / BB  48 / PCLK /1
    {192,  96, 0x1090, 0x10c6, 0x3001, 0x0000}, //  2: PLL 192 / CPU  96 / BB  48 / PCLK /1
    {144,  72, 0x106c, 0x10c6, 0x2001, 0x0000}, //  3: PLL 144 / CPU  72 / BB  48 / PCLK /1
    {600, 200, 0x1096, 0x1046, 0x3002, 0x0000}, //  4: PLL 600 / CPU 200 / BB 150 / PCLK /1
};
enum { SCAN_PROFILE=4 };

// GRF write masks preserve unrelated routing and remap bits.
// At 200/150 both SYS banks and BB use short responses. Only PMU is multi-cycle.
#define GRF_INTER_CON0 REG(0x500100c4)
enum { SYS_RAM=0x3040, BB_RAM=0xc000, PMU_RAM=1u<<6 };
static word restore_ram, switch_ram;

static int ram_timing(word mask,word value)
{
    GRF_INTER_CON0=(mask<<16)|(value&mask);
    __asm__ volatile("dsb" ::: "memory");
    return !((GRF_INTER_CON0^value)&mask);
}

// Borrow a stopped SysTick to count core cycles against TIMER0.
static word measure_cpu(void)
{
    REG(0xe000e014)=0xffffff;
    REG(0xe000e018)=0;
    SYSTICK=5;
    __asm__ volatile("dsb\n isb" ::: "memory");
    word t=TIME_LEFT, start=REG(0xe000e018), dt;
    do { dt=t-TIME_LEFT; } while (dt<MS*2);
    word cycles=(start-REG(0xe000e018))&0xffffff;
    SYSTICK=0;
    return (cycles*24+dt/2)/dt;
}

// Stock 0307DC9E PLL switch. Return the terminal diagnostic code.
// Never enter PLL mode before lock.
static word try_profile(const ClockProfile *p, word ok_code)
{
    volatile word *cru=(volatile word *)0x40180000;
    cru[4]=0x10000;
    __asm__ volatile("dsb\n isb" ::: "memory");
    cru[5]=0xffff0000;
    cru[6]=0x03000000;
    cru[1]=0x80008000;
    cru[1]=0x40004000;
    cru[2]=0x08000000;
    cru[0]=0xffff0000u|p->con0;
    cru[1]=0x11ff0000u|p->con1;
    cru[2]=0x08000000;
    cru[1]=0x40000000;
    if (switch_ram) {
        // Change response cycles only on the slow clock, with BB in reset.
        if (!ram_timing(SYS_RAM,switch_ram) || !ram_timing(BB_RAM,switch_ram)) return 3;
    }
    word t=TIME_LEFT;
    while (!(cru[1]&0x400)) if (t-TIME_LEFT>=5*MS) return 1;
    cru[5]=0xffff0000u|p->clksel0;
    cru[6]=0x03000000u|p->clksel1;
    __asm__ volatile("dsb" ::: "memory");
    if (switch_ram && ((cru[5]^p->clksel0)&0xffff)) return 3;
    cru[4]=0x10001;
    __asm__ volatile("dsb\n isb" ::: "memory");
    running_mhz=measure_cpu();
    if (running_mhz>=p->cpu-1 && running_mhz<=p->cpu+1) {
        active_pll=p->pll;
        return ok_code;
    }
    // Leave the rejected PLL before retrying or starting peripherals.
    cru[4]=0x10000;
    __asm__ volatile("dsb\n isb" ::: "memory");
    cru[5]=0xffff0000;
    cru[6]=0x03000000;
    __asm__ volatile("dsb\n isb" ::: "memory");
    return 3;
}

static word try_clock(word target)
{
    word idx=target==144 ? 0 : target==120 ? 1 : target==96 ? 2 : 3;
    word code=target==144 ? 6 : target==120 ? 5 : target==96 ? 4 : 2;
    word r=try_profile(&clock_profiles[idx],code);
    if (r==code) active_profile=idx;
    return r;
}

static __attribute__((noinline)) void playback_clock(void)
{
    initial_mhz=running_mhz=measure_cpu();
    pll_result=active_pll=0;
    active_profile=254;
    if ((initial_mhz<23 || initial_mhz>25) && (initial_mhz<47 || initial_mhz>49)) return;
    pll_result=try_clock(144);
    if (pll_result!=6) clock_uart_fallback();
}

// Called only with SysTick and the audio DMA stopped.
void clock_uart_fallback(void)
{
    if (pll_result!=5 && pll_result!=4) {
        pll_result=try_clock(120);
        if (pll_result==5) return;
    }
    if (pll_result!=4) {
        pll_result=try_clock(96);
        if (pll_result==4) return;
    }
    pll_result=try_clock(72);
    if (pll_result!=2) running_mhz=measure_cpu();
}

unsigned clock_mhz(void) { return running_mhz; }
unsigned usb_pll_mhz(void) { return (REG(0x40180010)&1) ? active_pll : 0; }
unsigned clock_bb_mhz(void)
{
    if (REG(0x50020010)&2) return 0;
    word sel=REG(0x40180014);
    word source=(sel&0x8000) ? 480 : usb_pll_mhz();
    return source/(1+((sel>>12)&7));
}

unsigned clock_fast_mhz(void)
{
    if (pll_result==6 || pll_result==5 || pll_result==4) return running_mhz;
    return 0;
}

void clock_report(void)
{
    native_log(EV_CLOCK,0,initial_mhz);
    native_log(EV_CLOCK,1,running_mhz);
    native_log(EV_CLOCK,6,pll_result);
    native_log(EV_CLOCK,2,REG(0x40180004));
    native_log(EV_CLOCK,3,REG(0x40180014));
    native_log(EV_WHEEL_EDGE,0,REG(0x40160050));
}

__attribute__((noinline)) void delay_us(unsigned us)
{
    // At most 7 ms. Keep watchdog writes outside the timing loop.
    kick();
    unsigned t=TIME_LEFT;
    while (t-TIME_LEFT < 24*us) __asm__ volatile("nop");
}

// Hold the radio in reset before the scheduler starts. Feed the watchdog
// at 5 ms intervals only while TIMER0 advances.
__attribute__((noinline)) void radio_reset_wait(void)
{
    unsigned t=TIME_LEFT;
    for (unsigned next=5*MS; next<=1000*MS; next+=5*MS) {
        kick();
        while (t-TIME_LEFT < next) __asm__ volatile("nop");
    }
}

// Interrupts post bits. The foreground owns callbacks and deadlines.
enum { CLOCK=1, WATCHDOG=2, HEARTBEAT=4, APPLICATION=8 };
static volatile word pending;
static void heartbeat(void)
{
    if (++status.heartbeat==1) {
        radio_sample(RADIO_RUNNING);
        save_warm();
    }
}

typedef struct {
    word event, period;
    Handler service;
} Job;

// Each ready job runs at most once per turn, in priority order. A zero
// period selects event-only dispatch. Periods must fit signed tick deltas.
static const Job jobs[] = {
    {WATCHDOG, 1, kick},
    {HEARTBEAT, 1000, heartbeat},
    {APPLICATION, 1, app_poll},
};
enum { JOBS=sizeof jobs/sizeof jobs[0] };
static word deadline[JOBS];

static void post(word event)
{
    word mask;
    __asm__ volatile("mrs %0,primask\n cpsid i" : "=r"(mask) :: "memory");
    pending |= event;
    __asm__ volatile("msr primask,%0" :: "r"(mask) : "memory");
}

static void wake(void)
{
    status.wakes++;
    post(CLOCK);
}

// The foreground switches only at job boundaries, with playback stopped
// and no storage transfer in flight. TIMER0 keeps running across the switch.
static word scan_return; // saved profile plus one, zero outside a scan

static int select_profile(word id)
{
    static const uint8_t codes[]={6,5,4,2};
    word code=id==SCAN_PROFILE ? 7 : codes[id];
    pll_result=try_profile(&clock_profiles[id],code);
    if (pll_result!=code) return 0;
    active_profile=id;
    return 1;
}

static int switch_profile(word target,word restore,word timing)
{
    // Keep BB in reset until its next decoder overlay is ready.
    REG(0x401800cc)=0x40004;
    delay_us(5);
    word mask;
    __asm__ volatile("mrs %0,primask\n cpsid i" : "=r"(mask) :: "memory");
    SYSTICK=0;
    // Bit 16 marks a transition even when every response bit is clear.
    switch_ram=(1u<<16)|timing;
    int ok=select_profile(target);
    switch_ram=(1u<<16)|restore_ram;
    if (!ok && !select_profile(restore)) {
        active_pll=0;
        active_profile=254;
        clock_uart_fallback();
    }
    switch_ram=0;
    REG(0xe000e014)=(running_mhz ? running_mhz : 24)*1000-1;
    REG(0xe000e018)=0;
    REG(0xe000ed04)=1u<<25;
    pending|=CLOCK;
    SYSTICK=7;
    __asm__ volatile("dsb\n isb\n msr primask,%0\n isb" :: "r"(mask) : "memory");
    kick();
    clock_report();
    return ok;
}

#include "standby.inc"
#include "playback_clock.inc"

int scan_clock_begin(void)
{
    if (!resume_clocks()) return 0;
    word previous=active_profile;
    if (scan_return || previous>=SCAN_PROFILE) return 0;
    restore_ram=GRF_INTER_CON0&(SYS_RAM|BB_RAM);
    if (!switch_profile(SCAN_PROFILE,previous,PMU_RAM)) return 0;
    scan_return=previous+1;
    return 1;
}

void scan_clock_end(void)
{
    if (!scan_return) return;
    word previous=scan_return-1;
    scan_return=0;
    switch_profile(previous,previous,restore_ram);
}

static word sample, idle_ticks, load_since, cpu_load, bb_percent;
extern word native_state_end[];
void system_info(uint8_t *dst)
{
    uint16_t mhz=initial_mhz;
    word sizes[]={0x70000,(word)native_state_end-0x03020000,(word)stack_top-(word)stack_bottom};
    memcpy(dst,&mhz,2);
    memcpy(dst+2,sizes,sizeof sizes);
}

void system_stats(uint8_t *dst)
{
    word now=native_ms(), sel=REG(0x40180014), sp;
    __asm__ volatile("mrs %0,msp" : "=r"(sp));
    static word peak;
    word used=(word)stack_top-sp;
    const word *p=stack_bottom;
    while ((word)p<sp && *p==CANARY) ++p;
    word high=(word)stack_top-(word)p;
    if (high>peak) peak=high;
    uint16_t mhz[]={running_mhz,REG(0x40180010)&1 ? active_pll : 0};
    uint8_t fields[]={cpu_load,sel>>15&1,1+((sel>>12)&7),1+((sel>>8)&7),
        1+((sel>>4)&7),1u<<((REG(0x40180018)>>8)&3),active_profile,pll_result};
    memcpy(dst,&now,4);
    dst[4]=fields[0];
    memcpy(dst+5,mhz,4);
    memcpy(dst+9,fields+1,7);
    memcpy(dst+16,&used,4);
    memcpy(dst+20,&peak,4);
    dst[24]=bb_percent;
}

static void clock_service(void)
{
    // TIMER0 is independent of CPU frequency. Retain the fractional millisecond.
    word elapsed=(sample-TIME_LEFT)/MS;
    sample-=elapsed*MS;
    word now=status.milliseconds+elapsed;
    status.milliseconds=now;
    if (now-load_since>=1000) {
        word percent=idle_ticks/((now-load_since)*(MS/100));
        cpu_load=percent>100 ? 0 : 100-percent;
        bb_percent=bb_load_percent(now-load_since);
        load_since=now;
        idle_ticks=0;
    }
    if (elapsed>=100) native_log(EV_STALL,0,elapsed);
    for (word i=0; i<JOBS; ++i) {
        word period=jobs[i].period;
        if (period && (int)(now-deadline[i])>=0) {
            // Skip overdue periods without accumulating drift or a callback burst.
            deadline[i]+=((now-deadline[i])/period+1)*period;
            post(jobs[i].event);
        }
    }
}

__attribute__((noinline)) static void idle(void)
{
    if (event_wait()) return;
    // PRIMASK stays set until WFI has observed any arriving interrupt.
    __asm__ volatile("dsb\n wfi\n isb" ::: "memory");
}

// Preboot commits GOOD before retiring the exact delivery. A cleanup I/O
// failure leaves the receipt pending without preventing local playback.
__attribute__((noinline)) static void confirm_startup(void)
{
    if (!BOOT[6]) return;
    int (*ready)(word)=(int (*)(word))BOOT[8];
    if (!native_storage_ready()) trap();
    int result=ready(0);
    if (!result) trap();
    // Preboot restores the LED pins, gates GPIO0 and stops TIMER0 on promotion.
    REG(0x401800a4)=1u<<20;
    start_timer();
    if (result==2) native_failure(EV_STORAGE,5,BOOT[1]);
}

__attribute__((used,noreturn)) static void run(const volatile word *boot)
{
    guard[0]=CANARY;
    guard[1]=~CANARY;
    SYSTICK=0;
    REG(0xe000ed04)=(1u<<25)|(1u<<27); // clear pending SysTick and PendSV
    for (word i=0; i<2; ++i) {
        REG(0xe000e180+4*i)=~0u;
        REG(0xe000e280+4*i)=~0u;
    }
    VTOR=(word)vectors;
    __asm__ volatile("dsb\n isb" ::: "memory");
    if (boot!=BOOT || boot[0]!=FULL_MAGIC || boot[1]>1 || !boot[2] ||
        !(boot[8]&1) || (boot[6] && boot[6]!=OTA_TRIAL)) trap();

    // Preserve GPIO2 A6 asserted by preboot.
    REG(0x50030000)|=64;
    REG(0x50030004)|=64;
    status.release=boot[2];
    status.crc=boot[3];
    status.slot=boot[1];
    start_log();
    native_stage(NS_ENTRY);
    start_timer();
    playback_clock();
    native_stage(NS_TIMER);
    app_start();
    confirm_startup();
    archive_fault();
    sample=TIME_LEFT;
    for (word i=0; i<JOBS; ++i) deadline[i]=jobs[i].period;
    pending=CLOCK;
    REG(0xe000e014)=(running_mhz ? running_mhz : 24)*1000-1;
    REG(0xe000e018)=0;
    SYSTICK=7;
    status.magic=0x31434e4c; // LNC1
    native_stage(NS_LOOP);
    for (;;) {
        __asm__ volatile("cpsid i" ::: "memory");
        word work=pending;
        pending=0;
        if (!work) {
            word before=TIME_LEFT;
            idle();
            idle_ticks+=before-TIME_LEFT;
        }
        __asm__ volatile("cpsie i\n isb" ::: "memory");
        if (guard[0]!=CANARY || guard[1]!=~CANARY) trap();
        if (!work) continue;
        status.turns++;
        if (work&CLOCK) clock_service();
        for (word i=0; i<JOBS; ++i)
            if (work&jobs[i].event) jobs[i].service();
    }
}

__attribute__((naked,noreturn)) void native_entry(void)
{
    __asm__("cpsid i\n movs r1,#0\n msr control,r1\n isb\n"
            "ldr r2,=stack_top\n msr msp,r2\n msr basepri,r1\n msr faultmask,r1\n"
            "ldr r3,=stack_bottom\n ldr r12,=0x534b4e4c\n"
            "1: str r12,[r3],#4\n cmp r3,r2\n blo 1b\n b run");
}
