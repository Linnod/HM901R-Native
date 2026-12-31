// Power policy for one open track. The catalog suffix belongs to the
// selected file only. A missing, unsupported or unconfirmed record keeps
// the normal 144 MHz profile. No extra reads or seeks on the audio file.
static struct {
    unsigned size, rate, bps, hint;
    uint8_t format, codec, bits, channels, confirmed;
} clock_track;

static struct {
    ClockDividers nominal;
    unsigned previous, stable_since, cycles, raised_at;
    enum ClockChange pending;
    int ape_seek, raised;
} power_clock;

void decoder_clock_track(const uint8_t *tail,unsigned size)
{
    clock_track=(typeof(clock_track)){0};
    if (!tail || !size) return;
    clock_track.size=size;
    clock_track.format=tail[4];
    clock_track.codec=tail[5];
    clock_track.rate=le32(tail+6);
    clock_track.bits=tail[10];
    clock_track.channels=tail[11];
    clock_track.bps=le32(tail+12);
}

static unsigned hint16(const uint8_t *p) { return p[0]|((unsigned)p[1]<<8); }

void decoder_clock_probe(const uint8_t *p,unsigned n,unsigned size)
{
    if (!n || n>512 || !size || clock_track.size!=size) return;
    clock_track.confirmed=1;
    if (n>=10 && (le32(p)&0xffffff)==TAG('I','D','3') && !(le32(p+6)&0x80808080u)) {
        unsigned skip=10+((unsigned)p[6]<<21)+((unsigned)p[7]<<14)+((unsigned)p[8]<<7)+p[9];
        if (skip>=n) return;
        p+=skip;
        n-=skip;
    }
    if (clock_track.format==5 && n>=76 && le32(p)==FOUR('M','A','C',' ') && hint16(p+4)>=3980) {
        unsigned d=le32(p+8);
        if (d>=52 && d<=n-24 && le32(p+12)>=24 &&
            hint16(p+d+16)==clock_track.bits && hint16(p+d+18)==clock_track.channels &&
            le32(p+d+20)==clock_track.rate) clock_track.hint=hint16(p+d);
    }
    if (clock_track.format==9 && n>=58 && le32(p)==FOUR('O','g','g','S') && !p[4] &&
        (p[5]&2) && p[26] && p[27]>=30 && 27u+p[26]+30u<=n) {
        const uint8_t *v=p+27+p[26];
        if (le32(v)==FOUR(1,'v','o','r') && (le32(v+4)&0xffffff)==TAG('b','i','s') &&
            !le32(v+7) && v[11]==clock_track.channels && le32(v+12)==clock_track.rate &&
            (v[29]&1)) {
            unsigned nominal=le32(v+20);
            if (nominal && nominal<=1000000) clock_track.hint=nominal;
            else if ((int32_t)nominal<=0 && clock_track.rate>48000) clock_track.hint=1;
        }
    }
}

// Catalog format and compression codes are distinct from decoder IDs.
static unsigned symmetric_mhz(unsigned id)
{
    unsigned fmt=clock_track.format, code=clock_track.codec, rate=clock_track.rate;
    unsigned bits=clock_track.bits, ch=clock_track.channels;
    unsigned bps=clock_track.bps, hint=clock_track.hint;
    if (!clock_track.confirmed || !ch || ch>2) return 0;
    if (id==DSF_ID || id==DFF_ID)
        return fmt==(id==DSF_ID ? 3 : 4) && code==3 && ch==2 && bits==1 &&
               (rate==2822400 || rate==5644800) ? 48 : 0;
    if (rate!=44100 && rate!=48000 && rate!=88200 && rate!=96000 &&
        rate!=176400 && rate!=192000) return 0;
    if (id==OGG_ID && fmt==9 && code==11 && rate<=96000 && hint)
        return rate>48000 || hint>256000 ? 96 : hint>144000 ? 72 : 48;

    if (id==WMA_ID && fmt==10 && code==12 && rate<=48000 && bps && bps<=320000) return 48;
    if (ch!=2 || (bits!=16 && bits!=24 && bits!=32)) return 0;
    if (id==WAV_ID && fmt==2 && code==2) return bits==24 && rate==192000 ? 72 : 48;
    if (bits>24) return 0;
    if (id==AIFF_ID && fmt==11 && code==2 && rate<=96000) return 48;
    if (id==FLAC_ID && fmt==1 && code==1) return 48;
    if (id==ALAC_ID && fmt==8 && code==10) return rate>96000 ? 96 : 48;
    if (id==APE_ID && fmt==5 && code==5 && hint>=1000 && hint<=5000 && !(hint%1000)) {
        if (rate>48000) return 0;
        if (hint>=4000) return 96;
        return hint>=3000 || bits>16 || rate>44100 ? 72 : 48;
    }
    return 0;
}

