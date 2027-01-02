// Audio power, routing, charge indication and shutdown sequences.
#include "battery.h"
#include "volume_steps.h"
#include "i2c.h"
#include "../core/board.h"
#define REG(a) (*(volatile unsigned *)(a))

static unsigned powered, startup_flags;

// MAX17262 VCell uses 78.125 microvolts per count.
#define VCELL_FROM_MV(mv) ((mv) * 64 / 5)
enum {
    VCELL_MIN_VALID = VCELL_FROM_MV(2000),
    VCELL_LOW       = VCELL_FROM_MV(3400),
    VCELL_FULL      = VCELL_FROM_MV(4120),
    VCELL_MAX_VALID = VCELL_FROM_MV(4400),
};

static int battery_ready(void)
{
    static int ready=-1;
    int flags=gauge_word(MAX_FSTAT);
    int valid=flags>=0 && !(flags&1);
    if (ready!=valid) {
        native_log(EV_GAUGE,valid,(unsigned)flags);
        ready=valid;
    }
    return valid;
}

static int read_vcell(void)
{
    return battery_ready() ? gauge_word(MAX_VCELL) : -1;
}

static int bus_byte(unsigned address, unsigned index, unsigned code, unsigned *readback)
{
    return !i2c1_transfer(address,index,code,readback,0);
}

static int write_level(unsigned level)
{
    if (level>VOLUME_MAX) return 0;
    unsigned code=volume_code(level);
    native_log(EV_VOLUME,level,code);
    if (!bus_byte(I2C_VOLUME,0,0,0)) return 0;
    return bus_byte(I2C_VOLUME,1,code,0) && bus_byte(I2C_VOLUME,2,code,0);
}

// SYS 030780E0 argument 0, selected when entering local playback.
// The 0x20 address byte identifies the route device on this bus, not
// a verified part number. Preserve bits outside each Stock mask.
static int update_route(unsigned reg,unsigned mask,unsigned value)
{
    unsigned prior=0;
    if (mask!=255 && !bus_byte(0x20,reg,0,&prior)) return 0;
    return bus_byte(0x20,reg,(prior&~mask)|(value&mask),0);
}

static unsigned configured;
static int select_source(unsigned input)
{
    if (!bridge_restore()) return 0;
    configured=0;
    static const uint8_t setup[][3]={
        {0x2b,255,8},{0x2b,255,0},{0x11,255,0},{0x13,255,0},
        {0x14,255,0x40},{0x30,255,0x23},{0x31,255,0x19},{0x39,255,0xf3},
        {0x3b,255,0xff},{0x40,255,2},{0x45,255,0},{0x47,255,0xa4},
        {0x4d,255,0x37},{0x4e,255,0x72},{0x61,255,8},{0x62,255,1},
        {4,0x70,0x30},{5,15,12},{4,7,6},{6,8,8},{6,4,0},{6,128,0},
        {0x12,255,0xf0},{0x45,32,32},{0x45,32,0},{0x10,2,0},
        {0x10,16,0},{0x10,8,0},{0x10,31,0},{0x10,255,0xc8}
    };
    for (unsigned i=0;i<sizeof setup/sizeof setup[0];++i) {
        const uint8_t *p=setup[i];
        unsigned value=(p[0]==4 && p[1]==7) ? input : p[2];
        if (!update_route(p[0],p[1],value)) return 0;
        if (p[0]==0x2b) delay_us(p[2] ? 10 : 20);
        if (p[0]==0x45 && p[2]==32) delay_us(2000);
    }
    unsigned status,mode;
    if (!bus_byte(0x20,0x70,0,&status) || !bus_byte(0x20,0x4d,0,&mode)) return 0;
    unsigned required=(status&2) ? 0x77 : 0x37;
    if (((required^mode)&64) && !update_route(0x4d,255,required)) return 0;
    native_log(EV_ROUTE,status,required);
    configured=input;
    return 1;
}

