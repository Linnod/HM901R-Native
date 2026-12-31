// One bounded catalog tag job at a time.
enum { TAG_MORE, TAG_DONE, TAG_BAD };
enum { TAG_UTF8, TAG_LATIN, TAG_UTF16, TAG_LE, TAG_BE, TAG_ID3, TAG_RAW, TAG_UNSYNC = 128 };
enum { TAG_PROBE, TAG_PARSE, TAG_OUTPUT };
static struct {
    unsigned state[64], size, base, steps, phase, fmt, needed;
    WORD mask, present, unknown, cut, used;
    WORD text_bytes;
    BYTE read_buf[128], raw[264], utf[255], result[560];
    unsigned value_pos, value_size, value_have, value_id, encoding;
} tags;

static const BYTE *tag_get(unsigned offset, unsigned n)
{
    if (!n || n > sizeof tags.read_buf || offset > tags.size-tags.base ||
        n > tags.size-tags.base-offset) {
        tags.needed = UINT32_MAX;
        return NULL;
    }
    unsigned at = offset + tags.base, copied = 0;
    while (copied < n) {
        unsigned i = 0;
        while (i < tag_cache.used && tag_cache.sector[i] != at/512) ++i;
        if (i == tag_cache.used) {
            tags.needed = 1 + at/512;
            return NULL;
        }
        unsigned bytes = 512 - at%512;
        if (bytes > n-copied) bytes = n-copied;
        memcpy(tags.read_buf+copied, tag_cache.data[i]+at%512, bytes);
        at += bytes;
        copied += bytes;
    }
    return tags.read_buf;
}

static int tag_want(unsigned id)
{
    unsigned bit = 1u << id;
    if (id == 3 || id == 6) bit |= bit << 1;
    return (tags.mask & ~tags.present & bit) != 0;
}

static void tag_unknown(unsigned mask)
{
    tags.unknown |= mask & tags.mask & ~tags.present;
}

static void tag_put(unsigned id, const BYTE *p, unsigned n, int cut)
{
    unsigned bit = 1u << id;
    if (!n || !(tags.mask & ~tags.present & bit)) return;
    if (tags.used + n + 2 > sizeof tags.result || (id < 11 && tags.text_bytes+n > 512)) {
        tag_unknown(bit);
        return;
    }
    if (id < 11) tags.text_bytes += n;
    tags.result[tags.used++] = id;
    tags.result[tags.used++] = n;
    memcpy(tags.result+tags.used, p, n);
    tags.used += n;
    tags.present |= bit;
    tags.unknown &= ~bit;
    if (cut) tags.cut |= bit;
}

static void tag_number(unsigned id, unsigned value)
{
    BYTE digits[10];
    unsigned i = sizeof digits;
    do {
        digits[--i] = '0' + value % 10;
        value /= 10;
    } while (value);
    tag_put(id, digits+i, sizeof digits-i, 0);
}

static void tag_decode(unsigned id, const BYTE *p, unsigned n, unsigned enc, int cut)
{
    unsigned len = 0;
    BYTE *out = tags.utf;
    unsigned bad = (id == 3 || id == 6 ? 3u : 1u) << id;
    // Native RIFF INFO, ID3v1 and AIFF fields can contain plain UTF-8.
    // Reject malformed byte sequences instead of guessing a code page.
    if (enc == TAG_RAW) enc = TAG_UTF8;
    if (enc == TAG_ID3) {
        if (!n || *p > 3) goto invalid;
        static const BYTE types[] = {TAG_LATIN, TAG_UTF16, TAG_BE, TAG_UTF8};
        enc = types[*p++];
        --n;
    }
    if (enc == TAG_UTF16) {
        if (n < 2) goto invalid;
        unsigned bom = ld_16(p);
        if (bom != 0xfeff && bom != 0xfffe) goto invalid;
        enc = bom == 0xfeff ? TAG_LE : TAG_BE;
        p += 2;
        n -= 2;
    }
    while (n) {
        unsigned c = *p++;
        --n;
        if (enc == TAG_LE || enc == TAG_BE) {
            if (!n) { if (!cut) goto invalid; break; }
            c = enc == TAG_LE ? c | *p << 8 : c << 8 | *p;
            ++p; --n;
            if (c >= 0xd800 && c <= 0xdfff) {
                if (c >= 0xdc00) goto invalid;
                if (n < 2) { if (!cut) goto invalid; break; }
                unsigned low = enc == TAG_LE ? ld_16(p) : p[0] << 8 | p[1];
                if (low < 0xdc00 || low > 0xdfff) goto invalid;
                c = 0x10000 + ((c-0xd800) << 10) + low-0xdc00;
                p += 2; n -= 2;
            }
        } else if (c >= 128 && enc != TAG_LATIN) {
            if (enc != TAG_UTF8 || c < 0xc2 || c > 0xf4) goto invalid;
            unsigned extra = c < 224 ? 1 : c < 240 ? 2 : 3;
            unsigned min = extra == 1 ? 128 : extra == 2 ? 2048 : 65536;
            if (n < extra) { if (!cut) goto invalid; break; }
            c &= 63u >> extra;
            n -= extra;
            while (extra--) {
                if ((*p & 192) != 128) goto invalid;
                c = c*64 + (*p++ & 63);
            }
            if (c < min || c > 0x10ffff || (c >= 0xd800 && c <= 0xdfff)) goto invalid;
        }
        if (!c) { cut = 0; n = 0; break; }
        if (!len && (c == 0xfeff || c == ' ')) continue;
        unsigned count = c < 128 ? 1 : c < 2048 ? 2 : c < 65536 ? 3 : 4;
        if (len + count > sizeof tags.utf) { cut = 1; break; }
        unsigned pos = len;
        len += count;
        for (unsigned j = len-1; j > pos; --j) {
            out[j] = 128 | (c & 63);
            c >>= 6;
        }
        out[pos] = c | (count == 1 ? 0 : count == 2 ? 192 : count == 3 ? 224 : 240);
    }
    while (len && out[len-1] == ' ') --len;
    if (id == 3 || id == 6) {
        unsigned i = 0;
        while (i < len && out[i] >= '0' && out[i] <= '9') ++i;
        if (i && i < len && out[i] == '/') {
            tag_put(id+1, out+i+1, len-i-1, cut);
            len = i;
            cut = 0;
        }
    }
    tag_put(id, out, len, cut);
    return;
invalid:
    tag_unknown(bad);
}

