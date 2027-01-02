// Two persistent rings. Publish the data sector before its commit index.
#include "history.h"
#include "api.h"
#include "reports.h"
#include "player_data.h"
#include "../core/board.h"
#include "../hardware/battery.h"
#include "../storage/storage_layout.h"

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
enum { CURVE, HEALTH, INDEX=32, LOOK=16, SPLIT=24576, END=32768, POINTS=19,
       GAP=1024, RESET=2048, CLOSING=4096, FULL=8192, FIRST=16384, VBUS=32, PERMIT=64,
       DISCOVER=1, VERIFY, CHECK_FIRST, RUN, BLOCKED, CLEARING };
#define CLEAR_MAGIC 0x31524342u // BCR1
typedef struct {
    u32 utc,ticks;
    u16 rep,vf,volt;
    int16_t current,avg;
    u16 cap,qh,flags;
} Point;
typedef struct { u32 utc,ticks; u16 flags,reason,raw[25]; } __attribute__((packed)) Health;
typedef union {
    struct {
        u32 magic,id;
        u64 pos,prev;
        u32 fw;
        u8 count,gap;
        u16 lost;
        u8 payload[476];
        u32 crc;
    } d;
    u32 words[128];
    u8 bytes[512];
} Page;
typedef struct { u64 head; u32 owner,lost,skips,dirty; } Ring;
typedef struct {
    Ring rings[2];
    u64 allowed[2];
    u32 now,last_ms,sec,phase,error,scan,stream,expected;
    u32 last_poll,next_point,last_health,prev_flags,previous_por;
    u32 have_health,endpoint,reason,low,health_n,n,stage,step,active;
    u32 writes,peak_us,failed_sweeps,round;
    u16 profile[6];
    u8 curve_gap;
    Point points[POINTS];
    Health health[2];
    Page scratch;
} Journal;
_Static_assert(sizeof(Page)==512 && __builtin_offsetof(Page,d.crc)==508,"page");
_Static_assert(sizeof(Point)==24 && sizeof(Health)==62 && __builtin_offsetof(Page,d.payload)==32,"records");
_Static_assert(END==(unsigned)BATTERY_HISTORY_SECTORS,"history extent");
static Journal history;
int history_clearing(void) { return history.phase==CLEARING; }

// Native uptime remains monotonic. Only the battery-backed interval between
// the last saved UTC sample and this boot depends on the MAX17262 oscillator.
typedef struct {
    u32 boot,sequence,ticks,utc;
    u8 scanned,blocked,source,save;
} Clock;
static Clock rtc;
#define UTC_MIN 1577836800u
#define UTC_END 4102444800u
#define CLOCK_MAGIC 0x31435455u  // UTC1


static unsigned base(unsigned r) { return r ? SPLIT : 0; }
static unsigned size(unsigned r) { return (r ? END-SPLIT : SPLIT)-INDEX; }
static u32 magic(unsigned r,unsigned ix)
{
    return ix ? (r ? 0x31494842 : 0x31494342) : (r ? 0x31544842 : 0x31544342);
}
static unsigned offset(unsigned r,u64 pos,unsigned ix)
{
    u64 x=pos-1;
    if (ix) return base(r)+((unsigned)x&31);
    unsigned n=size(r), rem=(unsigned)(x>>32)%n;
    rem=((rem<<16)|(u16)(x>>16))%n;
    return base(r)+INDEX+(((rem<<16)|(u16)x)%n);
}
static u32 crc(Page *p) { return ~ieee_crc32_update(~0u,p,508); }
static u32 uptime(Journal *j,unsigned now)
{
    return j->sec+(now-j->last_ms)/1000;
}

unsigned history_utc(unsigned now)
{
    if (!rtc.source) return 0;
    u32 utc=rtc.boot+uptime(&history,now);
    return (utc>=rtc.boot && utc<UTC_END) ? utc : 0;
}

static int timer_ready(void)
{
    int ready=gauge_word(MAX_FSTAT);
    if (ready<0 || (ready&1)) return 0;
    int status=gauge_word(MAX_STATUS);
    return status>=0 && !(status&2);
}

