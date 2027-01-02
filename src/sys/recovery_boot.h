/* Entry, handoff and I/O glue for the full A/B preloader. */
#define AIRCR REG(0xE000ED0C)
#define ID_OFFSET 0x54034u

__attribute__((section(".identity"), used)) static const volatile word identity = 0;
static volatile entry boot_vectors[64] __attribute__((aligned(256)));
static volatile word outcome;

/* No application is running to service POWER between installation steps.
   As in Native power_down(), a charger can keep the CPU alive. */
static void power_off_for_card(void)
{
    show(0);
    REG(0x50010040) = 0x0c000000;  /* GPIO2 A5, POWER input */
    REG(0x50030004) &= ~32u;
    REG(0x50030000) &= ~64u;       /* GPIO2 A6, power hold */
    __asm__ volatile ("dsb" ::: "memory");
    while (REG(0x50030050) & 32) hold_led(0, 10);
    for (word held = 0; held < 10;) {
        hold_led(0, 10);
        held = (REG(0x50030050) & 32) ? held + 1 : 0;
    }
    REG(0x50030000) |= 64;
}

__attribute__((noreturn)) static void stop(word result)
{
    if (result==FAULT) {
        log_enabled=0;
        record(B_FAULT,REG(0xe000ed28),REG(0xe000ed2c));
    } else {
        if (result!=RESTORED && result!=READY_FOR_CARD) record(B_FAILURE,B_STOP,result);
        checkpoint(B_STOP,result,card_error);
    }
    if (result == RESTORED || result >= NEED_NATIVE) end_update_io();
    if (result == READY_FOR_CARD) hold_led(0, 250);
    if (result == CARD_LEFT) {
        hold_led(RED, 2000);
        hold_led(0, 250);
    }
    if (result == RESTORED || result == READY_FOR_CARD) success_led();
    else error_led();
    outcome = result;
    if (result == RESTORED || result == READY_FOR_CARD || result == NEED_NATIVE || result == CARD_LEFT) {
        /* GPIO output latches can survive a warm reset. */
        if (result == RESTORED) show(0);
        else power_off_for_card();
        __asm__ volatile ("dsb" ::: "memory");
        AIRCR = 0x05FA0004;
    }
    for (;;) __asm__ volatile ("wfi");
}

#include "full_boot.h"

__attribute__((noreturn)) static void application(void)
{
    select_application();
    stop(NEED_NATIVE);
}

static void boot_fault(void) { stop(FAULT); }
/* Initial vectors must be usable even before the low copy is complete. */
static void early_fault(void) { for (;;) __asm__ volatile ("wfi"); }

static void boot_init(void)
{
    boot_vectors[1] = early_fault;
    for (word i = 2; i < 64; ++i) boot_vectors[i] = boot_fault;
    VTOR = (word)boot_vectors;
    kick();
}

/* Find a complete copy of this build to preserve. No cold-slot hint is assumed.
   Normalize the in-band CRC field to zero exactly as the builder does. */
static int complete_slot(word slot)
{
    word state = 0;
    for (word i = 0; i < COUNT; ++i) {
        if (!slot_io(sector(slot, i), buffer, SLOT_READ)) return -1;
        if (saving_source) retained[i] = target_block(i);
        if (i == ID_OFFSET / BLOCK) {
            if (buffer[ID_OFFSET % BLOCK / 4] != identity) return 0;
            buffer[ID_OFFSET % BLOCK / 4] = 0;
        }
        progress(i * 16);
        state = crc(state);
    }
    return state == identity;
}

static word source_slot(void)
{
    saving_source = 1;
    for (word slot = 0; slot < 2; ++slot) {
        int ok = complete_slot(slot);
        if (ok < 0) break;
        if (ok) {
            saved_slot = slot + 1;
            return slot;
        }
    }
    return ~0u;
}

static word io(word op, word pos, void *data, word bytes)
{
    switch (op) {
    case OPEN: return open_image();
    case CARD_READ: return read_image(pos, data, bytes);
    case BOOT_SLOT: return source_slot();
    case SLOT_READ:
    case SLOT_WRITE:
    case SLOT_COMMIT: return bytes == BLOCK && slot_io(pos, data, op);
    case FINISH:
        if (!restoring && (pos == IO_ERROR || pos == REJECTED || pos == UNKNOWN_SLOT)) {
            /* A rejected card must also prevent staged writes on this boot. */
            card_error = 1;
            {
                end_update_io();
                mmc_ready = 0;
            }
            application();
        }
        if (pos == NORMAL) application();
        stop(pos);
    }
    return 0;
}
