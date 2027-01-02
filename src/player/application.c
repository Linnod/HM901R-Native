/* Native foreground. USB storage and Bluetooth never own media together. */
#include "../core/board.h"
#include "../usb/usb.h"
#include "../storage/storage_layout.h"

#include "api.h"
#include "history.h"
#include "../bluetooth/transport.h"
#include "../library/library.h"
#include "player_data.h"

enum { UNPLUGGED, PROBING, RETRY_WAIT, SHARING, RELEASED };
static unsigned usb, media_ready;
static unsigned power_action, power_at;
static unsigned usb_input;

#include "player_ota.h"
#include "reports.h"
#include "controls.inc"


static void unmount(void)
{
    playback_clear();
    unmount_card();
    cached_lba=0;
}

__attribute__((noinline)) void card_remount(void)
{
    unmount();
    library_mount(!sd_present() ? 0 : mount_card() ? 1 : 2);
    media_ready=1;
}

int preload_allowed(void)
{
    return !active_format && !radio_format && !catalog_running() &&
           !ota_state() && !usb_input && usb!=SHARING;
}

unsigned history_flags(void)
{
    unsigned safe=0;
    if (preload_allowed() && !open_pending && !output_uncertain && !start_pending) {
        if (mode!=MUSIC_PLAYING) safe=HISTORY_IDLE;
        else if (audio_history_ready()) safe=HISTORY_BUFFERED;
    }
    return reported_mode() | ((confirmed_gain&1)<<2) | ((output_route()&3)<<3) |
        (usb_present()<<5) | (!charge_setting()<<6) | (!!usb_input<<7) |
        (!!active_format<<8) | ((usb==SHARING)<<9) | (charge_complete()<<13) | safe;
}

static void resume_local(void)
{
    storage_invalidate();
    card_remount();
    restore_queue(2,0);
}

static void toggle_input(void)
{
    if (output_uncertain || catalog_running() || ota_state() || (!usb_input && !usb_present())) return;
    if (!wake_output()) return;
    if (usb==SHARING) {
        if (!msc_run(MSC_IDLE)) return;
        msc_run(MSC_CLOSE);
        release_usb();
        usb=RELEASED;
        resume_local();
    } else if (usb==PROBING || usb==RETRY_WAIT) {
        if (usb==PROBING) release_usb();
        usb=RELEASED;
    }
    if (!pause_track() || (!output_level(0) && !usb_input)) return;
    if (dac_mode()!=DAC_OS) park_track();
    reset_radio_audio();
    transport_disconnect();
    usb_input=!usb_input;
    int ok=switch_input(usb_input);
    if (!usb_input && mode && !parked) ok=ok && local_source();
    if (ok) output_level(volume_level);
    charge_route(native_ms(),!ok ? USB_ROUTE_ERROR : usb_input ? USB_ENTER : USB_EXIT);
}

__attribute__((noinline)) static void poll_usb(unsigned now)
{
    static unsigned retry_at;
    int cable=usb_present();
    // Read the event only with clocks running. Never restart after a
    // bus reset, successful eject, DAC selection or a second timeout.
    int reset=usb==PROBING && cable && usb_reset_pending() && resume_clocks();
    int retry=(usb==PROBING || usb==RETRY_WAIT) && retry_at &&
              (int)(now-retry_at)>=0 && !reset;
    if (cable && !usb_input && (usb==UNPLUGGED || retry)) {
        if (retry) {
            retry_at=0;
            usb_mark(USB_PROBE_RETRY);
            if (usb==PROBING) release_usb();
        } else {
            usb_mark(USB_VBUS);
            retry_at=(now+1200u)|1u;
        }
        if (probe_usb()) {
            usb=PROBING;
            usb_mark(USB_PROBE_READY);
        } else {
            usb_mark(USB_PROBE_FAILED);
            release_usb();
            usb=retry ? RELEASED : RETRY_WAIT;
        }
    }

    if (reset && !catalog_running() && !ota_state()) {
        usb_mark(USB_HOST);
        usb_detach();
        if (media_ready) session_save();
        usb_mark(USB_SAVED);
        reset_radio_audio();
        transport_disconnect();
        unmount();
        media_ready=0;
        sd_start();
        usb_mark(USB_SD);
        usb=msc_run(MSC_OPEN) ? SHARING : RELEASED;
        if (usb==RELEASED) { release_usb(); resume_local(); }
    }
    if (usb==SHARING && (!cable || !msc_run(MSC_POLL))) {
        msc_run(MSC_CLOSE);
        release_usb();
        usb=RELEASED;
        resume_local();
    }
    if (!cable) {
        if (usb==PROBING) release_usb();
        if (usb==UNPLUGGED && !usb_input) park_usb();
        usb=UNPLUGGED;
    }
}

static struct {
    BYTE code, status, data[64];
    unsigned stream;
} reply;