// Stock startup overlay IMG 059BBC (RAM 030870C4), SYS 030790F6,
// 03078C14 mode 1. Masked writes preserve the other output latches.
static void settle(unsigned ms)
{
    while (ms) {
        unsigned n=ms>5 ? 5 : ms;
        delay_us(n*1000);
        ms-=n;
    }
}

static int latch(unsigned addr,unsigned mask,unsigned high)
{
    unsigned old=0,actual=0;
    for (unsigned attempt=0;attempt<4 && !old;attempt++)
        if (!bus_byte(addr,1,0,&old)) return 0;
    unsigned next=high ? old|mask : old&~mask;
    if (!bus_byte(addr,1,next,0) || !bus_byte(addr,1,0,&actual)) return 0;
    native_log(EV_EXPANDER,addr,old|(next<<8)|(actual<<16)|(mask<<24));
    return actual==next;
}

static int expander(unsigned addr,unsigned mask,unsigned high)
{
    if (!bus_byte(addr,3,0,0)) return 0;
    settle(20);
    if (!latch(addr,mask,high)) return 0;
    settle(10);
    return 1;
}

// Stock IMG 4C2CC (High) / 4C2F4 (Low). Leave the foreground free during each settle.
// Boot ends in Low. After a partial change the next press requests Low.
static unsigned gain, target, phase, since;
static LedSettings lights;
typedef struct { unsigned at, mode; } LedState;
static LedState gain_led, jack_led, usb_led;
static unsigned tf_lit;

void leds_configure(LedSettings settings)
{
    lights=settings;
}

unsigned gain_state(void)
{
    return powered ? gain : GAIN_UNKNOWN;
}

unsigned gain_request(unsigned desired)
{
    if (!powered) return GAIN_UNKNOWN;
    if (phase) return GAIN_BUSY;
    if (desired>GAIN_HIGH || desired==gain) return gain;
    if (gain==GAIN_UNKNOWN && desired!=GAIN_LOW) return GAIN_UNKNOWN;
    target=desired;
    phase=1;
    return GAIN_BUSY;
}

void gain_poll(unsigned keys)
{
    static const uint8_t masks[2][3]={{2,1,64},{64,2,1}};
    (void)keys;
    if (!phase) return;
    unsigned op=phase-1;
    if (op && native_ticks24()-since < (op&1 ? 20u : 10u)*24000u) return;
    if (op==6) {
        gain=target;
        gain_led.mode=lights.gain_mode;
        gain_led.at=native_ticks24();
        native_log(EV_GAIN,target,0);
        phase=0;
        return;
    }
    unsigned step=op/2;
    unsigned mask=masks[target][step];
    // Bits 0/1 drive the lamps. Bit 6 always follows the requested gain.
    int high=mask==64 ? target==GAIN_HIGH : lights.gain_mode==LED_OFF || mask!=(1u<<target);
    if ((op&1) ? latch(0x42,mask,high)
                  : bus_byte(0x42,3,0,0)) {
        since=native_ticks24();
        ++phase;
    } else {
        native_log(EV_GAIN,target,phase);
        gain=GAIN_UNKNOWN;
        phase=0;
    }
}

// Startup is still at the minimum level, with the radio and DMA idle.
void gain_restore_high(void)
{
    gain_request(GAIN_HIGH);
    while (phase) {
        gain_poll(0);
        if (phase) settle(1);
    }
}

static unsigned power_begin, power_step, power_elapsed;
static void mark_power(unsigned step)
{
    power_step=step;
    native_log(EV_AUDIO_POWER,step,(native_ticks24()-power_begin)/24000u);
}

static unsigned startup_volume(unsigned index,unsigned code)
{
    unsigned flags=0, shift=index*8;
    unsigned error=i2c1_transfer(I2C_VOLUME,index,code,0,&flags);
    startup_flags=(startup_flags&~(255u<<shift))|(flags<<shift);
    return error;
}

