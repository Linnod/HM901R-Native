// Incremental technical metadata. Never retain volume.win across foreground turns.
typedef struct {
    uint16_t present;
    BYTE container, codec, signal, channels, bits, flags;
    uint32_t rate, ms_low, ms_high, bps;
} Technical;
_Static_assert(sizeof(Technical) == 24, "technical record");

static void technical_send(BYTE *dst, Technical *r, unsigned mask)
{
    if (!(mask & 1)) r->container = r->codec = r->signal = 0;
    if (!(mask & 2)) r->rate = 0;
    if (!(mask & 4)) r->channels = 0;
    if (!(mask & 8)) r->bits = 0;
    if (!(mask & 16)) r->ms_low = r->ms_high = 0;
    if (!(mask & 32)) r->bps = 0;
    r->present = !!(r->container | r->codec | r->signal) | (!!r->rate << 1) | (!!r->channels << 2) |
                 (!!r->bits << 3) | (!!(r->ms_low | r->ms_high) << 4) |
                 (!!r->bps << 5);
    memcpy(dst, r, sizeof *r);
}

static uint32_t audio_be(const BYTE *p)
{
    return __builtin_bswap32(ld_32(p));
}

/* No EABI division helper. Divisors below 2^31 keep the doubled
   remainder in a word. */
static uint64_t audio_div(uint64_t value, uint32_t divisor)
{
    uint32_t rest = 0;
    for (unsigned i = 0; i < 64; ++i) {
        rest = (rest << 1) | (value >> 63);
        value <<= 1;
        if (rest >= divisor) {
            rest -= divisor;
            ++value;
        }
    }
    return value;
}

static void audio_time(Technical *r, uint64_t samples, uint32_t divisor)
{
    if (!samples || samples > UINT64_MAX / 1000 || !r->rate || r->rate > 32000000)
        return;
    uint64_t ms = audio_div(samples * 1000, divisor);
    r->ms_low = ms;
    r->ms_high = ms >> 32;
}

#define AUDIO_ID(p, id) (ld_32(p) == ld_32((const BYTE *)(id)))

/* Layer III. Size starts after ID3v2. A frame's rate alone cannot
   establish CBR, so mark both fallback values as estimates. */
static void mp3_info(Technical *r, const BYTE *p, unsigned n, unsigned size,
                     unsigned mpeg1, unsigned layer, unsigned index)
{
    if (layer != 1) {
        static const uint16_t l1[2][15] = {
            {0,32,48,56,64,80,96,112,128,144,160,176,192,224,256},
            {0,32,64,96,128,160,192,224,256,288,320,352,384,416,448}
        };
        static const uint16_t l2[2][15] = {
            {0,8,16,24,32,40,48,56,64,80,96,112,128,144,160},
            {0,32,48,56,64,80,96,112,128,160,192,224,256,320,384}
        };
        unsigned kbps = (layer == 3 ? l1 : l2)[mpeg1][index];
        unsigned samples = layer == 3 ? 384 : 1152;
        if (!kbps || (uint64_t)size * r->rate <= kbps * 125 * samples) return;
        r->flags = 3;
        r->bps = kbps * 1000;
        audio_time(r, size, kbps * 125);
        return;
    }
    static const uint16_t rates[2][15] = {
        {0,8,16,24,32,40,48,56,64,80,96,112,128,144,160},
        {0,32,40,48,56,64,80,96,112,128,160,192,224,256,320}
    };
    unsigned side = mpeg1 ? (r->channels == 1 ? 17 : 32) : (r->channels == 1 ? 9 : 17);
    unsigned frames, bytes = 0, samples = mpeg1 ? 1152 : 576;
    if (size < 24 || n < side + 4) return;
    const BYTE *x = p + 4 + side;
    if (n >= side + 16 && (AUDIO_ID(x, "Xing") || AUDIO_ID(x, "Info"))) {
        unsigned flags = audio_be(x+4);
        if (!(flags & 1)) return;
        frames = audio_be(x+8);
        if ((flags & 2) && n >= side + 20) bytes = audio_be(x+12);
    } else if (n >= 54 && AUDIO_ID(p+36, "VBRI")) {
        bytes = audio_be(p+46);
        frames = audio_be(p+50);
    } else {
        unsigned kbps = rates[mpeg1][index];
        /* Require room for the first complete frame, including padding. */
        unsigned padding = (p[2] >> 1) & 1;
        if (!kbps || ((uint64_t)size + 1 - padding) * r->rate <= kbps * 125 * samples) return;
        r->flags = 3;
        r->bps = kbps * 1000;
        audio_time(r, size, kbps * 125);
        return;
    }
    if (!frames || bytes > size || frames > size / 24) return;
    if (!bytes) {
        bytes = size;
        r->flags = 2;
    }
    if (frames > bytes / 24) return;
    audio_time(r, (uint64_t)frames * samples, r->rate);
    uint64_t avg = audio_div(audio_div((uint64_t)bytes * r->rate, frames), samples / 8);
    if (avg <= 640000) r->bps = avg;
}

