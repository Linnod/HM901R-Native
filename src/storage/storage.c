/* Dedicated polling controller owner. Only foreground tasks issue transfers.
   Reuse the board's command and FIFO routines without entering recovery. */
#include "../core/board.h"
#include "../usb/usb.h"
#include "../media/music_file.h"
#include "storage_layout.h"
#include "../sys/firmware_banks.h"
typedef unsigned word;
enum service { SLOT_READ, SLOT_COMMIT };
enum { MIRROR_BURSTS = 0 };
unsigned usb_cid;
static void save_cid(volatile word *h) { usb_cid=(h[13]<<16)|(h[12]>>16); }
#include "../sys/recovery_mmc.h"
#include "ff.h"
#include "diskio.h"
#include "string.h"

static void progress(word sectors) { (void)sectors; kick(); }
static int mounted, owned;
enum { BURST=8, DIRECT_LIMIT=32 };
static word *ahead;
static word first, valid, next_lba, blocks, hits, bursts, elapsed, direct_blocks;
static int single_only;
static const volatile word *const boot=(const volatile word *)NATIVE_HANDOFF;

static int removed(void) { return REG(0x40160050)&(1u<<11); }
unsigned sd_capacity(void) { return mounted && !removed() ? capacity : 0; }
int sd_present(void) { return !removed(); }

// Keep CLKENA[0] asserted. Bit 16 suppresses clocks between commands, so
// CMD13, metadata requests and session writes can still use either host.
enum { LOW_CLOCK=1u<<16, HOST_LOCK=0x1000 };
static unsigned parked_hosts;

static int host_free(host h)
{
    unsigned i=h==MMC;
    if ((REG(0x40180084)&(256u<<i)) || (REG(0x40180098)&(2048u<<i)) ||
        (REG(0x401800c4)&(2u<<i))) return 0;
    return !(h[CTRL]&7) && h[POWER]==1 && (h[ENABLE]&~LOW_CLOCK)==1 &&
           !(h[CMD]>>31) && !(h[RAW]&HOST_LOCK) && (h[STATUS]&0xfffe06fcu)==4;
}

static int set_idle_clock(host h,unsigned value)
{
    if (!host_free(h)) return 0;
    h[ENABLE]=value;
    __asm__ volatile("dsb" ::: "memory");
    if (h[ENABLE]!=value) return 0;
    h[CMD]=0x80202000;
    for (unsigned i=0;i<2048;i++) {
        int ready=!(h[CMD]>>31);
        if (h[RAW]&HOST_LOCK) { h[RAW]=HOST_LOCK; return 0; }
        if (ready) return h[ENABLE]==value;
    }
    return 0;
}

int storage_clocks(int low_power)
{
    if (low_power && (removed() || usb_present() || !host_free(SD) ||
        !host_free(MMC) || SD[ENABLE]!=1 || MMC[ENABLE]!=1)) return 0;
    for (unsigned i=0;i<2;i++) {
        host h=i ? MMC : SD;
        unsigned bit=1u<<i;
        if (low_power) {
            parked_hosts|=bit;
            if (!set_idle_clock(h,LOW_CLOCK|1)) return 0;
        } else if (parked_hosts&bit) {
            for (unsigned n=0;n<3;n++) {
                if (set_idle_clock(h,1)) { parked_hosts&=~bit; break; }
            }
        }
    }
    return low_power || !parked_hosts;
}

#include "sd_bus.inc"

// CMD13 cannot distinguish a replacement once CMD7 has selected it.
// Check the mounted volume before retrying any read on the new session.
static int reselect_sd(void)
{
    word old=capacity;
    valid=next_lba=0;
    single_only=1;
    return select_sd() && capacity==old && !removed() && native_same_volume(page);
}

int sd_start(void)
{
    valid=single_only=0;
    mounted=select_sd();
    return mounted;
}

static void bind_cache(void *buffer)
{
    valid=next_lba=0;
    ahead=buffer;
    if (buffer) blocks=hits=bursts=elapsed=direct_blocks=0;
}

