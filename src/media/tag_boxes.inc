/* Included by the tag service. One bounded read per turn, no recursion.
   The reader owns conversion, masks, duplicate suppression and n/total. */
static unsigned boxes_be16(const BYTE *p)
{
    return (p[0] << 8) | p[1];
}

static unsigned boxes_mp4(unsigned size, unsigned *s)
{
    // s[0] offset, [1] depth, [2] field, [3] pending payload/size,
    // [4..9] end stack, [10..15] container stack, [16] payload end.
    enum { ROOT_BOX, MOOV, UDTA, META, ILST, ITEM };
    enum { DATA_BOX = 1, MOBILE_BOX, ALBUM_TAIL, EXT_SIZE };
    unsigned pos = s[0], depth = s[1], field = s[2], mode = s[3];
    unsigned end = depth ? s[4+depth] : size;
    unsigned parent = s[10+depth];
    if (mode && mode != EXT_SIZE) {
        unsigned stop = s[16], len = stop-pos;
        if (mode == ALBUM_TAIL) {
            const BYTE *p = tag_get(stop-2, 2);
            if (!p) return TAG_MORE;
            s[3] = 0;
            if (!p[0] && p[1]) tag_number(3, p[1]);
            return TAG_MORE;
        }
        unsigned pair = field == 3 || field == 6;
        unsigned n = mode == MOBILE_BOX ? (len < 8 ? len : 8) :
                     pair ? 14 : field == 11 ? 10 : 8;
        if (len < n || n < 6) return TAG_BAD;
        const BYTE *p = tag_get(pos, n);
        if (!p) return TAG_MORE;
        s[0] = stop;
        s[3] = 0;
        if (mode == MOBILE_BOX) {
            if (ld_32(p)) return TAG_BAD;
            if (field == 8) {
                tag_number(8, boxes_be16(p+4));
            } else {
                int bom = len >= 8 && (ld_16(p+6) == 0xfffe || ld_16(p+6) == 0xfeff);
                if (field == 2 && len >= 8 && !bom && tag_want(3)) s[3] = ALBUM_TAIL;
                if (len > 6 && tag_want(field))
                    tag_value(field, pos+6, len-6, bom ? TAG_UTF16 : TAG_UTF8);
            }
        } else if (pair) {
            unsigned index = boxes_be16(p+10), total = boxes_be16(p+12);
            if (index) tag_number(field, index);
            if (total) tag_number(field+1, total);
        } else if (field == 11) {
            unsigned genre = boxes_be16(p+8);
            if (genre) tag_number(9, genre-1);
        } else {
            unsigned type = __builtin_bswap32(ld_32(p));
            if (type != 1 && type != 2) tag_unknown(1u << field);
            else if (len > 8) tag_value(field, pos+8, len-8, type == 1 ? TAG_UTF8 : TAG_BE);
        }
        return TAG_MORE;
    }
    if (pos == end && !mode) {
        if (!depth) return TAG_DONE;
        --s[1];
        return TAG_MORE;
    }
    if (end-pos < 8) return TAG_BAD;
    const BYTE *p = tag_get(pos, 8);
    if (!p) return TAG_MORE;
    unsigned length = __builtin_bswap32(ld_32(p)), type = ld_32(p+4);
    if (mode == EXT_SIZE) {
        if (length || !type) return TAG_BAD;
        length = __builtin_bswap32(type);
        if (length < 16) return TAG_BAD;
        length -= 8;
        type = s[17];
        s[3] = 0;
    } else if (length == 1) {
        s[0] += 8;
        s[17] = type;
        s[3] = EXT_SIZE;
        return TAG_MORE;
    } else if (!length) {
        length = end-pos;
    }
    if (length < 8 || length > end-pos) return TAG_BAD;
    unsigned start = pos+8, stop = pos+length, child = 0;
    s[0] = stop; // skip unknown boxes, mdat, covr and their contents
#define BOX_IS(name) (type == ld_32((const BYTE *)(name)))
    if (!parent && BOX_IS("mdat")) {
        unsigned body = stop - start;
        if (body <= UINT32_MAX - probe_job.mdat_bytes) probe_job.mdat_bytes += body;
    } else if (!parent && BOX_IS("moov")) {
        if (!probe_job.moov_at) probe_job.moov_at = pos + 1;
        child = MOOV;
    }
    else if (parent == MOOV && BOX_IS("udta")) child = UDTA;
    else if ((parent == MOOV || parent == UDTA) && BOX_IS("meta")) {
        if (length < 12) return TAG_BAD;
        start += 4; // FullBox version and flags
        child = META;
    } else if (parent == META && BOX_IS("ilst")) child = ILST;
    else if (parent == ILST) {
        static const char keys[] =
            "\251nam\251ART\251albtrkn    aARTdisk    \251day\251gen\251wrtgnre";
        for (unsigned i = 0; i < 12; ++i) {
            if (i == 4 || i == 7 || !BOX_IS(keys+4*i)) continue;
            if (tag_want(i == 11 ? 9 : i)) {
                s[2] = i;
                child = ITEM;
            }
            break;
        }
    } else if (parent == ITEM && BOX_IS("data")) {
        s[3] = DATA_BOX;
    } else if (parent == UDTA) {
        unsigned id = BOX_IS("titl") ? 0 : BOX_IS("perf") ? 1 : BOX_IS("albm") ? 2 :
                      BOX_IS("yrrc") ? 8 : BOX_IS("gnre") ? 9 : 11;
        if (id < 11 && (tag_want(id) || (id == 2 && tag_want(3)))) {
            s[2] = id;
            s[3] = MOBILE_BOX;
        }
    }
#undef BOX_IS
    if (child) {
        if (depth >= 5) return TAG_BAD;
        s[4+depth+1] = stop;
        s[10+depth+1] = child;
        ++s[1];
    }
    if (child || s[3]) {
        s[0] = start;
        s[16] = stop;
    }
    return TAG_MORE;
}

