#pragma once
#include "../hardware/battery.h"
#include "buttons.h"

static int writable_page(const unsigned *p,unsigned magic)
{
    return *p==magic || blank_page(p);
}

#include "ranges.inc"

typedef struct {
    BYTE shuffle, repeat, charging, timeout;
    BYTE buttons[9], hold[6], playback[5], startup[7];
} Preferences;
static const Preferences defaults={
    0,0,1,15,
    {BUTTON_PREV,BUTTON_INPUT,BUTTON_NEXT,BUTTON_OUTPUT,BUTTON_GAIN,
     BUTTON_NONE,BUTTON_CHARGE,BUTTON_NONE,BUTTON_PLAY},
    {1,1,1,1,1,1},{3,10,0,10,1},{0,15,15,255,1,2,0}
};
typedef struct {
    Preferences prefs;
    BYTE level, gain, output, mode;
    Playlist songs;
    unsigned position;
    LedSettings leds;
    // Keep the existing session prefix intact. Previously reserved bytes
    // are zero, while a configured zero means immediate standby.
    _Alignas(4) uint16_t idle_delay;
    BYTE idle_configured, dac_mode;
} Session;
_Static_assert(__builtin_offsetof(Session,idle_delay)==104,"saved session prefix");
_Static_assert(__builtin_offsetof(Session,dac_mode)==107 && sizeof(Session)==108,"DAC setting");
enum { IDLE_DEFAULT=10, IDLE_DISABLED=65535 };
_Static_assert(sizeof(LedSettings)==6,"LED settings wire size");
static const LedSettings default_leds={LED_TIMED,LED_TIMED,LED_TIMED,1,1,2};
typedef struct {
    unsigned magic, sequence;
    Session session;
    BYTE reserved[500-sizeof(Session)];
    unsigned crc;
} PlayerPage;
_Static_assert(sizeof(PlayerPage)==512,"settings");
enum { PLAYER_MAGIC=0x31504148 };
static Session saved;
unsigned dac_mode(void) { return saved.dac_mode; }
static unsigned serial, settings_slot, settings_blocked, settings_uncertain;
static unsigned mode, volume_level, idle_since, sleep_until, sleeping;
// Only an explicit start from local STOP can use the cold PCM guard.
// Reopens, seeks and interrupted handoffs use the ordinary pending value.
enum { OPEN_FROM_STOP=2 };
static unsigned open_pending, start_pending, parked, seek_to, seek_from, failures;
static enum Seek { NO_SEEK, COMMAND_SEEK, KEY_STEP, KEY_HOLD } pending_seek;
static unsigned output_uncertain, gain_pending, gain_button, confirmed_gain;
// The radio can keep streaming while the local decoder owns I2S.
static unsigned radio_format, active_format, format_since;
static MusicTrack selected;

// IRQ38 and the foreground sample one aligned word. Publish it only
// after restoring a valid page or committing a verified replacement.
static volatile unsigned active_hold;
unsigned hold_mask(void) { return active_hold; }
static void publish_hold(void)
{
    unsigned mask=0;
    for (unsigned i=0;i<6;i++) mask|=saved.prefs.hold[i]<<i;
    active_hold=mask;
}
unsigned charge_setting(void) { return saved.prefs.charging ? 0 : CHARGE_BLOCK; }

static int valid_options(unsigned cmd,const BYTE *p)
{
    if (cmd==SET_BUTTONS || cmd==SET_HOLD_SETTINGS) {
        for (unsigned i=0;i<(cmd==SET_BUTTONS ? 9 : 6);i++)
            if (p[i]>(cmd==SET_BUTTONS ? BUTTON_REWIND : 1)) return 0;
    }
    if (cmd==SET_LED_SETTINGS)
        return p[0]<=LED_ALWAYS && p[1]<=LED_ALWAYS && p[2]<=LED_ALWAYS &&
            p[3]<2 && p[4]<2 && (p[5]==1 || p[5]==2 || p[5]==3 || p[5]==5 || p[5]==10);
    if (cmd==SET_PLAYBACK_SETTINGS) return ld_16(p+1) && p[3] && p[4]<2;
    if (cmd==SET_STARTUP_SETTINGS)
        return p[0]<2 && p[1]<=64 && p[2]<=64 && (p[3]<2 || p[3]==255) &&
            (p[4]<4 || p[4]==255) && p[5]<3 && p[6]<2;
    return 1;
}
static int valid_delay(unsigned delay)
{
    return delay<=3600 || delay==IDLE_DISABLED;
}

