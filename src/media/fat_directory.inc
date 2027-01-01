/* Private FatFs cursor. Recreate the current exFAT folder from the
   persisted locator instead of retaining a table of directory handles. */
#if !FF_FS_READONLY || FF_FS_TINY || !FF_FS_EXFAT || FF_LFN_UNICODE != 1
#error Expected read-only FatFs with private sector buffers and UTF-16 names
#endif

static FATFS volume;
static DIR cursor;
static unsigned root_cluster, mounted;
enum { FOLDER_SECTORS=(1u<<20)-1, FOLDER_CONTIGUOUS=1u<<20 };
_Static_assert(MAX_DIR_EX/512<=FOLDER_SECTORS,"exFAT directory size");
typedef struct { uint32_t cluster, info; } Folder;
static Folder location;
static unsigned have_folder;
static FILINFO item;
static struct {
    unsigned folder, next, ordinal, name_length, lfn;
    BYTE alias[11], checksum;
} stream;

static const TCHAR root[] = {'/', 0};

static FRESULT begin_folder(uint32_t folder, int exfat, unsigned first)
{
    FRESULT result = FR_OK;
    // Re-registering the volume invalidates the live FIL, even with private buffers.
    if (!volume.fs_type) {
        result = f_mount(&volume, root, 1);
    }
    if (result != FR_OK)
        return result;
    if (volume.fs_type != (exfat ? FS_EXFAT : FS_FAT32))
        return FR_NOT_READY;
    // f_opendir calls mount_volume, which can invalidate a live FIL when
    // disk_status changes. Start from the already mounted root instead.
    memset(&cursor, 0, sizeof cursor);
    cursor.obj.fs = &volume;
    cursor.obj.id = volume.id;
    if (!exfat) {
        if (volume.dirbase != root_cluster || folder >= volume.n_fatent)
            return FR_NO_PATH;
        cursor.obj.sclust = folder;
        return dir_sdi(&cursor, (first - 1) * SZDIRE);
    }
    if (folder != FAT_LIST_ROOT) {
        if (folder != 3 || !have_folder)
            return FR_NO_PATH;
        const Folder *f = &location;
        cursor.obj.sclust = f->cluster;
        cursor.obj.stat = (f->info & FOLDER_CONTIGUOUS) ? 2 : 0;
        cursor.obj.objsize = (f->info & FOLDER_SECTORS) * 512u;
    }
    memset(&stream, 0, sizeof stream);
    stream.folder = folder;
    stream.next = 1;
    return dir_sdi(&cursor, 0);
}

static FRESULT physical(BYTE *entry)
{
    if (!cursor.sect) return FR_NO_FILE;
    FRESULT result = move_window(&volume, cursor.sect);
    if (result != FR_OK) return result;
    if (!cursor.dir[0]) return FR_NO_FILE;
    memcpy(entry, cursor.dir, SZDIRE);
    result = dir_next(&cursor, 0);
    return result == FR_NO_FILE ? FR_OK : result;
}

static void projected_alias(void)
{
    unsigned n = 0, ext = 0;
    while (item.fname[n]) {
        if (item.fname[n++] == '.') ext = n;
    }
    stream.name_length = n;
    stream.lfn = (n + 12) / 13;
    unsigned id = ++stream.ordinal;
    for (int i = 7; i >= 0; --i) {
        stream.alias[i] = "0123456789ABCDEF"[id & 15];
        id >>= 4;
    }
    for (unsigned i = 0; i < 3; ++i) {
        unsigned ch = ext && ext + i < n ? item.fname[ext + i] : ' ';
        if (ch >= 'a' && ch <= 'z') ch -= 32;
        stream.alias[8 + i] = ch < 128 ? ch : '_';
    }
    stream.checksum = sum_sfn(stream.alias);
}

static FRESULT next_item(void)
{
    FRESULT result = f_readdir(&cursor, &item);
    if (result != FR_OK) return result;
    if (!item.fname[0]) return FR_NO_FILE;
    projected_alias();
    return FR_OK;
}

static void set16(BYTE *dst, unsigned value)
{
    dst[0] = (BYTE)value;
    dst[1] = (BYTE)(value >> 8);
}