void api_result(unsigned status,const void *data,unsigned len)
{
    if (len>sizeof reply.data) { status=API_ERROR; len=0; }
    reply.status=status;
    reply.stream=0;
    native_error(reply.code,status==API_ERROR);
    if (len) memcpy(reply.data,data,len);
    transport_reply(2+len);
}

void api_stream(unsigned len)
{
    if (len>0xffffff-2) { api_result(API_ERROR,0,0); return; }
    reply.status=API_OK;
    reply.stream=1;
    transport_reply(len+2);
}

void api_event(unsigned code,const void *data,unsigned n)
{
    BYTE event[14];
    if (n>=sizeof event) return;
    event[0]=code;
    if (n) memcpy(event+1,data,n);
    transport_event(event,n+1);
}

int api_read(BYTE *dst,unsigned off,unsigned n)
{
    if (off<2) {
        if (!off && n) { *dst++=reply.code; n--; off++; }
        if (n) { *dst++=reply.status; n--; off++; }
        if (!n) return 1;
    }
    off-=2;
    if (reply.stream) {
        if (reply.code==GET_QUEUE) memcpy(dst,(BYTE *)&listing.page+off,n);
        else if (reply.code==GET_DIAGNOSTICS || reply.code==GET_BATTERY_HISTORY) memcpy(dst,diagnostics()+off,n);
        else return library_read(dst,off,n);
    } else memcpy(dst,reply.data+off,n);
    return 1;
}

void api_cancel(void)
{
    listing.limit=0;
    library_cancel();
    storage_report(0);
    ota_disconnect();
    gain_pending=0;
    if (pending_seek==COMMAND_SEEK) pending_seek=NO_SEEK;
    reply.code=0;
}

static void request_power(unsigned op)
{
    if (catalog_running() || usb==SHARING || !stage_status() || ota_state()==OTA_RECEIVING ||
        (op==REBOOT && !reboot_power_ready()) || !session_save()) {
        api_result(API_ERROR,0,0);
        return;
    }
    reset_radio_audio();
    close_track();
    mode=0;
    power_action=op;
    power_at=native_ms();
    api_result(API_OK,0,0);
}

// Only complete commands may change state. Fixed records fit in window
// zero. Variable-length requests have private streaming parsers.
void api_command(const BYTE *p,unsigned n,unsigned offset,unsigned total)
{
    static const BYTE args[CLEAR_BATTERY_HISTORY+1]={
        [PLAY_INDEX]=4,[GET_QUEUE]=8,[SEEK]=8,[SET_SHUFFLE]=1,[SET_REPEAT]=1,[SET_VOLUME]=1,
        [SET_GAIN]=1,[SET_OUTPUT]=1,[SET_CHARGING]=1,[SET_SLEEP]=4,
        [SET_AUTO_POWER_OFF]=1,[SET_BUTTONS]=9,[SET_HOLD_SETTINGS]=6,
        [SET_PLAYBACK_SETTINGS]=7,[SET_STARTUP_SETTINGS]=7,[GET_LIBRARY]=8,
        [GET_DIAGNOSTICS]=1,[OTA_BEGIN]=8,[SET_LED_SETTINGS]=sizeof(LedSettings),[SET_DAC_MODE]=1,
        [GET_BATTERY_HISTORY]=9,[SET_TIME]=4,[CLEAR_BATTERY_HISTORY]=4
    };
    if (!offset) reply.code=*p;
    unsigned op=reply.code;
    int last=offset+n==total;
    if (power_action) { if (last) api_result(API_ERROR,0,0); return; }
    if ((op==REBUILD_LIBRARY && ota_state()) || (op==OTA_BEGIN && catalog_running())) {
        if (last) api_result(API_ERROR,0,0);
        return;
    }
    if (op==GET_TRACK_INFO || (op>=GET_CARD_INFO && op<=CANCEL_LIBRARY_REBUILD)) {
        if (last && (op==REBUILD_LIBRARY || op==CANCEL_LIBRARY_REBUILD)) idle_since=native_ms();
        library_command(p,n,offset,total);
        return;
    }
    if (op==OTA_DATA) { ota_block(p,n,offset,total); return; }
    if (op==PLAY) {
        unsigned rc=play_window(p,n,offset,total);
        if (!last) return;
        idle_since=native_ms();
        if (!rc) rc=play_entry(op,ld_32(incoming.tail),incoming.tail[4],incoming.tail[5]);
        api_result(rc,0,0);
        return;
    }
    if (!last) return;
    if (!op || (op>SET_LED_SETTINGS && op<GET_DAC_MODE) || op>CLEAR_BATTERY_HISTORY) { api_result(API_UNKNOWN,0,0); return; }
    unsigned history=op==GET_DIAGNOSTICS && n>=2 && p[1]==6;
    if (total!=1u+args[op]+4*history) { api_result(API_INVALID,0,0); return; }
    if (op==CLEAR_BATTERY_HISTORY || op==PLAY_INDEX || (op>=PAUSE && op<=SET_OUTPUT) ||
        (op>=SET_CHARGING && op<=SET_STARTUP_SETTINGS && (op&1)) ||
        (op>=OTA_BEGIN && op<=POWER_OFF) || op==SET_LED_SETTINGS || op==SET_DAC_MODE)
        idle_since=native_ms();
    switch (op) {
    case GET_DEVICE_INFO: {
        if (!native_storage_ready()) { api_result(API_ERROR,0,0); return; }
        const struct __attribute__((packed)) {
            uint32_t device_id, firmware_version;
            uint16_t api_version;
            uint32_t firmware_crc;
        } info={usb_cid,handoff[2],1,handoff[3]};
        api_result(API_OK,&info,sizeof info);
        break;
    }
    case GET_SYSTEM_INFO:
        storage_report(1);
        break;
    case GET_SYSTEM_STATS:
        system_stats(reply.data);
        reply.status=reply.stream=0;
        transport_reply(27);
        break;
    case GET_TIME:
    case SET_TIME:
    case CLEAR_BATTERY_HISTORY:
    case GET_BATTERY_HISTORY_INFO:
    case GET_BATTERY_HISTORY: history_command(op,p); break;
    case GET_DIAGNOSTICS: diagnostic_command(p[1],history ? ld_32(p+2) : 0); break;
    case GET_OTA_STATUS: case OTA_BEGIN: case OTA_CANCEL:
        if (op==OTA_BEGIN && !resume_clocks()) api_result(API_ERROR,0,0);
        else ota_command(op,p+1);
        break;
    case REBOOT: case POWER_OFF: request_power(op); break;
    default: control_command(op,p+1,total-1);
    }
}