static int valid_session(const Session *s)
{
    const Preferences *v=&s->prefs;
    return v->shuffle<2 && v->repeat<3 && v->charging<2 &&
        valid_options(SET_BUTTONS,v->buttons) && valid_options(SET_HOLD_SETTINGS,v->hold) &&
        valid_options(SET_PLAYBACK_SETTINGS,v->playback) && valid_options(SET_STARTUP_SETTINGS,v->startup) &&
        valid_options(SET_LED_SETTINGS,(const BYTE *)&s->leds) &&
        s->idle_configured<=1 && valid_delay(s->idle_delay) &&
        s->level<=64 && s->gain<2 && s->output<4 && s->mode<3;
}

__attribute__((noinline)) static int save_session(const Session *s)
{
    if (settings_blocked || serial==~0u) return 0;
    if (serial && !settings_uncertain && !memcmp(s,&saved,sizeof saved)) return 1;
    PlayerPage p={.magic=PLAYER_MAGIC,.sequence=serial+1,.session=*s};
    p.crc=~ieee_crc32_update(~0u,&p,508);
    if (native_settings_write(2+(settings_slot^1),&p)) {
        // A lost verification read can leave a newer page on disk.
        // Rewrite that slot even if the next snapshot matches saved.
        settings_uncertain=1;
        native_failure(EV_STORAGE,3,NATIVE_SETTINGS_LBA+2+(settings_slot^1));
        return 0;
    }
    settings_uncertain=0;
    settings_slot^=1;
    serial=p.sequence;
    saved=*s;
    publish_hold();
    return 1;
}

static unsigned position(void)
{
    return !mode ? 0 : parked || open_pending ? seek_to : decoder_position();
}
__attribute__((noinline)) static int session_save(void)
{
    Session next=saved;
    next.level=volume_level;
    if (gain_state()<=1) next.gain=gain_state();
    next.output=output_route();
    next.songs=songs;
    next.mode=mode;
    next.position=position();
    return save_session(&next);
}

static void one_event(unsigned code,BYTE value) { api_event(code,&value,1); }
static void entry_event(unsigned code)
{
    unsigned v[]={songs.id,songs.cursor};
    api_event(code,v,sizeof v);
}
// Internal PLAYING drives wake and decoding. The remote timeline stays
// frozen until the first music descriptor, including after a parked seek.
static unsigned reported_mode(void)
{
    return mode==MUSIC_PLAYING && start_pending ? MUSIC_PAUSED : mode;
}
static void state_event(void)
{
    BYTE buf[5]={reported_mode()};
    unsigned ms=position();
    memcpy(buf+1,&ms,4);
    api_event(PLAYBACK_CHANGED,buf,5);
    idle_since=native_ms();
}
static void finish_seek(unsigned status)
{
    enum Seek request=pending_seek;
    pending_seek=NO_SEEK;
    if (status==API_OK && (request==COMMAND_SEEK || request==KEY_STEP)) state_event();
    if (request==COMMAND_SEEK) api_result(status,0,0);
}
static void close_track(void)
{
    finish_seek(API_ERROR);
    if (mode && !parked) native_close();
    open_pending=start_pending=parked=seek_to=0;
}

#include "park.inc"

static void release_radio_audio(void)
{
    if (active_format) bluetooth_stop();
    active_format=0;
}

static void reset_radio_audio(void)
{
    release_radio_audio();
    radio_format=0;
}

static void radio_audio_step(unsigned now,unsigned change)
{
    if (change) radio_format=change==1 ? 0 : change;
    if (pause_power.phase!=OUTPUT_ON) return;
    // Let a paused seek finish validation before relinquishing the file.
    // Local playback always wins, including between automatic track opens.
    if (mode==MUSIC_PLAYING || open_pending || pending_seek) return;
    if (output_uncertain) { reset_radio_audio(); return; }
    if (active_format==radio_format &&
        (!active_format || !change || now-format_since<500)) return;

    park_track();
    int ok=output_level(0);
    release_radio_audio();
    if (ok && radio_format) {
        ok=bluetooth_source() && bluetooth_start(radio_format);
        if (ok) {
            active_format=radio_format;
            format_since=now;
        }
    } else if (ok) ok=local_source();
    if (!ok || !output_level(volume_level)) {
        native_failure(EV_I2S,2,0);
        reset_radio_audio();
    }
}
void playback_stop(void)
{
    unsigned old=mode;
    if (old) native_log(EV_STOP,mode,position());
    close_track();
    if (clock_fault()) clock_retry();
    mode=failures=0;
    if (old) state_event();
}
void playback_clear(void)
{
    playback_stop();
    if (!songs.count) return;
    songs=(Playlist){.bank=songs.bank};
    queue_changed();
}