static FRESULT projected(BYTE *entry)
{
    memset(entry, 0, SZDIRE);
    unsigned child;
    if (stream.folder != FAT_LIST_ROOT && stream.next <= 2) {
        memset(entry, ' ', 11);
        entry[0] = '.';
        child = stream.folder;
        if (stream.next == 2) {
            entry[1] = '.';
            child = FAT_LIST_ROOT;
        }
        entry[11] = AM_DIR;
    } else {
        if (!stream.lfn && !stream.name_length) {
            FRESULT result = next_item();
            if (result != FR_OK) return result;
        }
        if (stream.lfn) {
            unsigned start = 13 * --stream.lfn;
            entry[0] = (BYTE)(stream.lfn + 1);
            if (start + 13 >= stream.name_length) entry[0] |= 0x40;
            entry[11] = 0x0F;
            entry[13] = stream.checksum;
            for (unsigned j = 0; j < 13; ++j) {
                unsigned i = start + j;
                set16(entry + LfnOfs[j], i <= stream.name_length ? item.fname[i] : 0xFFFF);
            }
            return FR_OK;
        }
        stream.name_length = 0;
        memcpy(entry, stream.alias, 11);
        entry[11] = item.fattrib;
        child = 0;
        set16(entry + 22, item.ftime);
        set16(entry + 24, item.fdate);
        uint32_t length = item.fsize > UINT32_MAX ? UINT32_MAX : (uint32_t)item.fsize;
        memcpy(entry + 28, &length, 4);
    }
    set16(entry + 20, child >> 16);
    set16(entry + 26, child);
    return FR_OK;
}

/* Consume a directory sequentially across pages. Cache the one-entry
   lookahead so a split VFAT name survives a request boundary. */

static FRESULT take(BYTE *entry, int exfat)
{
    if (!exfat) return physical(entry);
    FRESULT result=projected(entry);
    if (result==FR_OK) ++stream.next;
    return result;
}

static unsigned diagnose_vbr(const BYTE *b, unsigned result)
{
    if (ld_16(b + 510) != 0xAA55)
        return 0;
    if (!memcmp(b + 3, "EXFAT   ", 8)) {
        if (b[108] != 9)
            return ((unsigned)b[108] << 16) | (4u << 8) | result;
        if (b[109] >= 16)
            return ((unsigned)b[109] << 16) | (3u << 8) | result;
        return 0;
    }
    if (!memcmp(b + 3, "NTFS    ", 8))
        return (5u << 8) | result;
    if ((b[0] == 0xEB || b[0] == 0xE9) && !memcmp(b + 82, "FAT32   ", 8) && ld_16(b + 11) != 512)
        return (4u << 8) | result;
    return 0;
}

static unsigned diagnose_mount_failure(FRESULT result)
{
    if (result != FR_NO_FILESYSTEM)
        return (unsigned)result;
    if (disk_read(0, media_staging, 0, 1) != RES_OK)
        return (unsigned)result;
    unsigned detail = diagnose_vbr(media_staging, (unsigned)result);
    if (detail)
        return detail;
    if (ld_16(media_staging + 510) != 0xAA55)
        return (unsigned)result;
    DWORD parts[4];
    unsigned count = 0;
    for (unsigned i = 446; i < 510; i += 16) {
        BYTE type = media_staging[i + 4];
        DWORD lba = ld_32(media_staging + i + 8);
        if (lba && (type == 0x07 || type == 0x0B || type == 0x0C))
            parts[count++] = lba;
    }
    for (unsigned i = 0; i < count; ++i) {
        if (disk_read(0, media_staging, parts[i], 1) != RES_OK)
            continue;
        detail = diagnose_vbr(media_staging, (unsigned)result);
        if (detail)
            return detail;
    }
    return (unsigned)result;
}

static unsigned mount_media(const TCHAR *path)
{
    if (mounted)
        return (1u << 8) | 0xFEu;
    FRESULT result = f_mount(&volume, path, 1);
    if (result != FR_OK)
        return diagnose_mount_failure(result);
    if (volume.fs_type == FS_EXFAT)
        root_cluster = FAT_LIST_ROOT;
    else if (volume.fs_type == FS_FAT32 && volume.dirbase >= 2 &&
             volume.dirbase < volume.n_fatent)
        root_cluster = volume.dirbase;
    else
        return ((unsigned)volume.fs_type << 16) | (2u << 8) | 0xFFu;
    fs_volume_capture();
    mounted = 1;
    return FS_OK;
}
