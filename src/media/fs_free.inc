// Count free clusters exactly before committing the library bank.
enum { FREE_IDLE, FREE_ACTIVE, FREE_DONE, FREE_FAILED };
enum { FREE_COUNT, FREE_ROOT, FREE_END };
static struct {
    uint32_t processed, available, sector;
    BYTE state, phase;
} space;

static void free_start(void)
{
    memset(&space, 0, sizeof space);
    space.state = FREE_ACTIVE;
    if (volume.fs_type == FS_EXFAT) {
        space.phase = FREE_ROOT;
    } else {
        unsigned flags = media_info.fat_flags;
        unsigned copy = (flags & 128) ? flags & 15 : 0;
        if (!(media_info.valid & 2) || copy >= volume.n_fats)
            space.state = FREE_FAILED;
        space.sector = volume.fatbase + copy * volume.fsize;
    }
}

static int free_count_turn(unsigned *budget)
{
    if (space.state != FREE_ACTIVE) return 0;
    if (volume.n_fatent <= 2) goto failed;
    unsigned total = volume.n_fatent-2;
    if (space.processed >= total) goto failed;
    BYTE *data = media_staging;
    unsigned sector = space.sector;
    if (space.phase == FREE_ROOT)
        sector += clst2sect(&volume, volume.dirbase);
    if (space.phase == FREE_END)
        sector = volume.fatbase + sector / 128;
    // The catalog owns its own idle turns. Reuse the closed stream map
    // only while stopped, never across a yield or during a playback task.
    unsigned count = 1;
    if (space.phase == FREE_COUNT && *budget > 1 && !track.obj.fs) {
        unsigned bitmap = volume.fs_type == FS_EXFAT;
        unsigned remaining = total - space.processed;
        if (!bitmap && !space.processed) remaining += 2; // FAT[0..1]
        unsigned shift = bitmap ? 12 : 7;
        unsigned sectors = ((remaining - 1) >> shift) + 1;
        count = sectors < *budget ? sectors : *budget;
        if (count > 8) count = 8;
        _Static_assert(sizeof scratch.map >= 8 * 512, "allocation batch");
        if (count > 1) data = (BYTE *)scratch.map;
    }
    *budget -= count;
    if (disk_read(0, data, sector, count) != RES_OK) goto failed;

    // R0.16 checks a contiguous bitmap chain at mount, but does not check
    // the directory length against ClusterCount. Verify its last link too.
    if (space.phase == FREE_ROOT) {
        for (unsigned i = 0; i < 512; i += 32) {
            BYTE *p = data+i;
            if (!*p) goto failed;
            if (*p != ET_BITMAP) continue;
            unsigned first = ld_32(p+20);
            unsigned last = first + ((total-1)/4096) / volume.csize;
            if (p[1] || ld_64(p+24) != (total-1)/8+1 ||
                clst2sect(&volume, first) != volume.bitbase ||
                last < first || last >= volume.n_fatent)
                goto failed;
            space.sector = last;
            space.phase = FREE_END;
            return 1;
        }
        if (++space.sector >= volume.csize) goto failed;
        return 1;
    }
    if (space.phase == FREE_END) {
        if (ld_32(data+4*(space.sector % 128)) != UINT32_MAX) goto failed;
        space.sector = volume.bitbase;
        space.phase = FREE_COUNT;
        return 1;
    }

    unsigned done = space.processed, free_count = space.available;
    int bitmap = volume.fs_type == FS_EXFAT;
    for (unsigned i = done || bitmap ? 0 : 8; i < 512 * count && done < total; i += 4) {
        unsigned value = ld_32(data+i);
        if (!bitmap) {
            free_count += !(value & 0x0fffffff);
            done++;
        } else {
            unsigned bits = total-done < 32 ? total-done : 32;
            unsigned x = ~value << (32-bits); // exclude final bitmap padding
            x -= (x >> 1) & 0x55555555;
            x = (x & 0x33333333) + ((x >> 2) & 0x33333333);
            x = (x + (x >> 4)) & 0x0f0f0f0f;
            free_count += (x * 0x01010101u) >> 24;
            done += bits;
        }
    }
    space.processed = done;
    space.available = free_count;
    space.sector += count;
    if (done != total) return 1;
    space.state = FREE_DONE;
    return 0;
failed:
    space.state = FREE_FAILED;
    return 0;
}