/* ASF GUIDs in file byte order. Distinguish the two metadata objects from
   stream descriptions, padding and data even when a GUID prefix matches. */
static const BYTE boxes_guid[][16] = {
    {0x30,0x26,0xb2,0x75,0x8e,0x66,0xcf,0x11,0xa6,0xd9,0,0xaa,0,0x62,0xce,0x6c},
    {0x33,0x26,0xb2,0x75,0x8e,0x66,0xcf,0x11,0xa6,0xd9,0,0xaa,0,0x62,0xce,0x6c},
    {0x40,0xa4,0xd0,0xd2,0x07,0xe3,0xd2,0x11,0x97,0xf0,0,0xa0,0xc9,0x5e,0xa8,0x50},
    {0xea,0xcb,0xf8,0xc5,0xaf,0x5b,0x77,0x48,0x84,0x67,0xaa,0x8c,0x44,0xfa,0x4c,0xca},
    {0x94,0x1c,0x23,0x44,0x98,0x94,0xd1,0x49,0xa1,0x41,0x1d,0x13,0x4e,0x45,0x70,0x54},
    {0xb5,0x03,0xbf,0x5f,0x2e,0xa9,0xcf,0x11,0x8e,0xe3,0,0xc0,0x0c,0x20,0x53,0x65}
};

static unsigned boxes_key(const BYTE *p, unsigned n)
{
    // Fold ASCII only. Never truncate an arbitrary Unicode key to ASCII.
    static const char keys[] =
        "title\0author\0albumtitle\0tracknumber\0tracktotal\0albumartist\0"
        "partofset\0disctotal\0year\0genre\0composer\0totaltracks\0totaldiscs\0discnumber\0date\0artist";
    static const BYTE extra[] = {4,7,6,8,1};
    if (n >= 2 && !ld_16(p+n-2)) n -= 2;
    if (n >= 6 && (ld_16(p) | 32) == 'w' && (ld_16(p+2) | 32) == 'm' && ld_16(p+4) == '/') {
        p += 6;
        n -= 6;
    }
    const char *key = keys;
    for (unsigned field = 0; field < 11+sizeof extra; field++) {
        unsigned i = 0;
        while (*key && i < n && (ld_16(p+i) | 32) == (unsigned)*key) {
            key++;
            i += 2;
        }
        if (!*key && i == n) return field < 11 ? field : extra[field-11];
        while (*key++) {}
    }
    return 11;
}

