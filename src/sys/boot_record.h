/* Preboot is the sole writer. Events are emitted between transfers, never
   by the MMC command layer or the watchdog. No application symbols needed. */
#include "timer0.h"
#include "pmu_log.h"
#include "boot_journal.h"

enum boot_event {
    B_START=1, B_CARD, B_FAT, B_IMAGE, B_CLOCK, B_MMC, B_ROOT, B_SLOT,
    B_LOAD, B_LOADED, B_VERIFY, B_VERIFIED, B_INSTALL, B_PROGRESS, B_TRIAL,
    B_HANDOFF, B_CONFIRM, B_GOOD, B_STAGE, B_UNLINK, B_CHAIN, B_WRITE,
    B_BUSY, B_READBACK, B_UNLINKED, B_RECEIPT, B_MIRROR, B_MIRRORED,
    B_STOP, B_FAILURE, B_STATUS, B_READY, B_SESSION, B_REGISTERS, B_RETRY,
    B_FAULT, B_SELECT, B_CACHE, B_STARTUP, B_CARD_OPEN, B_STAGE_DONE, B_TRIM, B_TRIMMED, B_IO_RESTORED, B_RESULT, B_DIRECTORY_WRITE
};
enum { B_INFO=1, B_BACKUP, B_DIRECTORY, B_FAT2, B_FAT1 };
#define BJ_PENDING ((volatile BootPage *)0x0309ee00u)
static BootPage batch, scratch_log;
static word log_owner, log_last, log_error, log_enabled, log_ram, log_stage;
static word log_ticks, log_timeout, log_probes;

static void remember_batch(void)
{
    if (!log_ram || !batch.count || !log_ram_ready()) return;
    volatile BootPage *dst=BJ_PENDING;
    dst->magic=0;
    batch.checksum=boot_crc(&batch);
    for (word i=1;i<128;i++) dst->words[i]=batch.words[i];
    __asm__ volatile ("dsb" ::: "memory");
    dst->magic=BJ_MAGIC;
    __asm__ volatile ("dsb" ::: "memory");
}

static int log_read(word lba)
{
    return transfer(MMC,17,lba,scratch_log.words);
}

static int log_owned(word lba)
{
    if (!log_read(lba)) return -1;
    if (boot_valid(&scratch_log))
        return lba==boot_data(scratch_log.seq) || lba==boot_head(scratch_log.seq);
    word v=scratch_log.words[0];
    if (v && v!=~0u) return 0;
    for (word i=1;i<128;i++) if (scratch_log.words[i]!=v) return 0;
    return 1;
}

static int log_write(word addr, BootPage *p)
{
    journal_target=addr;
    int ok=transfer(MMC,24,addr,p->words);
    journal_target=0;
    if (!ok || !log_read(addr)) return 0;
    for (word i=0;i<128;i++) if (scratch_log.words[i]!=p->words[i]) return 0;
    return 1;
}

/* Skip torn and foreign sectors. Never replace the newest valid head.
   Losing power before head publication leaves the preceding chain readable. */
static int publish_batch(BootPage *p)
{
    for (word n=1;n<BJ_HEADS;n++) {
        word seq=log_last+n;
        if (seq<=log_last) return 0;
        int data=log_owned(boot_data(seq));
        if (data<0) return 0;
        if (!data) continue;
        int index=log_owned(boot_head(seq));
        if (index<0) return 0;
        if (!index) continue;
        p->seq=seq;
        p->prev=log_last;
        if (!p->boot) p->boot=seq;
        p->error=(p->flags&BJ_ERROR) ? seq : log_error;
        p->checksum=boot_crc(p);
        if (!log_write(boot_data(seq),p) || !log_write(boot_head(seq),p)) return 0;
        log_last=seq;
        log_error=p->error;
        return 1;
    }
    return 0;
}

static void log_flush(void)
{
    if (!batch.count || !log_enabled || !mmc_ready) return;
    word boot=batch.boot;
    if (!publish_batch(&batch)) {
        /* Keep a replayable uncommitted tail even after a torn first page. */
        batch.boot=boot;
        batch.seq=0;
        log_enabled=0;
        return;
    }
    if (log_ram && log_ram_ready()) BJ_PENDING->magic=0;
    batch.first+=batch.count;
    batch.count=batch.flags=batch.lost=batch.seq=0;
    batch.prev=log_last;
    for (word i=0;i<BJ_COUNT;i++)
        for (word j=0;j<4;j++) batch.words[11+4*i+j]=0;
}

/* Only after verifying an exact Native root. A reset can occur after
   publishing a page but before invalidating its PMU copy. */
static void log_attach(word owner)
{
    if (log_owner || !owner || !mmc_ready) return;
    log_owner=owner;
    batch.owner=owner;
    for (word i=0;i<BJ_HEADS;i++) {
        if (!log_read(BJ_BASE+i)) return;
        BootPage *p=&scratch_log;
        if (boot_valid(p) && p->owner==owner && p->seq%BJ_HEADS==i && p->seq>log_last) {
            log_last=p->seq;
            log_error=p->error;
        }
    }
    log_ram=log_ram_ready();
    if (log_ram && BJ_PENDING->magic==BJ_MAGIC) {
        BootPage pending;
        for (word i=0;i<128;i++) pending.words[i]=BJ_PENDING->words[i];
        if (pending.owner==owner && pending.prev==log_last && pending.count &&
            pending.count<=BJ_COUNT && pending.boot<=log_last && pending.checksum==boot_crc(&pending)) {
            pending.flags|=BJ_RECOVERED|BJ_ERROR;
            if (!publish_batch(&pending)) { log_ram=0; return; }
        }
        BJ_PENDING->magic=0;
    }
    batch.prev=log_last;
    log_enabled=1;
    remember_batch();
}

static void record(word code,word a,word b)
{
    /* Exceptions cannot re-enter the controller. */
    if (batch.count==BJ_COUNT && code!=B_FAULT) log_flush();
    if (batch.count==BJ_COUNT) { batch.lost++; return; }
    if (code==B_FAILURE || code==B_FAULT || code==B_RESULT) batch.flags|=BJ_ERROR;
    BootEvent *e=&batch.events[batch.count];
    e->tick=TIMER_CONTROL ? ~TIME_LEFT : ~0u;
    e->code=code;
    e->a=a;
    e->b=b;
    batch.count++;
    remember_batch();
}

static void checkpoint(word code,word a,word b)
{
    record(code,a,b);
    log_flush();
}
