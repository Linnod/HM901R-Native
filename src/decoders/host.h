/* Shared SYS ABI. The resident and each independently linked host overlay
   agree on function types, table size and the clock units. FLAC has its own
   control table because its producer and seek work span foreground turns. */
#pragma once
#include <stdint.h>
#include "codec.h"
#include "../core/journal_events.h"

enum { HOST_BASE=0x03014000u, HOST_CODE_BYTES=0x3000u, BB_CODE_BASE=0x01000000u };

typedef struct {
    int (*read)(void *dst, unsigned bytes);
    int (*seek)(unsigned pos);
    unsigned (*pos)(void);
    unsigned (*size)(void);
    void (*kick)(void);
    unsigned (*ticks24)(void);
    void (*delay_us)(unsigned us);
    void (*failure)(unsigned ev, unsigned code, unsigned detail);
} HostServices;

typedef struct {
    int (*open)(const HostServices *svc, unsigned *rate, unsigned *bits, unsigned *frames);
    int (*seek)(const HostServices *svc, unsigned target_frame);
    int (*decode_next)(const HostServices *svc, unsigned *ready, int *eof);
    void (*pcm_out)(uint32_t *dst, unsigned off, unsigned frames);
} HostApi;

_Static_assert(sizeof(HostServices)==32 && sizeof(HostApi)==16, "SYS overlay ABI");

static inline void host_barrier(void) { __asm__ volatile("dmb" ::: "memory"); }

// TIMER0 runs at 24 MHz even when the foreground clock service is blocked.
// Subtract before scaling. All deadlines fit within one unsigned wrap.
// OGG can issue reverse file requests while SYS waits for the final reply.
static inline int host_wait(const HostServices *svc, const volatile uint32_t *field,
                            unsigned expected, unsigned ms, unsigned codec, unsigned cmd,
                            void (*poll)(const HostServices *))
{
    unsigned start=svc->ticks24();
    while (*field!=expected) {
        if (poll) poll(svc);
        svc->kick();
        if (svc->ticks24()-start>=ms*24000u) {
            svc->failure(EV_RESOURCE,codec,0xee00u|cmd);
            return 0;
        }
    }
    host_barrier();
    return 1;
}

// Command zero identifies a startup timeout. Preserve the post-reset
// settling delay of the AAC and OGG drivers.
static inline int host_start(const HostServices *svc, const volatile uint32_t *magic,
                             unsigned expected, unsigned ms, unsigned codec)
{
    __asm__ volatile("dsb" ::: "memory");
    *(volatile uint32_t *)0x401800ccu=0x40000u;
    if (codec==OGG_ID || codec==AAC_ID) svc->delay_us(5);
    return host_wait(svc,magic,expected,ms,codec,0,0);
}