void sd_cache(void *buffer)
{
    bind_cache(buffer);
    if (!narrow_sd(buffer && !single_only ? SD_1BIT_24 : SD_1BIT_6))
        mounted=reselect_sd();
}

// Any ambiguous switch invalidates the session. Recheck the mounted
// volume on each retry and never repeat a failed speed or width.
static int reselect_24(void)
{
    mounted=reselect_sd();
    if (!mounted) return 0;
    if (!narrow_sd(SD_1BIT_24)) {
        mounted=reselect_sd();
        return 0;
    }
    single_only=0;
    return 1;
}

static void sd_retry_24(SdMode target)
{
    if (!reselect_24() || target==SD_1BIT_24) return;
    if (probe_sd(0,ahead,SD_4BIT_24)!=SD_PROBE_OK) reselect_24();
}

static SdMode sd_target(void) { return SD_4BIT_48; }

void sd_playback_cache(void *buffer)
{
    sd_cache(buffer);
    if (!buffer || !sd_capacity() || single_only) return;
    SdMode target=sd_target();
    SdProbeResult result=probe_sd(0,ahead,target);
    if (result!=SD_PROBE_OK)
        sd_retry_24(result==SD_CLOCK_FAILED ? SD_4BIT_24 : SD_1BIT_24);
}

// Borrow decoder scratch only while opening the file. Drop it even
// on failed opens, before probing or loading any decoder resources.
static struct { word active, ticks, fat_ticks, fat_sectors; } opening;

void sd_open_begin(void *buffer)
{
    sd_cache(buffer);
    opening=(typeof(opening)){.active=1};
}

void sd_open_report(void)
{
    opening.active=0;
    sd_cache(0);
    native_log(EV_AUDIO_TIME,6,opening.ticks);
    native_log(EV_AUDIO_TIME,7,opening.fat_ticks);
    native_log(EV_SD_STATS,6,opening.fat_sectors);
}

static void open_transfer(word lba, word n, word dt)
{
    opening.ticks+=dt;
    if (native_fat_sector(lba)) {
        opening.fat_ticks+=dt;
        opening.fat_sectors+=n;
    }
}

void sd_report(void)
{
    if (!blocks) return;
    word source=CARD_CLOCK, divider=SD[DIV]&255;
    word mhz=(source&CARD_OSC) ? 24 : usb_pll_mhz()/((source&31)+1);
    native_log(EV_CLOCK,4,source);
    native_log(EV_CLOCK,5,divider);
    native_log(EV_SD_STATS,7,SD[WIDTH]&1 ? 4 : 1);
    native_log(EV_SD_STATS,8,divider ? mhz/(2*divider) : mhz);
    native_log(EV_SD_STATS,0,blocks);
    native_log(EV_SD_STATS,1,bursts);
    native_log(EV_SD_STATS,2,hits);
    native_log(EV_SD_STATS,3,elapsed);
    native_log(EV_SD_STATS,5,direct_blocks);
    if (elapsed>=1000) native_log(EV_SD_STATS,4,(blocks*12000)/(elapsed/1000));
    blocks=hits=bursts=elapsed=direct_blocks=0;
}

DSTATUS disk_status(BYTE d) { return d || !mounted ? STA_NOINIT : 0; }
DSTATUS disk_initialize(BYTE d) { return disk_status(d); }

