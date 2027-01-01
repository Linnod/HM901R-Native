#pragma once
#include <stdint.h>
unsigned native_ms(void);
unsigned native_ticks24(void);
void delay_us(unsigned us);
void native_error(unsigned op, int failed);
#include "journal_events.h"
void native_log(unsigned event, unsigned arg, unsigned detail);
void native_failure(unsigned event, unsigned arg, unsigned detail);
unsigned native_live(unsigned sid, unsigned token, unsigned part, uint8_t *out);
// Stable diagnostic IDs for the PC journal reader.
enum NativeStage {
    NS_ENTRY=1, NS_TIMER, NS_KEYS, NS_UART_BEGIN, NS_UART_READY, NS_LOOP,
    NS_POLL, NS_RX, NS_TX=10, NS_SD=12, NS_MOUNT, NS_MOUNTED,
    NS_POWER, NS_RESET, NS_RADIO_HIGH, NS_RADIO_MISMATCH,
    NS_RADIO_LOW, NS_RADIO_LOW_MISMATCH, NS_UART_FAILED, NS_LIMIT
};
void native_stage(enum NativeStage stage);
int native_storage_ready(void);
int native_ota_io(unsigned lba, const unsigned *data, unsigned *out);
unsigned sd_capacity(void);
int sd_present(void);
int sd_changed(void);
int storage_clocks(int low_power);
int native_same_volume(unsigned *vbr);
int sd_start(void);
int native_read(unsigned sector, unsigned n, void *dst);
void archive_fault(void);
int native_journal_write(unsigned sector, const void *src);
int native_clock_write(unsigned index, const void *src);
int native_battery_write(unsigned offset, const void *src);
int charge_complete(void);
int audio_history_ready(void);
int native_settings_write(unsigned index, const void *src);
int native_catalog_write(unsigned sector, unsigned n, const void *src);
int native_resource_read(unsigned offset, void *dst, unsigned size);
int low_battery(unsigned now);
int usb_present(void);
enum BatterySample { USB_INTERVAL, USB_ENTER, USB_CHARGE_SHORT, USB_CHARGE_LONG,
                     USB_EXIT, USB_ROUTE_ERROR, LOCAL_INTERVAL, PROBE_BEGIN, PROBE_END };
enum ChargeMode { CHARGE_OFF, CHARGE_LOCAL, CHARGE_USB };
enum { CHARGE_BLOCK=16 };
unsigned charge_setting(void);
void charge_poll(unsigned now, enum ChargeMode mode, unsigned keys);
enum { LED_OFF, LED_TIMED, LED_ALWAYS };
typedef struct {
    uint8_t gain_mode, output_mode, usb_mode, charge_led, library_led, duration_s;
} LedSettings;
void leds_configure(LedSettings settings);
void leds_poll(int rebuilding);
void charge_route(unsigned now, enum BatterySample reason);
int switch_input(int usb);
int select_output(unsigned route, int retry);
unsigned output_route(void);
int reboot_power_ready(void);
__attribute__((noreturn)) void power_down(int reboot);
void keys_start(void);
enum { KEY_POWER=16, HOLD_WHEEL=32, HOLD_ALL=63 };
unsigned hold_mask(void);
unsigned hold_active(void);
unsigned keys_poll(unsigned now, unsigned *idle_since);
int keys_quiet(void);
void gain_poll(unsigned keys);
enum { GAIN_LOW, GAIN_HIGH, GAIN_BUSY, GAIN_UNKNOWN };
unsigned gain_state(void);
void gain_restore_high(void);
unsigned gain_request(unsigned desired);
int wheel_poll(unsigned now);
void dma_irq(void);
void wheel_irq(void);
void clock_report(void);
int clock_fault(void);
void clock_retry(void);
void clock_uart_fallback(void);
void radio_report(void);
unsigned clock_mhz(void);
unsigned clock_bb_mhz(void);
unsigned clock_fast_mhz(void);
int park_clocks(void);
int resume_clocks(void);
int player_quiet(void);
int radio_quiet(void);
int scan_clock_begin(void);
void scan_clock_end(void);
void sd_cache(void *buffer);
void sd_playback_cache(void *buffer);
void sd_report(void);
int native_fat_sector(unsigned lba);
enum { OPEN_SECTORS=16 };
void sd_open_begin(void *buffer);
void sd_open_report(void);
void app_start(void);
void app_poll(void);
void radio_start(void);
int radio_service(unsigned now);
void radio_reset_wait(void);
enum RadioPoint { RADIO_START, RADIO_RUNNING, RADIO_POWER };
typedef struct {
    uint32_t magic, config, received, sample[3][4];
} RadioTrace;
extern RadioTrace radio_trace;
void radio_sample(enum RadioPoint point);
int radio_receive(void);
void radio_irq(void);
void radio_disconnect(void);
void audio_power_start(void);
void audio_summary(void);
int audio_quiet(void);
int output_can_park(void);
int output_down(unsigned step);
int output_up(unsigned step,unsigned level);
void output_shutdown(void);
int output_level(unsigned level);
int local_source(void);
int bluetooth_source(void);
int bluetooth_start(unsigned code);
void bluetooth_stop(void);
void native_close(void);

void decoder_clock_track(const uint8_t *tail,unsigned size);
void decoder_clock_probe(const uint8_t *data,unsigned bytes,unsigned size);
void decoder_clock_ape_stop(void);
int decoder_begin(unsigned codec);
int decoder_step(int successor);
int decoder_started(void);
int preload_allowed(void);
unsigned playback_successor(void);
int playback_from_stop(void);
void preload_release(void);
void preload_join(unsigned id);
void native_continue(int replacing);
int native_manual_tail(void);
enum DacMode { DAC_OS, DAC_SRC, DAC_NOS };
unsigned dac_mode(void);
int bridge_restore(void);
int bridge_fault(void);
unsigned decoder_position(void);
unsigned decoder_duration(void);
typedef struct {
    unsigned decoder, rate, bits, duration, native;
} NativeFormat;
int decoder_format(NativeFormat *format);
int decoder_pause(int pause);
int decoder_manual_pause(void);
int decoder_live_seek(unsigned ms);
int decoder_seek(unsigned ms);
int decoder_seek_done(void);
unsigned native_prepare(unsigned folder, unsigned slot);
