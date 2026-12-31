#include "music_file.h"
#include "diskio.h"

// The projected alias truncates extensions and saturates file sizes.
// Check the actual exFAT set left in dirbuf by f_readdir before using either.
static int exfat_file(int wide)
{
    const BYTE *set = volume.dirbuf;
    unsigned n = set[XDIR_NumName];
    if (!item.fsize || (!wide && item.fsize > UINT32_MAX) ||
        ld_64(set + XDIR_ValidFileSize) != item.fsize ||
        (set[XDIR_GenFlags] & ~2u) != 1)
        return 0;
    for (unsigned i = 0; i < n; ++i)
        if (!item.fname[i]) return 0;
    // AIF and AIFF both end in F. Check the actual dot before stripping
    // a fourth character from a projected extension.
    if (n >= 4 && item.fname[n-4] == '.') return 1;
    if (n < 5 || item.fname[n-5] != '.') return 0;
    unsigned last = item.fname[n-1] | 32;
    return (last == 'c' && !memcmp(stream.alias + 8, "FLA", 3)) ||
           (last == 'f' && !memcmp(stream.alias + 8, "AIF", 3));
}

static unsigned fat_row(unsigned folder, unsigned slot, BYTE *entry)
{
    if (folder < 2 || !slot || slot > MUSIC_LAST_SLOT)
        return FS_ERROR;
    int exfat = root_cluster == FAT_LIST_ROOT;
    FRESULT result = FR_OK;
    // Replay the same dot, LFN and short slots as the library. During a forward
    // scan, keep the directory cursor so traversal is linear in skipped slots.
    if (!exfat || stream.folder != folder || stream.next != slot) {
        stream.folder = 0;
        result = begin_folder(folder, exfat, slot);
    }
    while (result == FR_OK) {
        result = take(entry, exfat);
        if (!exfat || stream.next > slot) break;
    }
    if (result != FR_OK) {
        stream.folder = 0;
        return FS_ERROR;
    }
    // Reject invalid exFAT data lengths before narrowing to 32 bits.
    if (exfat && !(entry[DIR_Attr] & (AM_DIR | AM_VOL)) && !exfat_file(0))
        entry[DIR_Attr] |= AM_HID;
    return FS_OK;
}

// R0.16 validates VFAT ordinals and the alias checksum. Start at most 20
// slots before the known short name and require the same physical entry.
static int track_name(unsigned slot, const BYTE *entry)
{
    DWORD position = (slot - 1) * SZDIRE;
    if (dir_sdi(&cursor, slot > 20 ? position - 20 * SZDIRE : 0) != FR_OK)
        return 0;
    while (DIR_READ_FILE(&cursor) == FR_OK && cursor.dptr <= position) {
        if (cursor.dptr == position) {
            if (memcmp(cursor.dir, entry, SZDIRE)) return 0;
            memset(item.fname, 0, sizeof item.fname);
            get_fileinfo(&cursor, &item);
            return item.fname[0] != 0;
        }
        if (dir_next(&cursor, 0) != FR_OK) break;
    }
    return 0;
}

static void fat_release(void)
{
    if (plan.phase==PLAN_SERVE) music_plan_cancel();
    if (track.obj.fs == &volume) f_close(&track);
    track.obj.fs = 0;
}

static int music_row(unsigned folder, unsigned slot, BYTE *entry)
{
    if (!mounted || (disk_status(0)&STA_NOINIT)) return FS_ERROR;
    return fat_row(folder,slot,entry) || !entry[0] || !playable_alias(entry) ||
           (disk_status(0)&STA_NOINIT);
}

int music_open(uint32_t folder, unsigned slot, MusicFile *file, uint8_t extension[3])
{
    BYTE entry[SZDIRE];
    plan_open(folder,slot);
    if (track.obj.fs || !mounted || (disk_status(0)&STA_NOINIT)) return FS_ERROR;
    // Revalidate the physical directory slot and build a complete private CLMT.
    stream.folder=0;
    volume.fs_type=0;
    if (fat_row(folder,slot,entry) || entry[0]==DDEM || entry[0]=='.' ||
        (entry[DIR_Attr] & (AM_DIR | AM_VOL | AM_HID | AM_SYS))) return FS_ERROR;
    DWORD length=ld_32(entry+DIR_FileSize);
    if (!length || (volume.fs_type==FS_FAT32 && !track_name(slot,entry))) return FS_ERROR;
    if (!bind_track(entry,length)) {
        fat_release();
        return FS_ERROR;
    }
    memcpy(extension,entry+8,3);
    *file=(MusicFile){length,0,1};
    return FS_OK;
}

void music_file_close(MusicFile *file)
{
    if (file->open) fat_release();
    file->open=0;
}

int music_file_read(MusicFile *file, void *dst, uint32_t count, uint32_t *done)
{
    *done=0;
    if (!file->open || file->position>file->size) return 0;
    unsigned left=file->size-file->position;
    if (count>left) count=left;
    if (!count) return 1;
    UINT n=0;
    FRESULT result=f_read(&track,dst,count,&n);
    if (n>count) return 0;
    file->position+=n;
    *done=n;
    return result==FR_OK;
}

int music_file_seek(MusicFile *file, uint32_t position)
{
    if (!file->open || position>file->size || f_lseek(&track,position)!=FR_OK ||
        f_tell(&track)!=position) return 0;
    file->position=position;
    return 1;
}