DRESULT disk_read(BYTE d, BYTE *dst, LBA_t lba, UINT count)
{
    if (d || !dst || !count || lba>=capacity || count>capacity-lba) return RES_PARERR;
    if (!sd_capacity()) return RES_NOTRDY;
    if (music_plan_read(dst,lba,count)) return RES_OK;
    while (count) {
        kick();
        if (valid && lba-first<valid) {
            word n=valid-(lba-first);
            if (n>count) n=count;
            memcpy(dst,ahead+128*(lba-first),512*n);
            hits+=n;
            dst+=512*n;
            lba+=n;
            count-=n;
            continue;
        }
        word n=1, t=native_ticks24();
        if (ahead && !single_only && (count>1 || lba==next_lba)) {
            // During open only read ahead on a sequential FAT walk.
            // Avoid speculative reads for scattered directory entries.
            if (opening.active) {
                if (lba==next_lba && capacity-lba>=OPEN_SECTORS &&
                    native_fat_sector(lba) && native_fat_sector(lba+OPEN_SECTORS-1)) n=OPEN_SECTORS;
            }
            // FatFs has already bounded count to a contiguous extent.
            // Only aligned direct reads may exceed the 4 KiB cache.
            else if (count>=BURST && !((uintptr_t)dst&3))
                n=count>DIRECT_LIMIT ? DIRECT_LIMIT : count;
            else n=capacity-lba<BURST ? capacity-lba : BURST;
        }
        if (n>1) {
            valid=0;
            // FatFs passes full sectors directly to the decoder. Avoid
            // bouncing large, aligned reads through the read-ahead page.
            int direct=n<=count && !((uintptr_t)dst&3);
            if (read_group(lba,n,direct ? (word *)dst : ahead)) {
                ++bursts;
                first=lba;
                valid=direct ? 0 : n;
                if (direct) direct_blocks+=n;
                blocks+=n;
                word dt=native_ticks24()-t;
                elapsed+=dt;
                if (opening.active) open_transfer(lba,n,dt);
                next_lba=lba+(opening.active || n<=count ? n : count);
                if (n>count) n=count;
                if (!direct) memcpy(dst,ahead,n*512);
                dst+=512*n;
                lba+=n;
                count-=n;
                continue;
            }
        } else if (transfer(SD,17,lba,page)) {
            if (opening.active) open_transfer(lba,1,native_ticks24()-t);
            if (ahead) {
                ++blocks;
                elapsed+=native_ticks24()-t;
                next_lba=lba+1;
            }
            memcpy(dst,page,512);
            dst+=512;
            ++lba;
            --count;
            continue;
        }
        if (!ahead || single_only || removed()) {
            mounted=0;
            native_failure(EV_SD_READ,n>1 ? 18 : 17,lba);
            return RES_ERROR;
        }
        native_log(EV_SD_READ,n>1 ? 18 : 17,lba);
        // Discard any partial burst and retry this LBA at a lower rate.
        if (sd_bus.mode==SD_4BIT_48) sd_retry_24(SD_4BIT_24);
        else mounted=reselect_sd();
        if (!mounted) return RES_ERROR;
    }
    return RES_OK;
}

int native_storage_ready(void)
{
    if (owned) return 1;
    if (boot[0]!=FULL_MAGIC || boot[1]>1 || !boot[4] || start_card(MMC)!=1 ||
        !transfer(MMC,17,FULL_ROOT,page) || page[0]!=FULL_MAGIC || page[1]!=FULL_FAMILY ||
        page[2]!=FULL_END || page[3]!=boot[4] || page[127]!=~boot[4]) return 0;
    for (unsigned i=4; i<127; ++i) if (page[i]) return 0;
    if (!transfer(MMC,17,FULL_SLOT(boot[1]),page) || !full_valid(page) ||
        page[2]!=boot[2] || page[3]!=boot[3] ||
        (page[4]!=OTA_TRIAL && page[4]!=OTA_GOOD)) return 0;
    return owned=1;
}