static int switch_output(unsigned route)
{
    if (output_route()==route && !output_uncertain) return 1;
    if (usb_input || !wake_output()) return 0;
    int playing=mode==MUSIC_PLAYING && !open_pending;
    if (playing && !decoder_pause(1)) return 0;
    int retry=output_uncertain;
    output_uncertain=1;
    if (output_level(0) && select_output(route,retry) && output_level(volume_level)) {
        output_uncertain=0;
        if (!playing || decoder_pause(0)) return 1;
    }
    if (playing) { mode=MUSIC_PAUSED; state_event(); }
    return 0;
}

static int set_level(unsigned level)
{
    if (output_uncertain || pause_power.phase==OUTPUT_FAULT) return 0;
    if (pause_power.phase!=OUTPUT_ON) {
        volume_level=level;
        return 1;
    }
    // A previous transfer may have updated only one channel. Always
    // write both, even when the requested level is the last confirmed one.
    if (!output_level(level)) {
        reset_radio_audio();
        playback_stop();
        return 0;
    }
    volume_level=level;
    return 1;
}

static void restore_queue(unsigned how,int automatic)
{
    if (!how || !ranges_valid(&saved.songs)) return;
    Playlist next=saved.songs;
    if (!!next.seed!=saved.prefs.shuffle && !order_from(&next,next.index,saved.prefs.shuffle)) return;
    songs=next;
    queue_changed();
    if (!saved.mode) return;
    seek_to=how==2 ? saved.position : 0;
    if (saved.mode==MUSIC_PLAYING && automatic && !output_uncertain) {
        mode=MUSIC_PLAYING;
        open_pending=start_pending=1;
    } else {
        mode=MUSIC_PAUSED;
        parked=1;
    }
}

__attribute__((noinline)) static void restore_media(void)
{
    restore_queue(saved.prefs.startup[5],saved.prefs.startup[6]);
}

__attribute__((noinline)) static void volume_restore(void)
{
    PlayerPage p;
    serial=settings_slot=settings_blocked=settings_uncertain=0;
    saved=(Session){.prefs=defaults,.output=1,.leds=default_leds,.idle_delay=IDLE_DEFAULT};
    for (unsigned i=0;i<2;++i) {
        if (native_read(NATIVE_SETTINGS_LBA+2+i,1,&p) ||
            !writable_page((const unsigned *)&p,PLAYER_MAGIC)) {
            settings_blocked=1;
            continue;
        }
        if (p.magic==PLAYER_MAGIC && p.sequence>serial &&
            p.crc==~ieee_crc32_update(~0u,&p,508)) {
            // The six bytes after position are zero until configured.
            if (!memcmp(&p.session.leds,&(LedSettings){0},sizeof(LedSettings)))
                p.session.leds=default_leds;
            if (!p.session.idle_configured) p.session.idle_delay=IDLE_DEFAULT;
            if (p.session.dac_mode>DAC_NOS) p.session.dac_mode=DAC_OS;
            if (!valid_session(&p.session)) continue;
            serial=p.sequence;
            settings_slot=i;
            saved=p.session;
        }
    }
    // Preserve the last confirmed native volume if this is the first API boot.
    if (!serial) {
        unsigned newest=0;
        for (unsigned i=0;i<2;i++) {
            if (native_read(NATIVE_SETTINGS_LBA+i,1,&p) || p.magic!=0x3456534c ||
                p.sequence<=newest || p.crc!=~ieee_crc32_update(~0u,&p,508)) continue;
            const BYTE *prior=(const BYTE *)&p;
            if (prior[11]>64 || prior[13]>1) continue;
            newest=p.sequence;
            saved.level=prior[11];
            saved.gain=prior[13];
            saved.prefs.charging=!(prior[15]&CHARGE_BLOCK);
        }
    }
    publish_hold();
    const BYTE *v=saved.prefs.startup;
    if ((v[3]==255 ? saved.gain : v[3])==1) gain_restore_high();
    confirmed_gain=gain_state()==GAIN_HIGH;
    unsigned level=v[0] ? v[1] : saved.level;
    if (level>v[2]) level=v[2];
    if (switch_output(v[4]==255 ? saved.output : v[4]) && gain_state()!=GAIN_UNKNOWN &&
        (!level || output_level(level))) volume_level=level;
    leds_configure(saved.leds);
}

static unsigned pending_open(void)
{
    // A cold bridge with live output rails differs from waking the amps.
    return !mode && !active_format && !radio_format && pause_power.phase==OUTPUT_ON ?
           OPEN_FROM_STOP : 1;
}

int playback_from_stop(void)
{
    return open_pending==OPEN_FROM_STOP && mode==MUSIC_PLAYING && !pending_seek;
}

