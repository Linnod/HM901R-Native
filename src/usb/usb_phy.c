/* Resident USB PHY control. The storage overlay only runs after a host reset. */
#include "../core/board.h"
#include "usb.h"

// TIMER0 keeps running inside a single foreground poll, unlike native_ms.
__attribute__((noinline)) void usb_mark(unsigned stage)
{
    static unsigned start;
    unsigned stamp=native_ticks24();
    if (stage==USB_VBUS) start=stamp;
    native_log(EV_USB_INIT,stage,(stamp-start)/24);
}

// Stock 0307DA28 and 030628A2. Poll reset before taking the decoder
// window: a power-only cable must leave playback and Bluetooth available.
static volatile unsigned *const otg=(volatile unsigned *)0x60080000;
static volatile unsigned *const cru=(volatile unsigned *)0x40180000;
static volatile unsigned *const grf=(volatile unsigned *)0x50010000;
static int parked_phy;
// Stock 03062530 updates one reset bit per write, in PHY, global,
// OTG order (1, 2, 0). The delay between writes matters on a warm port.
__attribute__((noinline)) static void usb_resets(unsigned value)
{
    volatile unsigned *reset=(volatile unsigned *)0x401800c0;
    *reset=value<<1;
    delay_us(5);
    *reset=value<<2;
    delay_us(5);
    *reset=value;
    delay_us(5);
}

static void usb_settle(void)
{
    delay_us(5000);
    delay_us(5000);
}

static void start_phy(void)
{
    cru[0x80/4]=0x800000;
    cru[0x98/4]=0x4000000;
    usb_resets(0x10000);
    delay_us(5);
    grf[0xb8/4]=0x10000;
    grf[0xb4/4]=0xe0002;
    grf[0x98/4]=0x40004;
    grf[0xb4/4]=0x10000;
    delay_us(205);
    usb_settle();
}

__attribute__((noinline)) int probe_usb(void)
{
    parked_phy=0;
    start_phy();
    grf[0x88/4]=0x0c000c00;
    grf[0x84/4]=0xe01f0003;
    grf[0x8c/4]=0x1c0014;
    grf[0x80/4]=0x70004;
    // Stock 0307F2A4 also resets the core before looking for the first
    // bus reset. A reset inside the storage overlay alone is too late.
    otg[0x804/4]=2;
    unsigned n=10000;
    while (!(otg[0x10/4]>>31)) if (!--n) return 0;
    otg[0x10/4]=1;
    n=10000;
    while (otg[0x10/4]&1) if (!--n) return 0;
    otg[0xe00/4]=15;
    usb_settle();
    otg[0xe00/4]=0;
    otg[8/4]=0x80;
    otg[0x800/4]&=~0x7f3u;
    otg[0x14/4]=~0u;
    otg[0x804/4]=0;
    return 1;
}

// Stock 0307DAAA. Power down the PHY and gate the device controller
// before handing the connector to the separate audio path.
__attribute__((noinline)) void release_usb(void)
{
    otg[0x804/4]=2;
    grf[0xb4/4]=0x10001;
    grf[0xb4/4]=0xe0004;
    grf[0xb8/4]=0x10001;
    grf[0x98/4]=0x40000;
    delay_us(5);
    usb_resets(0x10001);
    cru[0x80/4]=0x800080;
    cru[0x98/4]=0x4000400;
    parked_phy=1;
}

static unsigned phy_fields(void)
{
    return (grf[0xb4/4]&15)|((grf[0xb8/4]&1)<<4)|((grf[0x98/4]&4)<<3);
}

static unsigned usb_gates(void)
{
    return (cru[0x80/4]&128) | (cru[0x98/4]&1024);
}

// Preboot can leave an ungated controller on battery. Only touch DCTL
// with both clocks present. The normal VBUS probe owns the next start.
void park_usb(void)
{
    if (parked_phy || usb_gates() ||
        (cru[0xc0/4]&7) || ((*(volatile unsigned *)0xe000e100 |
        *(volatile unsigned *)0xe000e200)&32)) return;
    unsigned fields=phy_fields();
    if ((fields&~2u)!=32) return;
    unsigned disconnect=otg[0x804/4];
    if ((disconnect&~2u) || usb_present()) return;
    release_usb();
    __asm__ volatile("dsb\n isb" ::: "memory");
    if (usb_gates()!=(128|1024) ||
        (cru[0xc0/4]&7)!=7 || phy_fields()!=21) {
        // Restore only the unplugged state. Do not initialize endpoints
        // or touch the controller through a gate that failed to open.
        for (unsigned n=0;n<3;n++) {
            start_phy();
            if (fields==32) grf[0xb4/4]=0x20000;
            if (usb_gates() ||
                (cru[0xc0/4]&7) || phy_fields()!=fields) continue;
            otg[0x804/4]=disconnect;
            if ((otg[0x804/4]&2)==disconnect) break;
        }
    }
}

int usb_reset_pending(void) { return !!(otg[0x14/4]&4096); }
void usb_detach(void) { otg[0x804/4]=2; }
