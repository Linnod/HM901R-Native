/* The previous bank remains readable throughout a rebuild, even across a
   Bluetooth disconnect. The player and rebuild never own the FIL together. */
#include "../core/board.h"
#include "../usb/usb.h"
#include "../bluetooth/transport.h"
#include "string.h"
#include "library.h"
#include "../player/api.h"
#include "../core/crc32.h"
_Alignas(4) uint8_t media_staging[512];
#include "../media/volume.inc"

int native_fat_sector(unsigned lba)
{
    return volume.fs_type && lba-volume.fatbase<volume.fsize*volume.n_fats;
}
static uint8_t card_error;
int mount_card(void)
{
    if (!mounted) {
        card_error=0;
        native_stage(NS_SD);
        if (!sd_start()) {
            card_error=6;
            native_log(EV_CARD,1,0);
            return 0;
        }
        native_stage(NS_MOUNT);
        unsigned mount=mount_media(root);
        if (mount) {
            unsigned reason=(mount>>8)&255;
            card_error=reason ? (uint8_t)reason : ((mount&255)==FR_NO_FILESYSTEM ? 2 : 6);
            native_failure(EV_CARD,2,mount);
            return 0;
        }
        native_log(EV_CARD,3,sd_capacity());
        native_stage(NS_MOUNTED);
    }
    if (!sd_capacity()) return 0;
    return 1;
}

void unmount_card(void)
{
    music_plan_cancel();
    sd_cache(0);
    f_mount(NULL,root,0);
    have_folder=stream.folder=0;
    mounted=root_cluster=card_error=0;
}

enum {
    LIB_IDLE, LIB_SCAN, LIB_TAGS, LIB_FREE, LIB_PACK, LIB_SAVE, LIB_FAILED,
    LIB_MAGIC = 0x3242494c, LIB_SERIAL = 0x31524556,
    LIB_FIRST = 2, LIB_PAGE_IDS = 63, LIB_RAM_PAGES = USB_WRITE_SECTORS-1,
    LIB_TRACK_BYTES = 50, LIB_MAX_IDS = (0xffffff - 6) / LIB_TRACK_BYTES,
    LIB_SPILL = CATALOG_SECTORS - (LIB_MAX_IDS+LIB_PAGE_IDS-1)/LIB_PAGE_IDS
};

// Each bank starts with the commit and a separate version reservation.
// A power loss can skip a version but never recycle a published number.
typedef struct {
    unsigned version, tracks, folders, bytes;
} LibraryInfo;
typedef struct {
    unsigned magic;
    LibraryInfo info;
    unsigned card[9], available;
    unsigned index, records, packed;
} LibraryHeader;
typedef struct {
    unsigned offset, duration, directory, allocation;
    unsigned cluster, size;
    WORD length, slot;
    unsigned crc;
} LibraryEntry;
_Static_assert(sizeof(LibraryEntry)==32, "16 entries per page");
_Static_assert(sizeof(LibraryInfo)==16, "library info fields");

static struct {
    LibraryHeader live;
    unsigned card, bank, high, next_check, readable;
    unsigned cached;
    BYTE page[512];
} library;

static struct {
    LibraryHeader next;
    unsigned bank, stage, started, reported, folders, tracks, processed;
    unsigned depth, parent, stat, prefix, at, left, folder_bytes, track_bytes;
    unsigned input, phase;
    BYTE page[512];
} rebuild;

// The closed FatFs stream's CLMT holds the 4 KiB LZ history. The directory
// traversal uses scratch.job instead. Neither is used by a response reader.
static struct {
    WORD hash[2048];
    unsigned a, b, pos, bits, count;
} lib_work;

unsigned library_card(void) { return library.card; }
unsigned library_card_error(void) { return library.card==2 ? card_error : 0; }
unsigned library_version(void) { return library.live.info.version; }
unsigned library_count(void) { return library.live.info.tracks; }
unsigned library_stage(void) { return rebuild.stage; }
int catalog_running(void) { return rebuild.stage>=LIB_SCAN && rebuild.stage<=LIB_SAVE; }

static unsigned library_lba(unsigned bank, unsigned sector)
{
    return CATALOG_BASE+bank*CATALOG_SECTORS+sector;
}

static int library_store(unsigned bank, unsigned sector, const void *src)
{
    if (bank>=2 || sector>=CATALOG_SECTORS) return 0;
    library.cached=0;
    return !native_catalog_write(library_lba(bank,sector),1,src);
}

static const BYTE *library_sector(unsigned lba)
{
    if (library.cached!=lba) {
        library.cached=0;
        if (native_read(lba,1,library.page)) return NULL;
        library.cached=lba;
    }
    return library.page;
}

static const BYTE *library_page(unsigned bank, unsigned sector)
{
    if (bank>=2 || sector>=CATALOG_SECTORS) return NULL;
    return library_sector(library_lba(bank,sector));
}

static void library_identity(unsigned *p)
{
    p[0]=volume.fs_type;
    p[1]=media_info.valid&1;
    p[2]=media_info.serial;
    p[3]=volume.volbase;
    p[4]=media_info.sectors;
    p[5]=media_info.sectors>>32;
    p[6]=volume.dirbase;
    p[7]=volume.csize;
    p[8]=volume.n_fatent;
}

