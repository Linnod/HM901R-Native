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

static unsigned mount_media(const TCHAR *path)
{
    if (mounted || f_mount(&volume, path, 1) != FR_OK)
        return FS_ERROR;
    if (volume.fs_type == FS_EXFAT)
        root_cluster = FAT_LIST_ROOT;
    else if (volume.fs_type == FS_FAT32 && volume.dirbase >= 2 &&
             volume.dirbase < volume.n_fatent)
        root_cluster = volume.dirbase;
    else
        return FS_ERROR;
    fs_volume_capture();
    mounted = 1;
    return FS_OK;
}
