/* Player transport. One inbound command window and a seekable reply.
   The IRQ only moves bytes. Parsing, CRC and API calls stay in app_poll. */
#include "transport.h"
#include "../core/board.h"
#include "string.h"

enum { COMMAND, WINDOW, CHECK, SYNC };
enum { OFF, READY, RECEIVING, EXECUTING, RESULT };
enum { WIDTH=16, IN=19, OUT=54, EVENTS=8 };
volatile struct TransportStats transport_stats;

static struct {
    uint8_t data[29];
    uint8_t query, battery_pending, audio_acks, change;
    uint8_t link, format, loss;
    unsigned have, last;
} parser;

static struct {
    uint8_t phase, sequence, echo, token[8];
    uint8_t ack_sequence, asked_first;
    uint16_t ack_window, missing;
    struct {
        unsigned length;
        uint16_t window, received;
        uint8_t data[WIDTH*IN];
    } request;
    struct {
        unsigned length;
        uint16_t high, mask[2];
    } result;
    // LIBRARY_PROGRESS is the largest API v1 event.
    struct { uint8_t length, data[14]; } event[EVENTS];
    uint8_t head, count, before;
} wire;

// CRC-16/CCITT-FALSE, one byte at a time without a lookup table.
static unsigned crc16(const uint8_t *p, unsigned n)
{
    uint16_t crc=0xffff;
    while (n--) {
        unsigned x=(crc>>8)^*p++;
        x^=x>>4;
        crc=(crc<<8)^(x<<12)^(x<<5)^x;
    }
    return crc;
}

static unsigned get16(const uint8_t *p) { return p[0]|(p[1]<<8); }
static void put16(uint8_t *p,unsigned v) { p[0]=v; p[1]=v>>8; }

static int zero(const uint8_t *p,unsigned n)
{
    while (n--) if (*p++) return 0;
    return 1;
}

static unsigned selection(unsigned length, unsigned size, unsigned window)
{
    unsigned end=(length+3+size-1)/size;
    unsigned start=window*WIDTH;
    if (start>=end) return 0;
    return end-start>=WIDTH ? 0xffff : (1u<<(end-start))-1;
}

static unsigned bits(unsigned mask)
{
    unsigned n=0;
    for (;mask;mask&=mask-1) ++n;
    return n;
}

static void retire(void)
{
    if (wire.phase>=RECEIVING) api_cancel();
    memset(&wire,0,sizeof wire);
}

void transport_disconnect(void)
{
    radio_disconnect();
    memset(&parser,0,sizeof parser);
    retire();
}

int transport_busy(void)
{
    return wire.phase==RECEIVING || wire.phase==EXECUTING || wire.echo ||
           wire.ack_sequence || wire.count || wire.result.mask[0] ||
           wire.result.mask[1] || parser.battery_pending || parser.audio_acks || radio_pending();
}

unsigned transport_space(void) { return EVENTS-wire.count; }

__attribute__((noinline)) int transport_event(const uint8_t *message, unsigned length)
{
    if (!wire.phase || !length || length>sizeof wire.event[0].data || *message<128)
        return 0;
    if (!transport_space()) {
        ++transport_stats.events_lost;
        return 0;
    }
    unsigned i=(wire.head+wire.count++)%EVENTS;
    wire.event[i].length=length;
    memcpy(wire.event[i].data,message,length);
    return 1;
}

__attribute__((noinline)) void transport_reply(unsigned length)
{
    if (wire.phase!=EXECUTING || length<2 || length>0xffffff) return;
    wire.result.length=length;
    wire.result.high=0;
    wire.result.mask[0]=selection(length,OUT,0);
    wire.before=wire.count;
    wire.phase=RESULT;
}

static void acknowledge(unsigned seq,unsigned window,unsigned missing)
{
    wire.ack_sequence=seq;
    wire.ack_window=window;
    wire.missing=missing;
    transport_stats.repairs+=bits(missing);
}

static void check(unsigned seq,unsigned window)
{
    unsigned current=wire.request.window;
    ++transport_stats.checks;
    if (window<current) acknowledge(seq,window,0);
    else if (window==current) {
        if (wire.phase==RECEIVING) {
            unsigned n=wire.request.length;
            if (!n) wire.asked_first=1;
            acknowledge(seq,window,n ? selection(n,IN,window)&~wire.request.received : 1);
        } else if (wire.phase==RESULT && wire.result.high==0) {
            unsigned mask=selection(wire.result.length,OUT,0);
            transport_stats.repairs+=bits(mask);
            wire.result.mask[0]=mask;
        }
        // During execution the original response will answer CHECK.
    }
}

static void select_result(unsigned window,unsigned mask)
{
    unsigned high=wire.result.high;
    if (wire.phase!=RESULT || !mask || window>high+1 || window+1<high ||
        (mask&~selection(wire.result.length,OUT,window))) return;
    unsigned slot=window&1;
    if (window>high) {
        // A lookahead may overlap its predecessor but cannot evict
        // fragments still waiting for the UART in the older window.
        if (wire.result.mask[slot]) return;
        wire.result.high=window;
    } else transport_stats.repairs+=bits(mask);
    wire.result.mask[slot]|=mask;
}