static int library_plan_identity(unsigned out[9])
{
    if (!mounted || library.card!=1 || !library.readable || catalog_running()) return 0;
    library_identity(out);
    return !memcmp(library.live.card,out,sizeof library.live.card);
}

int native_same_volume(unsigned *vbr)
{
    // An initial mount has no open files or catalog walk to preserve.
    // During recovery, bypass the possibly stale FatFs sector window.
    if (!mounted) return 1;
    if (!(media_info.valid&1) || usb_sector(0,volume.volbase,0,vbr)) return 0;
    const BYTE *p=(const BYTE *)vbr;
    if (ld_16(p+510)!=0xaa55) return 0;
    if (volume.fs_type==FS_EXFAT)
        return !memcmp(p+3,"EXFAT   ",8) && ld_64(p+72)==media_info.sectors &&
            ld_32(p+80)==volume.fatbase-volume.volbase && ld_32(p+84)==volume.fsize &&
            ld_32(p+88)==volume.database-volume.volbase && ld_32(p+92)==volume.n_fatent-2 &&
            ld_32(p+96)==volume.dirbase && ld_32(p+100)==media_info.serial &&
            p[108]==9 && p[109]<16 && (1u<<p[109])==volume.csize;
    unsigned sectors=ld_16(p+19);
    if (!sectors) sectors=ld_32(p+32);
    return volume.fs_type==FS_FAT32 && ld_16(p+11)==512 && p[13]==volume.csize &&
        ld_16(p+14)==volume.fatbase-volume.volbase && p[16]==volume.n_fats &&
        sectors==media_info.sectors && ld_32(p+36)==volume.fsize && ld_32(p+44)==volume.dirbase &&
        p[66]==0x29 && ld_32(p+67)==media_info.serial;
}

static int library_valid(const LibraryHeader *h)
{
    return h->magic==LIB_MAGIC && h->info.version && h->info.bytes &&
           h->index>=LIB_FIRST && h->index<=h->records && h->records<=h->packed &&
           h->packed<LIB_SPILL && h->info.tracks<=(h->records-h->index)*16 &&
           h->info.bytes<=(LIB_SPILL-h->packed)*512 && h->available<=volume.n_fatent-2;
}

static int library_load(void)
{
    // Publish only after seeing both headers and version reservations.
    // An I/O error is different from an empty or invalid header.
    LibraryHeader best={0};
    unsigned identity[9], newest=0, selected=0, high=0;
    library_identity(identity);
    for (unsigned bank=0;bank<2;bank++) {
        const BYTE *p=library_page(bank,1);
        if (!p && !(p=library_page(bank,1))) return 0;
        if (ld_32(p)==LIB_SERIAL && ld_32(p+508)==~ieee_crc32_update(~0u,p,508) &&
            ld_32(p+4)>high) {
            high=ld_32(p+4);
            // Without a usable catalog, rebuild opposite the newest reservation.
            if (!newest) selected=bank;
        }
        p=library_page(bank,0);
        if (!p && !(p=library_page(bank,0))) return 0;
        if (ld_32(p+508)!=~ieee_crc32_update(~0u,p,508)) continue;
        LibraryHeader h;
        memcpy(&h,p,sizeof h);
        if (!library_valid(&h)) continue;
        if (h.info.version>high) high=h.info.version;
        if (h.info.version>newest) {
            newest=h.info.version;
            if (!best.info.version) selected=bank;
        }
        if (h.info.version>best.info.version && !memcmp(h.card,identity,sizeof identity)) {
            best=h;
            selected=bank;
        }
    }
    library.live=best;
    library.bank=selected;
    library.high=high;
    library.readable=1;
    return 1;
}

void library_mount(unsigned card)
{
    music_plan_cancel();
    memset(&library,0,sizeof library);
    rebuild.stage=LIB_IDLE;
    library.card=card;
    library.next_check=native_ms()+(card==2 && !sd_capacity() ? 5000 : 1000);
    if (card==1 && media_info.sectors && mounted) library_load();
}

// Each page stores 63 response-to-record mappings and an end sentinel.
// MSC takes both banks only after transport_disconnect retires the result.
// For a multi-page reply the first 8001 mappings stay in the second
// bank, with one page for overflow. Seeking backwards reuses the map.
typedef struct { unsigned position, address; } LibraryPoint;
typedef struct { LibraryPoint point[LIB_PAGE_IDS+1]; } LibraryMap;
_Static_assert(sizeof(LibraryMap)==512,"one lookup page");
static struct {
    LibraryHeader source;
    unsigned op, status, bank, count, size, base, done, page, cached;
    unsigned index[USB_WRITE_SECTORS];
} lib_reply;

int library_bulk_reply(void)
{
    return lib_reply.op==GET_TRACK_INFO && lib_reply.count>LIB_PAGE_IDS;
}