// Only retry the startup selector, never either channel or an unconfirmed
// STOP. All three acknowledgements are required before continuing.
static int initial_level(void)
{
    static const unsigned waits[]={50,250,750};
    unsigned code=volume_code(0);
    native_log(EV_VOLUME,0,code);
    for (unsigned i=0;;i++) {
        unsigned error=startup_volume(0,0);
        if (!error) return !startup_volume(1,code) && !startup_volume(2,code);
        if (error!=I2C_NACK || i>=sizeof waits/sizeof waits[0]) return 0;
        native_log(EV_LEVEL_RETRY,i+1,waits[i]);
        settle(waits[i]);
        mark_power(28);
    }
}

static int board_start(void)
{
    // Stock asserts A4 before source selection. UART2 and the full
    // low/high radio reset follow the audio sequence.
    REG(0x50010040)=0x03000000;
    REG(0x50030000)|=16;
    REG(0x50030004)|=16;
    // GPIO2 A1 high, A2 low.
    // A5, A6, UART2 and the loader's status LEDs retain their state.
    REG(0x50010040)=0x003c0000;
    REG(0x50030000)=(REG(0x50030000)&~4u)|2;
    REG(0x50030004)|=6;
    REG(0x50010040)=0xc0000000;
    REG(0x50030000)&=~128u;
    REG(0x50030004)|=128;
    REG(0x50010004)=0xc0000000;
    REG(0x50010008)=0xc00000;
    REG(0x40160000)|=0x88000;
    REG(0x40160004)|=0x88000;
    native_log(EV_GPIO,2,REG(0x50030000));
    native_log(EV_GPIO,0,REG(0x40160000));
    if (!select_source(7)) return 0;
    // Address byte, bit, value, additional delay after the standard 20/10 ms.
    static const struct { uint8_t addr,mask,high; uint16_t wait; } steps[]={
        {0x46,2,1,200},{0x46,4,1,200},{0x42,128,1,700},
        {0x46,128,1,0},{0x42,16,1,0},{0x4a,1,1,0},{0x4a,4,1,0},
        {0x4a,32,1,0},{0x42,4,1,0},
        {0x46,1,1,0},{0x46,8,0,0},{0x46,32,1,0},{0x46,64,1,0},
        {0x4a,8,0,0},{0x42,32,1,10},{0x42,8,1,10},
        {0x4a,64,0,100},{0x4a,128,1,100},{0x4a,64,1,100},{0x4a,128,1,100},
        // Keep the lamps dark until session restore selects the policy.
        {0x46,16,1,10},{0x4a,1,1,100},{0x42,16,0,10},
        {0x46,1,1,0},{0x42,2,1,0},{0x42,1,1,0},{0x42,64,0,0}
    };
    for (unsigned i=0;i<sizeof steps/sizeof steps[0];i++) {
        if (i==9) {
            REG(0x50010040)=0x00c00000;
            REG(0x50030000)|=8;
            REG(0x50030004)|=8;
            native_log(EV_GPIO,2,REG(0x50030000));
        }
        if (i==13) {
            REG(0x50010044)=0x00f00000;
            REG(0x50030000)|=0xc00;
            REG(0x50030004)|=0xc00;
            native_log(EV_GPIO,2,REG(0x50030000));
        }
        if (i==23) {
            mark_power(28);
            // Stock SYS 03077EC2, argument 0x280. Start at volume level 0.
            if (!update_route(9,255,0x28) || !update_route(8,15,0) ||
                !initial_level()) return 0;
        }
        mark_power(i+1);
        if (!expander(steps[i].addr,steps[i].mask,steps[i].high)) return 0;
        settle(steps[i].wait);
    }
    return 1;
}

__attribute__((noinline)) void audio_power_start(void)
{
    power_begin=native_ticks24();
    mark_power(0);
    powered=board_start();
    if (powered) mark_power(29);
    else {
        power_elapsed=(native_ticks24()-power_begin)/24000u;
        native_failure(EV_POWER_ERROR,power_step|(i2c1_blocked()<<7),power_elapsed);
    }
}

// Keep the boot result in the short retained page even after a long scan.
void audio_summary(void)
{
    native_log(EV_AUDIO_SUMMARY,power_step,startup_flags|(powered<<24)|(i2c1_blocked()<<25));
}

int output_level(unsigned level)
{
    if (!powered) {
        native_log(EV_POWER_ERROR,power_step|(i2c1_blocked()<<7),power_elapsed);
        return 0;
    }
    return write_level(level);
}