static void command(const uint8_t *body)
{
    unsigned window=wire.request.window, index=body[0];
    if (index/WIDTH!=window%WIDTH) return;
    unsigned pos=index%WIDTH, bit=1u<<pos;
    if (wire.request.received&bit) {
        ++transport_stats.duplicates;
        return;
    }
    const uint8_t *data=body+1;
    unsigned length=wire.request.length;
    if (!window && !pos) {
        length=get16(data)|(data[2]<<16);
        if (!length || (length<IN-3 && !zero(data+3+length,IN-3-length))) {
            ++transport_stats.invalid;
            return;
        }
        wire.request.length=length;
    }
    unsigned expected=length ? selection(length,IN,window) : 0xffff;
    if (!(expected&bit)) return;
    memcpy(wire.request.data+pos*IN,data,IN);
    wire.request.received|=bit;
    if (!length) {
        if (pos==WIDTH-1) {
            wire.asked_first=1;
            acknowledge(wire.sequence,0,1);
        }
        return;
    }

    // Length may arrive after the final fragment. Validate any retained
    // padding before accepting the window, including on a repair of zero.
    unsigned base=window*WIDTH*IN, used=length+3-base;
    unsigned last=(expected+1)>>1;
    if (used<WIDTH*IN && (wire.request.received&last) &&
        !zero(wire.request.data+used,(IN-used%IN)%IN)) {
        wire.request.received&=~last;
        ++transport_stats.invalid;
    }
    unsigned missing=expected&~wire.request.received;
    unsigned requested=wire.asked_first;
    wire.asked_first=0;
    if (missing) {
        if (bit==last || requested) acknowledge(wire.sequence,window,missing);
        return;
    }
    unsigned skip=window ? 0 : 3;
    if (used>WIDTH*IN) {
        used=WIDTH*IN;
        acknowledge(wire.sequence,window,0);
        ++wire.request.window;
        wire.request.received=0;
    } else {
        wire.phase=EXECUTING;
        wire.ack_sequence=0;
    }
    api_command(wire.request.data+skip,used-skip,base ? base-3 : 0,length);
}

static void accept(const uint8_t *p)
{
    unsigned type=p[3],seq=p[4];
    const uint8_t *body=p+5;
    if (type==SYNC) {
        if (seq || !zero(body+8,12)) return;
        // Already posted UART frames drain in FIFO order before this echo.
        retire();
        memcpy(wire.token,body,8);
        wire.echo=1;
        wire.phase=READY;
        return;
    }
    if (!wire.phase || !seq || type>CHECK) return;
    if (type==WINDOW) {
        if (seq==wire.sequence && zero(body+4,16))
            select_result(get16(body),get16(body+2));
        return;
    }
    if (type==CHECK && !zero(body+2,18)) return;
    if (seq!=wire.sequence) {
        unsigned next=wire.sequence==255 ? 1 : wire.sequence+1;
        if (seq!=next) return;
        if (wire.phase!=READY && (wire.phase!=RESULT ||
            wire.result.mask[0] || wire.result.mask[1] ||
            (wire.result.high+1u)*WIDTH*OUT<wire.result.length+3)) return;
        if (type==CHECK) {
            if (!get16(body)) {
                ++transport_stats.checks;
                wire.asked_first=1;
                acknowledge(seq,0,1);
            }
            return;
        }
        if (body[0]>=WIDTH) return;
        if (wire.phase==RESULT) api_cancel();
        wire.phase=RECEIVING;
        wire.sequence=seq;
        wire.request.length=wire.request.window=wire.request.received=0;
    }
    if (type==CHECK) check(seq,get16(body));
    else if (wire.phase==RECEIVING) command(body);
    else ++transport_stats.duplicates;
}

// A negotiated format can arrive on an idle Windows connection. The
// measured 52/53 transitions disambiguate it from a streaming source.
// Retain the format across a phone pause but never across link loss.
static void radio_notice(unsigned kind,unsigned code)
{
    enum { UNKNOWN, LINK_IDLE, STREAMING };
    if (kind==0x52 && code==2) {
        parser.loss=1;
    } else if (kind==0x53 && (code==1 || code==2) && parser.loss) {
        parser.link=UNKNOWN;
        parser.loss=parser.format=0;
        if (code==2) parser.change=1;
    } else if (kind==0x52 && code==4) {
        if (parser.loss) parser.format=0;
        parser.loss=0;
        parser.link=LINK_IDLE;
        parser.change=1;
    } else if (kind==0x52 && code==14) {
        if (parser.link==LINK_IDLE && parser.format) parser.change=parser.format;
        parser.link=STREAMING;
        parser.loss=0;
    } else if (kind==0xa0) {
        if (parser.audio_acks<255) ++parser.audio_acks;
        if (!code || code==8 || code>14) return;
        parser.loss=0;
        parser.format=code==1 ? 0 : code;
        parser.change=parser.link==LINK_IDLE ? 1 : code;
    }
}