enum Join { COLD_START, NATURAL_JOIN, MANUAL_JOIN };
static void select_entry(Playlist next,unsigned state,int reordered,enum Join join)
{
    unsigned old=mode;
    int changed_entry=next.bank!=songs.bank || next.index!=songs.index || !songs.count;
    int continuing=join==NATURAL_JOIN ||
        (join==MANUAL_JOIN && old==MUSIC_PLAYING && !start_pending && !open_pending &&
         !pending_seek && !parked && native_manual_tail());
    if (continuing) {
        finish_seek(API_ERROR);
        preload_join(next.id);
        native_continue(next.bank!=songs.bank);
        seek_to=0;
    } else close_track();
    songs=next;
    start_pending=state==MUSIC_PLAYING;
    open_pending=start_pending ? pending_open() : 0;
    mode=state;
    parked=state==MUSIC_PAUSED;
    if (reordered) queue_changed();
    if (changed_entry) entry_event(TRACK_CHANGED);
    if (old!=mode || !changed_entry) state_event();
}

static unsigned play_entry(unsigned op,unsigned index,unsigned shuffle,unsigned repeat)
{
    if (catalog_running() || output_uncertain) return API_ERROR;
    Playlist next=op==PLAY ? incoming.list : songs;
    if (index>=next.count || shuffle>1 || repeat>2) return API_INVALID;
    // PLAY selects an input entry. PLAY_INDEX moves within the existing order.
    if (op==PLAY) {
        if (!order_from(&next,index,shuffle)) return API_ERROR;
    } else if (!choose(&next,index)) return API_ERROR;
    Session s=saved;
    s.prefs.shuffle=shuffle; s.prefs.repeat=repeat;
    s.songs=next;
    s.position=0;
    s.mode=MUSIC_PLAYING;
    if (!save_session(&s)) return API_ERROR;
    failures=0;
    select_entry(next,MUSIC_PLAYING,op==PLAY,MANUAL_JOIN);
    return API_OK;
}

static unsigned apply_modes(unsigned shuffle,unsigned repeat)
{
    if (shuffle>1 || repeat>2) return API_INVALID;
    Playlist next=songs;
    int reordered=shuffle!=saved.prefs.shuffle && songs.count;
    if (reordered && !order_from(&next,songs.index,shuffle)) return API_ERROR;
    Session s=saved;
    s.prefs.shuffle=shuffle;
    s.prefs.repeat=repeat;
    s.songs=next;
    s.mode=mode;
    s.position=position();
    if (!save_session(&s)) return API_ERROR;
    songs=next;
    if (reordered) queue_changed();
    return API_OK;
}

static int pause_track(void)
{
    if (mode!=MUSIC_PLAYING) return 1;
    if (open_pending) {
        unsigned pos=position();
        close_track();
        parked=1; seek_to=pos;
    } else if (!decoder_manual_pause()) return 0;
    mode=MUSIC_PAUSED;
    state_event();
    return 1;
}

static int resume_track(void)
{
    if (catalog_running() || output_uncertain) return 0;
    if (mode==MUSIC_PLAYING || !songs.count) return 1;
    if (!mode || parked) {
        open_pending=pending_open();
        parked=0;
    } else if (!decoder_pause(0)) return 0;
    mode=MUSIC_PLAYING;
    start_pending=1;
    return 1;
}

static unsigned track_duration(void)
{
    if (mode && !parked && !open_pending) return decoder_duration();
    return library_duration(songs.id);
}

static void rollback_seek(void)
{
    // A failed prime can leave the file cursor in an unknown position.
    // Reopen at the last confirmed position without advancing the queue.
    native_close();
    parked=mode==MUSIC_PAUSED;
    open_pending=start_pending=!parked;
    seek_to=seek_from;
    finish_seek(API_ERROR);
}

static unsigned jump_to(unsigned ms,enum Seek request)
{
    if (!mode || (pending_seek==COMMAND_SEEK && request!=COMMAND_SEEK)) return API_OK;
    unsigned duration=track_duration();
    if (duration && ms>duration && request==COMMAND_SEEK) return API_INVALID;
    if (duration && ms>=duration) ms=duration-1;
    if (!pending_seek) seek_from=position();
    if (parked || open_pending) {
        parked=0;
        open_pending=1;
        seek_to=ms;
    } else if (!decoder_live_seek(ms)) {
        rollback_seek();
        return API_ERROR;
    }
    pending_seek=request;
    return API_OK;
}

