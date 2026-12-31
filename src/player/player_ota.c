#include "../core/board.h"
#include "api.h"
#include "player_data.h"
#include "player_ota.h"
#include "../sys/full_layout.h"

// The preboot format and stage ownership rules are unchanged. Only the
// publication sector makes an upload visible to the loader. Never touch
// either installed image. Partial body sectors are read back before ACK.
typedef struct {
    unsigned offset, crc, rock, sectors;
    unsigned header[16];
} Progress;
static struct {
    Progress accepted, pending;
    unsigned size, expected, state, error, checked, inherited, uncertain;
    unsigned matching, wanted, corrupt;
    unsigned page[128];
    BYTE tail[512];
} update;

static unsigned rock_crc(unsigned crc,const BYTE *p,unsigned n)
{
    while (n--) {
        crc^=(unsigned)*p++<<24;
        for (unsigned j=8;j;j--) crc=(crc<<1) ^ (crc>>31 ? 0x04c10db7 : 0);
    }
    return crc;
}

static int installed(unsigned *h)
{
    if (!native_ota_io(FULL_SLOT(handoff[1]),0,h) || !full_valid(h) ||
        h[2]!=handoff[2] || h[3]!=handoff[3] ||
        (h[4]!=OTA_GOOD && h[4]!=OTA_TRIAL)) return 0;
    unsigned state=h[4];
    h[4]=0;
    int ok=rock_crc(0,(const BYTE *)h,48)==h[12];
    h[4]=state;
    return ok;
}

static int stage_write(unsigned offset)
{
    return native_ota_io(FULL_STAGE+offset/512,update.page,0);
}

// A card delivery may precede an already published package. Read the
// publication marker once per boot, never inferring IDLE from zeroed RAM.
int stage_status(void)
{
    if (update.corrupt) return 0;
    if (update.checked && !update.uncertain) return 1;
    unsigned *h=update.page;
    if (!native_ota_io(FULL_STAGE,0,h)) return 0;
    if (h[0]==FULL_MAGIC) {
        if (!full_valid(h) || h[4] ||
            h[12]!=rock_crc(0,(BYTE *)h,48)) return 0;
        if (update.uncertain) {
            if (memcmp(h,update.pending.header,FULL_PREFIX)) return 0;
            update.accepted=update.pending;
        } else {
            update.accepted=(Progress){0};
            memcpy(update.accepted.header,h,FULL_PREFIX);
            update.size=h[6];
            update.inherited=1;
        }
        update.state=OTA_STAGED;
    }
    if (h[0]!=FULL_MAGIC && update.state==OTA_STAGED) update.state=update.inherited=0;
    update.checked=1;
    update.uncertain=0;
    return 1;
}

// Bound work per scheduler turn even when a card update took priority
// over a large staged delivery. A SYNC retires the waiter, not the scan.
static void stage_step(unsigned budget)
{
    if (!update.inherited) return;
    Progress *u=&update.accepted;
    while (budget-- && u->offset<update.size) {
        if (!native_ota_io(FULL_STAGE+u->offset/512,0,update.page)) goto failed;
        u->crc=~ieee_crc32_update(~u->crc,update.page,512);
        if (u->offset) u->rock=rock_crc(u->rock,(const BYTE *)update.page,512);
        u->offset+=512;
    }
    if (u->offset<update.size) return;
    if (u->rock!=u->header[8]) {
        update.corrupt=1;
        goto failed;
    }
    update.expected=u->crc;
    update.inherited=0;
    return;
failed:
    update.inherited=0;
    update.checked=0;
}

void stage_poll(void)
{
    stage_step(2);
    if (!update.matching || update.inherited) return;
    update.matching=0;
    int ok=update.checked && update.wanted==update.expected;
    api_result(ok ? API_OK : API_ERROR,&update.accepted,ok ? 8 : 0);
}

static unsigned begin_update(unsigned size,unsigned expected)
{
    if (size<5120 || size>FULL_MAX*512 || (size&511)) return API_INVALID;
    if (!stage_status()) return API_ERROR;
    if (update.inherited) {
        if (size!=update.size) return API_ERROR;
        stage_step(16);
        if (!update.checked) return API_ERROR;
        if (update.inherited) {
            update.matching=1;
            update.wanted=expected;
            return API_OK;
        }
    }
    if (update.state)
        return update.size==size && update.expected==expected ? API_OK : API_ERROR;
    unsigned *h=update.page;
    if (!installed(h) || h[4]!=OTA_GOOD || !native_ota_io(FULL_STAGE,0,h) || h[0]==FULL_MAGIC)
        return API_ERROR;
    update.accepted=(Progress){0};
    update.size=size;
    update.expected=expected;
    update.state=OTA_RECEIVING;
    return API_OK;
}

static int check_sector(Progress *u)
{
    unsigned *h=update.page;
    if (u->offset==512) {
        if (!full_accept(h,handoff[2],handoff[3]) ||
            h[6]!=update.size || h[12]!=rock_crc(0,(BYTE *)h,48)) return 0;
        memcpy(u->header,h,FULL_PREFIX);
        return 1;
    }
    if (u->offset<=5120) {
        for (unsigned j=0;j<128;j++) {
            unsigned word=h[j];
            for (unsigned bit=0;bit<32;bit+=2) {
                unsigned type=(word>>bit)&3;
                if (!type && u->header[10]==PACK_FULL) return 0;
                u->sectors+=type==1;
            }
        }
        if (u->offset==5120 && 5120+u->sectors*512!=update.size) return 0;
    }
    return stage_write(u->offset-512);
}

