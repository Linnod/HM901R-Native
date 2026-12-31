// Park only from profile 0 with the decoder closed. SYS and UART2 stay
// alive on xin24m. HIGH loses its contents, so BB stays in reset until
// the next decoder open loads its overlay.
#define MODE_CON REG(0x40180010)
#define SEL REG(0x40180014)
#define APLL0 REG(0x40180000)
#define APLL1 REG(0x40180004)
#define CLKSEL7 REG(0x40180030)
#define PD (1u<<14)
#define LOCK (1u<<10)
#define LOAD REG(0xe000e014)
#define VAL REG(0xe000e018)
enum { CAL=4, DATA=0x3ff, HIGH=0x1f0f, BOX=4 };
#define GATE(n) REG(0x40180080u+4u*(n))
#define BB_RESET (REG(0x401800cc)&4u)
#define PWR_REQ REG(0x5002000c)
#define PWR_STAT REG(0x50020010)
#define RST(n) REG(0x401800c0u+4u*(n))

// Record ownership before each first write. On a failed readback the
// next wake can retry from the last confirmed step.
static struct {
    unsigned attempted,sys,high,pll,cards;
    unsigned resets,gates,cal,data,bus,box;
} sleep_clock;

static void tick_period(unsigned cycles)
{
    SYSTICK=0;
    LOAD=cycles-1;
    VAL=0;
    SYSTICK=7;
    __asm__ volatile("dsb\n isb" ::: "memory");
}

static void select_field(unsigned mask,unsigned value)
{
    SEL=mask<<16|value;
    __asm__ volatile("dsb\n isb" ::: "memory");
}

static int crystal(int low)
{
    unsigned mask;
    __asm__ volatile("mrs %0,primask\n cpsid i" : "=r"(mask) :: "memory");
    SYSTICK=0;
    if (low) {
        select_field(8,8);
        if ((SEL&65535)==0x1009 && (MODE_CON&17)==1 && measure_cpu()==12)
            select_field(7,3);
    } else {
        // Restore /2 before selecting the 288 MHz parent.
        if ((SEL&7)!=1) select_field(7,1);
        if ((SEL&7)==1) select_field(8,0);
    }
    unsigned sel=SEL&65535, measured=measure_cpu();
    running_mhz=((sel&8) ? 24u : 288u)/((sel&7)+1);
    int ok=sel==(low ? 0x100b : 0x1001) && (MODE_CON&17)==1 && measured==running_mhz;
    active_profile=ok && !low ? 0 : 254;
    tick_period(1000*running_mhz);
    __asm__ volatile("msr primask,%0\n isb" :: "r"(mask) : "memory");
    return ok;
}

static unsigned gates(void)
{
    unsigned hi=GATE(4);
    return (GATE(3)&DATA)|((hi&15)<<10)|((hi&0x1f00)<<6)|
           ((GATE(0)&CAL)<<17)|((GATE(9)&BOX)<<18)|(BB_RESET<<19);
}

static int masked(volatile unsigned *addr,unsigned mask,unsigned value)
{
    *addr=(mask<<16)|(value&mask);
    __asm__ volatile("dsb\n isb" ::: "memory");
    return !((*addr^value)&mask);
}
#define gate(n,m,v) masked(&GATE(n),m,v)
#define reset_field(n,m,v) masked(&RST(n),m,v)

static unsigned high_resets(void)
{
    return (RST(1)&0x4000)|(RST(2)&15)|(RST(3)&0xc0);
}

// Keep the core reset asserted. Match the Stock mailbox, RAM, bridge
// and matrix order, also holding HIFIACC and DMAC2 across the power loss.
static int hold_high(void)
{
    return reset_field(1,0x4000,~0u) && reset_field(2,4,~0u) &&
           reset_field(3,0xc0,~0u) && reset_field(2,11,~0u) &&
           high_resets()==0x40cf && BB_RESET;
}

static int release_high(void)
{
    return reset_field(3,0x40,sleep_clock.resets) && reset_field(2,7,sleep_clock.resets) &&
           reset_field(2,8,sleep_clock.resets) && reset_field(3,0x80,sleep_clock.resets) &&
           reset_field(1,0x4000,sleep_clock.resets) && high_resets()==sleep_clock.resets && BB_RESET;
}

static int high_state(unsigned off)
{
    return (PWR_REQ&2)==off*2 && (PWR_STAT&2)==off*2;
}

static int power_high(unsigned off)
{
    if (off && (!BB_RESET || high_resets()!=0x40cf || gates()!=0x3fffff)) return 0;
    __asm__ volatile("dsb" ::: "memory");
    PWR_REQ=(PWR_REQ&~2u)|(off<<1);
    __asm__ volatile("dsb\n isb" ::: "memory");
    // Bound a failed handshake without blocking the foreground indefinitely.
    // Check an independent status word twice before allowing any HIGH access.
    for (unsigned i=0;i<5;i++) {
        delay_us(1000);
        if (high_state(off)) {
            __asm__ volatile("dsb\n isb" ::: "memory");
            if (high_state(off) && BB_RESET) return 1;
        }
    }
    return 0;
}

