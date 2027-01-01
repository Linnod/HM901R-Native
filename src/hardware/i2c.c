// Shared by the MAX17262, audio route, expanders and volume control.
#include "i2c.h"
#include "battery.h"
#include "../core/board.h"

const unsigned char battery_registers[]={
    MAX_REPSOC,MAX_VFSOC,MAX_VCELL,MAX_AVGVCELL,MAX_CURRENT,MAX_AVGCURRENT,
    MAX_REPCAP,MAX_FULLCAPREP,MAX_DESIGNCAP,MAX_FULLCAPNOM,MAX_CYCLES,MAX_TEMP,
    MAX_TTE,MAX_TTF,MAX_FSTAT,MAX_STATUS,MAX_QH,MAX_FULLSOCTHR,MAX_ICHGTERM,
    MAX_VEMPTY,MAX_AGE,MAX_DIETEMP,MAX_VFOCV,MAX_DEVNAME,MAX_CONFIG
};
#define REG(a) (*(volatile unsigned *)(a))

#define BUS ((volatile unsigned *)0x40050000u)
enum { CON, DIVIDER, MRXADDR, MRXRADDR, MTXCNT, MRXCNT, IEN, IPD, TX=0x100/4, RX=0x200/4 };
enum { TRANSMITTED=4, RECEIVED=8, START=16, STOP=32, CLEAR=127, GAUGE=0x6c };
static unsigned missing_stop;

unsigned i2c1_blocked(void) { return missing_stop; }

// I2C1 route 5. The 0003 gauge trace uses 0x12 for each half of CLKDIV.
static void acquire(void)
{
    REG(0x500100bc)=0xc0008;
    REG(0x50010044)=0xc000c00;
    REG(0x50010044)=0x3000300;
    REG(0x401800a0)=0x100000;
    REG(0x401800c4)=0x8000800;
    REG(0x401800c4)=0x8000000;
    BUS[CON]=0;
    unsigned div=clock_mhz()>144 ? (0x12u*clock_mhz()+143u)/144u : 0x12u;
    BUS[DIVIDER]=(div<<16)|div;
    BUS[CON]=1;
}

static void release(void)
{
    REG(0x50010044)=0xc000000;
    REG(0x50010044)=0x3000000;
    REG(0x401800c4)=0x8000800;
    REG(0x401800a0)=0x100010;
}

// CPU interrupts stay enabled. The controller's IRQ sources are masked
// until release so only the foreground consumes IPD.
static unsigned wait_event(unsigned event)
{
    for (unsigned left=65536; left; --left) {
        unsigned flags=BUS[IPD];
        if (flags&I2C_NACK) return I2C_NACK;
        if (flags&event) return 0;
    }
    return event;
}

unsigned i2c1_transfer(unsigned address, unsigned index, unsigned code,
                       unsigned *readback, unsigned *flags)
{
    unsigned detail=index|(readback ? 0x80000000u : code<<8);
    if (missing_stop) {
        native_log(EV_I2C_BLOCKED,address,detail);
        return STOP;
    }
    acquire();
    BUS[IEN]=0;
    BUS[IPD]=CLEAR;
    BUS[CON]=9;
    unsigned error=wait_event(START);
    unsigned volume_tx=!error && !readback && address==I2C_VOLUME;
    if (!error && readback) {
        BUS[CON]=3;
        BUS[IPD]=CLEAR;
        BUS[MRXADDR]=0x01000001|address;
        BUS[MRXRADDR]=0x01000000|index;
        BUS[CON]=0x23;
        BUS[MRXCNT]=2;
        error=wait_event(RECEIVED);
        if (!error) *readback=BUS[RX]&(address==GAUGE ? 65535u : 255u);
    } else if (!error) {
        BUS[IPD]=CLEAR;
        BUS[TX]=address | index<<8 | code<<16;
        BUS[CON]=1;
        BUS[MTXCNT]=address==GAUGE ? 4 : address==I2C_VOLUME && !index ? 2 : 3;
        // SYS 03076C50 waits 500 us before inspecting write completion.
        // On 88 let the short selector transfer finish even on early NACK.
        if (address==I2C_VOLUME) delay_us(500);
        error=wait_event(TRANSMITTED);
    }
    unsigned data_flags=BUS[IPD];
    if (flags) *flags=data_flags&CLEAR;
    if (data_flags&I2C_NACK) error=I2C_NACK;
    // NJU72344 DATA is input only. The ninth bit of each byte is high.
    // Accept the observed 45 only for completed volume writes, never
    // for a bare NACK, a read, a failed START or any other target.
    if (volume_tx && error==I2C_NACK && data_flags==0x45) error=0;
    BUS[IPD]=CLEAR;
    BUS[CON]=0x11;
    // SYS 03076C86 enables only STOP after a NACK. Poll STOP separately
    // with a deadline. Neither a NACK nor elapsed time releases the bus.
    unsigned start=native_ticks24(), first=BUS[IPD], ipd=first;
    for (unsigned left=65536; !(ipd&STOP) && left; --left) {
        if (native_ticks24()-start>=5000u*24) break;
        ipd|=BUS[IPD];
    }
    ipd|=BUS[IPD];
    unsigned elapsed=(native_ticks24()-start)/24;
    if (ipd&I2C_NACK) error=I2C_NACK;
    unsigned stop=(ipd&STOP) ? 0 : STOP;
    if (stop) missing_stop=1;
    BUS[CON]=0;
    BUS[IPD]=CLEAR;
    release();
    if (address==I2C_VOLUME)
        native_log(EV_VOLUME_TX,index,code|((data_flags&127)<<8)|((ipd&127)<<16)|
                   ((error || stop ? 1u : 0u)<<24));
    if (error || stop) {
        native_log(EV_STOP_WAIT,address,(data_flags&127)|((first&127)<<8)|
                   ((elapsed>65535 ? 65535 : elapsed)<<16));
        native_log(EV_BUS_STOP,address,ipd);
        // Keep the historical gauge and audio journal field layouts.
        native_failure(EV_I2C_ERROR,address,detail|(error<<16)|(stop<<(address==GAUGE ? 16 : 24)));
    } else if (address==0x20 || address==I2C_VOLUME)
        native_log(EV_I2C,address,detail|(readback ? *readback<<8 : 0));
    return error|stop;
}

int gauge_word(unsigned reg)
{
    unsigned word;
    unsigned error=i2c1_transfer(GAUGE,reg,0,&word,0);
    return error ? -(int)error : (int)word;
}

void gauge_temperature_start(void)
{
    // Stock reverses the Config bytes when enabling alerts. Only repair
    // those signatures. Preserve all unrelated controls and clear reserved D5.
    enum { TEN=1<<9, ETHRM=1<<4, RESERVED=1<<5, ATTEMPTS=3 };
    static unsigned attempts;
    if (attempts>=ATTEMPTS) return;
    ++attempts;
    if (gauge_word(MAX_DEVNAME)!=0x4039) return;
    int config=gauge_word(MAX_CONFIG);
    if (config<0) return;
    if (config==0x1426 || config==0x1422) {
        if (gauge_word(MAX_CONFIG)!=config) return;
        int target=(config|TEN|ETHRM)&~RESERVED;
        // TX FIFO sends the low byte first. Retry on a later poll only
        // after identifying the device and checking the old word again.
        if (i2c1_transfer(GAUGE,MAX_CONFIG,target,0,0) ||
            gauge_word(MAX_CONFIG)!=target) return;
    }
    attempts=ATTEMPTS;
}
