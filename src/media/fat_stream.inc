// One read-only FIL. The library reuses its map only after playback stops.
#if !FF_USE_FASTSEEK
#error The streaming reader requires a complete cluster link map
#endif

static FIL track;
enum { MAX_EXTENTS = 640 };
// Exclusive foreground use while no stream or playback task exists.
typedef struct {
    DWORD parent, first, size, clust, sector, slots, slot, anchor, span;
    BYTE stat, step;
} CatalogFrame;
typedef struct {
    DWORD parent, position, cluster, length, modified;
    WORD slot, units, used, present, cut, unknown;
    BYTE data[1536-32];
} CatalogRow;
_Static_assert(sizeof(CatalogRow) == 1536, "catalog row");
static union {
    DWORD map[2 * MAX_EXTENTS + 2];
    struct {
        CatalogFrame frames[64];
        CatalogRow row;
        DWORD sector[128];
    } job;
} scratch __attribute__((section(".work")));

#include "fat_plan.inc"

// Construct R0.16's link map, bounding traversal by file size. Never publish
// a partial table, a loop, or a chain whose length disagrees with the entry.
static int map_track(DWORD first, DWORD length) {
    if (plan_bind(first, length)) return 1;
    DWORD count = (length - 1) / 512 / volume.csize + 1;
    DWORD cluster = first;
    unsigned n = 0;
    if (count > volume.n_fatent - 2) return 0;
    // exFAT NoFatChain has no FAT entries to walk. Validate the entire run
    // against the heap before publishing even a one-cluster map.
    if (track.obj.stat == 2) {
        if (first < 2 || first > volume.n_fatent - count) return 0;
        scratch.map[1] = count;
        scratch.map[2] = first;
        n = 2;
    } else
    for (DWORD i = 0; i < count; ++i) {
        if (cluster < 2 || cluster >= volume.n_fatent) return 0;
        if (!n || cluster != scratch.map[n] + scratch.map[n-1]) {
            if (n == 2 * MAX_EXTENTS) return 0;
            scratch.map[++n] = 0;
            scratch.map[++n] = cluster;
        }
        ++scratch.map[n-1];
        cluster = get_fat(&track.obj, cluster);
    }
    if (volume.fs_type == FS_EXFAT) {
        // R0.16 masks the high bit of an exFAT chain terminator.
        if (track.obj.stat != 2 && cluster != 0x7FFFFFFFu) return 0;
    } else
    if (cluster < 0x0FFFFFF8u || cluster > 0x0FFFFFFFu) return 0;
    scratch.map[0] = n + 2;
    scratch.map[n+1] = 0;
    track.cltbl = scratch.map;
    return 1;
}

// Construct a read-only FIL from a verified directory entry.
// A slot is authoritative here, even if names in the folder are ambiguous.
static void init_track(void) {
    memset(&track, 0, sizeof track);
    track.obj.fs = &volume;
    track.obj.id = volume.id;
}

static int bind_track(const BYTE *entry, DWORD length) {
    init_track();
    if (volume.fs_type == FS_EXFAT) {
        init_alloc_info(&track.obj, NULL);
    } else {
        track.obj.sclust = ld_clust(&volume, entry);
        track.obj.objsize = length;
    }
    track.flag = FA_READ;
    return map_track(track.obj.sclust, length);
}