static int library_entry(unsigned bank, const LibraryHeader *h, unsigned id, LibraryEntry *e,
                         unsigned *cache)
{
    if (!id || id>h->info.tracks) return 0;
    unsigned sector=h->index+(id-1)/16;
    const BYTE *p;
    if (cache) {
        // The list is validated once, before publishing any response bytes.
        // Cache index sectors separately from the active player's page.
        unsigned slot=sector%(library_bulk_reply() ? USB_WRITE_SECTORS : LOCAL_INDEX_SECTORS);
        BYTE *data=usb_services.write_bank[0]+slot*512;
        if (cache[slot]!=sector) {
            if (native_read(library_lba(bank,sector),1,data)) return 0;
            cache[slot]=sector;
        }
        p=data;
    } else p=library_page(bank,sector);
    if (!p) return 0;
    memcpy(e,p+((id-1)%16)*32,sizeof *e);
    return e->crc==~ieee_crc32_update(~0u,e,28) && e->length>=LIB_TRACK_BYTES &&
           e->offset>=h->records*512 && e->offset<h->packed*512 &&
           e->length<=h->packed*512-e->offset;
}

unsigned library_duration(unsigned id)
{
    LibraryEntry e;
    return library_entry(library.bank,&library.live,id,&e,NULL) ? e.duration : 0;
}

// TrackInfo ends in duration, format, codec, rate, bits, channels and bps.
// A record can cross a sector. Copy each fragment before the next page read.
static int track_tail(const LibraryEntry *e, BYTE tail[16])
{
    unsigned pos=e->offset+e->length-16;
    for (unsigned i=0;i<16;) {
        const BYTE *p=library_page(library.bank,pos/512);
        if (!p) return 0;
        unsigned n=512-pos%512;
        if (n>16-i) n=16-i;
        memcpy(tail+i,p+pos%512,n);
        i+=n;
        pos+=n;
    }
    return ld_32(tail)==e->duration;
}

unsigned library_preview(unsigned id, unsigned rate)
{
    LibraryEntry e;
    if (library.card!=1 || !library.readable || catalog_running() ||
        !library_entry(library.bank,&library.live,id,&e,NULL)) return 0;
    // The usual open will check the actual directory row and probe the file.
    unsigned pos=e.offset+e.length-11;
    const BYTE *p=library_page(library.bank,pos/512);
    unsigned codec=p ? p[pos%512] : 0;
    music_plan_start(e.directory,e.slot,e.cluster,e.size,codec,rate);
    return codec;
}

int library_target(unsigned id, MusicTrack *target)
{
    LibraryEntry e;
    if (catalog_running() || !library_entry(library.bank,&library.live,id,&e,NULL)) return 0;
    // exFAT uses a private virtual folder handle. Recreate it from the
    // persistent locator instead of retaining one handle per library folder.
    unsigned folder=e.directory;
    int ex=volume.fs_type==FS_EXFAT;
    if (ex) {
        stream.folder=have_folder=0;
        if (folder) {
            location=(Folder){folder,e.allocation};
            have_folder=1;
            folder=3;
        } else folder=FAT_LIST_ROOT;
    }
    BYTE entry[32];
    if (music_row(folder,e.slot,entry) || ld_32(entry+DIR_FileSize)!=e.size) return 0;
    unsigned first=ex ? ld_32(volume.dirbuf+XDIR_FstClus) : ld_clust(&volume,entry);
    if (first!=e.cluster) return 0;
    BYTE tail[16];
    if (track_tail(&e,tail)) decoder_clock_track(tail,e.size);
    else decoder_clock_track(NULL,0);
    *target=(MusicTrack){folder,e.slot};
    return 1;
}

void library_cancel(void)
{
    lib_reply.op=0;
}

static LibraryMap *library_map(unsigned page)
{
    // A single page fits behind the smaller index, outside the playback
    // cache. A longer list owns both complete banks until library_cancel.
    if (!library_bulk_reply()) return (LibraryMap *)(usb_services.write_bank[0]+LOCAL_INDEX_SECTORS*512);
    unsigned slot=page<LIB_RAM_PAGES ? page : LIB_RAM_PAGES;
    return (LibraryMap *)(usb_services.write_bank[1]+slot*512);
}

static int library_seek(unsigned offset,unsigned *at,unsigned *length)
{
    unsigned lo=0, hi=(lib_reply.count-1)/LIB_PAGE_IDS, page=lib_reply.page;
    // Two transport windows fit within one lookup page. Check its neighbour
    // first, then use binary search for an arbitrary seek.
    for (unsigned attempt=0;;attempt++) {
        LibraryMap *map=library_map(page);
        if (page>=LIB_RAM_PAGES && lib_reply.cached!=page) {
            lib_reply.cached=0;
            if (native_read(library_lba(lib_reply.bank,LIB_SPILL+page),1,map)) return 0;
            lib_reply.cached=page;
        }
        unsigned count=lib_reply.count-page*LIB_PAGE_IDS;
        if (count>LIB_PAGE_IDS) count=LIB_PAGE_IDS;
        LibraryPoint *p=map->point;
        if (offset<p[0].position) {
            if (page==lo) return 0;
            hi=page-1;
            page=attempt ? (lo+hi)/2 : hi;
        } else if (offset>=p[count].position) {
            if (page==hi) return 0;
            lo=page+1;
            page=attempt ? (lo+hi)/2 : lo;
        } else {
            lib_reply.page=page;
            while (count>1) {
                unsigned mid=count/2;
                if (offset<p[mid].position) count=mid;
                else { p+=mid; count-=mid; }
            }
            unsigned size=p[1].position-p[0].position, address=p[0].address;
            if (size<LIB_TRACK_BYTES || size>sizeof scratch.job.row || address<lib_reply.source.records*512 ||
                address>lib_reply.source.packed*512-size) return 0;
            *at=address+(offset-p[0].position);
            unsigned remaining=p[1].position-offset;
            if (*length>remaining) *length=remaining;
            return 1;
        }
    }
}

