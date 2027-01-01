#pragma once
#include <stdint.h>

typedef struct { uint32_t folder; uint16_t slot; } MusicTrack;
enum MusicMode { MUSIC_IDLE=0, MUSIC_PLAYING, MUSIC_PAUSED };

// One non-retained sector, borrowed only during a foreground call.
extern uint8_t media_staging[512];
int mount_card(void);
void unmount_card(void);


// The foreground owns FatFs and the application eMMC controller.
unsigned library_card(void);
unsigned library_card_error(void);
unsigned library_version(void);
unsigned library_count(void);
unsigned library_stage(void);
unsigned library_duration(unsigned id);
int library_target(unsigned id, MusicTrack *target);
unsigned library_preview(unsigned id, unsigned rate);
int library_bulk_reply(void);
int catalog_running(void);
void library_mount(unsigned card);
void library_poll(unsigned now);
void library_command(const uint8_t *p, unsigned n, unsigned offset, unsigned total);
int library_read(uint8_t *dst, unsigned offset, unsigned n);
void library_cancel(void);
void library_shutdown(void);