enum Advance { BACK, FORWARD, NATURAL, BROKEN };
static int advance(enum Advance why)
{
    if (catalog_running()) return 0;
    if (!songs.count) return 1;
    unsigned pos=songs.cursor;
    unsigned threshold=saved.prefs.playback[0]*1000;
    if (why==BACK && threshold && position()>threshold) return jump_to(0,KEY_STEP)==API_OK;
    unsigned repeat=saved.prefs.repeat;
    Playlist next=songs;
    int ended=0, reordered=0;
    if (why==BACK) {
        if (!pos && repeat!=2) return 1;
        pos=pos ? pos-1 : songs.count-1;
    } else if (why==BROKEN && failures>=songs.count) ended=1;
    else if (why!=NATURAL || repeat!=1) {
        if (++pos==songs.count) {
            if (repeat!=2) {
                if (why==FORWARD) return 1;
                ended=1;
            } else if (why==NATURAL && saved.prefs.shuffle && saved.prefs.playback[4]) {
                if (!order_from(&next,random_seed()%songs.count,1)) return 0;
                reordered=1;
            }
            pos=0;
        }
    }
    if (ended) pos=0;
    if (!choose(&next,pos)) return 0;
    if (why!=BROKEN || ended) failures=0;
    enum Join join=ended || why==BROKEN ? COLD_START : why==NATURAL ? NATURAL_JOIN : MANUAL_JOIN;
    select_entry(next,ended ? 0 : mode,reordered,join);
    return 1;
}

// Do not consume a shuffle seed or mutate the live cursor to speculate.
// On reshuffle the first entry is unknowable until advance commits it.
unsigned playback_successor(void)
{
    unsigned pos=songs.cursor;
    if (pos>=songs.count || !songs.id || !songs.version ||
        songs.version!=library_version()) return 0;
    if (saved.prefs.repeat!=1 && ++pos==songs.count) {
        if (saved.prefs.repeat!=2 || (saved.prefs.shuffle && saved.prefs.playback[4])) return 0;
        pos=0;
    }
    return song_at(&songs,original(&songs,pos));
}

enum StartResult { TRACK_READY, BAD_TRACK, OUTPUT_FAILED };
static enum StartResult start_track(void)
{
    if (output_uncertain || clock_fault()) return OUTPUT_FAILED;
    if (!library_target(songs.id,&selected)) return BAD_TRACK;
    unsigned begin=native_ticks24();
    native_log(EV_PLAY,volume_level,selected.folder);
    native_log(EV_FILE,0,selected.slot);
    unsigned codec=native_prepare(selected.folder,selected.slot);
    native_log(EV_AUDIO_TIME,0,native_ticks24()-begin);
    if (codec==255) return BAD_TRACK;
    begin=native_ticks24();
    int from_radio=active_format!=0;
    unsigned error=!output_level(from_radio ? 0 : volume_level) ? 2 : 0;
    release_radio_audio();
    if (!error && !local_source()) error=3;
    if (!error && from_radio && !output_level(volume_level)) error=2;
    native_log(EV_AUDIO_TIME,9,native_ticks24()-begin);
    if (!error) {
        begin=native_ticks24();
        if (!decoder_begin(codec)) error=4;
        native_log(EV_AUDIO_TIME,10,native_ticks24()-begin);
    }
    if (error) {
        native_failure(EV_PLAY_ERROR,error,codec);
        return error==4 && !clock_fault() && !bridge_fault() ? BAD_TRACK : OUTPUT_FAILED;
    }
    if (mode==MUSIC_PAUSED && !decoder_pause(1)) return BAD_TRACK;
    open_pending=0;
    // All current decoders expose their duration before the first DMA
    // block. The catalog probe may have stopped before the format header.
    unsigned duration=decoder_duration();
    if (pending_seek==COMMAND_SEEK && duration && seek_to>duration) {
        seek_to=seek_from;
        finish_seek(API_INVALID);
    }
    if (duration && seek_to>=duration) seek_to=duration-1;
    unsigned ms=seek_to;
    seek_to=0;
    if ((ms || pending_seek) && !decoder_seek(ms)) {
        if (pending_seek) rollback_seek();
        else return BAD_TRACK;
    }
    return TRACK_READY;
}

static void player_step(void)
{
    if (!park_step()) return;
    if (!mode || parked) return;
    if (open_pending) {
        if (transport_space()<3) return;
        enum StartResult result=start_track();
        if (result==TRACK_READY) return;
        if (open_pending) native_close();
        if (result==OUTPUT_FAILED) { playback_stop(); return; }
    } else {
        // A very short file may fit inside the gapless look-ahead window
        // before the last silence block has finished. Publish its start first.
        int successor=!start_pending && !pending_seek && (songs.cursor+1<songs.count || saved.prefs.repeat);
        int rc=decoder_step(successor);
        if (rc>=0 && mode==MUSIC_PLAYING && start_pending && decoder_started() && transport_space()) {
            start_pending=0;
            state_event();
        }
        if (rc==3) {
            if (!advance(NATURAL)) playback_stop();
            return;
        }
        if (rc>=0) {
            if (pending_seek && decoder_seek_done()) finish_seek(API_OK);
            return;
        }
        if (bridge_fault()) { playback_stop(); return; }
        if (pending_seek && !decoder_seek_done()) { rollback_seek(); return; }
    }
    finish_seek(API_ERROR);
    native_failure(EV_PLAY_ERROR,5,songs.id);
    entry_event(PLAYBACK_ERROR);
    ++failures;
    if (!advance(BROKEN)) playback_stop();
}