/* Read at most the directory-validated length, capped at one sector.
   Use only complete chunks. Skip unrecognised subchunks with padding. */
static void audio_header(Technical *r, const BYTE *p, unsigned n, uint64_t size)
{
    uint64_t samples = 0;
    unsigned divisor = 0;
    if (n < 12) return;
    if (AUDIO_ID(p, "fLaC") && n >= 42 && (audio_be(p+4) & 0x7fffffff) == 34) {
        unsigned w = audio_be(p+18);
        r->container = r->codec = 1;
        r->rate = w >> 12;
        r->channels = 1 + ((w >> 9) & 7);
        r->bits = 1 + ((w >> 4) & 31);
        samples = ((uint64_t)(w & 15) << 32) | audio_be(p+22);
    } else if (AUDIO_ID(p, "MAC ") && n >= 76 && ld_16(p+4) >= 3980) {
        unsigned d = ld_32(p+8);
        if (d < 52 || d > n-24 || ld_32(p+12) < 24) goto limit;
        p += d;
        unsigned frames = ld_32(p+12);
        if (!frames || !ld_32(p+4) || ld_32(p+8) > ld_32(p+4) ||
            !p[18] || ld_16(p+18) > 255 || !p[16] || ld_16(p+16) > 64) return;
        r->container = r->codec = 5;
        r->rate = ld_32(p+20);
        r->channels = p[18];
        r->bits = p[16];
        samples = (uint64_t)(frames-1) * ld_32(p+4) + ld_32(p+8);
    } else if (AUDIO_ID(p, "DSD ") && n >= 80 && ld_64(p+4) == 28 &&
               AUDIO_ID(p+28, "fmt ") && ld_64(p+32) == 52 &&
               ld_32(p+40) == 1 && !ld_32(p+44) && p[52] && ld_32(p+52) <= 255 &&
               (ld_32(p+60) == 1 || ld_32(p+60) == 8)) {
        r->container = r->codec = 3;
        r->rate = ld_32(p+56);
        r->channels = p[52];
        samples = ld_64(p+64);
    } else if (AUDIO_ID(p, "FRM8") && n >= 16 && AUDIO_ID(p+12, "DSD ")) {
        r->container = 4;
        unsigned end = 0;
        for (unsigned pos = 16; pos+12 <= n; ) {
            const BYTE *q = p + pos;
            unsigned bytes = audio_be(q+8);
            pos += 12;
            if (AUDIO_ID(q, "DSD ") && r->channels && r->codec == 3) {
                uint64_t data = ((uint64_t)audio_be(q+4) << 32) | bytes;
                if (data <= size-pos && data <= UINT64_MAX / 8 &&
                    r->rate && r->rate <= 16000000 && r->channels <= 128) {
                    samples = data * 8;
                    divisor = r->rate * r->channels;
                }
                break;
            }
            if (audio_be(q+4) || bytes > n-pos) goto limit;
            if (!end && AUDIO_ID(q, "PROP") && bytes >= 4 && AUDIO_ID(q+12, "SND ")) {
                end = pos+bytes;
                pos += 4;
                continue;
            }
            if (pos+bytes <= end) {
                if (AUDIO_ID(q, "FS  ") && bytes == 4) r->rate = audio_be(q+12);
                if (AUDIO_ID(q, "CHNL") && bytes >= 2 && !q[12] &&
                    bytes == 2 + 4u*q[13]) r->channels = q[13];
                if (AUDIO_ID(q, "CMPR") && bytes >= 5) {
                    if (AUDIO_ID(q+12, "DSD ")) r->codec = 3;
                    if (AUDIO_ID(q+12, "DST ")) r->codec = 4;
                }
            }
            pos += bytes + (bytes & 1);
        }
    } else if (AUDIO_ID(p, "OggS") && n >= 58 && !p[4] && p[26]) {
        unsigned offset = 27 + p[26];
        r->container = 9;
        if (offset+30 > n) goto limit;
        if (p[27] >= 30 && !memcmp(p+offset, "\001vorbis", 7)) {
            r->codec = 11;
            r->channels = p[offset+11];
            r->rate = ld_32(p+offset+12);
            unsigned nominal = ld_32(p+offset+20);
            if (nominal && nominal <= 1000000) r->bps = nominal;
        }
    } else if (AUDIO_ID(p, "FORM") && AUDIO_ID(p+8, "AIFF")) {
        r->container = 11;
        if (n < 38 || !AUDIO_ID(p+12, "COMM") || audio_be(p+16) < 18) goto limit;
        if (p[20] || p[26] || p[28] != 0x40 || p[29] >= 31) return;
        r->codec = 2;
        r->channels = p[21];
        samples = audio_be(p+22);
        r->bits = p[27];
        r->rate = audio_be(p+30) >> (30-p[29]);
        if (r->rate && r->channels && r->bits <= 64) {
            unsigned align = (r->bits + 7) / 8 * r->channels;
            if (align && r->rate <= UINT32_MAX / 8 / align)
                r->bps = r->rate * align * 8;
        }
    } else if (AUDIO_ID(p+4, "ftyp") && audio_be(p) >= 16) {
        r->container = 8;
        goto limit;
    } else if (ld_32(p) == 0x75b22630 && ld_32(p+4) == 0x11cf668e &&
               n >= 30 && ld_32(p+8) == 0xaa00d9a6 && ld_32(p+12) == 0x6cce6200) {
        r->container = 10;
        goto limit;
    } else {
        unsigned h = audio_be(p), version = (h >> 19) & 3, layer = (h >> 17) & 3;
        if ((h & 0xfff60000) == 0xfff00000 && n >= 7) {
            static const unsigned freq[] = {96000,88200,64000,48000,44100,32000,
                                             24000,22050,16000,12000,11025,8000,7350};
            unsigned i = (h >> 10) & 15, channels = (h >> 6) & 7;
            if (i >= 13 || ((audio_be(p+2) >> 5) & 8191) < 7) return;
            r->container = 7;
            r->codec = 9;
            r->channels = channels == 7 ? 8 : channels;
            r->rate = freq[i];
            r->signal = 1;
            return;
        }
        unsigned index = (h >> 10) & 3;
        if ((h >> 21) != 2047 || version == 1 || !layer || index == 3 ||
            ((h >> 12) & 15) == 15 || (h & 3) == 2) return;
        static const uint16_t rates[] = {44100,48000,32000};
        r->container = 6;
        r->codec = 9-layer;
        r->rate = rates[index] >> (version == 3 ? 0 : version == 2 ? 1 : 2);
        r->channels = ((h >> 6) & 3) == 3 ? 1 : 2;
        mp3_info(r, p, n, size, version == 3, layer, (h >> 12) & 15);
    }
    if (!samples && size > n && r->container == 4)
        r->flags = 4;
finish:
    if (r->rate > 32000000) r->rate = 0;
    if (r->codec) r->signal = 1;
    if (r->container == 3 || r->container == 4) {
        r->signal = 2;
        r->bits = 1;
        if (r->codec == 3 && r->rate <= 16000000)
            r->bps = r->rate * r->channels;
    }
    audio_time(r, samples, divisor ? divisor : r->rate);
    return;
limit:
    r->flags = 4;
    goto finish;
}
/* Replace the completed directory cursor with one short-lived TRACK job.
   scan.found == 1 initializes it, 2 resumes it. A new search resets found.
   No FIL, CLMT or retained pointer into the shared FAT window. */
