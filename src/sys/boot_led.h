/* Stock IMG 47C72 / 47CA8 use GPIO0 C7 and D1, active low.
   The clock and mux registers have upper-half write enables. Leave
   power hold, charger control, audio routing and all other pins alone. */
#define LED_DR REG(0x40160000)
#define LED_DDR REG(0x40160004)
#define MUX_C REG(0x50010008)
#define MUX_D REG(0x5001000C)
#define GPIO_GATE REG(0x401800A4)
enum { RED=1u<<23, GREEN=1u<<25, LEDS=RED|GREEN, GATE=1u<<4,
       C7=3u<<14, D1=3u<<2 };
struct pins { word clock, data, direction, c, d; };

static void show(word light)
{
    LED_DR=(LED_DR & ~LEDS) | (LEDS & ~light);
}

static struct pins acquire(void)
{
    struct pins saved;
    saved.clock=GPIO_GATE & GATE;
    if (saved.clock) {
        GPIO_GATE=GATE<<16;
        __asm__ volatile("dsb" ::: "memory");
        for (volatile word i=0;i<32;i++) {}
    }
    saved.data=LED_DR & LEDS;
    saved.direction=LED_DDR & LEDS;
    saved.c=MUX_C & C7;
    saved.d=MUX_D & D1;
    show(0);
    LED_DDR |= LEDS;
    MUX_C=(word)C7<<16;
    MUX_D=D1<<16;
    return saved;
}

#include "timer0.h"

static word phase, light, last_change;

static void restore_led(struct pins saved)
{
    phase = 0;
    TIMER_CONTROL = 0;
    MUX_C=((word)C7<<16) | saved.c;
    MUX_D=(D1<<16) | saved.d;
    LED_DDR=(LED_DDR & ~LEDS) | saved.direction;
    LED_DR=(LED_DR & ~LEDS) | saved.data;
    __asm__ volatile("dsb" ::: "memory");
    if (saved.clock) GPIO_GATE=(GATE<<16) | GATE;
}

static void progress(word sectors)
{
    (void)sectors;
    kick();
    if (phase && last_change - TIME_LEFT >= 250 * MS) {
        last_change = TIME_LEFT;
        light ^= phase;
        show(light);
    }
}

static void indicate(word mask, word color)
{
    phase = mask;
    last_change = TIME_LEFT;
    show(light = color);
}

static void validating(void) { indicate(GREEN, GREEN); }
static void writing(void) { indicate(LEDS, RED); }

static void hold_led(word color, word ms)
{
    indicate(0, color);
    // A non-running oscillator must not strand the loader.
    for (word n = 16 * LIMIT; n && last_change - TIME_LEFT < ms * MS; n--) kick();
}

static void success_led(void) { hold_led(GREEN, 2000); }

static void error_led(void)
{
    for (word i = 0; i < 3; i++) {
        hold_led(RED, 80);
        hold_led(0, 80);
    }
}
