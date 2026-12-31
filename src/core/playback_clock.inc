// Change only the two dividers of the 288 MHz playback profile. TIMER0,
// APLL, the SD source and the peripheral bus divider remain untouched.
enum { NORMAL_SEL=0x1001, BOTH_DIVIDERS=0x7007 };
static unsigned clock_owned, restore_failed;

int clock_fault(void) { return restore_failed; }

static int change_dividers(ClockDividers div,enum ClockChange change,unsigned cycles)
{
    unsigned pair=((div.bb-1)<<12)|(div.sys-1);
    unsigned split=(pair&0x7000)|1;
    int live=change>=CLOCK_LOWER_SYS;
    int retime=change==CLOCK_LOWER_BOTH || change==CLOCK_RAISE_BOTH;
    unsigned fields=live && !retime ? 7 : BOTH_DIVIDERS;
    unsigned expected=change==CLOCK_RAISE_BOTH ? NORMAL_SEL :
        change==CLOCK_SPLIT || change==CLOCK_RAISE_SYS ? split : pair;
    unsigned mask;
    int ok=0;
    __asm__ volatile("mrs %0,primask\n cpsid i" : "=r"(mask) :: "memory");
    unsigned old=SEL&65535;
    if (scan_return || usb_pll_mhz()!=288 || (old&~BOTH_DIVIDERS)) goto done;
    if (!live && (!BB_RESET || bb_load_active())) goto done;
    if (live && old!=NORMAL_SEL && !clock_owned) goto done;
    if (live || pair!=NORMAL_SEL) {
        unsigned sys=change>=CLOCK_RAISE_BOTH ? running_mhz : 144;
        unsigned bd=!live || change==CLOCK_LOWER_BOTH ? 2 : div.bb;
        unsigned bb=288/bd;
        if (sys!=144 && sys!=288/div.sys) goto done;
        unsigned before=((bd-1)<<12)|(288/sys-1);
        if (old!=before || running_mhz!=sys || active_profile!=(before==NORMAL_SEL ? 0 : 254) ||
            (SYSTICK&7)!=7 || LOAD!=sys*1000-1 || clock_bb_mhz()!=bb ||
            (live && bb_load_mhz()!=bb)) goto done;
        if (retime) {
            if (!decoder_clock_idle() || bb_load->cycles!=cycles) goto done;
            bb_load_collect();
        }
    }
    clock_owned=1;
    SYSTICK=0;
    select_field(fields,expected&fields);
    unsigned actual=SEL&65535;
    running_mhz=288/((actual&7)+1);
    active_profile=actual==NORMAL_SEL ? 0 : 254;
    if (retime) bb_load_retime(actual==expected && bb_load->cycles==cycles);
    tick_period(1000*running_mhz);
    ok=actual==expected && LOAD==running_mhz*1000-1 && (SYSTICK&7)==7;
    if (ok && actual==NORMAL_SEL) clock_owned=0;
done:
    __asm__ volatile("msr primask,%0\n isb" : : "r"(mask) : "memory");
    return ok;
}

void clock_retry(void)
{
    if (bb_load_active()) return;
    for (unsigned i=0;clock_owned && BB_RESET && i<3;i++)
        change_dividers((ClockDividers){2,2},CLOCK_OPEN,0);
    restore_failed=clock_owned;
}

int clock_change(ClockDividers div,enum ClockChange change,unsigned cycles)
{
    if (restore_failed || div.sys<3 || div.sys>8 || div.bb<3 || div.bb>8) return 0;
    int ok=change_dividers(div,change,cycles);
    if (change<=CLOCK_SPLIT && !ok) clock_retry();
    return ok;
}
