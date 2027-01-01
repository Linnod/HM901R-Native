#pragma once
// The two legacy snapshots remain intact for card recovery. A block stores
// original endpoints and the first expanded index for logarithmic lookup.
enum { RANGE_BASE=STORAGE_QUEUES+2*SESSION_SECTORS,
       RANGE_PAGES=(STORAGE_PLAYLISTS-RANGE_BASE)/2, PER_PAGE=63,
       RANGE_MAGIC=0x31474e52 };
typedef struct { unsigned first,last; } Span;
typedef struct { unsigned magic,base; Span list[PER_PAGE]; } RangePage;
_Static_assert(sizeof(RangePage)==512,"queue sector");

typedef struct {
    unsigned bank, ranges, count, version, digest;
    unsigned cursor, index, id, first, seed;
    unsigned first_id, distinct, swap_a, swap_b;
} Playlist;
static Playlist songs;
static RangePage recent;
static unsigned cached_lba;
// PLAY writes to the other bank. Keep the active lookup intact until the
// replacement queue and its session have both been committed.
// The expanded queue is monotonic even for descending or repeated spans.
// Store 22 bits per page and the first page for each high 10-bit group.
// Four 6-bit fields share three bytes. The last read has one padding byte.
_Static_assert(RANGE_PAGES<=65535,"page index width");
typedef struct {
    uint16_t low[RANGE_PAGES];
    BYTE middle[(RANGE_PAGES*6+7)/8+1];
    uint16_t first[1024];
    unsigned groups;
} RangeIndex;
static RangeIndex indexes[2];

static void index_range(unsigned bank,unsigned i,unsigned base)
{
    RangeIndex *r=&indexes[bank];
    if (!i) r->groups=0;
    while (r->groups<=(base>>22)) r->first[r->groups++]=i;
    r->low[i]=base;
    unsigned bit=i*6, shift=bit%8;
    BYTE *p=r->middle+bit/8;
    uint16_t v=(ld_16(p)&~(63u<<shift))|(((base>>16)&63u)<<shift);
    memcpy(p,&v,2);
}

static unsigned page_base(unsigned bank,unsigned i)
{
    const RangeIndex *r=&indexes[bank];
    unsigned lo=0,hi=r->groups;
    while (lo+1<hi) {
        unsigned mid=(lo+hi)/2;
        if (r->first[mid]>i) hi=mid; else lo=mid;
    }
    unsigned bit=i*6;
    unsigned mid=(ld_16(r->middle+bit/8)>>(bit%8))&63;
    return (lo<<22)|(mid<<16)|r->low[i];
}
static struct {
    Playlist list;
    RangePage page;
    unsigned error;
    BYTE tail[6];
} incoming;

static int load_ranges(unsigned bank,unsigned i)
{
    if (i>=RANGE_PAGES || bank>1) return 0;
    unsigned lba=RANGE_BASE+bank*RANGE_PAGES+i;
    if (cached_lba==lba) return 1;
    cached_lba=0;
    if (native_read(lba,1,&recent) || recent.magic!=RANGE_MAGIC) return 0;
    cached_lba=lba;
    return 1;
}

static unsigned span_size(Span r)
{
    return (r.first>r.last ? r.first-r.last : r.last-r.first)+1;
}

static unsigned song_at(const Playlist *q,unsigned index)
{
    if (index>=q->count) return 0;
    unsigned lo=0, hi=(q->ranges+PER_PAGE-1)/PER_PAGE;
    while (lo+1<hi) {
        unsigned mid=(lo+hi)/2;
        if (page_base(q->bank,mid)>index) hi=mid; else lo=mid;
    }
    if (!load_ranges(q->bank,lo) || recent.base!=page_base(q->bank,lo)) return 0;
    index-=recent.base;
    for (unsigned j=0;j<PER_PAGE && lo*PER_PAGE+j<q->ranges;j++) {
        Span r=recent.list[j];
        unsigned n=span_size(r);
        if (index<n) return r.first<=r.last ? r.first+index : r.first-index;
        index-=n;
    }
    return 0;
}

// A reversible permutation on the enclosing power of two, restricted
// to the queue by cycle walking. Zero is fixed. Remember only the seed,
// the first original position and one swap to avoid a duplicate next ID.
static unsigned shuffled(const Playlist *q,unsigned k)
{
    if (!k || q->count<2) return q->first;
    unsigned bits=32-__builtin_clz(q->count-1), mask=~0u>>(32-bits);
    do {
        k=(k*(q->seed|1))&mask;
        k^=k>>((bits+1)/2);
        k=(k*((q->seed>>16)|5))&mask;
        k^=(k<<((bits+1)/2))&mask;
        k^=k>>((bits+2)/3);
    } while (k>=q->count);
    return k>=q->count-q->first ? k-(q->count-q->first) : k+q->first;
}
static unsigned original(const Playlist *q,unsigned pos)
{
    if (!q->seed) return pos;
    unsigned index=shuffled(q,pos);
    if (index==q->swap_a) return q->swap_b;
    if (index==q->swap_b) return q->swap_a;
    return index;
}
static int choose(Playlist *q,unsigned pos)
{
    unsigned index=original(q,pos), id=song_at(q,index);
    if (!id) return 0;
    q->cursor=pos;
    q->index=index;
    q->id=id;
    return 1;
}
static unsigned random_seed(void)
{
    static unsigned seed;
    seed=(seed^native_ticks24())*1664525u+1013904223u;
    return seed|1;
}
static int order_from(Playlist *q,unsigned start,int shuffle)
{
    q->first=start;
    q->seed=shuffle ? random_seed() : 0;
    q->swap_a=q->swap_b=0;
    if (!choose(q,shuffle ? 0 : start)) return 0;
    if (shuffle && q->distinct) {
        unsigned next=shuffled(q,1), id=song_at(q,next);
        if (!id) return 0;
        if (id==q->id) {
            q->swap_a=next;
            q->swap_b=q->id==q->first_id ? q->distinct : 0;
        }
    }
    return 1;
}

