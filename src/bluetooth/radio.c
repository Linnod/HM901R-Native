/* DesignWare UART2 at 115200 baud. RX and TX share IRQ24. */
#include "../core/board.h"
#include "transport.h"
#define UART(offset) (*(volatile unsigned *)(0x400c0000u+(offset)))
#define READ32(addr) (*(volatile const unsigned *)(addr))

RadioTrace radio_trace;
static volatile unsigned seen_status;

// IRQ24 owns RBR and LSR after the first byte. Only the foreground parses.
enum { RX_SIZE=1024, UART_BIT=1u<<24 };
static struct {
    volatile unsigned put, take, fault;
    uint8_t bytes[RX_SIZE];
} rx;
static unsigned active;
int radio_quiet(void)
{
    return active && rx.put==rx.take && (UART(4)&1) && !transport_busy();
}
static struct {
    volatile unsigned put, take;
    unsigned at;
    uint8_t frames[2][64];
    uint8_t length[2];
} tx;

static void mask_uart(void)
{
    *(volatile unsigned *)0xe000e180=UART_BIT;
    __asm__ volatile("dsb\nisb" ::: "memory");
}

void radio_disconnect(void)
{
    if (!active) return;
    mask_uart();
    UART(4)=0;
    *(volatile unsigned *)0xe000e280=UART_BIT;
    rx.take=rx.put;
    tx.take=tx.put;
    tx.at=0;
    active=0;
}

static void receive_fifo(void)
{
    unsigned put=rx.put, take=rx.take;
    for (unsigned n=0;n<32;++n) {
        unsigned usr=UART(0x7c);
        seen_status|=usr;
        if (!(usr&8)) break;
        unsigned lsr=UART(0x14);
        if (lsr&0x9e) {
            rx.fault=(usr<<8)|(lsr&255);
            ++transport_stats.uart_errors;
        }
        unsigned byte=UART(0);
        ++radio_trace.received;
        if (put-take==RX_SIZE) ++transport_stats.dropped;
        else rx.bytes[put++&(RX_SIZE-1)]=byte;
    }
    transport_stats.rx_bytes=radio_trace.received;
    __asm__ volatile("dmb" ::: "memory");
    rx.put=put;
}

static void transmit_fifo(void)
{
    while (tx.take!=tx.put && (UART(0x7c)&2)) {
        UART(0)=tx.frames[tx.take&1][tx.at++];
        ++transport_stats.tx_bytes;
        if (tx.at==tx.length[tx.take&1]) {
            tx.at=0;
            ++tx.take;
        }
    }
    UART(4)=tx.take!=tx.put ? 3 : 1;
}

// Keep the next frame ready while a decoder step runs. Publication and
// the foreground fallback mask only UART2, never DMA or the scheduler.
int radio_pending(void) { return tx.put!=tx.take; }

uint8_t *radio_output(void)
{
    unsigned put=tx.put;
    if (put-tx.take>=2) return 0;
    __asm__ volatile("dmb" ::: "memory");
    return tx.frames[put&1];
}

static void drain(void)
{
    mask_uart();
    transmit_fifo();
    __asm__ volatile("dmb" ::: "memory");
    *(volatile unsigned *)0xe000e100=UART_BIT;
}

void radio_publish(unsigned length)
{
    tx.length[tx.put&1]=length;
    __asm__ volatile("dmb" ::: "memory");
    ++tx.put;
    drain();
}

void radio_irq(void)
{
    receive_fifo();
    if (UART(4)&2) transmit_fifo();
}

void radio_sample(enum RadioPoint point)
{
    // USR exposes FIFO flags without popping RBR. Avoid IIR, LSR and MSR
    // reads here because they can acknowledge pending conditions.
    unsigned *s=radio_trace.sample[point];
    unsigned usr=UART(0x7c)&255;
    unsigned flags=((READ32(0x500100bc)>>10)&3)
        | (((READ32(0x40180084)>>14)&1)<<2)
        | (((READ32(0x401800a0)>>10)&1)<<3)
        | (((READ32(0x401800c0)>>9)&1)<<4)
        | (((READ32(0xe000e100)>>24)&1)<<5)
        | (((READ32(0xe000e200)>>24)&1)<<6)
        | (((READ32(0x50030050)>>4)&1)<<7)
        | (((READ32(0x40160050)>>13)&3)<<8)
        | (((READ32(0x50010040)>>8)&3)<<10)
        | (((READ32(0x50030004)>>4)&1)<<12)
        | (((READ32(0x50030000)>>4)&1)<<13);
    s[0]=native_ms();
    s[1]=(READ32(0x50010004)&65535)|(READ32(0x4018003c)<<16);
    s[2]=flags|((UART(12)&255)<<16)|(UART(4)<<24);
    s[3]=usr|((seen_status&255)<<8)|(transport_stats.tx_bytes<<16);
    radio_trace.config|=1u<<(16+point);
    radio_trace.magic=0x31543255; // U2T1
}

// Stock SYS IMG 47B8A. Only A4 changes, preserving A6 hold and A5 input.
static int radio_line(unsigned high)
{
    volatile unsigned *gpio=(volatile unsigned *)0x50030000;
    const unsigned radio=1u<<4;
    *(volatile unsigned *)0x50010040=0x03000000;
    gpio[1]|=radio;
    if (high) gpio[0]|=radio;
    else gpio[0]&=~radio;
    __asm__ volatile("dsb" ::: "memory");
    return (gpio[1]&radio) && !!(gpio[0]&radio)==high;
}