// Keep dividers exact. A BB divisor of five means 57.6 MHz.
static ClockDividers decoder_profile(unsigned id)
{
    unsigned rate=clock_track.rate, ch=clock_track.channels;
    unsigned fmt=clock_track.format, code=clock_track.codec;
    if (clock_track.confirmed) {
        if (id==MP3_ID && fmt==6 && code==8 && rate==44100 && ch==2)
            return (ClockDividers){8,3};
        if (id==AAC_ID && (fmt==7 || fmt==8) && code==9) {
            if (ch==2 && (rate==44100 || rate==48000)) return (ClockDividers){8,5};
            if (ch==2 && rate==96000) return (ClockDividers){6,3};
            if (ch==1 && rate==44100) return (ClockDividers){8,8};
        }
    }
    unsigned mhz=symmetric_mhz(id), d=mhz ? 288/mhz : 0;
    return (ClockDividers){d,d};
}

static unsigned catalog_output_rate(void)
{
    return clock_track.format==3 || clock_track.format==4 ? 88200 : clock_track.rate;
}

static void decoder_clock_close(int continuing)
{
    power_clock=(typeof(power_clock)){.previous=continuing ? catalog_output_rate() : 0};
}

// BB is held in reset. Same-rate joins have a limited DMA tail. Keep SYS
// fast for slow opens, and both cores fast through the costliest handoffs.
static void decoder_clock_open(unsigned codec)
{
    ClockDividers div=decoder_profile(codec);
    unsigned previous=pcm.join_rate ? pcm.join_rate : power_clock.previous;
    clock_track.size=clock_track.confirmed=0;
    power_clock=(typeof(power_clock)){0};
    if (!div.sys) return;
    int guard=previous && previous==catalog_output_rate() &&
        (previous>=88200 || codec==AAC_ID || codec==OGG_ID ||
         codec==WMA_ID || codec==ALAC_ID);
    if (guard && (codec==OGG_ID || (previous>=176400 && (codec==FLAC_ID || codec==ALAC_ID))))
        power_clock.pending=CLOCK_LOWER_BOTH;
    else {
        if (!clock_change(div,guard ? CLOCK_SPLIT : CLOCK_OPEN,0)) return;
        if (guard) power_clock.pending=CLOCK_LOWER_SYS;
    }
    power_clock.nominal=div;
}

// Never alter BB's divider while it owns a command, input request or free
// output slot. The dual host overlays share a six-word mailbox prefix.
// Only Vorbis uses the following two words for a reverse I/O request.
int decoder_clock_idle(void)
{
    unsigned id=audio.codec;
    if (CRU(0xcc)&4) return id==WAV_ID || id==AIFF_ID;
    if (id==FLAC_ID)
        return FL_BB->magic==FL_MAGIC && FL_BB->fmt.block && !FL_BB->cancel &&
            !FL_BB->error && !FL_BB->hw_fault && FL_BB->put-FL_BB->take==fl_slots();
    if (id==MP3_ID || id==DFF_ID || id==DSF_ID)
        return stream->magic==STREAM_MAGIC && stream->seq==stream->ack &&
            stream->ok==1 && stream->format==id && stream->request==stream->reply;
    if (id==APE_ID) {
        const ApeBbShared *a=APE_BB;
        return a->magic==APE_BB_MAGIC && a->cmd_seq==a->ack_seq && !a->err &&
            ((a->cmd==APE_BB_CMD_STOP && a->state==APE_BB_ST_READY) ||
             (a->cmd==APE_BB_CMD_RUN && a->state==APE_BB_ST_RUN &&
              a->pcm_wr-a->pcm_rd==APE_BB_PCM_SLOTS));
    }
    typedef struct {
        volatile unsigned magic,cmd,seq,ack,state,error,request,reply;
    } Mailbox;
    const Mailbox *box=(const Mailbox *)(id==ALAC_ID ? 0x01010000u : 0x01020000u);
    if (box->seq!=box->ack || box->state!=1 || box->error) return 0;
    if (id==OGG_ID) return box->magic==FOUR('O','G','G','1') && box->request==box->reply;
    if (id==ALAC_ID) return box->magic==FOUR('A','L','C','1');
    if (id==WMA_ID) return box->magic==FOUR('W','M','A','1');
    return id==AAC_ID && box->magic==FOUR('A','A','C','1');
}

