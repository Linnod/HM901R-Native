#include "../core/board.h"
#include "../usb/usb.h"
#include "api.h"
#include "../bluetooth/transport.h"
#include "player_data.h"
#include "../library/library.h"
#include "reports.h"
#include "history.h"

#include "../sys/journal_format.h"
#include "../sys/boot_journal.h"

_Static_assert(STORAGE_ORIGIN+BOOT_LOG_BASE==BJ_BASE &&
               BJ_BASE+BJ_SECTORS==STORAGE_ORIGIN+BATTERY_HISTORY_BASE,
               "Preboot journal bounds");

// MSC owns these banks only after transport_disconnect. Capture reports
// here while local playback is active, including during window repairs.
BYTE *diagnostics(void) { return usb_services.write_bank[0]; }

_Static_assert(4+32*512<=LOCAL_REPLY_BYTES,"fault report bank");
_Static_assert(4+128+9*512+544*16<=LOCAL_REPLY_BYTES,"session report bank");
enum { HEADS=16, COUNT=JOURNAL_SECTORS-HEADS };
static int journal_page_crc_valid(const JournalPage *p)
{
    return p->magic==J_MAGIC && p->checksum==~ieee_crc32_update(~0u,p,508);
}

static int journal_valid(const JournalPage *p)
{
    return p->installation==handoff[4] && journal_page_crc_valid(p);
}

static int journal_head(JournalPage *p,unsigned *latest,unsigned *fault)
{
    *latest=*fault=0;
    for (unsigned i=0;i<HEADS;++i) {
        if (native_read(JOURNAL_BASE+i,1,p)) return -1;
        if (p->kind==J_INDEX && p->seq%HEADS==i && p->seq>*latest &&
            journal_valid(p) && p->fault<=p->seq) {
            *latest=p->seq;
            *fault=p->fault;
        }
    }
    return 0;
}

static int journal_owned(unsigned sector,JournalPage *scratch)
{
    return !native_read(sector,1,scratch) &&
        (blank_page((const unsigned *)scratch) || journal_page_crc_valid(scratch));
}

static int journal_append(JournalPage *p,JournalPage *scratch,unsigned is_fault)
{
    unsigned latest,fault;
    if (journal_head(scratch,&latest,&fault) || latest==~0u) return -1;
    unsigned seq=latest+1, data=JOURNAL_BASE+HEADS+latest%COUNT, index=JOURNAL_BASE+seq%HEADS;
    if (!journal_owned(data,scratch) || !journal_owned(index,scratch)) return -1;
    unsigned prev_fault=(fault && seq-fault<COUNT) ? fault : 0;
    p->seq=seq;
    p->fault=is_fault ? prev_fault : 0;
    p->checksum=~ieee_crc32_update(~0u,p,508);
    if (native_journal_write(data,p)) return -1;
    p->kind=J_INDEX;
    p->fault=is_fault ? seq : prev_fault;
    p->checksum=~ieee_crc32_update(~0u,p,508);
    return native_journal_write(index,p);
}

// Never access a card or eMMC in the exception handler. On a warm boot
// commit the retained page before its index. Retry an interrupted write
// at the same position, leaving the last complete chain readable.
__attribute__((noinline)) void archive_fault(void)
{
    JournalPage *retained=(JournalPage *)NATIVE_RETAIN;
    if (retained->kind!=J_FAULT || !handoff[4] || !journal_valid(retained)) return;
    JournalPage *p=(JournalPage *)diagnostics(), *scratch=p+1;
    *p=*retained;
    if (!journal_append(p,scratch,1)) retained->magic=0;
}

// Persist each full 24-event batch from the foreground when storage is ready
// and playback is idle or buffered. Uses its own scratch so BT streams stay intact.
static JournalPage sample_buf[2];
static unsigned last_journal_ms, journal_err_logged;
__attribute__((noinline)) void journal_poll(unsigned now)
{
    if (!handoff[4] || !native_storage_ready()) return;
    // Skip initial boot/mount turns and throttle burst writes.
    if (!last_journal_ms) { last_journal_ms=now ? now : 1; return; }
    if (now-last_journal_ms<5000) return;
    unsigned flags=history_flags();
    if (!(flags&(HISTORY_IDLE|HISTORY_BUFFERED))) return;
    JournalPage *p=&sample_buf[0], *scratch=&sample_buf[1];
    int end=native_journal_sample(p,history_utc(now),now);
    if (end<=0) return;
    last_journal_ms=now ? now : 1;
    if (!journal_append(p,scratch,0)) {
        journal_err_logged=0;
        native_journal_committed((unsigned)end);
    } else if (!journal_err_logged) {
        journal_err_logged=1;
        native_log(EV_STORAGE,6,scratch->installation ? scratch->installation : scratch->magic);
    }
}

static int crash_report(BYTE *dst)
{
    JournalPage *p=(JournalPage *)(dst+4);
    unsigned latest,fault,n=0;
    if (journal_head(p,&latest,&fault)) return -1;
    while (fault && latest-fault<COUNT && n<32) {
        if (native_read(JOURNAL_BASE+HEADS+(fault-1)%COUNT,1,p) ||
            p->seq!=fault || !journal_valid(p) || p->kind!=J_FAULT || p->fault>=fault) return -1;
        fault=p->fault;
        p++; n++;
    }
    return n*512;
}