static int timer_words(u32 *ticks)
{
    for (unsigned i=0;i<3;i++) {
        int hi=gauge_word(MAX_TIMERH), lo=gauge_word(MAX_TIMER);
        int check=gauge_word(MAX_TIMERH);
        if (hi<0 || lo<0 || check<0) return 0;
        if (hi!=check) continue;
        *ticks=((u32)hi<<16)|(u32)lo;
        return 1;
    }
    return 0;
}

static int clock_page(Page *p,unsigned slot)
{
    u32 *w=p->words;
    if (w[0]!=CLOCK_MAGIC || w[1]!=handoff[4] || !w[2] || ((w[2]-1)&1)!=slot ||
        w[4]<UTC_MIN || w[4]>=UTC_END || p->d.crc!=crc(p)) return 0;
    for (unsigned i=5;i<127;i++) if (w[i]) return 0;
    return 1;
}

// Borrow only the foreground scratch sector, never the pending journal page.
// Each call does at most one sector operation (writes include readback).
static void clock_step(Journal *j,unsigned now)
{
    Page *p=&j->scratch;
    u32 *w=p->words;
    Clock *c=&rtc;
    if (c->scanned<2) {
        unsigned slot=c->scanned++;
        if (native_read(CLOCK_LBA+slot,1,p)) c->blocked=3;
        else if (!blank_page(w)) {
            if (!clock_page(p,slot)) c->blocked|=1u<<slot;
            else if (w[2]>c->sequence) {
                c->sequence=w[2]; c->ticks=w[3]; c->utc=w[4];
            }
        }
        if (c->scanned<2 || !c->utc || c->source) return;
    }
    unsigned save=c->save;
    c->save=0;
    u32 ticks;
    if (!timer_ready() || !timer_words(&ticks) || !timer_ready()) return;
    u32 seconds=uptime(j,now);
    if (c->utc && ticks>=c->ticks) {
        // 45/256 seconds per tick, rounded once, without a 64-bit divide.
        u32 d=ticks-c->ticks;
        u32 utc=c->utc+(d>>8)*45+(((d&255)*45+128)>>8);
        if (!save) {
            if (utc>=c->utc && utc<UTC_END && utc>seconds) {
                c->boot=utc-seconds;
                c->source=1;
            }
            return;
        }
        // Avoid a write on every reconnect. Compare to the saved anchor,
        // so small corrections cannot accumulate without a new checkpoint.
        u32 target=c->boot+seconds;
        if (utc>=target-2 && utc<=target+2) return;
    }
    unsigned slot=c->sequence&1;
    if (!save || c->sequence==0xffffffff || (c->blocked&(1u<<slot))) return;
    memset(p,0,sizeof *p);
    w[0]=CLOCK_MAGIC; w[1]=handoff[4]; w[2]=c->sequence+1;
    w[3]=ticks; w[4]=c->boot+seconds;
    p->d.crc=crc(p);
    if (w[4]>=UTC_END || native_clock_write(slot,p)) { c->blocked=3; return; }
    c->sequence=w[2]; c->ticks=ticks; c->utc=w[4];
}

static void clock_command(unsigned op,const u8 *p)
{
    u32 seconds=uptime(&history,native_ms());
    if (op==SET_TIME) {
        u32 utc;
        memcpy(&utc,p+1,4);
        if (utc<UTC_MIN || utc>=UTC_END || seconds>=utc) {
            api_result(API_INVALID,0,0);
            return;
        }
        rtc.boot=utc-seconds;
        rtc.source=2;
        rtc.save=1;
        api_result(API_OK,&utc,sizeof utc);
        return;
    }
    u32 utc=rtc.boot+seconds;
    u32 report[3]={0};
    if (rtc.source && utc>=rtc.boot && utc<UTC_END) {
        report[0]=utc; report[1]=rtc.boot; report[2]=rtc.source;
    }
    api_result(API_OK,report,9);
}