static unsigned get_sleep(unsigned now)
{
    if (!sleeping) return 0;
    if ((int)(sleep_until-now)<=0) return ~0u;
    return (sleep_until-now+999)/1000;
}

static unsigned battery=255, charging, discharging;
static int rep_soc=-1;
__attribute__((noinline)) static void gauge_poll(unsigned now)
{
    static unsigned when;
    if (when && (int)(now-when)<1000) return;
    when=now|1;
    int flags=gauge_word(MAX_FSTAT);
    rep_soc=flags>=0 && !(flags&1) ? gauge_word(MAX_REPSOC) : -1;
    int current=rep_soc<0 ? -1 : gauge_word(MAX_CURRENT);
    int average=current<0 ? -1 : gauge_word(MAX_AVGCURRENT);
    if (average>=0) gauge_temperature_start();
    unsigned level=current<0 ? 255u : (rep_soc+128)/256;
    if (level!=255 && level>100) level=100;
    unsigned active=current>=0 && (int16_t)current>0;
    discharging=average>=0 && (int16_t)average < -128;
    if (battery!=level || charging!=active) {
        battery=level; charging=active;
        BYTE values[]={battery,charging};
        api_event(BATTERY_CHANGED,values,2);
    }
}

static void gauge_report(void)
{
    static const BYTE registers[]={
        MAX_REPSOC,MAX_VFSOC,MAX_VCELL,MAX_AVGVCELL,MAX_CURRENT,MAX_AVGCURRENT,
        MAX_REPCAP,MAX_FULLCAPREP,MAX_DESIGNCAP,MAX_FULLCAPNOM,MAX_CYCLES,MAX_TEMP,
        MAX_TTE,MAX_TTF,MAX_FSTAT,MAX_STATUS,MAX_QH,MAX_FULLSOCTHR,MAX_ICHGTERM,
        MAX_VEMPTY,MAX_AGE,MAX_DIETEMP,MAX_VFOCV,MAX_DEVNAME,MAX_CONFIG
    };
    WORD result[sizeof registers];
    _Static_assert(sizeof result==50,"Player API v1 battery report");
    for (unsigned i=0;i<sizeof registers;i++) {
        int v=gauge_word(registers[i]);
        if (v<0 || (registers[i]==MAX_FSTAT && (v&1))) { api_result(API_ERROR,0,0); return; }
        result[i]=v;
    }
    api_result(API_OK,result,sizeof result);
}

static void state_report(void)
{
    unsigned ms=position(),version=library_version();
    BYTE report[24]={reported_mode()};
    memcpy(report+1,&songs.id,4);
    memcpy(report+5,&ms,4);
    BYTE fields[]={volume_level,confirmed_gain,output_route(),hold_active(),
        saved.prefs.shuffle,saved.prefs.repeat,battery,charging,saved.prefs.charging,library_card()};
    memcpy(report+9,fields,sizeof fields);
    memcpy(report+19,&version,4);
    report[23]=library_stage();
    api_result(API_OK,report,24);
}

static void gain_step(void)
{
    gain_poll(0);
    if (gain_state()<=1) confirmed_gain=gain_state();
    if (!gain_pending && !gain_button) return;
    unsigned value=gain_request(GAIN_UNKNOWN);
    if (value==GAIN_BUSY) return;
    BYTE confirmed=value;
    if (value<=1) confirmed_gain=value;
    if (gain_pending) api_result(value+1==gain_pending ? API_OK : API_ERROR,&confirmed,value<=1);
    if (gain_button && value<=1) one_event(GAIN_CHANGED,value);
    gain_pending=gain_button=0;
}

