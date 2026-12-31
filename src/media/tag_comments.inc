/* Included in the foreground tag reader. Retain offsets, never sector
   pointers. The only copied value is a prefix split between Ogg pages. */
enum {
    COMMENTS_BEGIN, COMMENTS_FLAC, COMMENTS_FOOTER, COMMENTS_SIGNATURE,
    COMMENTS_VENDOR, COMMENTS_COUNT, COMMENTS_ITEM, COMMENTS_KEY, COMMENTS_FRAME
};

typedef struct __attribute__((may_alias)) {
    unsigned pos, end, count, remain;
    unsigned serial, sequence, body;
    unsigned short items;
    BYTE phase, pages, laces, continued, binary, id, keylen, used;
    BYTE key[16], word[8], text[128];
} Comments;
_Static_assert(sizeof(Comments) <= 64 * sizeof(unsigned), "comment reader state");

static unsigned comments_key(Comments *c)
{
    // One-byte id + 1 followed by an uppercase NUL-terminated key.
    static const char keys[] =
        "\1TITLE\0\2ARTIST\0\3ALBUM\0\4TRACKNUMBER\0\4TRACK\0"
        "\5TRACKTOTAL\0\5TOTALTRACKS\0\6ALBUMARTIST\0\6ALBUM ARTIST\0"
        "\7DISCNUMBER\0\7DISC\0\10DISCTOTAL\0\10TOTALDISCS\0"
        "\11DATE\0\11YEAR\0\12GENRE\0\13COMPOSER\0";
    if (!c->binary && c->keylen < sizeof c->key) {
        const char *p = keys;
        while (*p) {
            unsigned id = *p++ - 1;
            const char *key = p;
            while (*p) ++p;
            if (p-key == c->keylen && !memcmp(key, c->key, c->keylen))
                return tag_want(id) ? id : 255;
            ++p;
        }
    }
    return 255;
}

/* Comment header packet only. A 255 lace continues the packet. Stop at
   the first shorter lace even when setup or audio follows on this page. */
static unsigned comments_page(Comments *c, unsigned size)
{
    if (!c->laces) {
        if (c->pos > size || size-c->pos < 27 || c->pages >= 64) return TAG_BAD;
        const BYTE *p = tag_get(c->pos, 27);
        if (!p) return TAG_MORE;
        if (memcmp(p, "OggS", 4) || p[4] || p[5] != !!c->pages || !p[26] ||
            ld_32(p+14) != c->serial || ld_32(p+18) != c->sequence+1 ||
            p[26] > size-c->pos-27) return TAG_BAD;
        ++c->sequence;
        ++c->pages;
        c->laces = p[26];
        c->pos += 27;
        c->end = c->body = c->pos + c->laces;
        return TAG_MORE;
    }
    unsigned n = c->laces > 128 ? 128 : c->laces;
    const BYTE *p = tag_get(c->pos, n);
    if (!p) return TAG_MORE;
    for (unsigned i = 0; i < n; ++i) {
        if (p[i] > size-c->end) return TAG_BAD;
        c->end += p[i];
        if (p[i] != 255) {
            c->continued = c->laces = 0;
            c->pos = c->body;
            return TAG_MORE;
        }
    }
    c->laces -= n;
    c->pos = c->laces ? c->pos+n : c->body;
    return TAG_MORE;
}

