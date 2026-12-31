// Read the next FAT32 chain without changing the open FIL, SD read-ahead
// or FatFs window. Only music_open can publish the plan, after resolving
// the same directory entry and remounting the volume in the usual way.
#include "music_file.h"
static int library_plan_identity(unsigned out[9]);

enum { PLAN_NONE, PLAN_WALK, PLAN_READY, PLAN_JOIN, PLAN_BIND, PLAN_SERVE };
enum { PLAN_EXTENTS=176, PREFIX_SECTORS=MUSIC_PLAN_PREFIX/512,
       TRAILER_SECTORS=(MUSIC_PLAN_ALAC-MUSIC_PLAN_PREFIX)/512 };
static struct {
    unsigned phase, folder, slot, first, length, codec;
    unsigned capacity, id, fatbase, fsize, database, card[9];
    unsigned current, left, words, checksum;
    BYTE *preview;
    unsigned base, prefix, after, tail;
    unsigned sector[128];
    DWORD map[2*PLAN_EXTENTS+2];
} plan;
_Static_assert(sizeof plan<=2200 && PLAN_EXTENTS<=MAX_EXTENTS,"FAT plan budget");

void music_plan_drop(void)
{
    plan.preview=NULL;
    plan.prefix=plan.after=plan.tail=0;
    if (plan.phase==PLAN_SERVE) plan.phase=PLAN_NONE;
}

void music_plan_cancel(void)
{
    music_plan_drop();
    plan.phase=PLAN_NONE;
}

static int plan_same(void);
static unsigned plan_checksum(void);

void music_plan_start(unsigned folder, unsigned slot, unsigned cluster,
                      unsigned size, unsigned codec, unsigned rate)
{
    // A long tag list can displace the shared preview repeatedly. Its
    // index does not touch the private FAT map for this same selection.
    if ((plan.phase==PLAN_WALK || plan.phase==PLAN_READY) &&
        plan.folder==folder && plan.slot==slot && plan.first==cluster &&
        plan.length==size && plan.id==volume.id && plan_same()) return;
    music_plan_cancel();
    if (!mounted || volume.fs_type!=FS_FAT32 || !volume.csize || !size ||
        cluster<2 || cluster>=volume.n_fatent || track.obj.fs!=&volume ||
        track.obj.id!=volume.id || !library_plan_identity(plan.card)) return;
    unsigned capacity=sd_capacity();
    unsigned count=(size-1)/512/volume.csize+1;
    if (count>volume.n_fatent-2 || volume.fatbase>=capacity ||
        volume.fsize>capacity-volume.fatbase) return;
    plan.folder=folder;
    plan.slot=slot;
    plan.first=plan.current=cluster;
    plan.length=size;
    plan.capacity=capacity;
    plan.id=volume.id;
    plan.fatbase=volume.fatbase;
    plan.fsize=volume.fsize;
    plan.database=volume.database;
    plan.left=count;
    plan.words=0;
    // Library codec codes. Only high-rate outgoing tracks need FLAC data.
    plan.codec=codec==10 || (codec==1 && rate>=176400) ? codec : 0;
    plan.phase=PLAN_WALK;
    // Restart of the open FAT32 stream. Copy only its complete, validated
    // CLMT before close. plan_bind still checks the card, VBR and new FIL.
    if (rate>=176400 && track.cltbl==scratch.map && !track.obj.stat &&
        track.obj.sclust==cluster && track.obj.objsize==size &&
        scratch.map[0]>=4 && scratch.map[0]<=2*PLAN_EXTENTS+2) {
        plan.words=scratch.map[0]-2;
        memcpy(plan.map,scratch.map,scratch.map[0]*sizeof(DWORD));
        plan.checksum=plan_checksum();
        plan.phase=PLAN_READY;
    }
}

static int plan_same(void)
{
    unsigned card[9];
    return mounted && volume.fs_type==FS_FAT32 && volume.fatbase==plan.fatbase &&
           volume.fsize==plan.fsize && volume.database==plan.database &&
           sd_capacity()==plan.capacity && library_plan_identity(card) &&
           !memcmp(card,plan.card,sizeof card);
}

static int plan_present(void)
{
    // Re-check the transfer session and read the VBR directly. An explicitly
    // selected secondary FAT cannot be walked using the first FAT's address.
    return !sd_changed() && native_same_volume(plan.sector) &&
           (!(plan.sector[10]&128) || !(plan.sector[10]&15));
}

static unsigned plan_checksum(void)
{
    return ieee_crc32_update(~0u,plan.map,(plan.words+2)*sizeof(DWORD));
}

static int plan_walk(void)
{
    unsigned sector=plan.current>>7;
    if (sector>=plan.fsize || usb_sector(0,plan.fatbase+sector,0,plan.sector) ||
        plan.phase!=PLAN_WALK) return 0;
    unsigned n=plan.words;
    // More than 128 visits without leaving the sector proves a cycle.
    for (unsigned i=0;i<128;i++) {
        unsigned cl=plan.current;
        if (cl<2 || cl>=volume.n_fatent || cl>=0x0ffffff0) return 0;
        if (!n || cl!=plan.map[n]+plan.map[n-1]) {
            if (n>=2*PLAN_EXTENTS) return 0;
            plan.map[++n]=0;
            plan.map[++n]=cl;
            plan.words=n;
        }
        ++plan.map[n-1];
        plan.current=plan.sector[cl&127]&0x0fffffff;
        if (!--plan.left) {
            if (plan.current<0x0ffffff8) return 0;
            plan.map[0]=n+2;
            plan.map[n+1]=0;
            plan.checksum=plan_checksum();
            plan.phase=PLAN_READY;
            return 1;
        }
        if ((plan.current>>7)!=sector) return 1;
    }
    return 0;
}