static int publish_update(const Progress *u)
{
    unsigned *p=update.page;
    if (u->crc!=update.expected || u->rock!=u->header[8] || !native_ota_io(FULL_STAGE,0,p) ||
        p[0]==FULL_MAGIC) return 0;
    // A previous failed trial can suppress only the same delivery. Clear
    // its pending receipt through the existing guarded inactive-slot writer.
    unsigned other=FULL_SLOT(!handoff[1]);
    if (!native_ota_io(other,0,p)) return 0;
    if (full_valid(p) && p[4]==OTA_TRIAL && p[14]==SOURCE_STAGE && p[15] &&
        !memcmp(p,u->header,16) && !memcmp(p+5,u->header+5,32)) {
        p[15]=0;
        if (!native_ota_io(other,p,0)) return 0;
    }
    memset(p,0,512);
    memcpy(p,u->header,FULL_PREFIX);
    if (stage_write(0)) return 1;
    // CMD24 can succeed even when the subsequent CMD17 times out.
    // Reconcile before another block is allowed to modify the body.
    update.uncertain=1;
    return stage_status() && update.state==OTA_STAGED;
}

void ota_block(const BYTE *p,unsigned n,unsigned offset,unsigned total)
{
    int last=offset+n==total;
    Progress *u=&update.pending;
    if (!offset) {
        update.error=API_OK;
        if (total<10 || ld_32(p+5)!=total-9) update.error=API_INVALID;
        else if (!stage_status() || update.state!=OTA_RECEIVING) update.error=API_ERROR;
        else if (ld_32(p+1)!=update.accepted.offset || total-9>update.size-update.accepted.offset)
            update.error=API_INVALID;
        else {
            *u=update.accepted;
            p+=9; n-=9;
            if (u->offset&511) {
                if (u->offset<512) {
                    memset(update.page,0,512);
                    memcpy(update.page,u->header,FULL_PREFIX);
                } else memcpy(update.page,update.tail,512);
            }
        }
    }
    while (!update.error && n) {
        unsigned i=u->offset&511, take=512-i;
        if (take>n) take=n;
        if (!i) memset(update.page,0,512);
        memcpy((BYTE *)update.page+i,p,take);
        u->crc=~ieee_crc32_update(~u->crc,p,take);
        if (u->offset>=512) u->rock=rock_crc(u->rock,p,take);
        u->offset+=take;
        p+=take; n-=take;
        if (!(u->offset&511) && !check_sector(u)) update.error=API_ERROR;
    }
    if (!last) return;
    if (!update.error && (u->offset&511)) {
        if (u->offset<512) {
            for (unsigned i=FULL_PREFIX;i<u->offset;i++)
                if (((BYTE *)update.page)[i]) update.error=API_ERROR;
            memcpy(u->header,update.page,FULL_PREFIX);
        } else if (!stage_write(u->offset&~511u)) update.error=API_ERROR;
    }
    if (!update.error && u->offset==update.size) {
        if (!publish_update(u)) update.error=API_ERROR;
        else update.state=OTA_STAGED;
    }
    if (!update.error) {
        // A later failed CMD24 may corrupt a partially shared sector.
        // Keep the accepted prefix independently until the next commit.
        if (u->offset>512 && (u->offset&511)) memcpy(update.tail,update.page,512);
        update.accepted=*u;
    }
    api_result(update.error,&update.accepted,update.error ? 0 : 8);
}

void ota_command(unsigned op,const BYTE *p)
{
    unsigned *h=update.page;
    if (op==GET_OTA_STATUS) {
        if (!stage_status() || !installed(h)) { api_result(API_ERROR,0,0); return; }
        BYTE data[18];
        memcpy(data,h+2,12);
        data[12]=handoff[1];
        memcpy(data+13,(const void *)(handoff+4),4);
        data[17]=update.state;
        api_result(API_OK,data,18);
    } else if (op==OTA_BEGIN) {
        unsigned rc=begin_update(ld_32(p),ld_32(p+4));
        if (!update.matching) api_result(rc,&update.accepted,rc ? 0 : 8);
    } else {
        // Explicit cancellation owns only the staging marker. It must
        // also work after a torn header or an uncertain publication.
        if (!native_ota_io(FULL_STAGE,0,h)) { api_result(API_ERROR,0,0); return; }
        if (h[0]==FULL_MAGIC) {
            memset(h,0,512);
            stage_write(0);
            update.checked=0;
            update.uncertain=0;
            if (!native_ota_io(FULL_STAGE,0,h) || h[0]==FULL_MAGIC) {
                api_result(API_ERROR,0,0); return;
            }
        }
        update.state=update.inherited=update.uncertain=update.corrupt=0;
        update.checked=1;
        api_result(API_OK,0,0);
    }
}

unsigned ota_state(void) { return update.state; }

// Disconnect abandons a pending response, never the committed prefix.
void ota_disconnect(void) { update.matching=0; }