static void append_range(unsigned i)
{
    Playlist *q=&incoming.list;
    RangePage *page=&incoming.page;
    Span r=page->list[i%PER_PAGE];
    unsigned max=library_count(), n=span_size(r);
    if (!r.first || r.first>max || !r.last || r.last>max || n>~q->count) {
        incoming.error=API_INVALID;
        return;
    }
    // Record a pair of different IDs while validating, so enabling
    // shuffle never scans an arbitrarily long run of duplicate entries.
    if (!i) q->first_id=r.first;
    if (!q->distinct) {
        if (r.first!=q->first_id) q->distinct=q->count;
        else if (n>1) q->distinct=q->count+1;
    }
    q->count+=n;
    if ((i+1)%PER_PAGE && i+1<q->ranges) return;
    unsigned lba=RANGE_BASE+q->bank*RANGE_PAGES+i/PER_PAGE;
    cached_lba=0;
    if (native_read(lba,1,&recent) || !writable_page((const unsigned *)&recent,RANGE_MAGIC) ||
        native_ranges_write(lba,page)) incoming.error=API_ERROR;
    index_range(q->bank,i/PER_PAGE,page->base);
    q->digest=ieee_crc32_update(q->digest,page,512);
    *page=(RangePage){.magic=RANGE_MAGIC,.base=q->count};
}

static unsigned play_window(const BYTE *p,unsigned n,unsigned offset,unsigned total)
{
    if (!offset) {
        incoming=(typeof(incoming)){0};
        unsigned count=n<11 ? 0 : ld_32(p+1);
        if (!count || count!=(total-11)/8 || total!=11+8*count) incoming.error=API_INVALID;
        else if (catalog_running() || count>PER_PAGE*RANGE_PAGES) incoming.error=API_ERROR;
        incoming.list=(Playlist){.bank=songs.bank^1,.version=library_version(),.ranges=count,.digest=~0u};
        incoming.page.magic=RANGE_MAGIC;
        if (!incoming.error) { p+=5; n-=5; offset=5; }
    }
    Playlist *q=&incoming.list;
    if (q->version!=library_version() || catalog_running()) incoming.error=API_ERROR;
    while (n && !incoming.error) {
        unsigned pos=offset-5;
        if (pos>=q->ranges*8) {
            memcpy(incoming.tail+(pos-q->ranges*8),p,n);
            break;
        }
        unsigned j=pos%8, take=8-j;
        if (take>n) take=n;
        memcpy((BYTE *)&incoming.page.list[pos/8%PER_PAGE]+j,p,take);
        if (j+take==8) append_range(pos/8);
        p+=take;
        offset+=take;
        n-=take;
    }
    return incoming.error;
}

static int ranges_valid(const Playlist *q)
{
    if (q->bank>1 || !q->count || !q->ranges || q->ranges>PER_PAGE*RANGE_PAGES ||
        q->index>=q->count || q->cursor>=q->count || q->first>=q->count ||
        q->swap_a>=q->count || q->swap_b>=q->count || q->distinct>=q->count ||
        q->version!=library_version() || !q->version) return 0;
    unsigned digest=~0u;
    for (unsigned i=0;i*PER_PAGE<q->ranges;i++) {
        if (!load_ranges(q->bank,i)) return 0;
        index_range(q->bank,i,recent.base);
        digest=ieee_crc32_update(digest,&recent,512);
    }
    return digest==q->digest && original(q,q->cursor)==q->index && q->id && song_at(q,q->index)==q->id;
}

enum { QUEUE_LIMIT=64 };
static struct {
    unsigned offset, limit;
    struct { unsigned total, cursor, count, tracks[QUEUE_LIMIT]; } page;
} listing;

static void queue_changed(void)
{
    // Restart an unfinished page. A published one stays immutable for repairs.
    if (listing.limit) listing.page.count=0;
    unsigned v[]={songs.count,songs.cursor};
    api_event(QUEUE_CHANGED,v,sizeof v);
}

static void finish_page(void)
{
    listing.limit=0;
    listing.page.total=songs.count;
    listing.page.cursor=songs.cursor;
    api_stream(12+4*listing.page.count);
}

static void request_queue(unsigned offset,unsigned limit)
{
    if (limit>QUEUE_LIMIT) { api_result(API_INVALID,0,0); return; }
    listing.offset=offset;
    listing.limit=limit;
    listing.page.count=0;
    if (!limit || offset>=songs.count) finish_page();
}

// Bound each foreground turn to one sector read, including in shuffle mode.
__attribute__((noinline)) static void queue_step(void)
{
    if (!listing.limit) return;
    unsigned pos=listing.offset+listing.page.count;
    if (pos<songs.count) {
        unsigned id=song_at(&songs,original(&songs,pos));
        if (!id) {
            listing.limit=0;
            api_result(API_ERROR,0,0);
            return;
        }
        listing.page.tracks[listing.page.count++]=id;
        if (listing.page.count<listing.limit && pos+1<songs.count) return;
    }
    finish_page();
}
