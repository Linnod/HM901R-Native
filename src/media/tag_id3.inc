/* Included by the text service. All offsets are absolute file bytes.
   Inspect one header per turn. Leave text conversion and pagination to
   the shared reader, and skip binary frames without reading their bodies. */
enum { ID3_START, ID3_CHUNK, ID3_HEADER, ID3_EXTENDED, ID3_FRAME, ID3_TAIL, ID3_FIXED };
typedef struct __attribute__((may_alias)) {
    unsigned pos, end, outer, resume, stop, next;
    BYTE phase, version, unsync, field, lengths[4];
} Id3State;
_Static_assert(sizeof(Id3State) <= 32 * sizeof(unsigned), "ID3 parser state");

static unsigned id3_be(const BYTE *p)
{
    return __builtin_bswap32(ld_32(p));
}

static unsigned id3_sync(const BYTE *p)
{
    if (ld_32(p) & 0x80808080u) return UINT32_MAX;
    return (p[0] << 21) | (p[1] << 14) | (p[2] << 7) | p[3];
}

#define ID3_EQ(p, key) (ld_32(p) == ld_32((const BYTE *)(key)))

/* Positions correspond to the wire IDs. A second date alias follows
   composer. Track and disc totals are split by the shared value reader. */
static unsigned id3_field(const BYTE *p, unsigned version)
{
    static const char keys[][4] = {
        "TIT2","TPE1","TALB","TRCK","","TPE2","TPOS","","TDRC","TCON","TCOM","TYER",
        "TT2","TP1","TAL","TRK","","TP2","TPA","","TYE","TCO","TCM","",
        "INAM","IART","IPRD","ITRK","","","","","ICRD","IGNR","ICMP",""
    };
    unsigned start = !version ? 24 : version == 2 ? 12 : 0;
    unsigned key = ld_32(p);
    if (version == 2) key &= 0xffffff;
    if (key) {
        for (unsigned i = 0; i < 12; ++i)
            if (key == ld_32((const BYTE *)keys[start+i]))
                return i == 11 ? 8 : i;
    }
    return 11;
}

static unsigned id3_chunk(Id3State *t, unsigned fmt)
{
    unsigned at = t->pos, left = t->end - at;
    if (!left) {
        if (!t->outer) return TAG_DONE;
        t->pos = t->resume;
        t->end = t->outer;
        t->outer = 0;
        return TAG_MORE;
    }
    unsigned h = fmt == 4 ? 12 : 8;
    if (left < h) return TAG_BAD;
    const BYTE *p = tag_get(at, left < h+4 ? left : h+4);
    if (!p) return TAG_MORE;
    if (fmt == 4 && ld_32(p+4)) return TAG_BAD;
    unsigned len = fmt == 2 ? ld_32(p+4) : id3_be(p+h-4);
    if (len > left-h || (len == left-h && (len & 1))) return TAG_BAD;
    at += h;
    t->pos = at + len + (len & 1);
    unsigned id = 11;
    if (t->outer) {
        if (fmt == 2) {
            id = id3_field(p, 0);
        } else if (ID3_EQ(p, "DITI") || ID3_EQ(p, "DIAR")) {
            if (len < 4 || id3_be(p+h) > len-4) return TAG_BAD;
            id = ID3_EQ(p, "DIAR");
            len = id3_be(p+h);
            at += 4;
        }
    } else if (ID3_EQ(p, "ID3 ") || ID3_EQ(p, "id3 ")) {
        t->next = t->pos;
        t->stop = at + len;
        t->pos = at;
        t->phase = ID3_HEADER;
    } else if ((fmt == 4 && ID3_EQ(p, "DIIN")) ||
               (fmt == 2 && ID3_EQ(p, "LIST") && len >= 4 && ID3_EQ(p+h, "INFO"))) {
        t->outer = t->end;
        t->resume = t->pos;
        t->end = at + len;
        t->pos = at + (fmt == 2 ? 4 : 0);
    } else if (fmt == 11) {
        if (ID3_EQ(p, "NAME")) id = 0;
        if (ID3_EQ(p, "AUTH")) id = 1;
    }
    if (id < 11 && len && tag_want(id)) tag_value(id, at, len, TAG_RAW);
    return TAG_MORE;
}

static unsigned id3_tail(Id3State *t, unsigned size)
{
    if (size < 128) return TAG_DONE;
    if (t->phase == ID3_TAIL) {
        const BYTE *p = tag_get(size-128, 128);
        if (!p) return TAG_MORE;
        if (memcmp(p, "TAG", 3)) return TAG_DONE;
        for (unsigned i = 0; i < 4; ++i) {
            unsigned n = i == 3 ? 4 : 30;
            const BYTE *value = p+3+30*i;
            while (n && (!value[n-1] || value[n-1] == ' ')) --n;
            t->lengths[i] = n;
        }
        if (!p[125] && p[126] && tag_want(3)) tag_number(3, p[126]);
        if (p[127] != 255 && tag_want(9)) tag_number(9, p[127]);
        t->phase = ID3_FIXED;
        return TAG_MORE;
    }
    unsigned index = t->field++;
    if (index == 4) return TAG_DONE;
    unsigned id = index == 3 ? 8 : index;
    if (t->lengths[index] && tag_want(id))
        tag_value(id, size-125+30*index, t->lengths[index], TAG_RAW);
    return TAG_MORE;
}