int local_source(void)
{
    return powered && (configured==6 || select_source(6));
}

int bluetooth_source(void)
{
    return powered && (configured==7 || select_source(7));
}


int usb_present(void) { return (REG(0x500100e8)>>1)&1; }

// Keep Current and QH together even when the main event ring wraps.
static int battery_sample(unsigned now, enum BatterySample reason)
{
    static unsigned last;
    if ((reason==USB_INTERVAL || reason==LOCAL_INTERVAL) && now-last<10000u) return 1;
    last=now;
    unsigned flags=reason | (usb_present()<<6) | ((REG(0x50030000)&4)<<3);
    int current=battery_ready() ? gauge_word(MAX_CURRENT) : -1;
    int qh=current>=0 ? gauge_word(MAX_QH) : -1;
    if (qh<0) native_log(EV_BATTERY_SAMPLE,flags|128,0);
    else native_log(EV_BATTERY_SAMPLE,flags,(unsigned)current | ((unsigned)qh<<16));
    return qh>=0;
}

// Stock 47C72 / 47CA8. GPIO0 C7 and D1 are active low. Preserve the
// source pins and the CHARGE key when acquiring the LEDs after preboot.
enum { RED=1u<<23, GREEN=1u<<25, LEDS=RED|GREEN };
static unsigned edges, led_at, indication, full_samples, blocked, inhibited;
int charge_complete(void) { return indication==GREEN; }

static void inhibit(unsigned active)
{
    if (active) REG(0x50030000)|=4;
    else REG(0x50030000)&=~4u;
}

static void charge_light(unsigned color)
{
    /* The loader may have left either active-low LED on across reset. */
    static unsigned shown=~0u;
    if (color==shown) return;
    shown=color;
    REG(0x40160000)=(REG(0x40160000)|LEDS)&~color;
    REG(0x40160004)|=LEDS;
    REG(0x50010008)=0xc0000000;
    REG(0x5001000c)=0x000c0000;
}

void charge_route(unsigned now, enum BatterySample reason)
{
    battery_sample(now,reason);
}

void charge_poll(unsigned now, enum ChargeMode mode, unsigned keys)
{
    unsigned vbus=usb_present();
    int eligible=mode!=CHARGE_OFF && powered && vbus;
    unsigned setting=charge_setting();
    if (blocked!=setting) {
        blocked=setting;
        edges=blocked ? 2 : 4;
        led_at=now;
    }
    unsigned active=eligible && blocked;
    if (active!=inhibited) {
        if (active) battery_sample(now,PROBE_BEGIN);
        inhibit(active);
        inhibited=active;
        if (!active) battery_sample(now,PROBE_END);
    } else if (eligible) {
        battery_sample(now,mode==CHARGE_USB ?
            (keys==0x800 ? USB_CHARGE_LONG : USB_INTERVAL) : LOCAL_INTERVAL);
    }
    if (!eligible || active) indication=full_samples=0;
    // A dark lead-in separates the acknowledgement from the steady LED.
    if (edges && now-led_at>=150) {
        led_at=now;
        --edges;
    }
    unsigned color=edges ? (edges&1 ? GREEN : 0) : indication;
    charge_light(lights.charge_led ? color : 0);
}

// Stock 32D60 and 4C31C. Ignore invalid samples and require sustained
// low VCell. Positive charging current with VBUS suppresses the count.
int low_battery(unsigned now)
{
    static unsigned last, count;
    if (now-last<1000) return 0;
    last=now;
    int v=read_vcell();
    int measure=usb_present() && v>=VCELL_MIN_VALID && v<=VCELL_MAX_VALID;
    int current=measure ? gauge_word(MAX_CURRENT) : 0;
    // A high voltage alone occurs during taper. Require ten quiet samples
    // near the observed endpoint before showing green (20 mA, 4.12 V).
    indication=0;
    int valid=measure && current>=0 && !inhibited;
    int raw=(int16_t)current;
    if (valid && v>=VCELL_FULL && raw>=-128 && raw<=128) {
        if (full_samples<10) ++full_samples;
        if (full_samples==10) indication=GREEN;
    } else {
        full_samples=0;
        if (valid && raw>128) indication=RED;
    }
    if (v<VCELL_MIN_VALID || v>VCELL_LOW || current<0 || (int16_t)current>0)
        count=0;
    else if (++count>=21) return 1;
    return 0;
}