static int dma_busy(void)
{
    unsigned reset=RST(3), matrix=RST(2), bus=GATE(9);
    if ((sleep_clock.bus&0x800) || (reset&128)) return 0;
    if (sleep_clock.cal || (sleep_clock.bus&0x1600) || (bus&128) || (reset&64) || (matrix&1)) return 1;
    return REG(0x010703a0)&255;
}

static int high_off(void)
{
    if (!audio_quiet() || (REG(0xe000e100)&(15u<<25)) || !BB_RESET || !high_state(0))
        return 0;
    sleep_clock.cal=GATE(0)&CAL;
    sleep_clock.data=GATE(3)&DATA;
    sleep_clock.bus=GATE(4)&HIGH;
    sleep_clock.box=GATE(9)&BOX;
    if (dma_busy()) return 0;
    unsigned irq;
    __asm__ volatile("mrs %0,primask\n cpsid i\n dsb" : "=r"(irq) :: "memory");
    sleep_clock.resets=high_resets();
    sleep_clock.gates=gates();
    sleep_clock.high=1;
    int ok=BB_RESET && hold_high() && gate(9,BOX,BOX) && gate(3,DATA,DATA) &&
           gate(4,0x090f,HIGH) && gate(4,0x1600,HIGH) && gate(0,CAL,CAL);
    __asm__ volatile("dsb\n isb\n msr primask,%0\n isb" :: "r"(irq) : "memory");
    return ok && power_high(1);
}

static int high_on(void)
{
    return power_high(0) && gate(0,CAL,sleep_clock.cal) &&
           gate(4,0x1600,sleep_clock.bus) && gate(4,0x090f,sleep_clock.bus) &&
           gate(3,DATA,sleep_clock.data) && gate(9,BOX,sleep_clock.box) &&
           gates()==sleep_clock.gates && release_high() && high_state(0);
}

static int normal_pll(void)
{
    return (APLL0&65535)==0x1090 && (APLL1&0xd5ff)==0x9486;
}

static int pll_on(void)
{
    if (APLL1&PD) {
        APLL1=PD<<16;
        __asm__ volatile("dsb\n isb" ::: "memory");
    }
    for (unsigned i=0;i<5 && !normal_pll();i++) delay_us(1000);
    if (!normal_pll() || !normal_pll()) return 0;
    return masked(&MODE_CON,1,1) && (MODE_CON&17)==1 && normal_pll();
}

static int pll_off(void)
{
    unsigned cards=CLKSEL7&0x9f9f;
    if (!normal_pll() || (MODE_CON&17)!=1 || (SEL&65535)!=0x100b ||
        (REG(0x4018003c)&0xbf)!=0x80 || (REG(0x4018001c)&0x9f) ||
        (cards!=0x8080 && cards!=0x8005) || !high_state(1) || gates()!=0x3fffff)
        return 0;
    sleep_clock.pll=1;
    if (!masked(&MODE_CON,1,0) || !normal_pll() || !masked(&APLL1,PD,PD)) return 0;
    for (unsigned i=0;i<5;i++) {
        delay_us(1000);
        if ((APLL1&(LOCK|PD))==PD && !(MODE_CON&17)) return 1;
    }
    return 0;
}

int resume_clocks(void)
{
    if (!sleep_clock.attempted) return 1;
    if (!storage_clocks(0)) return 0;
    for (unsigned i=0;i<3;i++) {
        if (sleep_clock.pll) {
            if (!pll_on()) continue;
            sleep_clock.pll=0;
        }
        if (sleep_clock.sys) {
            if (scan_return || active_pll!=288 || !(MODE_CON&1) || !crystal(0)) continue;
            sleep_clock.sys=0;
        }
        if (sleep_clock.high && !high_on()) continue;
        sleep_clock=(typeof(sleep_clock)){0};
        return 1;
    }
    return 0;
}

int park_clocks(void)
{
    if (!sleep_clock.attempted) {
        if (scan_return || active_profile || active_pll!=288 || running_mhz!=144 ||
            (SEL&65535)!=0x1001 || (MODE_CON&17)!=1 ||
            (SYSTICK&7)!=7 || LOAD!=143999) return 1;
        sleep_clock.attempted=sleep_clock.sys=1;
        if (!crystal(1) || !high_off() || !pll_off()) {
            if (!resume_clocks()) return 0;
            sleep_clock.attempted=1;
            return 1;
        }
    }
    if (sleep_clock.pll && !sleep_clock.cards && !usb_present()) {
        sleep_clock.cards=1;
        if (!storage_clocks(1) && !storage_clocks(0)) return 0;
    }
    return 1;
}