enum { AUDIO_SECTORS = 4, AUDIO_PREFIX = 54 };
static struct {
    Technical record;
    unsigned first, offset, end;
    BYTE direct, reads, carry;
    unsigned index, cluster, anchor;
    unsigned moov_at, mdat_bytes;
} probe_job __attribute__((section(".work"))); // Cleared on every fresh probe_turn.

/* A tag jump or WAV chunk can place a header across sectors. Save only
   the tail in the now unused name buffer, then complete it next turn. */
static unsigned probe_data(const BYTE *p, unsigned n)
{
    Technical *r = &probe_job.record;
    unsigned at = probe_job.offset - probe_job.carry;
    BYTE *scratch = (BYTE *)item.fname;
    if (probe_job.carry) {
        unsigned extra = sizeof item.fname - probe_job.carry;
        if (extra > n) extra = n;
        memcpy(scratch + probe_job.carry, p, extra);
        n = probe_job.carry + extra;
        p = scratch;
        probe_job.carry = 0;
    }
    for (;;) {
        unsigned left = probe_job.end - at;
        if (left < n) n = left;
        if (!at && n >= 10 && (ld_32(p) & 0xffffff) == 0x334449) {
            if (p[3] < 2 || p[3] > 4) return FS_OK;
            unsigned skip = 0;
            for (unsigned i = 6; i < 10; ++i) {
                if (p[i] & 128) return FS_OK;
                skip = skip * 128 + p[i];
            }
            skip += (p[3] == 4 && (p[5] & 16)) ? 20 : 10;
            if (skip >= left) return FS_OK;
            at += skip;
            if (skip >= n) break;
            p += skip;
            n -= skip;
            continue;
        }
        if (left < 8) return FS_OK;
        if (n < AUDIO_PREFIX && left > n) {
            if (!n) break;
            memcpy(scratch, p, n);
            probe_job.carry = n;
            at += n;
            break;
        }
        if (!r->container) {
            if (n < 12 || !AUDIO_ID(p, "RIFF") || !AUDIO_ID(p+8, "WAVE")) {
                audio_header(r, p, n, left);
                return FS_OK;
            }
            unsigned bytes = ld_32(p+4);
            if (bytes < 4 || bytes > left-8) return FS_OK;
            probe_job.end = at + 8 + bytes;
            r->container = 2;
            at += 12;
            p += 12;
            n -= 12;
            continue;
        }
        unsigned bytes = ld_32(p+4);
        if (bytes > left-8) return FS_OK;
        if (AUDIO_ID(p, "data")) {
            if (r->bps) audio_time(r, bytes, r->bps / 8);
            return FS_OK;
        }
        if (AUDIO_ID(p, "fmt ") && bytes >= 16) {
            unsigned type = ld_16(p+8), align = ld_16(p+20);
            unsigned rate = ld_32(p+12);
            if (type==0xfffe && bytes>=40 && n>=48 && ld_16(p+24)>=22 &&
                ld_16(p+26)<=ld_16(p+22) &&
                !memcmp(p+32,"\x01\0\0\0\0\0\x10\0\x80\0\0\xaa\0\x38\x9b\x71",16))
                type=1;
            if ((type != 1 && type != 3) || !p[10] || ld_16(p+10) > 255 ||
                !p[22] || ld_16(p+22) > 64 || align != (p[22]+7)/8*p[10] ||
                !rate || rate > UINT32_MAX / 8 / align) return FS_OK;
            r->codec = type == 1 ? 2 : 13;
            r->signal = 1;
            r->channels = p[10];
            r->rate = rate;
            r->bits = p[22];
            r->bps = rate * align * 8;
        }
        if (bytes == left-8) return FS_OK;
        unsigned advance = 8 + bytes + (bytes & 1);
        if (advance >= left) return FS_OK;
        at += advance;
        if (advance >= n) break;
        n -= advance;
        p += advance;
    }
    probe_job.offset = at;
    return FS_MORE;
}