static int sample_report(BYTE *dst)
{
    JournalPage *p=(JournalPage *)(dst+4);
    unsigned latest,fault,n=0;
    if (journal_head(p,&latest,&fault)) return -1;
    unsigned seq=latest, scanned=0;
    while (seq && scanned<COUNT && n<32) {
        if (native_read(JOURNAL_BASE+HEADS+(seq-1)%COUNT,1,p)) return -1;
        if (p->seq!=seq || !journal_valid(p)) break;
        if (p->kind==J_SAMPLE) { p++; n++; }
        seq--;
        scanned++;
    }
    return n*512;
}

static int session_report(BYTE *p,unsigned previous)
{
    const unsigned sid=1;
    if (!native_live(sid,0,128-previous,p)) return 0;
    unsigned token=ld_32(p+4), count=ld_32(p+8), keys=ld_32(p+24);
    if (count>9 || keys>544) return -1;
    if (!previous) {
        memcpy(p+28,"TRN1",4);
        memcpy(p+32,(const void *)&transport_stats,sizeof transport_stats);
    }
    for (unsigned i=0;i<count*4;i++)
        if (!native_live(sid,token,129+i,p+128*(i+1))) return -1;
    unsigned n=128+count*512;
    for (unsigned i=0;i*8<keys;i++)
        if (!native_live(sid,token,180+i,p+n+i*128)) return -1;
    return n+keys*16;
}

/* Preboot owns all writes. Follow only CRC-checked local links, newest
   first. A history cursor is a sequence number, never a physical LBA. */
static int boot_report(BYTE *dst, unsigned source, unsigned cursor)
{
    BootPage *p=(BootPage *)(dst+4);
    unsigned latest=0, error=0, boot=0, n=0;
    for (unsigned i=0;i<BJ_HEADS;i++) {
        if (native_read(BOOT_LOG_BASE+i,1,p)) return -1;
        if (boot_valid(p) && p->owner==handoff[4] && p->seq%BJ_HEADS==i && p->seq>latest) {
            latest=p->seq;
            error=p->error;
        }
    }
    unsigned seq=source==5 ? error : cursor ? cursor : latest;
    while (seq && seq<=latest && latest-seq<BJ_DATA && n<32) {
        if (native_read(boot_data(seq)-STORAGE_ORIGIN,1,p)) return -1;
        if (!boot_valid(p) || p->owner!=handoff[4] || p->seq!=seq) return -1;
        if (source==5 && !n && !(p->flags&BJ_ERROR)) return -1;
        if (!boot) boot=p->boot;
        if (source!=6 && boot!=p->boot) break;
        n++;
        if (source!=6 && seq==boot) break;
        seq=p->prev;
        p++;
    }
    return n*512;
}

void diagnostic_command(unsigned source,unsigned cursor)
{
    if (source>6) { api_result(API_INVALID,0,0); return; }
    BYTE *data=diagnostics();
    int n=source>=4 ? boot_report(data,source,cursor) :
          source==3 ? sample_report(data) :
          source==2 ? crash_report(data) : session_report(data+4,source);
    if (n<0) { api_result(API_ERROR,0,0); return; }
    memcpy(data,&n,4);
    api_stream(n+4);
}

static struct { unsigned sector, free, valid, pending; } storage_info;
void storage_report(int pending) { storage_info.pending=pending; }
void storage_invalidate(void) { storage_info=(typeof(storage_info)){0}; }

static void report_system(void)
{
    BYTE data[30];
    system_info(data);
    uint64_t bytes=(uint64_t)((USB_SECTORS-2080)/64)<<15;
    uint64_t available=(uint64_t)storage_info.free<<15;
    memcpy(data+14,&bytes,8);
    memcpy(data+22,&available,8);
    api_result(API_OK,data,sizeof data);
}

// Only LUN1 has this fixed FAT32 geometry. Count entries directly instead
// of trusting stale FSInfo, and split the walk across scheduler turns.
void storage_step(void)
{
    if (!storage_info.pending) return;
    if (storage_info.valid) {
        storage_info.pending=0;
        report_system();
        return;
    }
    enum { CLUSTERS=(USB_SECTORS-2080)/64 };
    unsigned *page=(unsigned *)media_staging;
    for (unsigned i=0;i<4;i++) {
        unsigned sector=storage_info.sector;
        if (usb_sector(1,sector ? 31+sector : 0,0,page)) goto fail;
        if (!sector) {
            if (blank_page(page)) {
                storage_info.free=CLUSTERS-1;
                storage_info.valid=1;
                return;
            }
            BYTE *b=(BYTE *)page;
            if (ld_16(b+11)!=512 || b[13]!=64 || ld_16(b+14)!=32 ||
                b[16]!=2 || ld_32(b+36)!=1024 || ld_32(b+32)!=USB_SECTORS) goto fail;
            storage_info.free=0;
        } else {
            for (unsigned j=0;j<128;j++) {
                unsigned k=(sector-1)*128+j;
                if (k>=2 && k<CLUSTERS+2 && !(page[j]&0xfffffff)) storage_info.free++;
            }
            if (sector*128>=CLUSTERS+2) { storage_info.valid=1; return; }
        }
        storage_info.sector++;
    }
    return;
fail:
    storage_info=(typeof(storage_info)){0};
    api_result(API_ERROR,0,0);
}
