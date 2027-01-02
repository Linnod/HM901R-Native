/* Temporary update clocks. The idle boot path does not enter these modes.
   Match the Native 144 MHz startup profile and USB's SDR bus settings. */
#define BOOT_CRU ((host)0x40180000u)
#define SD_MUX REG(0x50010024u)
#define MMC_MUX_A REG(0x50010000u)
#define MMC_MUX_B REG(0x50010004u)

static struct {
    word active, pll, sd, mmc, sd_pins, a, b;
} speed;

static word boot_mhz(void)
{
    REG(0xe000e014) = 0xffffff;
    REG(0xe000e018) = 0;
    REG(0xe000e010) = 5;
    __asm__ volatile ("dsb\n isb" ::: "memory");
    word start = TIME_LEFT, cycles = REG(0xe000e018), dt = 0;
    for (word n = LIMIT; n && dt < 2*MS; --n) dt = start - TIME_LEFT;
    cycles = (cycles - REG(0xe000e018)) & 0xffffff;
    REG(0xe000e010) = 0;
    return dt >= 2*MS ? (cycles*24 + dt/2)/dt : 0;
}

static void boot_oscillator(void)
{
    BOOT_CRU[4] = 0x10000;
    __asm__ volatile ("dsb\n isb" ::: "memory");
    BOOT_CRU[5] = 0xffff0000;
    BOOT_CRU[6] = 0x03000000;
    __asm__ volatile ("dsb\n isb" ::: "memory");
}

/* Stock 0307DC9E. Select APLL/2 only after lock. Unsupported clocks
   still allow wide I/O from the independent 24 MHz oscillator. */
static void update_clock(void)
{
    if (speed.active) return;
    speed.active = 1;
    if (REG(0xe000e010) & 1) return;
    word mhz = boot_mhz();
    if (mhz-23 > 2 && mhz-47 > 2) return;
    boot_oscillator();
    BOOT_CRU[1] = 0x80008000;
    BOOT_CRU[1] = 0x40004000;
    BOOT_CRU[2] = 0x08000000;
    BOOT_CRU[0] = 0xffff1090;
    BOOT_CRU[1] = 0x11ff1086;
    BOOT_CRU[2] = 0x08000000;
    BOOT_CRU[1] = 0x40000000;
    word start = TIME_LEFT;
    for (word n = LIMIT; !(BOOT_CRU[1] & 0x400); --n)
        if (!n || start - TIME_LEFT >= 5*MS) return;
    BOOT_CRU[5] = 0xffff1001;
    BOOT_CRU[6] = 0x03000000;
    __asm__ volatile ("dsb" ::: "memory");
    BOOT_CRU[4] = 0x10001;
    __asm__ volatile ("dsb\n isb" ::: "memory");
    if (boot_mhz()-143 <= 2) speed.pll = 1;
    else boot_oscillator();
}

static int media_clock(host h, word src)
{
    h[ENABLE] = 0;
    h[CMD] = 0x80202000;
    if (!idle(h, CMD, 1u<<31) || (h[RAW]&0x1000)) return 0;
    REG(0x40180030) = (0x009f0000u | src) << (h==MMC ? 8 : 0);
    return clock_card(h, 0);
}

static int speed_command(host h, word cmd, word arg)
{
    return command(h, cmd | RESPONSE, arg) && !(h[RESP] & 0xfdffe080);
}

static int sd_width(word wide)
{
    if (!speed_command(SD, 55, sd_rca) || !(SD[RESP]&32) ||
        !speed_command(SD, 6, wide ? 2 : 0)) return 0;
    SD[WIDTH] = wide;
    return 1;
}

static int switch_sd(word arg)
{
    SD[LENGTH] = SD[BYTES] = 64;
    if (!speed_command(SD, 6 | DATA, arg)) return 0;
    for (word i = 0; i < 16; ++i) {
        if (!idle(SD, STATUS, 4)) return 0;
        page[i] = SD[FIFO];
    }
    for (word n = LIMIT; n; --n) {
        word irq = SD[RAW];
        if (irq & ERRORS) return 0;
        if (irq & 8) return idle(SD, STATUS, 512);
    }
    return 0;
}