// SYS 4C064 and 4C166. The radio shares A4 with the source sequence.
int switch_input(int usb)
{
    configured=0;
    REG(0x50030000)|=0xc00;
    // A4 resets the radio. A3 is only the active-low USB DAC indicator.
    usb_led.mode=LED_OFF;
    REG(0x50030000)|=8;
    if (usb) REG(0x50030000)&=~16u;
    else {
        REG(0x50030000)=(REG(0x50030000)&~128u)|24;
    }
    int ok=expander(0x4a,8,0);
    if (usb) {
        REG(0x40160000)&=~0x88000u;
        settle(20);
        REG(0x50030000)|=128;
    } else REG(0x40160000)|=0x88000;
    if (!ok || !select_source(usb ? 5 : 7)) return 0;
    if (usb && lights.usb_mode!=LED_OFF) {
        REG(0x50030000)&=~8u;
        usb_led.mode=lights.usb_mode;
        usb_led.at=native_ticks24();
    }
    return 1;
}

// Stock 4BFA0..4C064, 48398 and 483CC. A selector encodes the expander
// and bit, bit 5 sets the latch, bit 6 adds 10 ms and bit 7 adds 100 ms.
#define PIN(chip,bit,on) (((chip)<<3)|(bit)|((on)<<5))
#define A(bit,on) PIN(0,bit,on)
#define B(bit,on) PIN(1,bit,on)
#define C(bit,on) PIN(2,bit,on)
static const uint8_t address[]={0x46,0x4a,0x42};
static int sequence(const uint8_t *steps,unsigned n)
{
    for (unsigned i=0;i<n;i++) {
        unsigned v=steps[i];
        if (!expander(address[(v>>3)&3],1u<<(v&7),v&32)) return 0;
        settle(v&128 ? 100 : v&64 ? 10 : 0);
    }
    return 1;
}

#define D(x) (64|(x))
#define L(x) (128|(x))
static unsigned jack=1;
unsigned output_route(void) { return jack; }

// Stock 33F5C releases these four active-low lines independently of
// the audio route. Use only the asserted line, never replay a route.
static const uint8_t output_pins[]={B(2,0),B(0,0),B(5,0),C(2,0)};

// The millisecond clock is sampled before the blocking route sequence.
// Measure from the completed switch on TIMER0. Even the longest timeout
// is much shorter than one counter cycle. Expired timers stay disarmed.
static unsigned led_mode(unsigned requested,LedState led)
{
    if (requested!=LED_TIMED) return requested;
    return led.mode==LED_TIMED && native_ticks24()-led.at<24000000u*lights.duration_s
        ? LED_TIMED : LED_OFF;
}

// All three expanders are already outputs. Update just the LED latch
// on an edge, without replaying the routing delays or blocking playback.
void leds_poll(int rebuilding)
{
    if (!powered) return;
    if (usb_led.mode && !led_mode(lights.usb_mode,usb_led)) {
        REG(0x50030000)|=8;
        usb_led.mode=LED_OFF;
    }
    unsigned now=native_ms();
    static unsigned failed, retry_at;
    if (phase || i2c1_blocked() || (failed && now-retry_at<500)) return;
    failed=0;
    unsigned g=led_mode(lights.gain_mode,gain_led);
    unsigned j=led_mode(lights.output_mode,jack_led);
    unsigned tf=rebuilding && lights.library_led;
    if (gain<=GAIN_HIGH && g!=gain_led.mode) {
        if (latch(0x42,1u<<gain,!g)) gain_led.mode=g;
        else failed=1;
    }
    if (j!=jack_led.mode) {
        unsigned pin=output_pins[jack];
        if (latch(address[pin>>3],1u<<(pin&7),!j)) jack_led.mode=j;
        else failed=1;
    }
    if (tf!=tf_lit) {
        if (latch(0x46,1,!tf)) tf_lit=tf;
        else failed=1;
    }
    if (failed) retry_at=now;
}

