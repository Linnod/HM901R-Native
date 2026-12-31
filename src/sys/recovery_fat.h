/* FAT32 recovery reader and Native-only installer retirement. LBAs and offsets use 512-byte logical sectors. */
static struct {
    word fat, data, spc, limit, first, size, index, cluster;
    word mirror, root, entry, offset, info, backup, rca, cached_fat;
} fs;
static word fat_page[128];

static word le16(const byte *p) { return p[0] | p[1] << 8; }
static word le32(const byte *p) { return le16(p) | le16(p + 2) << 16; }

static int valid(word c) { return c >= 2 && c < fs.limit; }
static word lba(word c) { return fs.data + (c - 2) * fs.spc; }

static word next_cluster(word c)
{
    if (!valid(c)) return 0;
    word addr = fs.fat + c / 128;
    if (addr != fs.cached_fat) {
        fs.cached_fat = 0;
        if (!transfer(SD, 17, addr, fat_page)) return 0;
        fs.cached_fat = addr;
    }
    return fat_page[c % 128] & 0x0FFFFFFF;
}

/* Leave exFAT music cards to Native. Only FAT32 may supply an installer. */
static int exfat_boot(const byte *b)
{
    return le32(b+3)==0x41465845 && le32(b+7)==0x20202054;
}

static int mount_fat32(void)
{
    byte *b = (byte *)page;
    word base = 0, count = capacity;
    if (!transfer(SD, 17, 0, page) || le16(b+510) != 0xAA55) return 0;
    if (exfat_boot(b)) return 2;
    if (le16(b+11) != 512 || le16(b+22) || (b[0] != 0xEB && b[0] != 0xE9)) {
        for (word i = 446; i < 510; i += 16) {
            if (b[i+4]==7 && !base) {
                base=le32(b+i+8);
                count=le32(b+i+12);
            }
            if (b[i+4] != 11 && b[i+4] != 12) continue;
            base = le32(b+i+8);
            count = le32(b+i+12);
            break;
        }
        if (!base || base >= capacity || count > capacity - base ||
            !transfer(SD, 17, base, page) || le16(b+510) != 0xAA55) return 0;
    }
    if (exfat_boot(b)) return 2;
    word reserved = le16(b+14), copies = b[16], total = le32(b+32);
    word fat = le32(b+36), active = b[40] & 128 ? b[40] & 15 : 0;
    fs.spc = b[13];
    if (le16(b+11) != 512 || le16(b+17) || le16(b+19) || le16(b+22) ||
        le16(b+42) || !reserved || !fs.spc || fs.spc > 128 ||
        (fs.spc & (fs.spc - 1)) || copies > 2 || active >= copies ||
        total > count || total <= reserved || !fat || fat > (total - reserved) / copies)
        return 0;
    word skip = reserved + copies * fat;
    fs.limit = (total - skip) / fs.spc + 2;
    if (fs.limit < 65527 || fs.limit > 0x0FFFFFF0 || fat < (fs.limit + 127) / 128)
        return 0;
    fs.fat = base + reserved + active * fat;
    word info = le16(b+48), spare = le16(b+50);
    fs.mirror = copies == 2 && !(b[40] & 128) ? fat : 0;
    fs.info = info && info < reserved ? base + info : 0;
    fs.backup = fs.info && spare && spare + info < reserved ? base + spare + info : 0;
    fs.root = le32(b+44);
    fs.data = base + skip;
    fs.cluster = le32(b+44);
    return valid(fs.cluster);
}

static __attribute__((section(".early"),noinline)) word open_image(void)
{
    fs.spc = fs.first = 0;
    int present = start_card(SD);
    if (!present) return 0;
    if (present<0) return ~0u;
    fs.rca = SD[ARG]; /* CMD7, before the first FAT read */
    fs.cached_fat = 0;
    int type=mount_fat32();
    if (!type) return ~0u;
    if (type==2) return 0;
    word c = fs.cluster;
    for (word budget = 8192; valid(c) && budget; c = next_cluster(c)) {
        for (word i = 0; i < fs.spc && budget; ++i, --budget) {
            if (!transfer(SD, 17, lba(c) + i, page)) return ~0u;
            for (byte *e = (byte *)page; e < (byte *)(page + 128); e += 32) {
                if (!e[0]) return 0;
                if (e[0] == 0xE5 || (e[11] & 0x18)) continue;
                word j = 0;
                while (j < 11 && e[j] == "HM901RFWIMG"[j]) ++j;
                if (j != 11) continue;
                fs.entry = lba(c) + i;
                fs.offset = e - (byte *)page;
                fs.first = fs.cluster = le16(e+26) | le16(e+20) << 16;
                fs.size = le32(e+28);
                fs.index = 0;
                return valid(fs.first) && fs.size ? fs.size : ~0u;
            }
        }
    }
    return c >= 0x0FFFFFF8 ? 0 : ~0u;
}