int library_read(BYTE *dst, unsigned offset, unsigned n)
{
    if (!lib_reply.op || offset>lib_reply.size+4 || n>lib_reply.size+4-offset) return 0;
    if (offset<4) {
        unsigned k=n<4-offset ? n : 4-offset;
        memcpy(dst,(BYTE *)&lib_reply.count+offset,k);
        offset+=k; n-=k; dst+=k;
        if (!n) return 1;
    }
    offset-=4;
    while (n) {
        unsigned at=lib_reply.base+offset, k=n;
        if (lib_reply.op==GET_TRACK_INFO) {
            if (!library_seek(offset,&at,&k)) return 0;
        } else at+=lib_reply.source.packed*512;
        if (k>512-at%512) k=512-at%512;
        const BYTE *p=library_page(lib_reply.bank,at/512);
        if (!p) return 0;
        memcpy(dst,p+at%512,k);
        dst+=k; n-=k; offset+=k;
    }
    return 1;
}

static unsigned library_request_ids(const BYTE *p, unsigned n, unsigned offset, unsigned total)
{
    if (!offset) {
        if (total<5 || n<5) return API_INVALID;
        lib_reply.count=ld_32(p+1);
        if (lib_reply.count>LIB_MAX_IDS || 5+4*lib_reply.count!=total) return API_INVALID;
        if (library_bulk_reply()) preload_release();
        p+=5;
        n-=5;
    }
    if (n%4) return API_INVALID;
    while (n) {
        unsigned id=ld_32(p);
        if (!id || id>lib_reply.source.info.tracks) return API_INVALID;
        LibraryEntry e;
        if (!library_entry(lib_reply.bank,&lib_reply.source,id,&e,lib_reply.index)) return API_ERROR;
        if (e.length>0xffffff-6-lib_reply.size) return API_INVALID;
        unsigned i=lib_reply.done++;
        unsigned page=i/LIB_PAGE_IDS, j=i%LIB_PAGE_IDS;
        LibraryMap *map=library_map(page);
        if (!j && page>=LIB_RAM_PAGES) memset(map,0,sizeof *map);
        map->point[j]=(LibraryPoint){lib_reply.size,e.offset};
        lib_reply.size+=e.length;
        if (j+1==LIB_PAGE_IDS || lib_reply.done==lib_reply.count) {
            map->point[j+1]=(LibraryPoint){lib_reply.size,0};
            if (page>=LIB_RAM_PAGES &&
                !library_store(lib_reply.bank,LIB_SPILL+page,map)) return API_ERROR;
        }
        p+=4;
        n-=4;
    }
    return API_OK;
}

// The first pass writes FolderInfo records in preorder and counts the
// tracks. The second pass adds the index and TrackInfo records. Rescanning
// directories avoids a temporary copy of every path and file locator.
static void library_progress(unsigned stage)
{
    if (rebuild.stage!=stage) native_log(EV_CATALOG,stage,rebuild.processed);
    rebuild.stage=stage;
    rebuild.reported=native_ms();
    BYTE data[13];
    data[0]=(BYTE)stage;
    memcpy(data+1,&rebuild.folders,4);
    memcpy(data+5,&rebuild.tracks,4);
    memcpy(data+9,&rebuild.processed,4);
    api_event(LIBRARY_PROGRESS,data,sizeof data);
}

static void library_stop(unsigned stage)
{
    if (rebuild.stage>=LIB_SCAN && rebuild.stage<=LIB_FREE) sd_cache(0);
    scan_clock_end();
    space.state=FREE_IDLE;
    stream.folder=0;
    library_progress(stage);
    if (stage==LIB_FAILED) native_failure(EV_CATALOG,stage,rebuild.at);
}

static void library_enter(unsigned parent)
{
    memset(&scan,0,sizeof scan);
    scan.anchor=cursor.clust;
    scan.ordinal=255;
    scan.slot=parent && volume.fs_type==FS_EXFAT ? 2 : 0;
    rebuild.parent=parent;
}

void library_shutdown(void)
{
    if (catalog_running()) library_stop(LIB_IDLE);
}

static int library_begin_walk(void)
{
    if (begin_folder(root_cluster,volume.fs_type==FS_EXFAT,1)) return 0;
    library_enter(0);
    return 1;
}

static int library_start(void)
{
    if (library.card!=1 || !sd_capacity() || !media_info.sectors || !mounted ||
        catalog_running() || (!library.readable && !library_load()) ||
        library.high==UINT32_MAX) return 0;
    playback_stop();
    if (!scan_clock_begin()) return 0;
    memset(&rebuild,0,sizeof rebuild);
    rebuild.bank=library.bank^1;
    rebuild.started=native_ms();
    rebuild.next.magic=LIB_MAGIC;
    rebuild.next.info.version=library.high+1;
    library_identity(rebuild.next.card);
    rebuild.at=LIB_FIRST*512;
    library_progress(LIB_SCAN);
    return 1;
}