static int valid(Page *p,unsigned id,unsigned r,unsigned ix,unsigned at)
{
    if (!id || p->d.magic!=magic(r,ix) || p->d.id!=id || !p->d.pos ||
        offset(r,p->d.pos,ix)!=at || crc(p)!=p->d.crc) return 0;
    unsigned used=20;
    if (!ix) {
        if (p->d.prev>=p->d.pos || p->d.pos-p->d.prev>LOOK ||
            p->d.gap>1 || !p->d.count || p->d.count>(r ? 1 : POINTS)) return 0;
        unsigned stride=r ? sizeof(Health) : sizeof(Point);
        used=32+p->d.count*stride;
        for(unsigned i=32;i<used;i+=stride) {
            u32 utc=p->words[i/4];
            unsigned f=p->bytes[i+(r ? 8 : 22)] | (p->bytes[i+(r ? 9 : 23)]<<8);
            if (utc && (utc<UTC_MIN || utc>=UTC_END)) return 0;
            if ((f&3)==3 || (f&0x8000) || (i!=32 && (f&FIRST))) return 0;
            if (r && (!p->bytes[i+10] || p->bytes[i+10]>15 || p->bytes[i+11])) return 0;
        }
    }
    for (unsigned i=used;i<508;i++) if (p->bytes[i]) return 0;
    return 1;
}
static void fault(Journal *j,unsigned code)
{
    j->error=code;
    j->phase=BLOCKED;
}
static int read_page(Journal *j,unsigned at)
{
    if (at>=END || native_read(BATTERY_HISTORY_BASE+at,1,&j->scratch)) { fault(j,1); return 0; }
    return 1;
}
static void commit(Journal *j)
{
    unsigned r=j->active;
    j->rings[r].head+=j->step;
    j->writes++;
    j->stage=0;
    j->round=r^1;
}
static void profile(Journal *j,const u8 *raw)
{
    static const u8 fields[]={23,8,18,19,17,10};
    for(unsigned i=0;i<6;i++) memcpy(&j->profile[i],raw+fields[i]*2,2);
}
static void next_ring(Journal *j)
{
    j->scan=0;
    if (!j->stream) { j->stream=HEALTH; j->phase=DISCOVER; return; }
    j->phase=RUN;
    j->reason=1;
}
// Sector zero is the durable reset marker. Invalidate all cursors and
// buffered samples together, keeping the clock's uptime across the reset.
static void restart_history(Journal *j,unsigned phase)
{
    u32 sec=j->sec,last=j->last_ms;
    memset(j,0,sizeof *j);
    j->sec=sec; j->last_ms=last;
    j->phase=phase;
    j->scan=phase==CLEARING;
}

static void clear_step(Journal *j)
{
    // Skip blank sectors. The next turn rereads no scratch state because
    // the clock may have borrowed the buffer in the meantime.
    if (j->scan<END && !j->stage) {
        if (!read_page(j,j->scan)) return;
        if (blank_page(j->scratch.words)) j->scan++;
        else j->stage=1;
        return;
    }
    memset(&j->scratch,0,sizeof j->scratch);
    if (native_battery_write(j->scan==END ? 0 : j->scan,&j->scratch)) {
        fault(j,7); return;
    }
    if (j->scan==END) {
        restart_history(j,RUN);
        j->rings[CURVE].owner=j->rings[HEALTH].owner=handoff[4];
        j->reason=1;
    } else { j->scan++; j->stage=0; }
}

static void discover(Journal *j)
{
    unsigned r=j->stream, at, id=handoff[4];
    Ring *t=&j->rings[r];
    Page *p=&j->scratch;
    if (j->phase==DISCOVER && j->scan<INDEX) {
        at=base(r)+j->scan++;
        if (!read_page(j,at) || blank_page(p->words)) return;
        if (!at && p->d.magic==CLEAR_MAGIC && p->d.id==id && p->d.crc==crc(p)) {
            for (unsigned i=2;i<127;i++) if (p->words[i]) { fault(j,3); return; }
            restart_history(j,CLEARING);
            return;
        }
        // Stock recovery can replace the installation root while leaving
        // both rings intact. Require one consistent owner and verify its
        // newest commit before allowing any reads or writes.
        if (!valid(p,p->d.id,r,1,at)) { t->dirty|=1u<<(j->scan-1); return; }
        if (t->owner && t->owner!=p->d.id) { fault(j,3); return; }
        t->owner=p->d.id;
        if (p->d.pos>t->head) { t->head=p->d.pos; j->expected=p->words[4]; }
        return;
    }
    if (j->phase==DISCOVER) {
        if (!t->owner) t->owner=id;
        if (!t->head && !t->dirty) { next_ring(j); return; }
        if (t->head) j->phase=VERIFY;
        else {
            if (t->dirty>>LOOK) { fault(j,3); return; }
            j->phase=CHECK_FIRST;
            j->scan=0;
        }
    }
    if (j->phase==CHECK_FIRST) {
        at=base(r)+INDEX+j->scan;
        if (!read_page(j,at)) return;
        if (j->scan<LOOK && (t->dirty&(1u<<j->scan))) {
            if (!valid(p,id,r,0,at) || p->d.pos!=j->scan+1 || p->d.prev) { fault(j,3); return; }
            t->skips=j->scan+1;
            t->lost=1;
        } else if (!blank_page(p->words)) { fault(j,3); return; }
        if (++j->scan==size(r)) next_ring(j);
        return;
    }
    at=offset(r,t->head,0);
    if (!read_page(j,at)) return;
    if (!valid(p,t->owner,r,0,at) || p->d.pos!=t->head || p->d.crc!=j->expected) {
        fault(j,4); return;
    }
    if (r) {
        profile(j,p->d.payload+12);
        j->previous_por=p->d.payload[12+30]&2;
    }
    next_ring(j);
}

