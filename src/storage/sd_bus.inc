// Shared by FatFs and the USB overlay. Keep one copy of the polling host,
// its sector buffer and the selected card in the resident storage unit.
#define SD_PINS REG(0x50010024u)
#define CARD_CLOCK REG(0x40180030u)
enum { SD_PIN_MASK=0x003f0000u, SD_DAT123=0x15,
       SD_CHECK_HS=0x00fffff1, SD_SELECT_HS=0x80fffff1 };

static SdBus sd_bus;
static word saved_pins;

// SD and eMMC have independent masked fields in CRU_CLKSEL7.
static word card_divisor(void)
{
    word pll=usb_pll_mhz();
    return pll>=144 && pll<=384 && !(pll%48) ? pll/48-1 : 0;
}

static int card_source(host h,word source)
{
    h[ENABLE]=0;
    h[CMD]=0x80202000;
    if (!idle(h,CMD,1u<<31) || (h[RAW]&0x1000)) return 0;
    CARD_CLOCK=(0x009f0000u|source)<<(h==MMC ? 8 : 0);
    return clock_card(h,0);
}

// A clock change can fail after the CRU write but before verification.
static int sd_oscillator(void)
{
    return !saved_pins || (CARD_CLOCK&CARD_OSC) || card_source(SD,CARD_OSC);
}

static void release_sd_pins(void)
{
    if (saved_pins) SD_PINS=saved_pins;
    saved_pins=0;
}

static int select_sd(void)
{
    music_plan_cancel();
    // A failed probe can leave the host and card at different widths.
    // start_card resets both and selects the oscillator before CMD0.
    sd_oscillator();
    release_sd_pins();
    sd_bus=(SdBus){.mode=SD_1BIT_6};
    if (removed() || start_card(SD)!=1) return 0;
    sd_bus.rca=SD[ARG]; // CMD7 leaves the RCA in ARG.
    return 1;
}

// A reinserted card cannot answer CMD13 in the old transfer session.
int sd_changed(void)
{
    if (!sd_capacity()) return 1;
    for (word retry=0;retry<2;++retry)
        if (command(SD,13|RESPONSE,sd_bus.rca) && (SD[RESP]&0xFDFFFFC0)==0x900) return 0;
    return 1;
}

static int sd_app_command(word cmd,word arg)
{
    return command(SD,55|RESPONSE,sd_bus.rca) && !(SD[RESP]&CARD_ERRORS) &&
           (SD[RESP]&32) && command(SD,cmd|RESPONSE,arg) && !(SD[RESP]&CARD_ERRORS);
}

static int sd_width(word wide)
{
    if (!sd_app_command(6,wide ? 2 : 0)) return 0;
    SD[WIDTH]=wide;
    return 1;
}

// Restore the oscillator and pins even when the owner lost the card.
static int narrow_sd(SdMode target)
{
    int present=sd_capacity()!=0;
    int ok=sd_oscillator();
    if (ok && present && sd_bus.mode!=target)
        ok=clock_card(SD,target==SD_1BIT_6 ? 2 : 0) && (!saved_pins || sd_width(0));
    release_sd_pins();
    if (ok) sd_bus.mode=present ? target : SD_1BIT_6;
    return ok;
}

// CMD6 returns a 64-byte function status block, unlike ACMD6 (bus width).
static int sd_switch(word arg,word *status)
{
    SD[LENGTH]=SD[BYTES]=64;
    if (!command(SD,6|RESPONSE|DATA,arg) || (SD[RESP]&CARD_ERRORS)) return 0;
    for (word i=0;i<16;++i) {
        if (!idle(SD,STATUS,4)) return 0;
        status[i]=SD[FIFO];
    }
    for (word n=LIMIT;n;--n) {
        word flags=SD[RAW];
        if (flags&ERRORS) return 0;
        if (flags&8) return idle(SD,STATUS,512);
    }
    return 0;
}

// Keep the narrow reference unchanged through both read-only trials.
// The caller lends one aligned sector until the synchronous probe returns.
static int sd_matches(word lba,void *scratch)
{
    return transfer(SD,17,lba,scratch) && !memcmp(page,scratch,512);
}

static SdProbeResult probe_sd(word lba,void *scratch,SdMode target)
{
    if (lba>=sd_capacity() || !transfer(SD,17,lba,page)) return SD_READ_FAILED;
    saved_pins=SD_PIN_MASK|(SD_PINS&(SD_PIN_MASK>>16));
    SD_PINS=SD_PIN_MASK|SD_DAT123;
    if (!sd_width(1) || (sd_bus.mode==SD_1BIT_6 && !clock_card(SD,0)) ||
        !sd_matches(lba,scratch)) return SD_WIDTH_FAILED;
    sd_bus.mode=SD_4BIT_24;
    if (target==SD_4BIT_24) return SD_PROBE_OK;

    // Lack of High Speed support leaves a verified four-line 24 MHz bus.
    word divisor=card_divisor();
    if (!divisor) return SD_PROBE_OK;
    const byte *status=scratch;
    if (!sd_switch(SD_CHECK_HS,scratch)) return SD_CLOCK_FAILED;
    if (!(status[13]&2)) return SD_PROBE_OK;
    if (!sd_switch(SD_SELECT_HS,scratch) || (status[16]&15)!=1 ||
        !card_source(SD,divisor) || !sd_matches(lba,scratch)) return SD_CLOCK_FAILED;
    sd_bus.mode=SD_4BIT_48;
    return SD_PROBE_OK;
}