static int library_prepare(void)
{
    BYTE *p=media_staging;
    memset(p,0,512);
    unsigned serial[]={LIB_SERIAL,rebuild.next.info.version};
    memcpy(p,serial,sizeof serial);
    unsigned crc=~ieee_crc32_update(~0u,p,508);
    memcpy(p+508,&crc,4);
    if (!library_store(rebuild.bank,1,p)) return 0;
    library.high=serial[1];
    // Invalidate only the inactive bank before the first payload write.
    memset(p,0,512);
    if (!library_store(rebuild.bank,0,p)) return 0;
    rebuild.phase=1;
    // The zlib encoder has not started yet. Reuse its hash table for the
    // eight-sector SD read-ahead cache during scan, tags and free-space walk.
    _Static_assert(sizeof lib_work.hash>=4096,"SD cache");
    sd_cache(lib_work.hash);
    return library_begin_walk();
}

static int library_flush(void)
{
    unsigned at=rebuild.at;
    if (at>LIB_SPILL*512) return 0;
    if (!(at%512)) return 1;
    memset(rebuild.page+at%512,0,512-at%512);
    return library_store(rebuild.bank,at/512,rebuild.page);
}

static int library_append(const BYTE *data, unsigned n)
{
    if (rebuild.at>LIB_SPILL*512 || n>LIB_SPILL*512-rebuild.at) return 0;
    while (n) {
        unsigned i=rebuild.at%512;
        unsigned k=n<512-i ? n : 512-i;
        memcpy(rebuild.page+i,data,k);
        data+=k;
        n-=k;
        rebuild.at+=k;
        if (!(rebuild.at%512) && !library_store(rebuild.bank,rebuild.at/512-1,rebuild.page)) return 0;
    }
    return 1;
}

// VFAT/exFAT names are UTF-16. A surrogate pair emits one scalar. Refuse
// unpaired surrogates rather than publishing an undecodable library.
static unsigned library_name(BYTE *dst, unsigned id)
{
    memcpy(dst,&id,4);
    memcpy(dst+4,&rebuild.parent,4);
    unsigned n=10;
    for (unsigned i=0;i<255 && item.fname[i];i++) {
        unsigned c=item.fname[i];
        if (c>=0xd800 && c<=0xdfff) {
            unsigned next=item.fname[++i];
            if (c>=0xdc00 || next<0xdc00 || next>0xdfff) return 0;
            c=0x10000+((c-0xd800)<<10)+next-0xdc00;
        }
        unsigned width=c<128 ? 1 : c<2048 ? 2 : c<65536 ? 3 : 4;
        for (unsigned j=width-1;j;j--) {
            dst[n+j]=128|(c&63);
            c>>=6;
        }
        dst[n]=(width==1 ? 0 : width==2 ? 192 : width==3 ? 224 : 240)|c;
        n+=width;
    }
    set16(dst+8,n-10);
    return n==10 ? 0 : n;
}

static int library_descend(void)
{
    if (rebuild.depth==64 || cursor.obj.sclust==scan.cluster || volume.dirbase==scan.cluster) return 0;
    for (unsigned i=0;i<rebuild.depth;i++)
        if (scratch.job.frames[i].first==scan.cluster) return 0;
    unsigned id=++rebuild.next.info.folders;
    if (rebuild.stage==LIB_SCAN) {
        BYTE *row=(BYTE *)&scratch.job.row;
        unsigned bytes=library_name(row,id);
        if (!bytes || !library_append(row,bytes)) return 0;
        rebuild.folders++;
    } else if (id>rebuild.folders) return 0;
    scratch.job.frames[rebuild.depth++]=(CatalogFrame){
        rebuild.parent,cursor.obj.sclust,cursor.obj.objsize,cursor.clust,cursor.sect,
        scan.slots,scan.slot,scan.anchor,scan.span,cursor.obj.stat,scan.step};
    cursor.obj.sclust=scan.cluster;
    cursor.obj.objsize=cursor.obj.stat=0;
    if (volume.fs_type==FS_EXFAT) {
        init_alloc_info(&cursor.obj,NULL);
        if (!cursor.obj.objsize || cursor.obj.objsize>MAX_DIR_EX ||
            cursor.obj.objsize%(volume.csize*512) ||
            cursor.obj.objsize!=ld_64(volume.dirbuf+XDIR_ValidFileSize)) return 0;
    }
    if (dir_sdi(&cursor,0)) return 0;
    library_enter(id);
    return 1;
}

static void library_ascend(void)
{
    CatalogFrame *p=&scratch.job.frames[--rebuild.depth];
    cursor.obj.sclust=p->first;
    cursor.obj.objsize=p->size;
    cursor.obj.stat=p->stat;
    cursor.clust=p->clust;
    cursor.sect=p->sector;
    library_enter(p->parent);
    scan.slots=p->slots;
    scan.slot=p->slot;
    scan.anchor=p->anchor;
    scan.span=p->span;
    scan.step=p->step;
}