static void option_command(unsigned op,const BYTE *a,unsigned n)
{
    Session next=saved;
    Preferences *p=&next.prefs;
    BYTE *data;
    unsigned len;
    if (op==GET_DAC_MODE || op==SET_DAC_MODE) {
        unsigned rc=API_OK;
        if (op==SET_DAC_MODE) {
            if (*a>DAC_NOS) { api_result(API_INVALID,0,0); return; }
            unsigned changed=*a!=saved.dac_mode;
            next.dac_mode=*a;
            if (pending_seek || !save_session(&next)) rc=API_ERROR;
            else if (changed && mode && !open_pending && !parked) {
                NativeFormat fmt;
                if (decoder_format(&fmt) && fmt.rate<=192000) {
                    // Reopen PCM at its audible position. Never switch the
                    // bridge underneath an outstanding music descriptor.
                    unsigned ms=position();
                    close_track();
                    seek_to=ms;
                    parked=mode==MUSIC_PAUSED;
                    open_pending=start_pending=!parked;
                    state_event();
                }
            }
        }
        api_result(rc,&saved.dac_mode,1);
        return;
    }
    if (op==GET_PLAYBACK_SETTINGS || op==SET_PLAYBACK_SETTINGS) {
        unsigned rc=API_OK;
        BYTE settings[7];
        if (op==SET_PLAYBACK_SETTINGS) {
            if (n!=sizeof settings || !valid_options(op,a) || !valid_delay(ld_16(a+5))) {
                api_result(API_INVALID,0,0);
                return;
            }
            memcpy(p->playback,a,5);
            next.idle_delay=ld_16(a+5);
            next.idle_configured=1;
            int changed=next.idle_delay!=saved.idle_delay;
            if (!save_session(&next)) rc=API_ERROR;
            else if (changed) pause_power.timing=0;
        }
        memcpy(settings,saved.prefs.playback,5);
        memcpy(settings+5,&saved.idle_delay,2);
        api_result(rc,settings,sizeof settings);
        return;
    }
    if (op==GET_LED_SETTINGS || op==SET_LED_SETTINGS) {
        data=(BYTE *)&next.leds;
        len=sizeof next.leds;
    } else if (op==SET_CHARGING) { data=&p->charging; len=1; }
    else if (op<=SET_AUTO_POWER_OFF) { data=&p->timeout; len=1; }
    else if (op<=SET_BUTTONS) { data=p->buttons; len=9; }
    else if (op<=SET_HOLD_SETTINGS) { data=p->hold; len=6; }
    else { data=p->startup; len=7; }
    if (!(op&1)) { api_result(API_OK,data,len); return; }
    if (n!=len || !valid_options(op,a) || (op==SET_CHARGING && *a>1)) {
        api_result(API_INVALID,0,0); return;
    }
    memcpy(data,a,len);
    if (!save_session(&next)) {
        api_result(API_ERROR,(BYTE *)&saved+(data-(BYTE *)&next),len);
        return;
    }
    if (op==SET_LED_SETTINGS) leds_configure(saved.leds);
    if (op==SET_CHARGING) charge_poll(native_ms(),CHARGE_LOCAL,0);
    api_result(API_OK,data,len);
}

static void control_command(unsigned op,const BYTE *a,unsigned n)
{
    unsigned rc=API_OK,now=native_ms();
    if (op==GET_STATE) { state_report(); return; }
    if (op==GET_BATTERY) { gauge_report(); return; }
    if (op==GET_QUEUE) { request_queue(ld_32(a),ld_32(a+4)); return; }
    if (op==SET_CHARGING || op>=GET_AUTO_POWER_OFF) { option_command(op,a,n); return; }
    if (op==SET_SLEEP || op==GET_SLEEP) {
        if (op==SET_SLEEP) {
            unsigned seconds=ld_32(a);
            if (seconds>86400) { api_result(API_INVALID,0,0); return; }
            sleeping=seconds!=0;
            sleep_until=now+seconds*1000;
        }
        unsigned left=get_sleep(now);
        api_result(API_OK,&left,4); return;
    }
    if (op==PLAY_INDEX) rc=play_entry(op,ld_32(a),saved.prefs.shuffle,saved.prefs.repeat);
    else if (op==PAUSE) rc=pause_track() ? API_OK : API_ERROR;
    else if (op==RESUME) rc=resume_track() ? API_OK : API_ERROR;
    else if (op==STOP) playback_stop();
    else if (op==NEXT || op==PREV) rc=advance(op==NEXT ? FORWARD : BACK) ? API_OK : API_ERROR;
    else if (op==SEEK) {
        if (mode && songs.id==ld_32(a)) {
            rc=jump_to(ld_32(a+4),COMMAND_SEEK);
            if (rc==API_OK) return;
        }
    } else {
        BYTE value=*a;
        int confirmed=1;
        switch (op) {
        case SET_SHUFFLE: rc=apply_modes(value,saved.prefs.repeat); value=saved.prefs.shuffle; break;
        case SET_REPEAT: rc=apply_modes(saved.prefs.shuffle,value); value=saved.prefs.repeat; break;
        case SET_VOLUME:
            if (value>64) rc=API_INVALID;
            else if (!set_level(value)) { rc=API_ERROR; confirmed=0; }
            value=volume_level;
            break;
        case SET_GAIN:
            if (value>1) rc=API_INVALID;
            else {
                unsigned v=set_gain(value);
                if (v==GAIN_BUSY) { gain_pending=value+1; return; }
                if (v!=value) { rc=API_ERROR; confirmed=v<=1; value=v; }
            }
            break;
        case SET_OUTPUT:
            if (value>3) rc=API_INVALID;
            else if (!switch_output(value)) { rc=API_ERROR; confirmed=!output_uncertain; }
            value=output_route();
            break;
        default: rc=API_UNKNOWN; confirmed=0;
        }
        api_result(rc,&value,confirmed && rc!=API_INVALID);
        return;
    }
    api_result(rc,0,0);
}