static unsigned attempts, faults, configured;
static int configure_uart(void)
{
    ++attempts;
    radio_trace.config&=0xfff70000u;
    // Stock UARTInit selector 6, route 0 (IMG 37F36), GPIO0 B5/B6.
    volatile unsigned *cru=(volatile unsigned *)0x40180000;
    volatile unsigned *mux=(volatile unsigned *)0x50010004;
    *(volatile unsigned *)0x500100bc=0x0c000000;
    *mux=0x30001000;
    *mux=0x0c000400;
    cru[0x84/4]=0x40000000;
    cru[0xa0/4]=0x04000000;
    cru[0xc0/4]=0x02000200;
    delay_us(1000);
    cru[0xc0/4]=0x02000000;
    cru[0x3c/4]=0x00800080;
    cru[0x3c/4]=0x003f0000;
    __asm__ volatile("dsb" ::: "memory");
    delay_us(1000);
    UART(0x88)=7;
    delay_us(1000);
    UART(4)=0;
    UART(0xa8)=1;
    UART(0x10)=0;
    UART(0x98)=1;
    UART(0x9c)=0;
    UART(0xa0)=0;
    UART(12)=3;
    UART(12)=0x83;
    // Never access DLL/DLH through the data port unless DLAB latched.
    unsigned error=1;
    if ((UART(12)&255)==0x83) {
        UART(0)=13;
        UART(4)=0;
        unsigned divisor=UART(0)&255;
        divisor|=(UART(4)&255)<<8;
        radio_trace.config|=(1u<<19)|divisor;
        error=divisor==13 ? 0 : 2;
    }
    UART(12)=3;
    UART(0x88)=6;
    if ((UART(12)&255)!=3) error|=4;
    faults|=error;
    configured=!error;
    return configured;
}

void radio_report(void)
{
    native_log(EV_UART_INIT,attempts,faults|(configured<<8)|(clock_mhz()<<16));
}

__attribute__((noinline)) void radio_start(void)
{
    if (configure_uart()) native_stage(NS_UART_READY);

    // Trial policy: run Stock BtModuleReset (IMG 35F72) once per entry.
    int low=radio_line(0);
    unsigned start=native_ticks24();
    native_stage(low ? NS_RADIO_LOW : NS_RADIO_LOW_MISMATCH);
    if (!configured) {
        // Retry with the bridge quiet. A clock change is safe only here.
        for (unsigned i=0; i<2 && !configured; ++i) configure_uart();
        while (!configured && clock_fast_mhz()) {
            faults|=8;
            clock_uart_fallback();
            for (unsigned i=0; i<2 && !configured; ++i) configure_uart();
        }
        native_stage(configured ? NS_UART_READY : NS_UART_FAILED);
    }
    radio_report();
    radio_reset_wait();
    int high=radio_line(1);
    unsigned elapsed=(native_ticks24()-start)/24000u;
    radio_trace.config|=(elapsed>4095 ? 4095 : elapsed)<<20;
    radio_sample(RADIO_START);
    native_stage(high ? NS_RADIO_HIGH : NS_RADIO_MISMATCH);
}

// Recover a bad configuration or BUSY with TX empty and no RX
// for three continuous seconds before the first byte. Keep POWER and
// watchdog service running while A4 is low. Never reset a working session.
int radio_service(unsigned now)
{
    static unsigned since, state, errors, faults_seen, dropped;
    if (active) {
        if (radio_pending() && (UART(0x7c)&2)) drain();
        if (faults_seen!=transport_stats.uart_errors) {
            faults_seen=transport_stats.uart_errors;
            unsigned sample=rx.fault;
            native_log(EV_UART_ERROR,sample&255,sample>>8);
        }
        if (dropped!=transport_stats.dropped) {
            dropped=transport_stats.dropped;
            native_log(EV_UART_DROP,0,dropped);
        }
        return configured;
    }
    if (state==2) {
        if (now-since<1000) return 0;
        configure_uart();
        unsigned ok=radio_line(1);
        state=3;
        radio_report();
        native_log(EV_UART_RECOVERY,ok ? 2 : 4,UART(0x7c)&255);
        radio_sample(RADIO_RUNNING);
        return configured;
    }
    unsigned usr=UART(0x7c)&255;
    // LSR clears sticky errors. Leave the first byte's status to receive_fifo.
    unsigned lsr=(usr&8) ? 0 : UART(0x14)&255;
    unsigned fault=lsr&0x9e;
    if (fault && fault!=errors) {
        faults_seen=++transport_stats.uart_errors;
        native_log(EV_UART_ERROR,lsr,usr);
    }
    errors=fault;
    if (state==3 || radio_trace.received) return configured;
    if ((UART(12)&255)!=3) {
        configured=0;
        faults|=4;
    }
    if (configured && usr!=7) {
        if (state) native_log(EV_UART_STATUS,usr,now-since);
        state=0;
    } else if (!state) {
        state=1;
        since=now;
        native_log(EV_UART_STATUS,usr,0);
    } else if (now-since>=3000 && (!configured || (UART(0x7c)&255)==7)) {
        unsigned ok=radio_line(0);
        native_log(EV_UART_RECOVERY,ok ? 1 : 3,usr);
        since=now;
        state=2;
        return 0;
    }
    return configured;
}

int radio_receive(void)
{
    if (!active) {
        unsigned status=UART(0x7c);
        seen_status|=status;
        if (!(status&8)) return -1;
        receive_fifo();
        active=1;
        *(volatile unsigned char *)0xe000e418=0xc0;
        UART(4)=1;
        *(volatile unsigned *)0xe000e100=UART_BIT;
    }
    unsigned take=rx.take;
    if (take==rx.put) return -1;
    __asm__ volatile("dmb" ::: "memory");
    unsigned byte=rx.bytes[take&(RX_SIZE-1)];
    __asm__ volatile("dmb" ::: "memory");
    rx.take=take+1;
    return (int)byte;
}
