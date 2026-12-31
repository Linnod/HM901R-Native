/* Kept in the library translation unit to use FatFs private directory,
   allocation and link-map primitives without exporting mutable cursors. */
#include "ff.c"
enum {
    FS_OK=0, FS_ERROR=6, FS_LIMIT=8, FS_MORE=0x100, FS_ROW,
    MUSIC_LAST_SLOT=65534, FAT_LIST_ROOT=0x0fffffef
};
static void fs_volume_capture(void);
#include "fat_directory.inc"
#include "fat_stream.inc"
#include "fat_source.inc"
#include "fs_directory.inc"
#include "fs_metadata.inc"
#include "fs_tags.inc"

static struct {
    uint64_t sectors;
    uint32_t serial;
    uint16_t fat_flags;
    BYTE valid;
} media_info;

static void fs_volume_capture(void)
{
    memset(&media_info, 0, sizeof media_info);
    if (move_window(&volume, volume.volbase) != FR_OK)
        return;
    const BYTE *vbr = volume.win;
    media_info.valid = 2;
    if (volume.fs_type == FS_EXFAT) {
        media_info.sectors = ld_64(vbr + 72);
        media_info.serial = ld_32(vbr + 100);
        media_info.valid |= 1;
    } else {
        media_info.fat_flags = ld_16(vbr + 40);
        media_info.sectors = ld_16(vbr + 19);
        if (!media_info.sectors) media_info.sectors = ld_32(vbr + 32);
        if (vbr[66] == 0x29) {
            media_info.serial = ld_32(vbr + 67);
            media_info.valid |= 1;
        }
    }
}

#include "fs_free.inc"