// A combined lookup retains at most four sectors, including every
// technical probe. Never hold volume.win across foreground turns.
static struct {
    unsigned used, sector[AUDIO_SECTORS], next;
    BYTE data[AUDIO_SECTORS][512];
} tag_cache;

static void tag_remember(unsigned sector)
{
    unsigned i = tag_cache.used;
    if (i < AUDIO_SECTORS) {
        if (!i) tag_cache.next = 0;
        tag_cache.used++;
    } else {
        i = tag_cache.next++ % AUDIO_SECTORS;
    }
    tag_cache.sector[i] = sector;
    memcpy(tag_cache.data[i], volume.win, 512);
}

static unsigned probe_sector(unsigned sector)
{
    unsigned first = probe_job.first;
    unsigned index = sector / volume.csize;
    unsigned cluster = first + index;
    if (!probe_job.direct) {
        // Artwork and trailing ID3 can put text thousands of clusters away.
        // Resume at the last cluster, yielding at each FAT sector boundary.
        if (index >= volume.n_fatent-2) return FS_LIMIT;
        if (!probe_job.cluster || index < probe_job.index) {
            probe_job.cluster = probe_job.anchor = first;
            probe_job.index = 0;
        }
        cluster = probe_job.cluster;
        if (probe_job.index < index) {
            unsigned page = cluster / 128;
            for (unsigned i = 0; i < 128; i++) {
                cluster = get_fat(&cursor.obj, cluster);
                // Preserve I/O and malformed-chain failures. Never publish
                // a partial scan over an unreadable FAT as a missing tag.
                if (cluster < 2 || cluster >= volume.n_fatent || cluster == probe_job.anchor)
                    return FS_ERROR;
                unsigned step = ++probe_job.index;
                if (!(step & (step-1))) probe_job.anchor = cluster;
                probe_job.cluster = cluster;
                if (step == index || cluster / 128 != page) break;
            }
            return FS_MORE;
        }
    }
    LBA_t lba = clst2sect(&volume, cluster);
    if (!lba || move_window(&volume, lba + sector % volume.csize) != FR_OK)
        return FS_ERROR;
    return FS_OK;
}

