#pragma once
#include <stdint.h>

enum PlayerStatus { API_OK, API_UNKNOWN, API_INVALID, API_ERROR };
enum PlayerCommand {
    GET_DEVICE_INFO=1, GET_STATE, GET_TRACK_INFO, PLAY, PLAY_INDEX, GET_QUEUE,
    PAUSE, RESUME, STOP, NEXT, PREV, SEEK, SET_SHUFFLE, SET_REPEAT, SET_VOLUME,
    SET_GAIN, SET_OUTPUT, GET_BATTERY, SET_CHARGING, GET_SLEEP, SET_SLEEP,
    GET_AUTO_POWER_OFF, SET_AUTO_POWER_OFF, GET_BUTTONS, SET_BUTTONS,
    GET_HOLD_SETTINGS, SET_HOLD_SETTINGS, GET_PLAYBACK_SETTINGS,
    SET_PLAYBACK_SETTINGS, GET_STARTUP_SETTINGS, SET_STARTUP_SETTINGS,
    GET_CARD_INFO, GET_LIBRARY_INFO, GET_LIBRARY, REBUILD_LIBRARY,
    CANCEL_LIBRARY_REBUILD, GET_SYSTEM_INFO, GET_SYSTEM_STATS, GET_DIAGNOSTICS,
    GET_OTA_STATUS, OTA_BEGIN, OTA_DATA, OTA_CANCEL, REBOOT, POWER_OFF,
    GET_LED_SETTINGS, SET_LED_SETTINGS,
    GET_DAC_MODE=0x35, SET_DAC_MODE
};
enum PlayerEvent {
    TRACK_CHANGED=0x80, PLAYBACK_CHANGED, SHUFFLE_CHANGED, REPEAT_CHANGED,
    VOLUME_CHANGED, GAIN_CHANGED, OUTPUT_CHANGED, BATTERY_CHANGED,
    CHARGING_ENABLED_CHANGED, HOLD_CHANGED, CARD_CHANGED, LIBRARY_PROGRESS,
    LIBRARY_CHANGED, PLAYBACK_ERROR, QUEUE_CHANGED
};

void api_result(unsigned status,const void *data,unsigned len);
void api_stream(unsigned len);
void api_event(unsigned code,const void *data,unsigned n);
void playback_clear(void);
void playback_stop(void);
void card_remount(void);
void system_stats(uint8_t *dst);
void system_info(uint8_t *dst);
unsigned seek_elapsed(unsigned now,unsigned key,unsigned released);
int native_ranges_write(unsigned lba, const void *src);