int native_resource_read(unsigned offset, void *dst, unsigned size)
{
    if (!dst || !size || offset<512 || offset>=BANK_SECTORS*512 ||
        size>BANK_SECTORS*512-offset || !native_storage_ready()) return 0;
    // Only whole, aligned groups of this resource may go directly to RAM.
    // The slot and ownership checks above precede every grouped read.
    static int single_only;
    while (!single_only && size>=8192 && !(offset&8191) && !((uintptr_t)dst&3)) {
        kick();
        full_owned=1;
        int ok=transfer(MMC,18,FULL_SLOT(boot[1])+1+offset/512,(word *)dst);
        full_owned=0;
        if (!ok) {
            // Discard the partial group. Re-select and validate the same slot
            // before retrying from its first sector with single reads.
            single_only=1;
            owned=mmc_ready=0;
            if (!native_storage_ready()) return 0;
            break;
        }
        dst=(byte *)dst+8192;
        offset+=8192;
        size-=8192;
    }
    while (size) {
        word skip=offset%512, n=512-skip;
        if (n>size) n=size;
        kick();
        if (!transfer(MMC,17,FULL_SLOT(boot[1])+1+offset/512,page)) {
            native_failure(EV_STORAGE,1,offset);
            return 0;
        }
        memcpy(dst,(byte *)page+skip,n);
        dst=(byte *)dst+n;
        offset+=n;
        size-=n;
    }
    return 1;
}

int native_read(unsigned sector, unsigned n, void *dst)
{
    if (!dst || !n || sector>=STORAGE_END || n>STORAGE_END-sector || !native_storage_ready()) return -1;
    while (n--) {
        kick();
        if (!transfer(MMC,17,STORAGE_ORIGIN+sector++,page)) {
            native_failure(EV_STORAGE,2,sector-1);
            return -1;
        }
        memcpy(dst,page,512);
        dst=(byte *)dst+512;
    }
    return 0;
}

static int write_verified(unsigned sector, unsigned n, const void *src);

// A catalog writer may never cross a bank boundary or reach firmware slots.
int native_catalog_write(unsigned sector, unsigned n, const void *src)
{
    unsigned relative=sector-CATALOG_BASE;
    if (!src || !n || relative>=2*CATALOG_SECTORS ||
        n>CATALOG_SECTORS-relative%CATALOG_SECTORS || !sd_capacity() || !native_storage_ready()) return -1;
    return write_verified(sector,n,src);
}

int native_ranges_write(unsigned sector, const void *src)
{
    if (sector<STORAGE_QUEUES+2*SESSION_SECTORS || sector>=STORAGE_PLAYLISTS ||
        !src || !native_storage_ready()) return -1;
    return write_verified(sector,1,src);
}

int native_journal_write(unsigned sector, const void *src)
{
    if (sector-JOURNAL_BASE>=JOURNAL_SECTORS || !src || !native_storage_ready()) return -1;
    return write_verified(sector,1,src);
}

int native_clock_write(unsigned index, const void *src)
{
    if (index>1 || !src || !native_storage_ready()) return -1;
    return write_verified(CLOCK_LBA+index,1,src);
}

int native_battery_write(unsigned offset, const void *src)
{
    if (offset>=BATTERY_HISTORY_SECTORS || !src || !native_storage_ready()) return -1;
    return write_verified(BATTERY_HISTORY_BASE+offset,1,src);
}

int native_settings_write(unsigned index, const void *src)
{
    if (index<2 || index>3 || !src || !native_storage_ready()) return -1;
    return write_verified(NATIVE_SETTINGS_LBA+index,1,src);
}

// CMD24 always writes exactly one block. SD has a card-assigned RCA,
// so use DAT0 and CMD17 readback instead of the eMMC-specific CMD13.
static int write_block(host h, word lba, const void *src)
{
    kick();
    if (!idle(h,STATUS,512)) return -1;
    h[LENGTH]=h[BYTES]=512;
    if (!command(h,24|RESPONSE|DATA|WRITE,lba) || (h[RESP]&CARD_ERRORS)) return -1;
    memcpy(page,src,512);
    for (word i=0;i<128;++i) {
        if (!idle(h,STATUS,8)) return -1;
        h[FIFO]=page[i];
    }
    word wait=LIMIT;
    while (wait && !(h[RAW]&(ERRORS|8))) --wait;
    if (!wait || (h[RAW]&ERRORS) || !idle(h,STATUS,512) ||
        (h==MMC && (!command(h,13|RESPONSE,1<<16) || (h[RESP]&0xFDFFFFC0)!=0x900)) ||
        !transfer(h,17,lba,page) || memcmp(src,page,512)) return -1;
    return 0;
}