static void volume_change(int step)
{
    int next=(int)volume_level+step;
    if (next>=0 && next<=64 && set_level(next)) {
        native_log(EV_WHEEL,step>0,volume_level);
        one_event(VOLUME_CHANGED,volume_level);
    }
}

static void seek_key(unsigned action,unsigned delta,int notify)
{
    if (!mode) return;
    unsigned pos=position();
    if (action==BUTTON_FORWARD) pos=delta>~pos ? ~0u : pos+delta;
    else pos=pos>delta ? pos-delta : 0;
    jump_to(pos,notify ? KEY_STEP : KEY_HOLD);
}

static void toggle_input(void);
static void button(unsigned action)
{
    if (action==BUTTON_INPUT) { toggle_input(); return; }
    if (action==BUTTON_OUTPUT) {
        if (switch_output((output_route()+1)&3)) one_event(OUTPUT_CHANGED,output_route());
        return;
    }
    if (action==BUTTON_GAIN) {
        if (!gain_pending && set_gain(gain_state()==GAIN_LOW)==GAIN_BUSY) gain_button=1;
        return;
    }
    if (action==BUTTON_CHARGE) {
        Session next=saved;
        next.prefs.charging^=1;
        if (save_session(&next)) one_event(CHARGING_ENABLED_CHANGED,saved.prefs.charging);
        return;
    }
    if (action==BUTTON_LOUDER || action==BUTTON_QUIETER) {
        volume_change(action==BUTTON_LOUDER ? 1 : -1);
        return;
    }
    if (usb_input) return;
    switch (action) {
    case BUTTON_PLAY: if (mode==MUSIC_PLAYING) pause_track(); else resume_track(); break;
    case BUTTON_STOP: playback_stop(); break;
    case BUTTON_NEXT: case BUTTON_PREV: advance(action==BUTTON_NEXT ? FORWARD : BACK); break;
    case BUTTON_SHUFFLE:
        if (!apply_modes(!saved.prefs.shuffle,saved.prefs.repeat))
            one_event(SHUFFLE_CHANGED,saved.prefs.shuffle);
        break;
    case BUTTON_REPEAT:
        if (!apply_modes(saved.prefs.shuffle,(saved.prefs.repeat+1)%3))
            one_event(REPEAT_CHANGED,saved.prefs.repeat);
        break;
    case BUTTON_FORWARD: case BUTTON_REWIND:
        seek_key(action,ld_16(saved.prefs.playback+1)*1000,1);
        break;
    }
}

static void panel_step(unsigned now,unsigned keys)
{
    static unsigned prev_hold, seeking, last;
    unsigned hold=hold_active();
    if (hold!=prev_hold) { prev_hold=hold; one_event(HOLD_CHANGED,hold); }
    int step=wheel_poll(now);
    if (step || keys) idle_since=now;
    if (step && usb!=SHARING) volume_change(step);
    const BYTE *map=saved.prefs.buttons;
    for (unsigned i=0;i<5;i++) {
        unsigned bit=1u<<i;
        unsigned action=map[2*i];
        if (keys&bit) {
            if (usb!=SHARING || action==BUTTON_INPUT) button(action);
        } else if (i<4) {
            action=map[2*i+1];
            unsigned released=keys&(bit<<8);
            unsigned elapsed=action>=BUTTON_FORWARD ? seek_elapsed(now,i,released) : 0;
            if (elapsed && usb!=SHARING && !usb_input && mode) {
                if (!seeking) { seeking=bit; last=0; }
                if (seeking==bit && (released || elapsed-last>=100)) {
                    seek_key(action,(elapsed-last)*saved.prefs.playback[3],released);
                    last=elapsed;
                    if (released) seeking=0;
                }
            } else if (seeking==bit) {
                if (mode) state_event();
                seeking=0;
            } else if (released && action<BUTTON_FORWARD && (usb!=SHARING || action==BUTTON_INPUT))
                button(action);
        }
    }
}
