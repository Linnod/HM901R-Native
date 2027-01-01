/* Included after fat_source.c. Foreground only. One physical sector or one
   FAT transition per turn. The FatFs window can be replaced between turns. */
static BYTE ahead[12];
static struct {
    unsigned slots, slot, cluster, anchor, span;
    BYTE ordinal, sum, secondary, step, found, direct;
} scan;


/* FatFs is built for CP437. The desktop uses CP866 for SFNs. Both
   share ASCII and the box drawing block at B0..DF. */
static void fs_short_name(const BYTE *row)
{
    static const WORD tail[16] = {
        0x401,0x451,0x404,0x454,0x407,0x457,0x40e,0x45e,
        0xb0,0x2219,0xb7,0x221a,0x2116,0xa4,0x25a0,0xa0
    };
    unsigned j = 0;
    for (unsigned i = 0; i < 11; i++) {
        unsigned c = row[i];
        if (c == ' ') continue;
        if (i == 8) item.fname[j++] = '.';
        if (!i && c == RDDEM) c = DDEM;
        if (c >= 240) c = tail[c-240];
        else if (c >= 224) c += 0x360;
        else if (c >= 176) c = ff_oem2uni(c, CODEPAGE);
        else if (c >= 128) c += 0x390;
        if (row[DIR_NTres] & (i < 8 ? NS_BODY : NS_EXT)) {
            if (IsUpper(c) || (c >= 0x410 && c <= 0x42f)) c += 32;
            else if (c >= 0x400 && c < 0x410) c += 80;
        }
        item.fname[j++] = c;
    }
    item.fname[j] = 0;
}

/* Return FS_MORE only when another physical slot is needed. */
static unsigned fs_item(BYTE *row, int ex)
{
    unsigned type = row[0];
    BYTE *block = volume.dirbuf;
    if (ex) {
        unsigned n = scan.secondary;
        if (!n) {
            if (type != ET_FILEDIR) return FS_MORE;
            if (row[1] < 2 || row[1] > 18) return FS_ERROR;
        } else if (type != (n == 1 ? ET_STREAM : ET_FILENAME))
            return FS_ERROR;
        memcpy(block + n*32, row, 32);
        if (n < block[1]) {
            scan.secondary++;
            return FS_MORE;
        }
        scan.secondary = 0;
        if (!block[XDIR_NumName] || MAXDIRB(block[XDIR_NumName]) != (n+1)*32 ||
            xdir_sum(block) != ld_16(block + XDIR_SetSum)) return FS_ERROR;
        get_fileinfo(&cursor, &item);
        projected_alias();
        if (stream.name_length != block[XDIR_NumName]) return FS_ERROR;
        scan.slot += stream.lfn + 1;
        scan.cluster = ld_32(block + XDIR_FstClus);
        memcpy(ahead, stream.alias, 11);
        ahead[11] = item.fattrib;
        row = ahead;
    } else {
        unsigned attr = row[DIR_Attr] & AM_MASK;
        unsigned ord = scan.ordinal;
        scan.ordinal = 255;
        if (type == DDEM || type == '.') return FS_MORE;
        if (attr == AM_LFN) {
            if (type & LLEF) {
                ord = type &= ~LLEF;
                scan.sum = row[LDIR_Chksum];
            }
            if (type && type == ord && row[LDIR_Chksum] == scan.sum &&
                pick_lfn(volume.lfnbuf, row)) scan.ordinal = type-1;
            return FS_MORE;
        }
        if (attr & AM_VOL) return FS_MORE;
        cursor.blk_ofs = ord || sum_sfn(row) != scan.sum ? UINT32_MAX : 0;
        cursor.dir = row;
        get_fileinfo(&cursor, &item);
        cursor.dir = NULL;
        if (cursor.blk_ofs == UINT32_MAX || !item.altname[0]) fs_short_name(row);
        scan.cluster = ld_clust(&volume, row);
        scan.slot = scan.slots;
    }
    if (scan.slot > MUSIC_LAST_SLOT) return FS_LIMIT;
    unsigned dir = item.fattrib & AM_DIR;
    if ((item.fattrib & (AM_HID | AM_SYS)) || (!dir && (item.fname[0] == '.' && item.fname[1] == '_')) ||
        (!dir && !playable_alias(row))) {
        return FS_MORE;
    }
    if (dir && (scan.cluster < 2 || scan.cluster >= volume.n_fatent)) return FS_ERROR;
    if (!dir) {
        if (!item.fsize || scan.cluster < 2 || scan.cluster >= volume.n_fatent ||
            (ex && !exfat_file(1))) return FS_MORE;
        scan.direct = ex && (block[XDIR_GenFlags] & 2);
    }
    return FS_ROW;
}

static unsigned fs_turn(void)
{
    int ex = volume.fs_type == FS_EXFAT;
    unsigned sector = scan.slots / 16;
    for (;;) {
        if (scan.step) {
            if (scan.slots/16 != sector) return FS_MORE;
            scan.step = 0;
            unsigned next = get_fat(&cursor.obj, cursor.clust);
            int last = ex ? next == 0x7fffffff :
                (next >= 0x0ffffff8 && next <= 0x0fffffff);
            if (cursor.obj.objsize && last != (sector*512 >= cursor.obj.objsize))
                return FS_ERROR;
            if (last) return scan.secondary ? FS_ERROR : FS_OK;
            if (next < 2 || next >= volume.n_fatent || next == scan.anchor)
                return FS_ERROR;
            // Brent's cycle check, no extra FAT reads.
            ++scan.span;
            if (!(scan.span & (scan.span-1))) scan.anchor = next;
            cursor.clust = next;
            cursor.sect = clst2sect(&volume, next);
            return FS_MORE;
        }
        if (scan.slots/16 != sector) return FS_MORE;
        if (move_window(&volume, cursor.sect) != FR_OK) return FS_ERROR;
        BYTE *row = volume.win + (scan.slots % 16)*32;
        if (++scan.slots > (ex ? MAX_DIR_EX/32 : MUSIC_LAST_SLOT)) return FS_LIMIT;
        if (!row[0]) return scan.secondary ? FS_ERROR : FS_OK;
        unsigned status = fs_item(row, ex);
        if (status != FS_ROW && status != FS_MORE && (status || scan.found)) return status;
        if (!(scan.slots % 16)) {
            ++cursor.sect;
            scan.step = !((sector+1) % volume.csize);
        }
        if (status == FS_ROW) return FS_ROW;
    }
}
