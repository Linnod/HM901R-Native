// A paused track may already be parked by the radio or session restore.
// Board ownership is independent of the file, including during a new PLAY.
enum ParkPhase {
    OUTPUT_ON, AMP_DOWN, HALF_DOWN, PAIR_DOWN, OUTPUT_OFF,
    FIRST_UP, BOTH_UP, AMP_UP, OUTPUT_FAULT
};
static struct {
    enum ParkPhase phase;
    unsigned stamp,delay,checking,checked_at,cancel;
    unsigned timing,since;
} pause_power;

static void park_track(void)
{
    if (mode==MUSIC_PAUSED && !parked) {
        unsigned ms=position();
        close_track();
        parked=1;
        seek_to=ms;
    }
}

static int park_allowed(void)
{
    return mode!=MUSIC_PLAYING && saved.idle_delay!=IDLE_DISABLED &&
           !open_pending && !pending_seek && !output_uncertain &&
           !radio_format && !active_format && !power_action && !usb_input &&
           usb!=SHARING && !catalog_running() && !ota_state();
}

int player_quiet(void)
{
    return pause_power.phase==OUTPUT_OFF && (!mode || parked) && park_allowed();
}

// TIMER0 also advances inside a single foreground operation. Only explicit
// route, gain and power changes wait synchronously for a pending edge.
static void rail_wait(enum ParkPhase phase,unsigned ms)
{
    pause_power.phase=phase;
    pause_power.stamp=native_ticks24();
    pause_power.delay=ms*24000u;
}

static unsigned rail_remaining(void)
{
    if (!pause_power.delay) return 0;
    unsigned elapsed=native_ticks24()-pause_power.stamp;
    return elapsed>=pause_power.delay ? 0 : (pause_power.delay-elapsed+23)/24;
}

static void finish_delay(void)
{
    unsigned us=rail_remaining();
    while (us>5000) { delay_us(5000); us-=5000; }
    if (us) delay_us(us);
}

static void defer_park(void)
{
    pause_power.cancel=1;
    pause_power.checked_at=native_ms();
    pause_power.timing=0;
}

static void park_fault(void)
{
    native_failure(EV_POWER_ERROR,30,pause_power.phase);
    // Do not restart a failed radio stream during automatic recovery.
    radio_format=0;
    defer_park();
    rail_wait(OUTPUT_FAULT,0);
    if (open_pending) {
        if (pending_seek) seek_to=seek_from;
        finish_seek(API_ERROR);
        open_pending=0;
        parked=1;
        mode=MUSIC_PAUSED;
        state_event();
    }
}

static int wake_step(void)
{
    pause_power.timing=0;
    unsigned step=pause_power.phase;
    unsigned n=step>=FIRST_UP && step<=AMP_UP ? step-FIRST_UP+1 : 0;
    if (resume_clocks()) {
        for (unsigned attempt=0;attempt<3;attempt++) {
            if (output_up(n,volume_level)) {
                if (n==3) rail_wait(OUTPUT_ON,0);
                else rail_wait(FIRST_UP+n,n==2 ? 700 : 200);
                return 1;
            }
            for (unsigned i=0;i<10;i++) delay_us(5000);
        }
    }
    park_fault();
    return 0;
}

static int wake_output(void)
{
    while (pause_power.phase!=OUTPUT_ON) {
        finish_delay();
        if (!wake_step()) return 0;
    }
    return 1;
}

static void park_shutdown(void)
{
    finish_delay();
    if (pause_power.phase==OUTPUT_OFF || pause_power.phase==PAIR_DOWN)
        output_shutdown();
}

static int park_step(void)
{
    enum ParkPhase step=pause_power.phase;
    if (mode==MUSIC_PLAYING) pause_power.cancel=0;
    int eligible=park_allowed();
    if (!eligible) pause_power.timing=0;
    // A transient volume NACK during a scan must not inhibit STOP forever.
    // Back off on persistent faults. Explicit wake requests still take priority.
    int retry=pause_power.cancel && native_ms()-pause_power.checked_at>=5000;
    if (step==OUTPUT_FAULT && !open_pending && !radio_format && !(eligible && retry)) return 0;
    if (step==OUTPUT_ON && retry) pause_power.cancel=0;
    if (rail_remaining()) return 0;
    if (step>OUTPUT_OFF || pause_power.cancel || !eligible) {
        if (step==OUTPUT_ON) return 1;
        return wake_step() && pause_power.phase==OUTPUT_ON;
    }
    if (step==OUTPUT_ON) {
        unsigned now=native_ms();
        // Independent of the idle shutdown timer. Remote reads and wheel
        // activity must not postpone standby. Leave the decoder open here.
        if (pause_power.timing!=mode+1) {
            pause_power.since=now;
            pause_power.timing=mode+1;
        }
        if (now-pause_power.since<1000u*saved.idle_delay) return 1;
        if (pause_power.checking && now-pause_power.checked_at<500) return 1;
        pause_power.checking=1;
        pause_power.checked_at=now;
        if (!output_can_park()) return 1;
        pause_power.checking=0;
        if (!output_level(0)) {
            defer_park();
            if (!output_level(volume_level)) { park_track(); park_fault(); }
            return 0;
        }
        park_track();
    }
    if (step<OUTPUT_OFF) {
        if (!output_down(step)) {
            defer_park();
            native_failure(EV_POWER_ERROR,31,step);
        }
        rail_wait(step+1,step==PAIR_DOWN ? 0 : 1000);
        if (pause_power.cancel || step!=PAIR_DOWN) return 0;
    }
    if (!park_clocks()) park_fault();
    return 0;
}

static unsigned set_gain(unsigned desired)
{
    if (desired<=GAIN_HIGH && desired!=gain_state() && !wake_output()) return GAIN_UNKNOWN;
    return gain_request(desired);
}