static unsigned library_number(const BYTE *s)
{
    unsigned value=0;
    if (!s) return 0;
    for (unsigned i=0;i<s[0];i++) {
        unsigned digit=s[i+1]-'0';
        if (digit>9) break;
        value=value*10+digit;
        if (value>65535) return 0;
    }
    return value;
}

static int library_record(void)
{
    // Tags use the existing bounded UTF-8 reader and technical probe.
    // The total text budget is 512 bytes, in addition to the file name.
    const BYTE *fields[12]={0};
    for (unsigned i=0;i<tags.used;) {
        if (i+2>tags.used || tags.result[i]>=12) return 0;
        fields[tags.result[i]]=tags.result+i+1;
        i+=2+tags.result[i+1];
        if (i>tags.used) return 0;
    }
    BYTE *row=(BYTE *)&scratch.job.row;
    unsigned n=rebuild.prefix;
    static const BYTE strings[]={0,1,2,5,9};
    for (unsigned i=0;i<sizeof strings;i++) {
        const BYTE *s=fields[strings[i]];
        unsigned bytes=s ? *s : 0;
        set16(row+n,bytes);
        n+=2;
        if (bytes) memcpy(row+n,s+1,bytes);
        n+=bytes;
    }
    set16(row+n,library_number(fields[8]));
    set16(row+n+2,library_number(fields[6]));
    set16(row+n+4,library_number(fields[3]));
    Technical *audio=&probe_job.record;
    unsigned ms=audio->ms_high ? 0 : audio->ms_low;
    memcpy(row+n+6,&ms,4);
    row[n+10]=audio->container;
    row[n+11]=audio->codec;
    memcpy(row+n+12,&audio->rate,4);
    row[n+16]=audio->bits;
    row[n+17]=audio->channels;
    memcpy(row+n+18,&audio->bps,4);
    n+=22;
    _Static_assert(sizeof scratch.job.row>=LIB_TRACK_BYTES+765+512,"maximum encoded TrackInfo");

    unsigned allocation=(unsigned)cursor.obj.objsize/512;
    if (rebuild.stat==2) allocation|=FOLDER_CONTIGUOUS;
    LibraryEntry e={rebuild.at,ms,cursor.obj.sclust,allocation,scan.cluster,tags.size,
                    n,scan.slot,0};
    e.crc=~ieee_crc32_update(~0u,&e,28);
    unsigned i=rebuild.processed;
    if (!(i%16)) memset(scratch.job.sector,0,512);
    memcpy((BYTE *)scratch.job.sector+(i%16)*32,&e,sizeof e);
    if (!library_append(row,n)) return 0;
    if ((i%16==15 || i+1==rebuild.tracks) &&
        !library_store(rebuild.bank,rebuild.next.index+i/16,scratch.job.sector)) return 0;
    rebuild.processed++;
    cursor.obj.stat=rebuild.stat;
    scan.found=0;
    return 1;
}

static int library_end_walk(void)
{
    if (!library_flush()) return 0;
    LibraryHeader *h=&rebuild.next;
    unsigned next=(rebuild.at+511)/512;
    if (rebuild.stage==LIB_SCAN) {
        h->info.folders=0;
        h->info.tracks=rebuild.tracks;
        h->index=next;
        h->records=next+(rebuild.tracks+15)/16;
        if (h->records>=LIB_SPILL) return 0;
        rebuild.folder_bytes=rebuild.at-LIB_FIRST*512;
        rebuild.at=h->records*512;
        library_progress(LIB_TAGS);
        return library_begin_walk();
    }
    if (h->info.folders!=rebuild.folders || rebuild.processed!=rebuild.tracks ||
        next>=LIB_SPILL) return 0;
    h->packed=next;
    rebuild.track_bytes=rebuild.at-h->records*512;
    rebuild.at=next*512;
    free_start();
    library_progress(LIB_FREE);
    return 1;
}

#include "library_audio.inc"

static int library_walk(void)
{
    if (scan.found) {
        unsigned result=scan.found==3 ? FS_OK : tag_turn();
        if (!result) result=library_audio_turn();
        if (result==FS_MORE) return 1;
        return !result && library_record();
    }
    unsigned rc=fs_turn();
    if (rc==FS_MORE) return 1;
    if (!rc) {
        if (!rebuild.depth) return library_end_walk();
        library_ascend();
        return 1;
    }
    if (rc!=FS_ROW) return 0;
    if (item.fattrib&AM_DIR) return library_descend();
    if (rebuild.stage==LIB_SCAN) return ++rebuild.tracks<LIB_SPILL*16;
    if (rebuild.processed>=rebuild.tracks) return 0;
    BYTE *row=(BYTE *)&scratch.job.row;
    unsigned n=library_name(row,rebuild.processed+1);
    if (!n) return 0;
    memcpy(row+n,&item.fsize,8);
    rebuild.prefix=n+8;
    rebuild.stat=cursor.obj.stat;
    memset(&tags,0,sizeof tags);
    tag_cache.used=0;
    // The decoder and tag reader use 32-bit file positions. A larger
    // exFAT object is still a valid catalogue entry with exact u64 size.
    if (item.fsize>UINT32_MAX) {
        memset(&probe_job.record,0,sizeof probe_job.record);
        return library_record();
    }
    tags.size=item.fsize;
    tags.mask=0xb6f; // text, track, disc, year, genre and technical fields
    tags.phase=TAG_PROBE;
    scan.found=1;
    return 1;
}