int select_output(unsigned route,int retry)
{
    // Keep Stock's order and delays for adjacent routes. Release the other
    // selectors before configuring the target, then assert only that output.
    static const uint8_t release[][3]={
        {B(0,1),B(5,1),C(2,1)}, {B(5,1),C(2,1),B(2,1)},
        {B(2,1),B(0,1),C(2,1)}, {B(5,1),B(2,1),B(0,1)}
    };
    static const uint8_t pulse[][4]={
        {L(B(6,1)),L(B(7,0)),L(B(6,1)),L(B(7,1))},
        {L(B(6,0)),L(B(7,1)),L(B(6,1)),L(B(7,1))}
    };
    if (route>3) return 0;
    if (retry) {
        // A failed readback may have left a selector or a pulse asserted.
        static const uint8_t reset[]={B(0,1),B(2,1),B(5,1),C(2,1),L(B(6,1)),L(B(7,1))};
        if (!sequence(reset,sizeof reset)) return 0;
    } else if (!sequence(release[route],3)) return 0;
    if (route==3) {
        // Stock enters Line Out from 4.4 mm, where C3 is already low.
        static const uint8_t line[]={D(C(3,0)),D(C(4,1)),D(A(4,0)),D(C(7,0))};
        unsigned skip=jack==2 && !retry;
        if (!sequence(line+skip,sizeof line-skip)) return 0;
    } else {
        // Only the Stock 3 -> 0 path restores C7 and A4 after Line Out.
        unsigned skip=jack!=3 && !retry;
        const uint8_t phones[]={D(C(7,1)),D(C(5,1)),D(C(4,0)),D(C(3,route!=2))};
        static const uint8_t a4=D(A(4,1));
        if (!sequence(phones+skip,sizeof phones-skip)) return 0;
        if (route<2 && !sequence(pulse[route],4)) return 0;
        if (!skip && !sequence(&a4,1)) return 0;
    }
    uint8_t pin=output_pins[route] | (lights.output_mode==LED_OFF ? 32 : 0);
    if (!sequence(&pin,1)) return 0;
    jack_led.mode=lights.output_mode;
    jack_led.at=native_ticks24();
    jack=route;
    return 1;
}

// Derive the expected latch image from the confirmed route and lamps.
// Match all latches and directions before taking ownership of the rails.
enum { A=0x46, B=0x4a, C=0x42, BAD=0x100 };
static unsigned port_read(unsigned addr,unsigned index)
{
    unsigned x;
    return bus_byte(addr,index,0,&x) ? x : BAD;
}

// Line Out already holds A4 and C7 low and C4 high. Never pulse the
// headphone amplifier or change the selected route during its wake.
static unsigned rail_a(unsigned a)
{
    return jack==3 ? a&~16u : a;
}

static unsigned awake_b(void)
{
    return jack_led.mode && jack!=3 ? 0xf7u & ~(1u<<(output_pins[jack]&7)) : 0xf7u;
}

static unsigned awake_c(void)
{
    unsigned c=jack==3 ? 0x37 : jack==2 ? 0xa7 : 0xaf;
    if (gain==GAIN_HIGH) c|=64;
    if (gain_led.mode) c&=~(1u<<gain);
    if (jack==3 && jack_led.mode) c&=~4u;
    return c;
}

static int shape(unsigned a,unsigned c)
{
    return port_read(A,1)==rail_a(a) && port_read(C,1)==c && port_read(B,1)==awake_b() &&
           port_read(A,3)==0 && port_read(C,3)==0 && port_read(B,3)==0;
}

// Reconcile an ambiguous ACK before retrying. Wait even on a failed transfer.
static int ensure(unsigned addr,unsigned mask,unsigned on,unsigned delay)
{
    for (unsigned i=0;i<3;i++) {
        unsigned v=port_read(addr,1);
        if (v!=BAD && v) {
            if (!!(v&mask)==on || expander(addr,mask,on)) return 1;
            settle(delay+10);
        } else settle(10);
    }
    unsigned v=port_read(addr,1);
    return v!=BAD && v && !!(v&mask)==on;
}