/* At most one data sector or one FAT lookup per turn. get_fat with
   stat=0 walks the file chain even when the parent was NoFatChain. */
static unsigned probe_turn(unsigned first, unsigned length)
{
    if (scan.found == 1) {
        scan.found = 2;
        memset(&probe_job, 0, sizeof probe_job);
        probe_job.end = length;
        probe_job.first = first;
        if (!length || first < 2 || first >= volume.n_fatent) return FS_ERROR;
        if (scan.direct == 1) {
            if ((length-1)/512/volume.csize >= volume.n_fatent-first)
                return FS_ERROR;
            probe_job.direct = 1;
        }
        cursor.obj.stat = 0;
        cursor.obj.n_frag = 0;
    }
    unsigned sector = probe_job.offset / 512;
    unsigned status = probe_sector(sector);
    if (status == FS_LIMIT) goto limit;
    if (status) return status;
    tag_remember(sector);
    unsigned off = probe_job.offset % 512;
    unsigned n = 512-off;
    if (n > length-probe_job.offset) n = length-probe_job.offset;
    unsigned result = probe_data(volume.win+off, n);
    if (result != FS_MORE || ++probe_job.reads < AUDIO_SECTORS) return result;
limit:
    probe_job.record.flags |= 4;
    return FS_OK;
}
#undef AUDIO_ID