// One zlib stream, one final DEFLATE block with fixed Huffman codes.
// Each turn consumes at most one input sector. Match distance is bounded
// by the preceding 4096 bytes; the hash stores just one candidate.
#define LIB_Z lib_work

static void library_bits(unsigned value, unsigned bits)
{
    if (rebuild.at==UINT32_MAX) return;
    LIB_Z.bits|=(value&((1u<<bits)-1))<<LIB_Z.count;
    LIB_Z.count+=bits;
    while (LIB_Z.count>=8) {
        if (rebuild.at>=LIB_SPILL*512) { rebuild.at=UINT32_MAX; return; }
        rebuild.page[rebuild.at++%512]=(BYTE)LIB_Z.bits;
        if (!(rebuild.at%512) && !library_store(rebuild.bank,rebuild.at/512-1,rebuild.page)) {
            rebuild.at=UINT32_MAX;
            return;
        }
        LIB_Z.bits>>=8;
        LIB_Z.count-=8;
    }
}

static void library_code(unsigned value, unsigned bits)
{
    library_bits(__builtin_bitreverse32(value)>>(32-bits),bits);
}

static void library_symbol(unsigned symbol)
{
    if (symbol<144) library_code(48+symbol,8);
    else if (symbol<256) library_code(400+symbol-144,9);
    else if (symbol<280) library_code(symbol-256,7);
    else library_code(192+symbol-280,8);
}

static void library_match(unsigned length, unsigned distance)
{
    unsigned v=length-3;
    if (length==258) library_symbol(285);
    else if (v<8) library_symbol(257+v);
    else {
        unsigned extra=29-__builtin_clz(v);
        library_symbol(261+4*extra+((v>>extra)&3));
        library_bits(v,extra);
    }
    v=distance-1;
    if (v<4) library_code(v,5);
    else {
        unsigned extra=30-__builtin_clz(v);
        library_code(2+extra*2+((v>>extra)&1),5);
        library_bits(v,extra);
    }
}

static void library_deflate(const BYTE *data, unsigned n)
{
    BYTE *history=(BYTE *)scratch.map;
    _Static_assert(sizeof scratch.map>=4096,"zlib history");
    while (n && rebuild.at!=UINT32_MAX) {
        unsigned length=0, distance=0;
        if (n>=3) {
            unsigned h=(((data[0]<<16)|(data[1]<<8)|data[2])*2654435761u)>>21;
            distance=(WORD)(LIB_Z.pos-LIB_Z.hash[h]);
            LIB_Z.hash[h]=(WORD)LIB_Z.pos;
            if (distance && distance<=4096 && distance<=LIB_Z.pos) {
                unsigned limit=n<258 ? n : 258;
                while (length<limit) {
                    unsigned j=length-distance;
                    BYTE other=length<distance ? history[(LIB_Z.pos+j)&4095] : data[j];
                    if (data[length]!=other) break;
                    length++;
                }
            }
        }
        if (length>=3) library_match(length,distance);
        else { library_symbol(*data); length=1; }
        n-=length;
        while (length--) {
            history[LIB_Z.pos++&4095]=*data;
            LIB_Z.a+=*data++;
            LIB_Z.b+=LIB_Z.a;
        }
    }
    LIB_Z.a%=65521;
    LIB_Z.b%=65521;
}

static int library_pack(void)
{
    if (rebuild.left) {
        BYTE *p=media_staging;
        unsigned n=rebuild.left<512 ? rebuild.left : 512;
        if (native_read(library_lba(rebuild.bank,rebuild.input++),1,p)) return 0;
        library_deflate(p,n);
        rebuild.left-=n;
    } else if (rebuild.phase==0) {
        memset(&LIB_Z,0,sizeof LIB_Z);
        LIB_Z.a=1;
        library_bits(0x0178,16);
        library_bits(3,3);
        library_deflate((const BYTE *)&rebuild.folders,4);
        rebuild.input=LIB_FIRST;
        rebuild.left=rebuild.folder_bytes;
        rebuild.phase=1;
    } else if (rebuild.phase==1) {
        library_deflate((const BYTE *)&rebuild.tracks,4);
        rebuild.input=rebuild.next.records;
        rebuild.left=rebuild.track_bytes;
        rebuild.phase=2;
    } else {
        library_symbol(256);
        library_bits(0,(8-LIB_Z.count)&7);
        library_bits(__builtin_bswap16(LIB_Z.b),16);
        library_bits(__builtin_bswap16(LIB_Z.a),16);
        if (!library_flush()) return 0;
        rebuild.next.info.bytes=rebuild.at-rebuild.next.packed*512;
        library_progress(LIB_SAVE);
    }
    return rebuild.at!=UINT32_MAX;
}