static __attribute__((noinline)) int card_group(word addr, word count, word *p)
{
    return read_group(addr, count, p);
}

static int read_image(word pos, word *p, word bytes)
{
    if (pos % 512 || pos >= fs.size || bytes > fs.size - pos ||
        (bytes != BLOCK && bytes != 4 && bytes != 512)) return 0;
    for (word n = 0; n < bytes; n += 512) {
        word sector = (pos + n) / 512, index = sector / fs.spc;
        if (index < fs.index) {
            fs.cluster = fs.first;
            fs.index = 0;
        }
        while (fs.index < index) {
            fs.cluster = next_cluster(fs.cluster);
            if (!valid(fs.cluster)) return 0;
            ++fs.index;
        }
        word addr = lba(fs.cluster) + sector % fs.spc;
        if (bytes == 512 &&
            pos + 512 == fs.size &&
            next_cluster(fs.cluster) < 0x0FFFFFF8) return 0;
        if (bytes == 4) {
            if (next_cluster(fs.cluster) < 0x0FFFFFF8 || !transfer(SD, 17, addr, page))
                return 0;
            *p = page[0];
        } else if (bytes == BLOCK && fs.spc > 1) {
            /* An installer block can straddle discontinuous FAT clusters. */
            word count = fs.spc - sector % fs.spc;
            if (count > (bytes-n)/512) count = (bytes-n)/512;
            if (!card_group(addr, count, p + n/4)) return 0;
            n += (count-1)*512;
        } else if (!transfer(SD, 17, addr, p + n / 4)) return 0;
    }
    return 1;
}

/* Only after validation and successful boot. Keep unrelated entries and
   the high nibble of each FAT word intact. Never free a referenced file. */
static int commit_sd(word addr, word *check)
{
    if (!transfer(SD, 24, addr, page) || !transfer(SD, 17, addr, check)) return 0;
    for (word i = 0; i < 128; i++) if (page[i] != check[i]) return 0;
    return 1;
}

static int file_fat(word addr, word *check)
{
    if (!transfer(SD, 17, addr, page)) return 0;
    if (!fs.mirror) return 1;
    if (!transfer(SD, 17, addr + fs.mirror, check)) return 0;
    for (word i = 0; i < 128; i++) if (page[i] != check[i]) return 0;
    return 1;
}

static int unlink_image(word *check)
{
    fs.cached_fat = 0;
    word count = (fs.size - 1) / (fs.spc * 512) + 1;
    word c = fs.first, tail = 0, last = 0;
    for (word i = 0; i < count; ++i) {
        if (!valid(c)) return 0;
        word addr = fs.fat + c/128;
        if (addr != last && !file_fat(addr, check)) return 0;
        last = addr;
        tail = c;
        c = page[c%128] & 0x0fffffff;
    }
    if (c < 0x0ffffff8) return 0;
    /* Intersecting chains necessarily have the same last cluster. */
    c = fs.root;
    for (word n = 8192; n && valid(c); --n) {
        if (c == tail) return 0;
        c = next_cluster(c);
    }
    if (c < 0x0ffffff8) return 0;
    for (word i = 0; i < 2; ++i) {
        word addr = i ? fs.backup : fs.info;
        if (!addr) continue;
        if (!transfer(SD, 17, addr, page)) return 0;
        if (page[0] == 0x41615252 && page[121] == 0x61417272 && page[127] == 0xaa550000) {
            page[122] = page[123] = ~0u;
            if (!commit_sd(addr, check)) return 0;
        }
    }
    if (!transfer(SD, 17, fs.entry, page)) return 0;
    byte *e = (byte *)page + fs.offset;
    for (word i = 0; i < 11; i++) if (e[i] != "HM901RFWIMG"[i]) return 0;
    if ((e[11] & 0x19) || le32(e+28) != fs.size ||
        (le16(e+26) | le16(e+20) << 16) != fs.first) return 0;
    e[0] = 0xe5;
    if (!commit_sd(fs.entry, check)) return 0;
    c = fs.first;
    while (count) {
        word addr = fs.fat + c/128;
        if (!valid(c) || !file_fat(addr, check)) return 0;
        do {
            word next = page[c%128] & 0x0fffffff;
            if (--count ? !valid(next) : next < 0x0ffffff8) return 0;
            page[c%128] &= 0xf0000000;
            c = next;
        } while (count && fs.fat + c/128 == addr);
        if (fs.mirror && !commit_sd(addr + fs.mirror, check)) return 0;
        if (!commit_sd(addr, check)) return 0;
    }
    return 1;
}