static void tag_text(unsigned id, const BYTE *data, unsigned len, int truncated)
{
    tag_decode(id, data, len, TAG_UTF8, truncated);
}

static void tag_value(unsigned id, unsigned offset, unsigned len, unsigned encoding)
{
    if (!tag_want(id) || !len) return;
    if (offset > tags.size-tags.base || len > tags.size-tags.base-offset) {
        tags.needed = UINT32_MAX;
        return;
    }
    tags.value_id = id;
    tags.value_pos = offset;
    tags.value_size = len;
    tags.value_have = 0;
    tags.encoding = encoding;
}

static unsigned tag_collect(void)
{
    unsigned n = tags.value_size;
    if (n > sizeof tags.raw) n = sizeof tags.raw;
    unsigned k = n-tags.value_have;
    if (k > 128) k = 128;
    const BYTE *p = tag_get(tags.value_pos + tags.value_have, k);
    if (!p) return TAG_MORE;
    memcpy(tags.raw+tags.value_have, p, k);
    tags.value_have += k;
    if (tags.value_have == n) {
        int cut = n < tags.value_size;
        if (tags.encoding & TAG_UNSYNC) {
            unsigned j = 0;
            for (unsigned i = 0; i < n; ++i) {
                tags.raw[j++] = tags.raw[i];
                if (tags.raw[i] == 255 && i+1 < n && !tags.raw[i+1]) ++i;
            }
            n = j;
        }
        tag_decode(tags.value_id, tags.raw, n, tags.encoding & 127, cut);
        tags.value_size = 0;
    }
    return TAG_MORE;
}

#include "tag_comments.inc"
#include "tag_boxes.inc"
#include "tag_id3.inc"

static unsigned tag_step(void)
{
    if (++tags.steps > 768) return TAG_BAD;
    if (tags.value_size) return tag_collect();
    if (!(tags.mask & 0x7ff)) return TAG_DONE;
    if (tags.fmt != 9 && !(tags.mask & ~tags.present & 0x7ff)) return TAG_DONE;
    unsigned fmt = tags.fmt, size = tags.size-tags.base;
    if (fmt == 1 || fmt == 5 || fmt == 9) return tag_comments(fmt, size, tags.state);
    if (fmt == 8 || fmt == 10) return tag_boxes(fmt, size, tags.state);
    if (fmt) return tag_id3(fmt, size, tags.state);
    return TAG_BAD;
}

static void tag_begin(void)
{
    Technical r = probe_job.record;
    if (tags.mask & 0x800) {
        BYTE raw[24];
        technical_send(raw, &r, 63);
        if (ld_16(raw)) tag_put(11, raw, sizeof raw, 0);
        else tag_unknown(0x800);
    }
    tags.fmt = r.container;
    const BYTE *p = tag_cache.data[0];
    if (tags.size >= 10 && !memcmp(p, "ID3", 3)) {
        if (tags.fmt == 1) {
            unsigned off = 0;
            for (unsigned i = 6; i < 10; ++i) off = 128*off + p[i];
            off += p[3] == 4 && (p[5] & 16) ? 20 : 10;
            if (off < tags.size) tags.base = off;
        } else if (!tags.fmt) tags.fmt = 6;
    }
    if (!tags.fmt && tags.size >= 12) {
        if (!memcmp(p, "MAC ", 4)) tags.fmt = 5;
        if (!memcmp(p, "FORM", 4) && !memcmp(p+8, "AIFC", 4)) tags.fmt = 11;
    }
    tags.phase = TAG_PARSE;
}

// One FAT lookup or file-sector miss per foreground turn.
static unsigned tag_turn(void)
{
    int io = 0;
    if (tags.phase == TAG_PROBE) {
        unsigned rc = probe_turn(scan.cluster, tags.size);
        if (rc) return rc;
        tag_begin();
        io = 1;
    }
    if (tags.phase == TAG_PARSE) {
        for (unsigned i=0; i<64; ++i) {
            unsigned result = TAG_MORE;
            if (!tags.needed) result = tag_step();
            if (tags.needed) {
                unsigned sector = tags.needed-1;
                if (sector > (tags.size-1)/512) result = TAG_BAD;
                else {
                    if (io) return FS_MORE;
                    unsigned rc = probe_sector(sector);
                    if (rc == FS_LIMIT) result = TAG_BAD;
                    else if (rc) return rc;
                    else {
                        tag_remember(sector);
                        tags.needed = 0;
                        io = 1;
                        continue;
                    }
                }
            }
            if (result != TAG_MORE) {
                if (result == TAG_BAD) tag_unknown(tags.mask);
                tags.phase = TAG_OUTPUT;
                return FS_OK;
            }
        }
        return FS_MORE;
    }
    return FS_OK;
}