// The receiver cannot publish a GOOD or select an application. Only a
// matching suppressed TRIAL receipt in the inactive slot can be re-armed.
int native_ota_io(unsigned lba, const unsigned *data, unsigned *out)
{
    if (!native_storage_ready()) return 0;
    int slot=lba==FULL_A || lba==FULL_B;
    if (!slot && (lba<FULL_STAGE || lba>=FULL_END)) return 0;
    if (!data) return transfer(MMC,17,lba,out);
    if (slot) {
        if (lba==FULL_SLOT(boot[1]) || !transfer(MMC,17,lba,page) ||
            !full_valid(page) || page[4]!=OTA_TRIAL || page[14]!=SOURCE_STAGE ||
            !page[15]) return 0;
        page[15]=0;
        if (memcmp(page,data,512)) return 0;
    }
    return !write_block(MMC,lba,data);
}

static int write_verified(unsigned sector, unsigned n, const void *src)
{
    while (n--) {
        unsigned lba=STORAGE_ORIGIN+sector++;
        // A failed readback may follow a completed CMD24. Reconcile
        // against the whole sector before rejecting a settings or library
        // commit that the next boot would otherwise already consider live.
        if (write_block(MMC,lba,src) &&
            (!transfer(MMC,17,lba,page) || memcmp(src,page,512))) return -1;
        src=(const byte *)src+512;
    }
    return 0;
}

// Only reinitialize an already validated controller. On failure force
// the normal ownership and boot checks before any later local I/O.
static int reset_usb_mmc(void)
{
    mmc_ready=0;
    if (owned && start_card(MMC)==1) return 1;
    owned=0;
    return 0;
}

static void usb_trace(unsigned stage,unsigned value)
{
    native_log(EV_USB_INIT,stage,value);
}

// Exclusive foreground ownership. Local playback reserves 33 sectors for
// diagnostics or one page of tag mappings and its index. The decoder cache
// extends 4 KiB beyond the two idle MSC banks, even in a Dev build.
static _Alignas(32) union {
    BYTE bank[2][USB_WRITE_SECTORS*512];
    struct { BYTE reply[LOCAL_REPLY_BYTES], preload[PRELOAD_BYTES]; } local;
} usb_write_banks;
_Static_assert(LOCAL_REPLY_BYTES<=USB_WRITE_SECTORS*512 &&
               sizeof usb_write_banks==sizeof usb_write_banks.bank+4096,"local storage overlay");
BYTE *preload_buffer(void) { return usb_write_banks.local.preload; }
const UsbServices usb_services={
    .card=sd_capacity, .sector=usb_sector, .ticks=native_ticks24,
    .mark=usb_mark, .cid=&usb_cid, .trace=usb_trace, .write_bank=usb_write_banks.bank,
    .command=command, .clock=clock_card, .divisor=card_divisor, .source=card_source,
    .sd=&sd_bus, .probe_sd=probe_sd, .narrow_sd=narrow_sd, .sd_app=sd_app_command,
    .start_sd=sd_start, .reset_mmc=reset_usb_mmc
};

// Single-sector probe and initial filesystem metadata only. The overlay
// bounds ordinary USB transfers separately before issuing each command.
int usb_sector(unsigned lun,unsigned lba,unsigned write,void *data)
{
    if (!data || write>1) return -1;
    if (lun==0) {
        if (lba>=sd_capacity()) return -1;
        if (write) return -1;
        return transfer(SD,17,lba,data) ? 0 : -1;
    }
    if (lun!=1 || lba>=USB_SECTORS || !native_storage_ready()) return -1;
    unsigned sector=usb_mmc_lba(lba)-STORAGE_ORIGIN;
    return write ? write_verified(sector,1,data) : native_read(sector,1,data);
}