static void lost(Ring *t)
{
    if (t->lost<65535) t->lost++;
}
static void sample(Journal *j,unsigned flags,int close)
{
    unsigned now=j->now;
    unsigned change=j->last_poll && ((flags^j->prev_flags)&(VBUS|PERMIT));
    j->last_poll=now|1;
    j->prev_flags=flags;
    if (!(flags&VBUS)) j->endpoint=0;
    if ((flags&(VBUS|FULL))!=(VBUS|FULL)) j->reason&=~2u;
    else if (!j->endpoint) j->reason|=2;
    if (j->have_health && now-j->last_health>=86400000) j->reason|=4;
    if (!close && !change && !j->reason && j->next_point && (int32_t)(now-j->next_point)<0) return;
    if (close) flags|=CLOSING;
    int ready=gauge_word(MAX_FSTAT);
    int status=ready>=0 && !(ready&1) ? gauge_word(MAX_STATUS) : -1;
    if (status<0) goto bad;
    if ((status&2) && !j->previous_por) j->reason|=8;
    u16 raw[25];
    for (unsigned i=0;i<25;i++) {
        if (!j->reason && i!=0 && i!=1 && i!=2 && i!=4 && i!=5 && i!=6 && i!=16) continue;
        int word=gauge_word(battery_registers[i]);
        if (word<0) goto bad;
        raw[i]=(u16)word;
    }
    // The existing FStat/Status checks also bracket the timer read.
    u32 ticks;
    if ((status&2) || !timer_words(&ticks)) ticks=0xffffffff;
    ready=gauge_word(MAX_FSTAT);
    if (ready<0 || (ready&1)) goto bad;
    int end=gauge_word(MAX_STATUS);
    if (end<0 || ((status^end)&2)) goto bad;
    if (j->reason && ((raw[14]&1) || ((raw[15]^end)&2))) goto bad;
    // A later sync must not retime queued samples.
    u32 utc=rtc.boot && j->sec<UTC_END-rtc.boot ? rtc.boot+j->sec : 0;
    if (!j->have_health) flags|=FIRST;
    j->previous_por=end&2;
    if (j->reason) {
        u16 prev[6];
        memcpy(prev,j->profile,sizeof prev);
        profile(j,(u8 *)raw);
        if (prev[0]) {
            for(unsigned k=0;k<5;k++) if (prev[k]!=j->profile[k]) j->reason|=8;
            if (prev[5]>j->profile[5]) j->reason|=8;
        }
        if (j->reason&8) flags|=RESET;
        if (j->health_n==2) {
            memcpy(&j->health[0],&j->health[1],sizeof(Health));
            j->health[0].flags|=GAP;
            j->health_n--;
            lost(&j->rings[HEALTH]);
        }
        Health *h=&j->health[j->health_n++];
        h->utc=utc; h->ticks=ticks; h->flags=flags; h->reason=j->reason;
        memcpy(h->raw,raw,sizeof raw);
        if (j->reason&2) j->endpoint=1;
        j->reason=0;
        j->have_health=1;
        j->last_health=now;
    }
    if (raw[0]<10*256) j->low=1;
    if (raw[0]>=11*256) j->low=0;
    if (j->n==POINTS) {
        for (unsigned i=1;i<POINTS;i++) j->points[i-1]=j->points[i];
        --j->n;
        j->points[0].flags|=GAP;
        lost(&j->rings[CURVE]);
    }
    Point *p=&j->points[j->n++];
    p->utc=utc; p->ticks=ticks; p->rep=raw[0]; p->vf=raw[1]; p->volt=raw[2];
    p->current=raw[4]; p->avg=raw[5]; p->cap=raw[6]; p->qh=raw[16];
    p->flags=flags|(j->curve_gap ? GAP : 0);
    j->curve_gap=0;
    j->next_point=now+(j->low ? 10000 : 60000);
    return;
bad:
    j->failed_sweeps++;
    j->curve_gap=1;
    lost(&j->rings[CURVE]);
    j->next_point=now+1000;
}
static void start(Journal *j)
{
    if (!j->health_n && !j->n) return;
    j->active=j->health_n && (!j->n || j->round);
    j->step=j->rings[j->active].skips;
    j->stage=1;
}
// Build only on the write turn. Reads and clock saves may reuse scratch
// between any two steps. The data CRC alone binds the index to the page.
static void build_page(Journal *j,unsigned ix,u64 pos)
{
    unsigned r=j->active;
    Ring *t=&j->rings[r];
    Page *p=&j->scratch;
    memset(p,0,sizeof *p);
    p->d.magic=magic(r,ix); p->d.id=t->owner; p->d.pos=pos;
    if (ix) {
        p->words[4]=j->expected;
        p->d.crc=crc(p);
        return;
    }
    p->d.prev=t->head; p->d.fw=handoff[3];
    p->d.lost=t->lost; p->d.gap=!!t->lost;
    t->lost=0;
    if (r) {
        p->d.count=1;
        memcpy(p->d.payload,&j->health[0],sizeof(Health));
        if (--j->health_n) memcpy(&j->health[0],&j->health[1],sizeof(Health));
    } else {
        p->d.count=j->n;
        memcpy(p->d.payload,j->points,j->n*sizeof(Point));
        if (j->points[0].flags&GAP) p->d.gap=1;
        j->n=0;
    }
    j->expected=p->d.crc=crc(p);
}
static void write_step(Journal *j)
{
    unsigned r=j->active;
    Page *p=&j->scratch;
    u64 head=j->rings[r].head;
    u32 owner=j->rings[r].owner;
    if (j->stage==1 && (++j->step>LOOK || head+j->step<=head)) { fault(j,5); return; }
    u64 pos=head+j->step;
    unsigned ix=j->stage==2 || j->stage==4 || j->stage==6;
    unsigned at=offset(r,pos,ix);
    if (at<base(r) || at>=base(r)+size(r)+INDEX) { fault(j,6); return; }
    if (j->stage<=2) {
        if (!read_page(j,at)) return;
        if (!blank_page(p->words) && !valid(p,owner,r,ix,at)) {
            j->stage=1; return;
        }
        ++j->stage;
        return;
    }
    if (j->stage>=5) {
        if (!read_page(j,at)) return;
        if (!valid(p,owner,r,ix,at) || p->d.pos!=pos ||
            (ix ? p->words[4] : p->d.crc)!=j->expected) { fault(j,7); return; }
        if (ix) commit(j); else j->stage=4;
        return;
    }
    build_page(j,ix,pos);
    if (!valid(p,owner,r,ix,at)) { fault(j,8); return; }
    u32 before=native_ticks24();
    int failed=native_battery_write(at,p);
    u32 us=(native_ticks24()-before)/24;
    if (us>j->peak_us) j->peak_us=us;
    if (failed) j->stage=ix ? 6 : 5;
    else if (ix) commit(j);
    else j->stage=4;
}