// Downshifts can wait across foreground turns. A boost gets one bounded
// 100 us observation with IRQs enabled, then falls back to SYS alone.
static int stable_worker(int immediate)
{
    if (!decoder_clock_idle()) {
        power_clock.stable_since=0;
        return 0;
    }
    __asm__ volatile("dmb" ::: "memory");
    unsigned cycles=bb_load->cycles, now=native_ticks24();
    if (immediate) {
        power_clock.cycles=cycles;
        for (unsigned i=0;i<1024;i++)
            if (native_ticks24()-now>=2400)
                return decoder_clock_idle() && bb_load->cycles==cycles;
        return 0;
    }
    if (!power_clock.stable_since || cycles!=power_clock.cycles) {
        power_clock.stable_since=now;
        power_clock.cycles=cycles;
        return 0;
    }
    return now-power_clock.stable_since>=2400;
}

static void decoder_clock_raise(void)
{
    ClockDividers div=power_clock.nominal;
    if (!div.sys || clock_fault() || !bb_load_active() || pcm.error) return;
    power_clock.stable_since=0;
    if (power_clock.pending) {
        power_clock.raised=1;
        power_clock.raised_at=native_ms();
        if (audio.codec!=APE_ID || power_clock.pending!=CLOCK_LOWER_SYS) return;
    }
    int both=stable_worker(1);
    if (!both && clock_mhz()==144) return;
    if (!clock_change(div,both ? CLOCK_RAISE_BOTH : CLOCK_RAISE_SYS,power_clock.cycles)) {
        power_clock.nominal.sys=0;
        return;
    }
    power_clock.pending=both ? CLOCK_LOWER_BOTH : CLOCK_LOWER_SYS;
    power_clock.raised=1;
    power_clock.raised_at=native_ms();
}

// APE seeks dispatch STOP from a later foreground turn. Wait for its ACK
// and use the quiet interval before RUN, never the active decode loop.
void decoder_clock_ape_stop(void)
{
    if (power_clock.ape_seek) {
        power_clock.ape_seek=0;
        decoder_clock_raise();
    }
}

// Called immediately after publishing a real block, including while
// the previous file still owns DMA. Never cut short a seek boost.
static void decoder_clock_published(void)
{
    if (audio.codec!=AAC_ID || !audio.warm || audio.blocks!=9 ||
        power_clock.pending!=CLOCK_LOWER_SYS || power_clock.raised ||
        !power_clock.nominal.sys || (CRU(0xcc)&4)) return;
    if (clock_change(power_clock.nominal,CLOCK_LOWER_SYS,0))
        power_clock.pending=CLOCK_OPEN;
}

static void decoder_clock_step(void)
{
    if (!power_clock.nominal.sys || !audio.sent || audio.paused || audio.end ||
        !pcm.active || pcm.error || pcm.paused || pcm.repeat_frames ||
        pcm.join_rate || !decoder_started() || !decoder_seek_done()) return;
    unsigned used=pcm.writer-pcm.reader,rate=audio.rate;
    if (!rate || rate>192000 || used>C_RING) return;
    if (!power_clock.pending) {
        unsigned low=rate/8;
        if (used<=(low<8192 ? 8192 : low)) decoder_clock_raise();
        return;
    }
    // Eight bytes per stereo frame. Require 40 ms after a boost or before
    // touching a live BB divider. Avoid oscillation for 800 ms after SEEK.
    if (power_clock.raised && (native_ms()-power_clock.raised_at<800 || used<rate*8/25)) return;
    if (used<45056 || used<rate/5) return;
    if (power_clock.pending==CLOCK_LOWER_BOTH &&
        (used<rate*8/25 || decoder_position()<120 || !stable_worker(0))) return;
    if (!clock_change(power_clock.nominal,power_clock.pending,power_clock.cycles))
        power_clock.nominal.sys=0;
    power_clock.pending=CLOCK_OPEN;
    power_clock.raised=0;
}
