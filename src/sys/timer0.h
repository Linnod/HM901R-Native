#pragma once
/* Stock 3072E..30856 and 3165A select oscillator / 1 for TIMER0.
   Use the low half of the 64-bit down-counter, interrupts disabled.
   Unlike a CPU delay this does not depend on the boot PLL. */
#define TIME_LEFT REG(0x400E0008)
#define TIMER_CONTROL REG(0x400E0010)
enum { MS = 24000 };

static void start_timer(void)
{
    REG(0x40180080) = 1u << 27; // TIMER0
    REG(0x401800A0) = 1u << 30; // Timer bus
    REG(0x401800C4) = 1u << 20; // Release TIMER0 reset
    REG(0x4018001C) = 0x009F0000;
    __asm__ volatile ("dsb" ::: "memory");
    TIMER_CONTROL = 0;
    REG(0x400E0000) = ~0u;
    REG(0x400E0004) = ~0u;
    TIMER_CONTROL = 1;
}
