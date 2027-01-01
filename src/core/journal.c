/* The exception path must run on the fault stack without a live device,
   interrupts, a working main stack or any eMMC access. */
#include "board.h"
#include "journal.h"
#include "../usb/usb.h"
#include "string.h"
#include "../sys/ota_layout.h"
#include "../sys/journal_format.h"
#include "crc32.h"

typedef unsigned word;
#define REG(a) (*(volatile word *)(a))
#define BOOT ((const volatile word *)NATIVE_HANDOFF)
extern word stack_bottom[], stack_top[];

static word page_crc(const JournalPage *p)
{
    return ~ieee_crc32_update(~0u,p,__builtin_offsetof(JournalPage,checksum));
}

// One foreground writer. Publish head last. Fault capture reads only the
// previous 24 committed entries, never the slot being overwritten.
enum { LOG_SIZE=192, PAGE_EVENTS=24, LIVE_PAGES=LOG_SIZE/PAGE_EVENTS };
_Static_assert(PAGE_EVENTS<LOG_SIZE,"fault capture must exclude the next slot");
typedef struct { word tick, code, detail; } Event;
typedef struct {
    Event events[LOG_SIZE];
} History;
static volatile word head;
static word incident, active, seen, live_token, live_sid, live_count, flushed_head;
enum { KEY_COUNT=472+USB_STAGE_COUNT, KEY_PART=180, LOG_MAGIC=0x35474f4c };
typedef struct __attribute__((packed)) { word tag, tick; uint16_t code; word detail; } KeyRecord;
typedef struct {
    History ring;
    KeyRecord keys[KEY_COUNT];
    JournalPage pinned, info;
    word size;
    volatile word magic;
} LogSession;

// Not part of the zero-filled Native segment. Publish identity last so
// a reset during rotation cannot promote a partially copied session.
_Static_assert(KEY_COUNT<=544 && KEY_PART+(KEY_COUNT+7)/8<=256,"KEY1 exceeds the live protocol");
static LogSession current_log __attribute__((section(".pmu")));
static LogSession previous_log __attribute__((section(".pmu")));
static LogSession *frozen_src;
static JournalPage frozen_pinned, frozen_info;
static word logging, frozen_pin;
static int valid_log(const LogSession *s)
{
    return s->magic==LOG_MAGIC && s->size==sizeof *s && s->info.magic==J_MAGIC &&
        s->info.installation==BOOT[4] && s->info.kind==J_WARM && s->info.head &&
        s->info.slot<2 && s->info.version && s->info.version<=9999;
}

void start_log(void)
{
    // Verify the bridge, both PMU SRAM banks and the address map before access.
    if ((REG(0x40180080)&0x2040) || (REG(0x401800a0)&1) ||
        (REG(0x40180094)&0x1c9) || (REG(0x401800cc)&0x28) ||
        (REG(0x50020010)&1) || (REG(0x50020014)&1) || (REG(0x50020080)&5) ||
        (REG(0x500100c4)&0x100)) return;
    if (valid_log(&current_log)) {
        previous_log.magic=0;
        memcpy(&previous_log,&current_log,__builtin_offsetof(LogSession,magic));
        __asm__ volatile("dsb" ::: "memory");
        previous_log.magic=LOG_MAGIC;
    } else previous_log.magic=0;
    current_log.magic=0;
    memset(&current_log,0,sizeof current_log);
    current_log.size=sizeof current_log;
    current_log.info.magic=J_MAGIC;
    current_log.info.installation=BOOT[4];
    current_log.info.kind=J_WARM;
    current_log.info.version=BOOT[2];
    current_log.info.crc=BOOT[3];
    current_log.info.slot=BOOT[1];
    __asm__ volatile("dsb" ::: "memory");
    current_log.magic=LOG_MAGIC;
    flushed_head=0;
    logging=1;
}

static word key_count, codec_id, seek_seq, wheel_seq, fault_seq, battery_seq;