void history_command(unsigned op,const u8 *p)
{
    Journal *j=&history;
    if (op==GET_TIME || op==SET_TIME) { clock_command(op,p); return; }
    if (op==CLEAR_BATTERY_HISTORY) {
        u32 id;
        memcpy(&id,p+1,4);
        if (!id || id!=handoff[4]) { api_result(API_INVALID,0,0); return; }
        if (j->phase==CLEARING || !(history_flags()&HISTORY_IDLE)) {
            api_result(API_ERROR,0,0); return;
        }
        Page *marker=&j->scratch;
        memset(marker,0,sizeof *marker);
        marker->d.magic=CLEAR_MAGIC;
        marker->d.id=id;
        marker->d.crc=crc(marker);
        if (native_battery_write(0,marker)) {
            fault(j,7); api_result(API_ERROR,0,0); return;
        }
        restart_history(j,CLEARING);
        api_result(API_OK,0,0);
        return;
    }
    if (op==GET_BATTERY_HISTORY_INFO) {
        u32 report[]={j->phase,j->error,handoff[4],j->failed_sweeps,
            (u32)j->rings[0].head,(u32)(j->rings[0].head>>32),
            (u32)j->rings[1].head,(u32)(j->rings[1].head>>32),
            j->phase==CLEARING ? j->scan-1 : j->n|(j->health_n<<8)|(j->stage<<16),j->writes,j->peak_us};
        for (unsigned r=0;r<2;r++) j->allowed[r]=j->rings[r].head;
        api_result(API_OK,report,sizeof report);
        return;
    }
    u64 pos;
    memcpy(&pos,p+2,8);
    unsigned r=p[1];
    if (r>1 || !pos) { api_result(API_INVALID,0,0); return; }
    unsigned at=offset(r,pos,0);
    // A busy reader returns before touching eMMC or advancing either cursor.
    if (j->phase!=RUN || pos!=j->allowed[r] ||
        j->rings[r].head-pos>=size(r)-LOOK || !(history_flags()&(HISTORY_IDLE|HISTORY_BUFFERED)) ||
        native_read(BATTERY_HISTORY_BASE+at,1,&j->scratch) ||
        !valid(&j->scratch,j->rings[r].owner,r,0,at) || j->scratch.d.pos!=pos) {
        api_result(API_ERROR,0,0);
        return;
    }
    // INFO and OTA identify the active installation. Translate only the
    // verified RAM copy, leaving the persistent chain and its CRCs intact.
    if (j->scratch.d.id!=handoff[4]) {
        j->scratch.d.id=handoff[4];
        j->scratch.d.crc=crc(&j->scratch);
    }
    memcpy(diagnostics(),&j->scratch,512);
    j->allowed[r]=j->scratch.d.prev;
    api_stream(512);
}