void app_start(void)
{
    keys_start();
    native_stage(NS_KEYS);
    audio_power_start();
    volume_restore();
    native_stage(NS_UART_BEGIN);
    radio_start();
}

static void shutdown_player(int reboot,int critical)
{
    resume_clocks();
    library_shutdown();
    if (usb==SHARING) msc_run(MSC_CLOSE);
    charge_poll(native_ms(),CHARGE_OFF,0);
    audio_summary();
    radio_report();
    radio_sample(RADIO_POWER);
    transport_disconnect();
    native_stage(NS_POWER);
    if (!power_action && usb!=SHARING && media_ready) session_save();
    reset_radio_audio();
    close_track();
    if (!critical && !ota_state() && !usb_input && usb!=SHARING)
        history_poll(native_ms(),1);
    park_shutdown();
    native_stage(NS_RESET);
    __asm__ volatile("dsb" ::: "memory");
    power_down(reboot);
}

void app_poll(void)
{
    native_stage(NS_POLL);
    unsigned now=native_ms();
    if (power_action) {
        transport_poll(now,rep_soc);
        // A lost connection or a partial second request must not keep an
        // accepted shutdown pending indefinitely. Leave time for the ACK.
        if (low_battery(now)) shutdown_player(0,1);
        if (keys_poll(now,&idle_since)&0x1000) shutdown_player(0,0);
        if (now-power_at>=350 && (!transport_busy() || now-power_at>=1500)) {
            if (power_action==REBOOT && !reboot_power_ready()) {
                power_action=0;
                if (saved.mode) state_event();
            } else shutdown_player(power_action==REBOOT,0);
        }
        return;
    }
    poll_usb(now);
    if (usb!=SHARING && !media_ready) {
        stage_status();
        card_remount();
        restore_media();
    }
    if (usb_input && !usb_present()) toggle_input();
    unsigned keys=keys_poll(now,&idle_since);
    if (keys) native_log(EV_KEY,0,keys);
    if (low_battery(now)) shutdown_player(0,1);
    if (keys&0x1000) shutdown_player(0,0);
    gain_step();
    panel_step(now,keys);
    charge_poll(now,usb_input ? CHARGE_USB : CHARGE_LOCAL,keys);
    gauge_poll(now);
    history_poll(now,0);
    if (usb!=SHARING && !usb_input) {
        journal_poll(now);
        unsigned change=transport_poll(now,rep_soc);
        if (power_action) return;
        library_poll(now);
        player_step();
        radio_audio_step(now,change);
        queue_step();
        storage_step();
        stage_poll();
    }
    if (pause_power.phase==OUTPUT_ON) leds_poll(catalog_running());
    int protected=usb==SHARING || catalog_running() || ota_state();
    unsigned minutes=saved.prefs.timeout;
    if (protected || history_clearing() || !discharging || usb_input || active_format || mode==MUSIC_PLAYING || !minutes)
        idle_since=now;
    else if (now-idle_since>=60000*minutes) shutdown_player(0,0);
    if (!protected && get_sleep(now)==~0u) shutdown_player(0,0);
}
