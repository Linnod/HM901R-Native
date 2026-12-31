#include "bb_load.h"
#include "board.h"

// Work can cross a sample boundary. Charge each short span when BB
// publishes it. A reset ends the current worker, not the SYS window.
static struct { unsigned active, mhz, cycles, overruns; } worker;
static struct { unsigned us, invalid; } window;

int bb_load_active(void) { return worker.active!=0; }
unsigned bb_load_mhz(void) { return worker.active ? worker.mhz : 0; }

void bb_load_start(void)
{
    // Only reset owns these words. A live divider change preserves them.
    bb_load->cycles=bb_load->overruns=0;
    worker=(typeof(worker)){.active=1,.mhz=clock_bb_mhz()};
}

void bb_load_collect(void)
{
    if (!worker.active) return;
    unsigned cycles=bb_load->cycles, overruns=bb_load->overruns;
    unsigned delta=cycles-worker.cycles; // Unsigned difference survives wrap.
    if (overruns!=worker.overruns || (delta && !worker.mhz)) window.invalid=1;
    else if (delta) {
        // clock_bb_mhz truncates 288 / 5. Account in exact microseconds.
        if (worker.mhz==57) window.us+=delta/288*5+(delta%288)*5/288;
        else window.us+=delta/worker.mhz;
    }
    worker.cycles=cycles;
    worker.overruns=overruns;
}

void bb_load_retime(int valid)
{
    worker.mhz=clock_bb_mhz();
    if (!valid) window.invalid=1;
}

void bb_load_stop(void)
{
    bb_load_collect();
    worker.active=0;
}

unsigned bb_load_percent(unsigned ms)
{
    bb_load_collect();
    unsigned percent=(window.us+ms*5)/(ms*10);
    if (percent>100) percent=100;
    if (window.invalid) percent=255;
    window=(typeof(window)){0};
    return percent;
}