static int same_read(host h, word lba)
{
    if (!transfer(h, 17, lba, page)) return 0;
    for (word i = 0; i < 128; ++i) if (page[i] != verify[i]) return 0;
    return 1;
}

/* Probe a known sector at each width before allowing any file writes.
   Re-select the card on a failed switch, including a lost response. */
static int speed_sd(void)
{
    if (sdsc) return 1; /* Keep the initial one-bit bus and clock on SDSC. */
    word sectors = capacity;
    speed.sd_pins = SD_MUX & 63;
    if (!transfer(SD, 17, fs.entry, verify)) return 0;
    for (word hs = speed.pll; ; hs = 0) {
        SD_MUX = 0x003f0015;
        int ok = sd_width(1) && clock_card(SD, 0) && same_read(SD, fs.entry);
        byte *status = (byte *)page;
        if (ok && hs) {
            ok = switch_sd(0x00fffff1);
            if (ok && (status[13]&2))
                ok = switch_sd(0x80fffff1) && (status[16]&15)==1 &&
                     media_clock(SD, 5) && same_read(SD, fs.entry);
        }
        if (ok) return speed.sd = 1;
        SD_MUX = 0x003f0000 | speed.sd_pins;
        if (start_card(SD) != 1 || capacity != sectors) return 0;
        if (!same_read(SD, fs.entry)) return 0;
        if (!hs) return 1;
    }
}

static int mmc_switch(word index, word value)
{
    if (!speed_command(MMC, 6, 0x03000000 | index<<16 | value<<8) ||
        !idle(MMC, STATUS, 512)) return 0;
    if (index == 183) MMC[WIDTH] = value == 2 ? 65536 : value;
    return speed_command(MMC, 13, 1<<16) && (MMC[RESP]&0x1f00)==0x900;
}

static int check_ext(word hs)
{
    byte *ext = (byte *)page;
    return transfer(MMC, 8, 0, page) && page[53]==0xe90000 &&
           !(ext[179]&7) && !ext[33] && !ext[61] && (ext[185]&15)==hs;
}

static void narrow_pins(void)
{
    MMC_MUX_A = 0xff000000u | speed.a;
    MMC_MUX_B = 0x003f0000u | speed.b;
}

/* Only volatile BUS_WIDTH and HS_TIMING. Test SDR at 24 MHz first.
   A failed 48 MHz trial retains the working width if possible. */
static int speed_mmc(void)
{
    if (speed.mmc) return 1;
    speed.a = MMC_MUX_A & 0xff00;
    speed.b = MMC_MUX_B & 63;
    if (!transfer(MMC, 17, BANK_START, verify)) return 0;
    for (word width = 2; width; --width) {
        word hs = speed.pll;
        for (;;) {
            if (width==2) {
                MMC_MUX_A = 0xff005500;
                MMC_MUX_B = 0x003f0015;
            } else MMC_MUX_A = 0x3f001500;
            int wide = mmc_switch(183, width) && clock_card(MMC, 0) &&
                       same_read(MMC, BANK_START) && check_ext(0);
            if (wide && (!hs || !(((byte *)page)[196]&2) ||
                (mmc_switch(185, 1) && check_ext(1) && media_clock(MMC, 5) &&
                 check_ext(1) && same_read(MMC, BANK_START)))) return speed.mmc = 1;
            narrow_pins();
            mmc_ready = 0;
            if (start_card(MMC) != 1 || !same_read(MMC, BANK_START)) return 0;
            if (!wide || !hs) break;
            hs = 0;
        }
    }
    return 1;
}

static void end_update_io(void)
{
    if (!speed.active) return;
    if (speed.sd) {
        if (!media_clock(SD, 0x80) || !clock_card(SD, 2) || !sd_width(0))
            start_card(SD);
        SD_MUX = 0x003f0000 | speed.sd_pins;
    }
    if (speed.mmc) {
        if (!media_clock(MMC, 0x80) || !clock_card(MMC, 2) ||
            !mmc_switch(185, 0) || !mmc_switch(183, 0)) start_card(MMC);
        narrow_pins();
    }
    if (speed.pll) boot_oscillator();
    speed.active = speed.pll = speed.sd = speed.mmc = 0;
}