static int library_publish(void)
{
    if (!library_valid(&rebuild.next)) return 0;
    BYTE *p=media_staging;
    memset(p,0,512);
    memcpy(p,&rebuild.next,sizeof rebuild.next);
    unsigned crc=~ieee_crc32_update(~0u,p,508);
    memcpy(p+508,&crc,4);
    if (!library_store(rebuild.bank,0,p)) return 0;
    library.live=rebuild.next;
    library.bank=rebuild.bank;
    rebuild.stage=LIB_IDLE;
    stream.folder=0;
    native_log(EV_CATALOG_TIME,LIB_IDLE,native_ms()-rebuild.started);
    playback_clear();
    api_event(LIBRARY_CHANGED,&library.live.info.version,4);
    scan_clock_end();
    return 1;
}

__attribute__((noinline)) static int library_step(void)
{
    switch (rebuild.stage) {
    case LIB_SCAN:
        if (!rebuild.phase) return library_prepare();
        return library_walk();
    case LIB_TAGS:
        return library_walk();
    case LIB_FREE: {
        unsigned budget=8;
        if (free_count_turn(&budget)) return 1;
        if (space.state!=FREE_DONE) return 0;
        sd_cache(0);
        rebuild.next.available=space.available;
        rebuild.phase=0;
        library_progress(LIB_PACK);
        return 1;
    }
    case LIB_PACK:
        return library_pack();
    case LIB_SAVE:
        return library_publish();
    default:
        return 0;
    }
}
#undef LIB_Z

void library_poll(unsigned now)
{
    int present=sd_present();
    int changed=present!=(library.card!=0);
    int retry=0;
    if (!changed && present) {
        int selected=sd_capacity()!=0;
        if (library.card==1 && !selected) changed=1;
        else if ((int)(now-library.next_check)>=0) {
            library.next_check=now+1000;
            // A card with an unsupported filesystem still has an RCA, so
            // check for replacement as usual. If identification itself
            // failed, retry occasionally without repeating the ERROR event.
            retry=!selected;
            changed=retry || sd_changed();
        }
    }
    if (!changed && catalog_running()) {
        if (now-rebuild.reported>=1000) library_progress(rebuild.stage);
        if (library_step()) return;
        // A failed transfer can itself discover a removal or replacement
        // while renegotiating SD. Cancel before reporting the new card.
        if (sd_capacity()) { library_stop(LIB_FAILED); return; }
        changed=1;
    }
    if (changed) {
        library_shutdown();
        playback_clear();
        card_remount();
        if (retry && library.card==2) return;
        BYTE data[6];
        data[0]=(BYTE)library.card;
        memcpy(data+1,&library.live.info.version,4);
        data[5]=library.card==2 ? card_error : 0;
        api_event(CARD_CHANGED,data,sizeof data);
    }
}

void library_command(const BYTE *p, unsigned n, unsigned offset, unsigned total)
{
    if (!offset) {
        // Keep the command's original source even if the foreground finishes
        // a rebuild while an unusually long list is arriving.
        memset(&lib_reply,0,sizeof lib_reply);
        lib_reply.op=p[0];
        lib_reply.bank=library.bank;
        lib_reply.source=library.live;
    }
    if (lib_reply.op==GET_TRACK_INFO) {
        if (!lib_reply.status) lib_reply.status=library_request_ids(p,n,offset,total);
        if (offset+n!=total) return;
        if (lib_reply.status) {
            api_result(lib_reply.status,NULL,0);
            return;
        }
        api_stream(lib_reply.size+4);
        return;
    }
    if (offset+n!=total) return;
    unsigned op=lib_reply.op;
    if (total!=(op==GET_LIBRARY ? 9 : 1)) {
        api_result(API_INVALID,NULL,0);
        return;
    }
    switch (op) {
    case GET_CARD_INFO:
        if (library.card==1) {
            BYTE data[17];
            uint64_t unit=(uint64_t)volume.csize<<9;
            uint64_t capacity=(volume.n_fatent-2)*unit;
            uint64_t available=library.live.available*unit;
            data[0]=volume.fs_type==FS_EXFAT ? 2 : 1;
            memcpy(data+1,&capacity,8);
            memcpy(data+9,&available,8);
            api_result(API_OK,data,sizeof data);
            return;
        }
        break;
    case GET_LIBRARY_INFO:
        if (library_version()) {
            api_result(API_OK,&library.live.info,sizeof library.live.info);
            return;
        }
        break;
    case GET_LIBRARY:
        if (library_version()) {
            unsigned at=ld_32(p+1), nbytes=ld_32(p+5);
            if (!nbytes || at>=library.live.info.bytes) {
                api_result(API_INVALID,NULL,0);
                return;
            }
            unsigned left=library.live.info.bytes-at;
            if (nbytes>left) nbytes=left;
            if (nbytes>0xffffff-6) {
                api_result(API_INVALID,NULL,0);
                return;
            }
            lib_reply.base=at;
            lib_reply.count=lib_reply.size=nbytes;
            api_stream(nbytes+4);
            return;
        }
        break;
    case REBUILD_LIBRARY:
        if (!library_start()) break;
        api_result(API_OK,NULL,0);
        return;
    case CANCEL_LIBRARY_REBUILD:
        if (catalog_running()) library_stop(LIB_IDLE);
        api_result(API_OK,NULL,0);
        return;
    }
    api_result(API_ERROR,NULL,0);
}