static unsigned boxes_asf(unsigned size, unsigned *s)
{
    enum { HEADER, OBJECT, EXTENSION, DESCRIPTION, AUTHOR, COUNT, RECORD, NAME, LENGTH, VALUE };
    enum { STEP, POS, END, OUTER, OBJECTS, LIMIT, LEFT, SHORT_FORM, FIELD, TYPE, LEN };
    unsigned pos = s[POS], phase = s[STEP];
    unsigned end = phase == HEADER ? size : phase == OBJECT ? s[END] : s[LIMIT];
    unsigned length = s[LEN], field = s[FIELD], type = s[TYPE];
    if (phase == OBJECT && pos == end) {
        if (!s[OUTER]) return s[OBJECTS] ? TAG_BAD : TAG_DONE;
        s[END] = s[OUTER];
        s[OUTER] = 0;
        return TAG_MORE;
    }
    if (phase == RECORD && !s[LEFT]) {
        s[POS] = end;
        s[STEP] = OBJECT;
        return TAG_MORE;
    }
    if (pos > end) return TAG_BAD;
    unsigned n = 0;
    switch (phase) {
    case HEADER: n = 30; break;
    case OBJECT: n = 24; break;
    case EXTENSION: n = 22; break;
    case DESCRIPTION: n = 10; break;
    case COUNT: n = 2; break;
    case RECORD: n = s[SHORT_FORM] ? 2 : 12; break;
    case NAME: n = s[FIELD]; break;
    case LENGTH: n = 4; break;
    case VALUE:
        if (length > end-pos) return TAG_BAD;
        if (field < 11 && tag_want(field) && type)
            n = type == 3 ? 4 : type == 4 ? 8 : type == 5 ? 2 : 0;
        if (n != length) n = 0;
    }
    if (n > end-pos) return TAG_BAD;
    // Overlong names cannot match. Skip them without reading binary data.
    const BYTE *p = n && n <= 64 ? tag_get(pos, n) : NULL;
    if (n && n <= 64 && !p) return TAG_MORE;
    s[POS] = pos+n;
    s[STEP]++;
    switch (phase) {
    case HEADER:
        if (memcmp(p, boxes_guid[0], 16) || ld_32(p+20)) return TAG_BAD;
        s[END] = ld_32(p+16);
        s[OBJECTS] = ld_32(p+24);
        if (s[END] < n || s[END] > size) return TAG_BAD;
        break;
    case OBJECT: {
        if (!s[OUTER]) {
            if (!s[OBJECTS]) return TAG_BAD;
            --s[OBJECTS];
        }
        length = ld_32(p+16);
        if (ld_32(p+20) || length < n || length > end-pos) return TAG_BAD;
        s[LIMIT] = pos+length;
        unsigned i = 1;
        while (i < 6 && memcmp(p, boxes_guid[i], 16)) ++i;
        if (i == 1) s[STEP] = DESCRIPTION;
        else if (i < 5) {
            s[SHORT_FORM] = i == 2;
            s[STEP] = COUNT;
        } else if (i != 5) {
            s[STEP] = OBJECT;
            s[POS] = s[LIMIT];
        }
        break;
    }
    case EXTENSION:
        if (s[OUTER] || ld_32(p+18) != end-pos-n) return TAG_BAD;
        s[OUTER] = s[END];
        s[END] = end;
        s[STEP] = OBJECT;
        break;
    case DESCRIPTION:
        length = ld_16(p);
        s[LEN] = ld_16(p+2);
        if (length+s[LEN] > end-pos-n || ((length | s[LEN]) & 1)) return TAG_BAD;
        s[POS] += length;
        if (length && tag_want(0)) tag_value(0, pos+n, length, TAG_LE);
        break;
    case AUTHOR:
        s[POS] = end;
        s[STEP] = OBJECT;
        if (length && tag_want(1)) tag_value(1, pos, length, TAG_LE);
        break;
    case COUNT:
        s[LEFT] = ld_16(p);
        break;
    case RECORD:
        --s[LEFT];
        s[FIELD] = ld_16(p+(n == 2 ? 0 : 4));
        if (s[FIELD] & 1) return TAG_BAD;
        if (n == 12) {
            s[TYPE] = ld_16(p+6);
            s[LEN] = ld_32(p+8);
        }
        break;
    case NAME:
        s[FIELD] = p ? boxes_key(p, n) : 11;
        if (!s[SHORT_FORM]) s[STEP] = VALUE;
        break;
    case LENGTH:
        s[TYPE] = ld_16(p);
        s[LEN] = ld_16(p+2);
        break;
    case VALUE:
        s[POS] = pos+length;
        s[STEP] = RECORD;
        if (field >= 11 || !tag_want(field) || !length) break;
        if (!type && !(length & 1)) tag_value(field, pos, length, TAG_LE);
        else if (n && (n != 8 || !ld_32(p+4)))
            tag_number(field, n == 2 ? ld_16(p) : ld_32(p));
        else tag_unknown(1u << field);
    }
    return TAG_MORE;
}

static unsigned tag_boxes(unsigned fmt, unsigned size, unsigned *s)
{
    return fmt == 8 ? boxes_mp4(size, s) : boxes_asf(size, s);
}