static void keep_event(word event, word arg, word detail)
{
    if (!logging) return;
    word index, base=codec_id<11 ? codec_id*18 : 319+(codec_id-11)*24;
    word extra=codec_id<11 ? 264+codec_id*5 : base+18;
    if (event==EV_FILE && arg==2 && detail<14) {
        codec_id=detail;
        return;
    }
    if (codec_id==13) { base=407; extra=425; }
    // Reuse the two former trim slots for the latest file open.
    if (event==EV_USB_INIT && arg<KEY_COUNT-472) {
        if (!arg) for (word i=472;i<KEY_COUNT;i++) current_log.keys[i].tag=0;
        index=472+arg;
    }
    else if (event==EV_BATTERY_SAMPLE) index=456+battery_seq++%16;
    else if (event==EV_AUDIO_TIME && (arg==5 || arg==7)) index=431+(arg==7);
    else if (event==EV_AUDIO_TIME && arg>=10 && arg<=16) index=449+arg-10;
    else if (event==EV_FLAC && arg<=12) index=arg<2 ? 433+arg : 436+arg;
    else if (event==EV_FLAC && arg>=13 && arg<=15) index=446+arg-13;
    else if (event==EV_CLOCK && arg<6) index=198+arg;
    else if (event==EV_CLOCK && arg==6) index=367;
    else if (event==EV_I2S_REG && arg==5) index=codec_id==13 ? 436 : 368+codec_id*2;
    else if (event==EV_DMA_STATS && arg==4) index=codec_id==13 ? 435 : 369+codec_id*2;
    else if (event==EV_WHEEL_STATS && arg<5) index=204+arg;
    else if (event==EV_WHEEL || event==EV_GAIN || (event==EV_WHEEL_EDGE && arg)) index=209+wheel_seq++%16;
    else if (event==EV_SEEK) index=225+seek_seq++%24;
    else if (event==EV_BB_ERROR || event==EV_BB_TIMEOUT || event==EV_STALL ||
             event==EV_SD_READ || event==EV_DMA_ERROR || event==EV_PLAY_ERROR)
        index=249+fault_seq++%15;
    else if (event==EV_FORMAT) index=extra;
    else if (event==EV_STREAM && arg>=6 && arg<=9) index=extra+1+arg-6;
    else if (event==EV_STREAM && arg==10 && codec_id>=11) index=extra+5;
    else if (event==EV_STREAM && arg<6) index=base+arg;
    else if (event==EV_DMA_STATS && arg<4) index=base+6+arg;
    else if (event==EV_DMA_STARVE) index=base+10;
    else if (event==EV_SD_STATS && arg==5) index=codec_id==13 ? 437 : 394+codec_id;
    else if (event==EV_SD_STATS && arg<5) index=base+11+arg;
    else if (event==EV_AUDIO_TIME && (arg==2 || arg==3)) index=base+14+arg;
    else return;
    current_log.keys[index]=(KeyRecord){((codec_id+1)<<24)|(head&0xffffff),native_ms(),
                          event|(arg<<8),detail};
}
_Static_assert(sizeof(RadioTrace)==__builtin_offsetof(JournalPage,events)-
               __builtin_offsetof(JournalPage,exception), "warm UART trace size");
_Static_assert(NS_LIMIT<=32, "stage bitset");

static int append(word tag, word code, word detail)
{
    if (!logging) return 0;
    word n=head;
    // Keep distinct timestamps even when the gauge returns identical words.
    if (n && tag==0xfc && (code&255)!=EV_BATTERY_SAMPLE) {
        word slot=(n-1)%LOG_SIZE;
        Event *prev=&current_log.ring.events[slot];
        if (prev->code>>16 && (prev->code&65535)==code && prev->detail==detail) {
            if ((prev->code>>16)!=65535) prev->code+=65536;
            return 0;
        }
    }
    Event *e=&current_log.ring.events[n%LOG_SIZE];
    e->tick=tag==0xfc ? native_ms() : native_ms()/10;
    e->code=code | (tag==0xfc ? 65536 : 0);
    e->detail=tag==0xfc ? detail : tag;
    __asm__ volatile("" ::: "memory");
    current_log.info.tick=native_ms()/10;
    current_log.info.op=incident;
    current_log.info.head=n+1;
    head=n+1;
    return 1;
}