static void receive(uint8_t byte)
{
    uint8_t *p=parser.data;
    // Radio packets share the buffer only between controller frames.
    // A new header always takes precedence over a truncated radio packet.
    if (!parser.have) {
        if (byte==0x8c) { parser.query=1; return; }
        if (byte!=0x9c) {
            if (!parser.query) return;
            p[parser.query++]=byte;
            if (parser.query==5) {
                parser.query=0;
                if (p[1]!=1 || byte!=0xff) return;
                unsigned code=p[3];
                if (p[2]==0x55 && code==1) parser.battery_pending=1;
                radio_notice(p[2],code);
            }
            return;
        }
        parser.query=0;
    }
    p[parser.have++]=byte;
    if (parser.have<sizeof parser.data) return;
    if (p[1]==0 && p[2]==0x30 && p[27]==255 && p[28]==4 &&
        crc16(p+3,22)==get16(p+25)) {
        parser.have=0;
        accept(p);
    } else {
        ++transport_stats.invalid;
        // A truncated frame may already contain the start of the next one.
        parser.have=0;
        for (unsigned i=1;i<sizeof parser.data;++i) {
            if (parser.have || p[i]==0x9c) p[parser.have++]=p[i];
        }
    }
}

static int response(uint8_t *p)
{
    unsigned window=wire.result.high;
    if (wire.result.mask[(window&1)^1]) --window;
    uint16_t *mask=wire.result.mask+(window&1);
    unsigned pos=__builtin_ctz(*mask);
    unsigned index=window*WIDTH+pos;
    unsigned offset=index ? index*OUT-3 : 0;
    unsigned n=wire.result.length-offset, skip=index ? 0 : 3;
    if (n>OUT-skip) n=OUT-skip;
    p[4]=wire.sequence;
    p[5]=index;
    if (!index) {
        put16(p+6,wire.result.length);
        p[8]=wire.result.length>>16;
    }
    *mask&=~(1u<<pos);
    return api_read(p+6+skip,offset,n);
}

static void transmit(int rep_soc)
{
    if ((unsigned)rep_soc>0x64ff) parser.battery_pending=0;
    for (unsigned budget=2;budget;--budget) {
        unsigned pending=wire.result.mask[0]|wire.result.mask[1];
        if (!(parser.audio_acks || parser.battery_pending || wire.echo || wire.ack_sequence || wire.count || pending)) return;
        uint8_t *p=radio_output();
        if (!p) return;
        if (parser.audio_acks) {
            // Stock SYS 34522. The AD terminator is specific to this reply.
            static const uint8_t reply[]={0x8c,1,0x51,1,0xad,4};
            memcpy(p,reply,sizeof reply);
            --parser.audio_acks;
            radio_publish(sizeof reply);
            continue;
        }
        if (parser.battery_pending) {
            // Lite uses raw RepSOC: 0..10% -> 0, >10..20% -> 1, >90% -> 9.
            unsigned level=rep_soc>90*256 ? 9 : rep_soc ? (rep_soc-1)/(10*256) : 0;
            const uint8_t reply[]={0x8c,1,0x90,0x55,level,0xff,4};
            memcpy(p,reply,sizeof reply);
            parser.battery_pending=0;
            radio_publish(sizeof reply);
            continue;
        }
        memcpy(p,"\x8c\x3b\x80\x5a",4);
        memset(p+4,0,56);
        if (wire.echo) {
            p[9]=SYNC;
            memcpy(p+10,wire.token,8);
            wire.echo=0;
        } else if (wire.ack_sequence) {
            p[4]=wire.ack_sequence;
            put16(p+9,wire.ack_window);
            put16(p+11,wire.missing);
            wire.ack_sequence=0;
        } else if (wire.count && (wire.before || !pending || wire.result.high)) {
            unsigned i=wire.head;
            p[6]=wire.event[i].length;
            memcpy(p+9,wire.event[i].data,p[6]);
            wire.head=(i+1)%EVENTS;
            --wire.count;
            if (wire.before) --wire.before;
        } else if (!response(p)) {
            // The immutable source failed. Leave a gap, never fabricate data.
            continue;
        }
        put16(p+60,crc16(p+4,56));
        put16(p+62,0x04ff);
        radio_publish(64);
        native_stage(NS_TX);
    }
}

unsigned transport_poll(unsigned now, int rep_soc)
{
    if (!radio_service(now)) return 0;
    parser.change=0;
    if ((parser.have || parser.query) && now-parser.last>250) {
        if (parser.have) native_log(EV_RX_TIMEOUT,parser.have,now-parser.last);
        parser.have=parser.query=0;
    }
    for (unsigned budget=96;budget;--budget) {
        int c=radio_receive();
        if (c<0) break;
        if (budget==96) native_stage(NS_RX);
        parser.last=now;
        receive(c);
    }
    transmit(rep_soc);
    return parser.change;
}