void history_poll(unsigned now,int close)
{
    Journal *j=&history;
    if (!j->phase) {
        if (!handoff[4]) return;
        j->phase=DISCOVER;
    }
    // Extend the wrapping millisecond counter even if journal discovery fails.
    unsigned delta=now-j->last_ms;
    if (delta>=1000) {
        unsigned seconds=delta/1000;
        j->sec+=seconds;
        j->last_ms+=seconds*1000;
    }
    unsigned clock_work=rtc.scanned<2 || rtc.save;
    if (j->phase==BLOCKED && !clock_work) return;
    unsigned poll=!j->last_poll || (int32_t)(now-j->last_poll)>=1000;
    if (!clock_work && j->phase==RUN && !poll && !close && !j->stage && !j->health_n && !j->n) return;
    unsigned flags=history_flags();
    // Shutdown has already stopped audio. The saved playback mode can still be playing.
    int writable=close || (flags&(HISTORY_IDLE|HISTORY_BUFFERED));
    if (clock_work && writable) {
        clock_step(j,now);
        if (!close) return;
    }
    if (j->phase==BLOCKED) return;
    if (j->phase==CLEARING) {
        if (!close && (flags&HISTORY_IDLE)) clear_step(j);
        return;
    }
    if (j->phase!=RUN) {
        if (writable && !close) discover(j);
        return;
    }
    j->now=now;
    if (poll || close) sample(j,flags,close);
    if (!writable) return;
    // One I/O per normal poll. Bound the work on a normal power-off.
    unsigned began=native_ticks24();
    for (unsigned k=0;k<12 && j->phase==RUN;k++) {
        if (!j->stage) start(j);
        if (!j->stage) break;
        write_step(j);
        if (!close || native_ticks24()-began>24*30000u) break;
    }
}