static void export_events(JournalPage *p, const History *ring, word count)
{
    for (word i=0;i<count;i++) {
        word seq=p->head-i, slot=(seq-1)%LOG_SIZE;
        const Event *e=&ring->events[slot];
        uint32_t *dst=p->events[23-i];
        word repeated=e->code>>16;
        dst[0]=((repeated ? 0xfcu : e->detail)<<24)|(seq&0xffffff);
        dst[1]=e->tick;
        dst[2]=e->code;
        dst[3]=repeated ? e->detail : 0;
    }
}

static void snapshot(JournalPage *p, word kind, word end, word limit)
{
    for (word i=0; i<sizeof *p; ++i) ((volatile unsigned char *)p)[i]=0;
    p->magic=J_MAGIC;
    p->kind=kind;
    p->installation=BOOT[4];
    p->version=BOOT[2];
    p->crc=BOOT[3];
    p->slot=BOOT[1];
    p->tick=native_ms()/10;
    if (kind==J_WARM && radio_trace.magic) {
        unsigned char *dst=(unsigned char *)p+__builtin_offsetof(JournalPage,exception);
        for (word i=0;i<sizeof radio_trace;i++) dst[i]=((const unsigned char *)&radio_trace)[i];
    }
    p->op=incident;
    p->head=end;
    word n=end<limit ? end : limit;
    p->lost=end-n;
    if (n) export_events(p,&current_log.ring,n);
}

void save_warm(void)
{
    JournalPage *p=(JournalPage *)NATIVE_RETAIN;
    if (p->magic==J_MAGIC && p->installation==BOOT[4] &&
        p->kind==J_FAULT && p->checksum==page_crc(p)) return;
    snapshot(p,J_WARM,head,PAGE_EVENTS);
    if (logging) memcpy(&current_log.info,p,__builtin_offsetof(JournalPage,events));
    p->checksum=page_crc(p);
    __asm__ volatile("dsb" ::: "memory");
}

void native_log(unsigned event, unsigned arg, unsigned detail)
{
    append(0xfc,event|((arg&255)<<8),detail);
    keep_event(event,arg&255,detail);
}

void native_failure(unsigned event, unsigned arg, unsigned detail)
{
    if (!append(0xfc,event|((arg&255)<<8),detail)) return;
    keep_event(event,arg&255,detail);
    snapshot(&current_log.pinned,J_WARM,head,PAGE_EVENTS);
    save_warm();
}

void native_stage(enum NativeStage stage)
{
    if (!stage || stage>=NS_LIMIT || (seen & (1u<<stage))) return;
    seen|=1u<<stage;
    append(0xfd,stage,0);
    save_warm();
}

void native_error(word op, int failed)
{
    if (!failed) {
        if (active==op) active=0;
        return;
    }
    if (!op || active==op) return;
    active=incident=op;
    append(0xfe,op,0);
    save_warm();
}

int native_journal_sample(void *out, unsigned utc, unsigned uptime_ms)
{
    if (!logging || !out) return 0;
    word cur=head;
    if (cur-flushed_head<PAGE_EVENTS) return 0;
    if (cur-flushed_head>LOG_SIZE) flushed_head=cur-LOG_SIZE;
    word end=flushed_head+PAGE_EVENTS;
    JournalPage *p=(JournalPage *)out;
    snapshot(p,J_SAMPLE,end,PAGE_EVENTS);
    p->exception=utc;
    p->sp=uptime_ms;
    return (int)end;
}

void native_journal_committed(unsigned end)
{
    if (end>flushed_head && end<=head) flushed_head=end;
}