static unsigned tag_comments(unsigned fmt, unsigned size, unsigned *s)
{
    Comments *c = (Comments *)s;
    const int ape = fmt == 5, ogg = fmt == 9;
    const BYTE *p;
    if (c->phase == COMMENTS_BEGIN) {
        if (ape) {
            if (size < 32) return TAG_BAD;
            unsigned end = size;
            if (size >= 128) {
                p = tag_get(size-128, 3);
                if (!p) return TAG_MORE;
                if (!memcmp(p, "TAG", 3)) end -= 128;
            }
            if (end < 32) return TAG_DONE;
            c->pos = end-32;
            c->phase = COMMENTS_FOOTER;
        } else if (ogg) {
            if (size < 58) return TAG_BAD;
            p = tag_get(0, 58);
            if (!p) return TAG_MORE;
            if (memcmp(p, "OggS\0\2", 6) || p[26] != 1 || p[27] != 30 ||
                memcmp(p+28, "\1vorbis", 7) || ld_32(p+35) || p[57] != 1)
                return TAG_BAD;
            c->serial = ld_32(p+14);
            c->sequence = ld_32(p+18);
            c->pos = c->end = 58;
            c->continued = 1;
            c->phase = COMMENTS_SIGNATURE;
        } else {
            if (fmt != 1 || size < 42) return TAG_BAD;
            p = tag_get(0, 8);
            if (!p) return TAG_MORE;
            if (memcmp(p, "fLaC", 4) || (p[4] & 127) || p[5] || p[6] || p[7] != 34)
                return TAG_BAD;
            if (p[4] & 128) return TAG_DONE;
            c->pos = 42;
            c->phase = COMMENTS_FLAC;
        }
        return TAG_MORE;
    }
    if (c->phase == COMMENTS_FLAC) {
        if (size-c->pos < 4 || c->pages >= 128) return TAG_BAD;
        p = tag_get(c->pos, 4);
        if (!p) return TAG_MORE;
        ++c->pages;
        c->pos += 4;
        unsigned n = (p[1]<<16) | (p[2]<<8) | p[3];
        if (n > size-c->pos || (p[0] & 127) == 127) return TAG_BAD;
        if ((p[0] & 127) == 4) {
            c->end = c->pos+n;
            c->phase = COMMENTS_VENDOR;
        } else {
            if (p[0] & 128) return TAG_DONE;
            c->pos += n;
        }
        return TAG_MORE;
    }
    if (c->phase == COMMENTS_FOOTER) {
        p = tag_get(c->pos, 32);
        if (!p) return TAG_MORE;
        if (memcmp(p, "APETAGEX", 8)) return TAG_DONE;
        unsigned bytes = ld_32(p+12);
        if (ld_32(p+8) != 2000 || bytes < 32 || bytes-32 > c->pos ||
            (ld_32(p+20) & 0x7fffffff)) return TAG_BAD;
        c->end = c->pos;
        c->pos -= bytes-32;
        c->count = ld_32(p+16);
        c->phase = COMMENTS_ITEM;
        return TAG_MORE;
    }

    if (c->laces || (c->pos == c->end && c->continued)) return comments_page(c, size);
    if (c->phase == COMMENTS_FRAME) return c->pos == c->end ? TAG_DONE : TAG_BAD;
    unsigned available = c->end-c->pos;
    // Vendor and unrequested/binary values advance by validated offsets.
    if (c->phase != COMMENTS_KEY && c->remain) {
        unsigned n = c->remain < available ? c->remain : available;
        if (!n || (n < c->remain && !c->continued)) return TAG_BAD;
        if (c->id != 255 && c->used < sizeof c->text) {
            if (!c->used && n == c->remain) {
                tag_value(c->id, c->pos, n, TAG_UTF8);
            } else {
                unsigned k = sizeof c->text - c->used;
                if (k > n) k = n;
                p = tag_get(c->pos, k);
                if (!p) return TAG_MORE;
                memcpy(c->text+c->used, p, k);
                c->used += k;
                if (n == c->remain || c->used == sizeof c->text) {
                    tag_text(c->id, c->text, c->used, k < c->remain);
                    c->id = 255;
                    c->used = 0;
                }
            }
        }
        c->pos += n;
        c->remain -= n;
        return TAG_MORE;
    }

    if (c->phase == COMMENTS_ITEM && !c->count) {
        if (!ogg) return available ? TAG_BAD : TAG_DONE;
        if (available != 1) return TAG_BAD;
        p = tag_get(c->pos, 1);
        if (!p) return TAG_MORE;
        if (!(*p & 1)) return TAG_BAD;
        // A packet exactly divisible by 255 may terminate with a zero
        // lace in a following continuation page.
        if (!c->continued) return TAG_DONE;
        ++c->pos;
        c->phase = COMMENTS_FRAME;
        return TAG_MORE;
    }
    if (!available) return TAG_BAD;
    if (c->phase == COMMENTS_KEY) {
        unsigned n = available < 16 ? available : 16;
        if (!ape && n > c->remain) n = c->remain;
        if (!n) return TAG_BAD;
        p = tag_get(c->pos, n);
        if (!p) return TAG_MORE;
        for (unsigned i = 0; i < n; ++i) {
            unsigned ch = p[i];
            ++c->pos;
            if (!ape) --c->remain;
            if (ch == (ape ? 0 : '=')) {
                if (!c->keylen || (ape && c->keylen < 2)) return TAG_BAD;
                c->id = comments_key(c);
                c->phase = COMMENTS_ITEM;
                return TAG_MORE;
            }
            if (ch < 32 || ch > (ape ? 126u : 125u) || c->keylen == 255) return TAG_BAD;
            if (c->keylen < sizeof c->key)
                c->key[c->keylen] = ch >= 'a' && ch <= 'z' ? ch-32 : ch;
            ++c->keylen;
        }
        return TAG_MORE;
    }

    // Length words may straddle an Ogg page header. Sector splits are
    // handled separately by tag_get, including for the eight-byte APE prefix.
    unsigned need = ape ? 8 : c->phase == COMMENTS_SIGNATURE ? 7 : 4;
    unsigned n = need-c->used;
    if (n > available) n = available;
    p = tag_get(c->pos, n);
    if (!p) return TAG_MORE;
    memcpy(c->word+c->used, p, n);
    c->pos += n;
    c->used += n;
    if (c->used != need) return TAG_MORE;
    c->used = 0;
    unsigned length = ld_32(c->word);
    if (c->phase == COMMENTS_SIGNATURE) {
        if (memcmp(c->word, "\3vorbis", 7)) return TAG_BAD;
        c->phase = COMMENTS_VENDOR;
    } else if (c->phase == COMMENTS_VENDOR) {
        c->remain = length;
        c->id = 255;
        c->phase = COMMENTS_COUNT;
    } else if (c->phase == COMMENTS_COUNT) {
        c->count = length;
        c->phase = COMMENTS_ITEM;
    } else {
        if (++c->items > 512 || length > size-c->pos) return TAG_BAD;
        --c->count;
        c->binary = ape && (ld_32(c->word+4) & ~1u);
        c->keylen = 0;
        c->remain = length;
        c->phase = COMMENTS_KEY;
    }
    return TAG_MORE;
}