#define SCR REG(0xe000ed10)
#define ICSR REG(0xe000ed04)
#define ENABLE0 REG(0xe000e100)
#define ENABLE1 REG(0xe000e104)
#define PEND0 REG(0xe000e200)
#define PEND1 REG(0xe000e204)
#define GPIO0 ((volatile unsigned *)0x40160000)
#define GPIO2 ((volatile unsigned *)0x50030000)
enum { U2=1u<<24, BANK2=1u<<4, BANK0=1u<<6, KEYS0=0x01600000,
       KEYS2=0x4020, PWRKEY=0x20, EVENT_ON_PENDING=16, TICK_PENDING=1u<<26 };
enum { DIR=1, EN=12, MASK=13, EDGE=14, POL=15, ISR=16, EOI=19, PINS=20 };

typedef struct { unsigned en,mask,edge,pol; } IrqPins;
static void arm_pins(volatile unsigned *g,IrqPins *old,unsigned keys,unsigned high)
{
    old->en=g[EN]; old->mask=g[MASK]; old->edge=g[EDGE]; old->pol=g[POL];
    g[EDGE]=old->edge|keys;
    g[POL]=(old->pol&~keys)|high;
    g[EOI]=keys;
    g[MASK]=old->mask&~keys;
    g[EN]=old->en|keys;
}

static void disarm_pins(volatile unsigned *g,const IrqPins *old,unsigned keys)
{
    g[EN]=old->en;
    g[EOI]=keys;
    g[MASK]=old->mask;
    g[EDGE]=old->edge;
    g[POL]=old->pol;
}

static unsigned keys_held(void)
{
    // C5/C6/D0 and B6 active low. POWER on A5 active high.
    return (~GPIO0[PINS]&KEYS0) | ((GPIO2[PINS]^0x4000)&KEYS2);
}

static unsigned service_ms(void)
{
    unsigned ms=50;
    // Keep the watchdog policy intact. Bound a wait to less than half
    // of the current countdown, conservatively assuming a 24 MHz clock.
    if (!(GATE(8)&0x8000) && !(GATE(0)&16) && !(RST(1)&0x8000) &&
        (REG(0x40120000)&1)) {
        unsigned left=REG(0x40120008);
        while (ms>1 && left<=48000*ms) ms/=2;
    }
    return ms;
}

static int quiet(void)
{
    unsigned mask;
    __asm__ volatile("mrs %0,primask" : "=r"(mask));
    if (!mask || !sleep_clock.pll || running_mhz!=6 || LOAD!=5999 ||
        (SYSTICK&7)!=7 || (SCR&6) || !player_quiet() || !keys_quiet() ||
        !(ENABLE0&U2) || !(ENABLE1&BANK0) || (ENABLE1&BANK2) ||
        (PEND1&BANK2) || !radio_quiet()) return 0;
    return !(GPIO0[EN]&KEYS0) && !GPIO2[EN] && !(GPIO0[DIR]&KEYS0) &&
           !(GPIO2[DIR]&KEYS2) && !keys_held();
}

static int event_wait(void)
{
    if (!quiet()) return 0;
    unsigned ms=service_ms();
    if (ms<2) return 0;
    unsigned scr=SCR;
    SCR=scr|EVENT_ON_PENDING;
    __asm__ volatile("dsb\n isb" ::: "memory");
    if (!(SCR&EVENT_ON_PENDING)) { SCR=scr; return 0; }
    IrqPins a,b;
    arm_pins(GPIO0,&a,KEYS0,0);
    arm_pins(GPIO2,&b,KEYS2,PWRKEY);
    tick_period(6000u*ms);
    // GPIO2 IRQ36 has no resident handler. Keep it disabled in the NVIC.
    // SEVONPEND still signals WFE. Drain the stale event before the final
    // checks. A later edge is latched even between the checks and WFE.
    __asm__ volatile("sev\n wfe\n dsb" ::: "memory");
    if (!(ICSR&TICK_PENDING) && !(PEND0&U2) && !(PEND1&(BANK0|BANK2)) &&
        !keys_held() && (GPIO0[EN]&KEYS0)==KEYS0 && (GPIO2[EN]&KEYS2)==KEYS2) {
        __asm__ volatile("dsb\n wfe\n isb" ::: "memory");
    }
    disarm_pins(GPIO2,&b,KEYS2);
    disarm_pins(GPIO0,&a,KEYS0);
    __asm__ volatile("dsb" ::: "memory");
    REG(0xe000e284)=BANK2;
    SCR=scr;
    tick_period(6000);
    post(CLOCK);
    return 1;
}