// JOURNAL (0,128) freezes the current session metadata, (0,127) the previous one.
// Subsequent 128-byte fragments carry the returned token. No disk reads and no mutable cursor.
unsigned native_live(unsigned sid, unsigned token, unsigned part, uint8_t *out)
{
    JournalPage page;
    if (!sid || !logging) return 0;
    if (!token && (part==127 || part==128)) {
        LogSession *src=part==127 ? &previous_log : &current_log;
        if (!valid_log(src)) return 0;
        frozen_src=src;
        frozen_info=src->info;
        frozen_pinned=src->pinned;
        word end=frozen_info.head, n=end<LOG_SIZE ? end : LOG_SIZE;
        word lost=end-n;
        if (part==128) snapshot(&frozen_info,J_WARM,end,0);
        frozen_info.lost=lost;
        live_sid=sid;
        if (!++live_token) ++live_token;
        frozen_pin=frozen_pinned.magic==J_MAGIC && frozen_pinned.head<=lost;
        live_count=frozen_pin+(n+PAGE_EVENTS-1)/PAGE_EVENTS;
        key_count=0;
        for (word i=0;i<KEY_COUNT;i++)
            if (src->keys[i].tag) ++key_count;
        word info[]={0x314c344e,live_token,live_count,end,lost,0x3159454b,key_count};
        for (word i=0;i<128;i++) out[i]=i<sizeof info ? ((uint8_t *)info)[i] : 0;
        return 1;
    }
    if (part>=KEY_PART && token && token==live_token && sid==live_sid && frozen_src) {
        word start=(part-KEY_PART)*8;
        if (start>=key_count) return 0;
        for (word i=0;i<128;i++) out[i]=0;
        word seen_keys=0, copied=0;
        for (word i=0;i<KEY_COUNT && copied<8;i++) {
            if (!frozen_src->keys[i].tag) continue;
            if (seen_keys++<start) continue;
            KeyRecord *k=&frozen_src->keys[i];
            word record[]={k->tag,k->tick,k->code|65536,k->detail};
            const uint8_t *src=(const uint8_t *)&record;
            for (word j=0;j<16;j++) out[copied*16+j]=src[j];
            ++copied;
        }
        return copied ? 1 : 0;
    }
    word index=(part-129)/4;
    if (part<129 || !token || sid!=live_sid || token!=live_token || !frozen_src || index>=live_count) return 0;
    JournalPage *p;
    if (frozen_pin && !index) {
        p=&frozen_pinned;
        if (!p->seq) {
            p->seq=1;
            p->checksum=page_crc(p);
        }
    } else {
        p=&page;
        word pi=index-frozen_pin;
        word n=frozen_info.head-frozen_info.lost;
        word off=pi*PAGE_EVENTS;
        word take=n-off;
        if (take>PAGE_EVENTS) take=PAGE_EVENTS;
        *p=frozen_info;
        for (word i=0;i<PAGE_EVENTS-take;i++)
            for (word j=0;j<4;j++) p->events[i][j]=0;
        p->head=frozen_info.lost+off+take;
        p->lost=frozen_info.lost;
        p->seq=index+1;
        export_events(p,&frozen_src->ring,take);
        p->checksum=page_crc(p);
    }
    uint8_t *src=(uint8_t *)p+128*((part-129)%4);
    for (word i=0;i<128;i++) out[i]=src[i];
    return 1;
}

__attribute__((used,noreturn))
static void capture(word sp, word lr, word exception)
{
    JournalPage *p = (JournalPage *)NATIVE_RETAIN;
    snapshot(p,J_FAULT,head,PAGE_EVENTS);
    p->exception=exception;
    p->sp=sp;
    p->exc_return=lr;
    p->cfsr=REG(0xe000ed28);
    p->hfsr=REG(0xe000ed2c);
    p->mmfar=REG(0xe000ed34);
    p->bfar=REG(0xe000ed38);
    if (exception && !(sp&3) && !(p->cfsr&0x1818) &&
        sp>=(word)stack_bottom && sp<=(word)stack_top-32)
        for (word i=0; i<8; ++i) p->frame[i]=REG(sp+4*i);
    p->checksum=page_crc(p);
    __asm__ volatile("dsb" ::: "memory");
    REG(0xe000ed0c)=0x05fa0004;
    for (;;) __asm__ volatile("dsb\n wfi");
}

__attribute__((naked,noreturn)) void trap(void)
{
    __asm__("cpsid i\n mrs r0,msp\n mov r1,lr\n mrs r2,ipsr\n"
            "ldr r3,=fault_top\n msr msp,r3\n b capture");
}
