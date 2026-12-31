/* One foreground-owned, read-only stream. Short reads report any
   delivered prefix even on error. Seek is absolute and must be exact. */
#pragma once
#include <stdint.h>

typedef struct {
    uint32_t size, position;
    int open;
} MusicFile;

int music_open(uint32_t folder, unsigned slot, MusicFile *file, uint8_t extension[3]);
int music_file_read(MusicFile *file, void *dst, uint32_t count, uint32_t *done);
int music_file_seek(MusicFile *file, uint32_t position);
void music_file_close(MusicFile *file);
int playable_alias(const uint8_t *row);
unsigned music_probe(MusicFile *file, const uint8_t extension[3]);

// Foreground only. The caller verifies queue and catalog ownership before
// join. Offer a word-aligned prefix for FLAC or prefix + trailer for ALAC
// only while the matching code is ready. NULL allows just the FAT walk.
enum { MUSIC_PLAN_PREFIX=127*512, MUSIC_PLAN_ALAC=MUSIC_PLAN_PREFIX+40*512 };
void music_plan_start(unsigned folder, unsigned slot, unsigned cluster,
                      unsigned size, unsigned codec, unsigned rate);
void music_plan_poll(uint8_t *preview);
void music_plan_join(void);
void music_plan_cancel(void);
void music_plan_drop(void); // Release only the preview before reusing its buffer.
int music_plan_read(void *dst, unsigned lba, unsigned count);