static int port(unsigned addr,unsigned value)
{
    unsigned dir=port_read(addr,3);
    if (!dir) return 1;
    if (dir!=255 || !bus_byte(addr,1,value,0) || port_read(addr,1)!=value ||
        !bus_byte(addr,3,0,0)) return 0;
    settle(20);
    return port_read(addr,3)==0 && port_read(addr,1)==value;
}

int output_can_park(void)
{
    return powered && jack<=3 && gain<=GAIN_HIGH && !phase && !i2c1_blocked() &&
           gain_led.mode!=LED_TIMED && jack_led.mode!=LED_TIMED &&
           shape(0xf7,awake_c());
}

int output_down(unsigned step)
{
    switch (step) {
    case 0:
        return expander(A,128,0) && expander(C,16,1) && shape(0x77,awake_c()|16) &&
               expander(C,128,0) && shape(0x77,(awake_c()|16)&~128u);
    case 1:
        return port_read(A,1)==rail_a(0x77) && expander(A,4,0) && port_read(A,1)==rail_a(0x73);
    case 2:
        return port_read(A,1)==rail_a(0x73) && expander(A,2,0) && port_read(A,1)==rail_a(0x71);
    case 3:
        return port_read(A,1)==rail_a(0x71);
    default: return 0;
    }
}

int output_up(unsigned step,unsigned level)
{
    switch (step) {
    case 0: return ensure(A,2,1,200);
    case 1: return ensure(A,4,1,200);
    case 2: return (port_read(A,1)&6)==6 && port(C,(awake_c()|16)&~128u) && port(B,awake_b()) &&
                   ensure(C,128,jack!=3,700);
    case 3:
        if (!ensure(A,128,1,0) || !output_level(0) || !ensure(C,16,jack==3,10)) return 0;
        settle(10);
        if (!shape(0xf7,awake_c()) || !output_level(level)) return 0;
        configured=0;
        return 1;
    default: return 0;
    }
}

void output_shutdown(void)
{
    // A parked board needs no second level write or power cycle on shutdown.
    if (port_read(A,1)==rail_a(0x71)) powered=0;
}

int reboot_power_ready(void)
{
    int v=read_vcell();
    return v>VCELL_LOW && v<=VCELL_MAX_VALID;
}

// Stock 48680 shutdown. Only an explicit warm reset retains POWERHOLD.
void power_down(int reboot)
{
    charge_light(0);
    lights.output_mode=LED_OFF;
    static const uint8_t off[]={A(7,0),C(4,1),B(0,1),B(2,1),A(6,1),B(5,1),C(2,1),A(0,1)};
    if (powered && !i2c1_blocked()) {
        write_level(0);
        if (jack==3) select_output(0,0);
        sequence(off,sizeof off);
    }
    REG(0x50030000)=(REG(0x50030000)|0xc08)&~0x90u;
    if (powered && !i2c1_blocked()) {
        expander(0x42,2,1);
        expander(0x42,1,1);
        expander(0x42,128,0);
        settle(1000);
        expander(0x46,4,0);
        settle(1000);
        expander(0x46,2,0);
        settle(1000);
    }
    if (!reboot) {
        REG(0x50030000)&=~64u;
        __asm__ volatile("dsb" ::: "memory");
        // External power may keep the CPU alive. As at 4EA26, require
        // release then a fresh POWER press before entering preboot again.
        while (REG(0x50030050)&32) settle(10);
        for (unsigned held=0;held<10;) {
            settle(10);
            held=(REG(0x50030050)&32) ? held+1 : 0;
        }
        REG(0x50030000)|=64;
    }
    __asm__ volatile("dsb" ::: "memory");
    REG(0xe000ed0c)=0x05fa0004;
    __asm__ volatile("dsb" ::: "memory");
    for (;;) __asm__ volatile("wfi");
}