static unsigned tag_id3(unsigned fmt, unsigned size, unsigned *s)
{
    Id3State *t = (Id3State *)s;
    int stream = fmt == 6 || fmt == 7;
    if (t->phase == ID3_START) {
        if (stream) {
            t->stop = size;
            t->phase = ID3_HEADER;
            return TAG_MORE;
        }
        unsigned h = fmt == 3 ? 28 : fmt == 4 ? 16 : 12;
        if (size < h) return TAG_BAD;
        const BYTE *p = tag_get(0, h);
        if (!p) return TAG_MORE;
        if (fmt == 3) {
            if (!ID3_EQ(p, "DSD ") || ld_32(p+4) != 28 || ld_32(p+8) || ld_32(p+24))
                return TAG_BAD;
            unsigned offset = ld_32(p+20);
            if (!offset) return TAG_DONE;
            if (offset < h || offset > size) return TAG_BAD;
            t->pos = offset;
            t->stop = size;
            t->phase = ID3_HEADER;
        } else {
            if (fmt == 2) {
                if (!ID3_EQ(p, "RIFF") || !ID3_EQ(p+8, "WAVE")) return TAG_BAD;
            } else if (fmt == 4) {
                if (!ID3_EQ(p, "FRM8") || ld_32(p+4) || !ID3_EQ(p+12, "DSD ")) return TAG_BAD;
            } else if (fmt != 11 || !ID3_EQ(p, "FORM") ||
                       (!ID3_EQ(p+8, "AIFF") && !ID3_EQ(p+8, "AIFC"))) return TAG_BAD;
            unsigned n = fmt == 2 ? ld_32(p+4) : id3_be(p+h-8);
            if (n < 4 || n > size-(h-4)) return TAG_BAD;
            t->end = n + h-4;
            t->pos = h;
            t->phase = ID3_CHUNK;
        }
        return TAG_MORE;
    }
    if (t->phase == ID3_CHUNK) return id3_chunk(t, fmt);
    if (t->phase >= ID3_TAIL) return id3_tail(t, size);

    unsigned left = t->stop - t->pos;
    unsigned v = t->version;
    if (t->phase == ID3_HEADER) {
        if (left < 10) return TAG_BAD;
        const BYTE *p = tag_get(t->pos, 10);
        if (!p) return TAG_MORE;
        if (memcmp(p, "ID3", 3)) {
            if (!stream) return TAG_BAD;
            t->phase = ID3_TAIL;
            return TAG_MORE;
        }
        v = p[3];
        unsigned flags = p[5], n = id3_sync(p+6);
        /* v2.2/3 whole-tag unsynchronization changes frame boundaries.
           Do not scan pictures looking for inserted zeros. */
        if (v < 2 || v > 4 || p[4] == 255 || (flags & (255u >> v)) ||
            (v < 4 && (flags & 128)) || (v == 2 && (flags & 64)) ||
            n > left-10 || ((flags & 16) && left-10-n < 10)) return TAG_BAD;
        t->version = v;
        t->unsync = flags & 128;
        t->pos += 10;
        t->stop = t->pos + n;
        t->phase = flags & 64 ? ID3_EXTENDED : ID3_FRAME;
        return TAG_MORE;
    }
    if (t->phase == ID3_EXTENDED) {
        if (left < 6) return TAG_BAD;
        const BYTE *p = tag_get(t->pos, 6);
        if (!p) return TAG_MORE;
        unsigned n = v == 4 ? id3_sync(p) : id3_be(p);
        if (n < 6 || n > left-(v == 3 ? 4 : 0)) return TAG_BAD;
        t->pos += n + (v == 3 ? 4 : 0);
        t->phase = ID3_FRAME;
        return TAG_MORE;
    }
    unsigned h = v == 2 ? 6 : 10;
    if (left) {
        const BYTE *p = tag_get(t->pos, left < h ? left : h);
        if (!p) return TAG_MORE;
        if (p[0]) {
            if (left < h) return TAG_BAD;
            unsigned n = v == 2 ? id3_be(p+2) & 0xffffff :
                         v == 3 ? id3_be(p+4) : id3_sync(p+4);
            if (n > left-h) return TAG_BAD;
            unsigned at = t->pos+h;
            t->pos = at+n;
            unsigned id = id3_field(p, v);
            if (id < 11 && n && tag_want(id)) {
                unsigned flags = v == 2 ? 0 : p[9];
                unsigned skip = v == 3 ? !!(flags & 32) :
                                !!(flags & 64) + ((flags & 1) ? 4 : 0);
                if ((flags & (v == 3 ? 0xdf : 0xbc)) || skip >= n)
                    tag_unknown((id == 3 || id == 6 ? 3u : 1u) << id);
                else
                    tag_value(id, at+skip, n-skip, TAG_ID3 |
                              ((t->unsync || (flags & 2)) ? TAG_UNSYNC : 0));
            }
            return TAG_MORE;
        }
    }
    if (fmt == 3) return TAG_DONE;
    t->phase = stream ? ID3_TAIL : ID3_CHUNK;
    t->pos = t->next;
    return TAG_MORE;
}
#undef ID3_EQ