// Only a hint for ALAC reads following a large mdat. The normal probe
// still validates all bytes and chooses the codec.
static unsigned plan_trailer(const BYTE *p)
{
    for (unsigned i=0,pos=0;i<32 && pos<=504;i++) {
        unsigned size=__builtin_bswap32(ld_32(p+pos));
        if (size<8 || size>plan.length-pos) break;
        if (ld_32(p+pos+4)==0x7461646d) {
            unsigned sector=(pos+size)/512;
            if (sector>=PREFIX_SECTORS && sector+TRAILER_SECTORS<=plan.length/512)
                return sector;
            break;
        }
        pos+=size;
    }
    return 0;
}

static void plan_preview(BYTE *buffer, unsigned start)
{
    if (!plan.prefix) {
        unsigned first=plan.first-2;
        if (plan.database>=plan.capacity || first>(plan.capacity-plan.database)/volume.csize)
            return;
        plan.base=plan.database+first*volume.csize;
        if (plan.length/512>plan.capacity-plan.base) return;
        plan.preview=buffer;
    }
    for (unsigned i=0;i<4 && native_ticks24()-start<28800;i++) {
        int front=plan.prefix<PREFIX_SECTORS;
        if (!front && (!plan.after || plan.tail==TRAILER_SECTORS)) break;
        unsigned at=front ? plan.prefix : plan.after+plan.tail;
        BYTE *p=buffer+512*(front ? plan.prefix : PREFIX_SECTORS+plan.tail);
        if (usb_sector(0,plan.base+at,0,p) || plan.phase!=PLAN_READY) {
            music_plan_drop();
            plan.codec=0;
            return;
        }
        if (!at && plan.codec==10) plan.after=plan_trailer(p);
        if (front) ++plan.prefix;
        else ++plan.tail;
    }
}

void music_plan_poll(uint8_t *preview)
{
    if (plan.phase!=PLAN_WALK && plan.phase!=PLAN_READY) return;
    if (plan.preview!=preview) music_plan_drop();
    if (plan.phase==PLAN_READY && (!preview || ((uintptr_t)preview&3) || !plan.codec ||
        plan.words!=2 || plan.length<MUSIC_PLAN_PREFIX ||
        (plan.prefix==PREFIX_SECTORS && (!plan.after || plan.tail==TRAILER_SECTORS)))) return;
    unsigned start=native_ticks24();
    if (volume.id!=plan.id || !plan_same() || (!plan.words && !plan_present())) {
        music_plan_cancel();
        return;
    }
    if (plan.phase==PLAN_READY) plan_preview(preview,start);
    // At most four single-sector requests. Leave after 1.2 ms even if
    // the nominal per-turn request budget has not been used up.
    for (unsigned i=0;i<4 && plan.phase==PLAN_WALK && native_ticks24()-start<28800;i++)
        if (!plan_walk()) music_plan_cancel();
}

void music_plan_join(void)
{
    if (plan.phase==PLAN_READY) plan.phase=PLAN_JOIN;
    else music_plan_cancel();
}

static void plan_open(unsigned folder, unsigned slot)
{
    if (plan.phase==PLAN_JOIN && plan.folder==folder && plan.slot==slot &&
        volume.id==plan.id && plan_same()) plan.phase=PLAN_BIND;
    else music_plan_cancel();
}

static int plan_bind(DWORD first, DWORD length)
{
    if (plan.phase!=PLAN_BIND) return 0;
    if (first!=plan.first || length!=plan.length || volume.id!=(WORD)(plan.id+1) ||
        track.obj.fs!=&volume || track.obj.id!=volume.id || track.obj.stat ||
        track.obj.sclust!=first || track.obj.objsize!=length ||
        track.flag!=FA_READ || track.fptr || track.cltbl || !plan.words ||
        plan.words>2*PLAN_EXTENTS || plan.map[0]!=plan.words+2 ||
        plan.checksum!=plan_checksum() || !plan_same() || !plan_present() ||
        plan.phase!=PLAN_BIND) {
        music_plan_cancel();
        return 0;
    }
    // Only the permanent CLMT may outlive this open. The next plan can
    // recycle its private map without affecting seek or read on this track.
    for (unsigned i=0;i<plan.words+2;i++) scratch.map[i]=plan.map[i];
    track.cltbl=scratch.map;
    if (plan.words==2 && plan.prefix==PREFIX_SECTORS) plan.phase=PLAN_SERVE;
    else music_plan_cancel();
    return 1;
}

int music_plan_read(void *dst, unsigned lba, unsigned count)
{
    if (plan.phase!=PLAN_SERVE || !count || !dst || track.obj.fs!=&volume ||
        track.obj.id!=volume.id || track.cltbl!=scratch.map || sd_capacity()!=plan.capacity)
        return 0;
    unsigned at=lba-plan.base;
    if (at<PREFIX_SECTORS && count<=PREFIX_SECTORS-at) {
        // A complete request is in the prefix.
    } else if (at-plan.after<plan.tail && count<=plan.tail-(at-plan.after)) {
        at=PREFIX_SECTORS+(at-plan.after);
    } else return 0;
    BYTE *p=plan.preview+at*512;
    if ((uintptr_t)dst&3) memcpy(dst,p,count*512);
    else {
        typedef unsigned Word __attribute__((may_alias));
        Word *to=dst, *from=(Word *)(void *)p;
        for (unsigned i=0;i<count*128;i++) to[i]=from[i];
    }
    return 1;
}
