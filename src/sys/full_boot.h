/* Application updates own A/B only. Full-size card images have already
   been handled separately by the preboot installer. */
#define APP ((volatile word *)0x03008000)

enum { CACHE_MAGIC = 0x32524343u };

static word installation;
static word full_card;
static word header[128];
static word cached[128];

static int read_sector(word lba, word *p)
{
    return transfer(MMC, 17, lba, p);
}

static int persist(word lba, word *p)
{
    if (lba < FULL_ROOT || lba >= FULL_STAGE || !transfer(MMC, 24, lba, p) ||
        !read_sector(lba, verify)) return 0;
    for (word i = 0; i < 128; i++) if (p[i] != verify[i]) return 0;
    return 1;
}

static word crc_bytes(word state, const void *data, word len)
{
    const unsigned char *p = (const unsigned char *)data;
    for (word i = 0; i < len; i++) state = (state << 8) ^ table[(state >> 24) ^ p[i]];
    return state;
}

static int packet(word index, word *p)
{
    if (index >= FULL_MAX) return 0;
    return full_card ? read_image(index * 512, p, 512) : read_sector(FULL_STAGE + index, p);
}

static int valid_header(word *h)
{
    if (!full_valid(h)) return 0;
    word state = h[4];
    h[4] = 0;
    word check = crc_bytes(0, h, 48);
    h[4] = state;
    return h[12] == check;
}

static int verify_packet(void)
{
    record(B_VERIFY,header[3],header[6]);
    word sum = 0, literals = 0;
    for (word i = 1; i < header[6] / 512; i++) {
        progress(i);
        if (!packet(i, buffer)) return 0;
        sum = crc_bytes(sum, buffer, 512);
        if (i <= FULL_MAP) {
            for (word j = 0; j < 128; j++) {
                word v = buffer[j];
                block_crc[(i - 1) * 128 + j] = v;
                for (word k = 0; k < 16; k++, v >>= 2) {
                    if ((v & 3) == 1) literals++;
                    else if (!(v & 3) && header[10] == PACK_FULL) return 0;
                }
            }
        }
    }
    int valid=sum == header[8] && 1 + FULL_MAP + literals == header[6] / 512;
    record(valid ? B_VERIFIED : B_FAILURE,B_VERIFY,sum);
    return valid;
}

#include "provision.h"

/* Two bits per sector: unchanged, literal, zero or FF. No arbitrary offsets. */
_Static_assert(sizeof(block_crc) == FULL_MAP * 512, "sector map size");
static int identical(void)
{
    for (word j = 0; j < WORDS; j++) if (buffer[j] != verify[j]) return 0;
    return 1;
}

static int update_block(word src, word dst, word index, word *cursor)
{
    if (header[10] == PACK_DELTA && src >= FULL_ROOT) {
        if (!transfer(MMC, 18, src + index, verify)) return 0;
    }
    word kinds = block_crc[index / 16];
    for (word j = 0; j < 16; j++, kinds >>= 2) {
        word kind = kinds & 3;
        word *out = verify + j * 128;
        if (!kind) {
            if (src < FULL_ROOT && !read_sector(src + index + j, out)) return 0;
        } else if (kind == 1) {
            if (*cursor >= header[6] / 512 || !packet((*cursor)++, out)) return 0;
        } else if (kind) {
            for (word k = 0; k < 128; k++) out[k] = kind == 2 ? 0 : ~0u;
        }
    }
    if (!transfer(MMC, 18, dst + index, buffer)) return 0;
    if (identical()) return 1;
    return transfer(MMC, 25, dst + index, verify) &&
           transfer(MMC, 18, dst + index, buffer) && identical();
}

static int same_packet(const word *slot, const word *wire)
{
    if (!slot[15] || wire[4] || wire[13] || wire[14] || wire[15]) return 0;
    for (word j = 0; j < 13; j++) if (j != 4 && slot[j] != wire[j]) return 0;
    return 1;
}

#include "native_boot.h"

static word startup_crc(void)
{
    return crc_bytes(0, (const void *)APP, 512);
}

static int matches_start(const volatile word *p)
{
    return p[0] == CACHE_MAGIC && p[1] == header[12] && p[2] == header[13] &&
           p[3] == header[3] && p[5] == crc_bytes(0, (const void *)p, 20);
}

/* These sectors are scratch within STAGE, never required for recovery.
   A maximum-sized packet may evict them. Never touch a live packet. */
static void remember(word slot)
{
    word lba = FULL_END - 2 + slot;
    if (!full_owned || card_error || !read_sector(FULL_STAGE, page)) return;
    if (page[0] == FULL_MAGIC && page[6] > (lba - FULL_STAGE) * 512) return;
    for (word j = 0; j < 128; j++) cached[j] = 0;
    cached[0] = CACHE_MAGIC;
    cached[1] = header[12];
    cached[2] = header[13];
    cached[3] = header[3];
    cached[4] = startup_crc();
    cached[5] = crc_bytes(0, cached, 20);
    if (!transfer(MMC, 24, lba, cached) || !read_sector(lba, verify)) return;
    for (word j = 0; j < 128; j++) if (cached[j] != verify[j]) return;
}

static int verify_full(word slot, word src)
{
    word cursor = 1 + FULL_MAP;
    if (src) {
        for (word j = 0; j < 128; j++) buffer[j] = 0;
        if (!persist(FULL_SLOT(slot), buffer)) return 0;
    }
    if (!src && header[4] == OTA_GOOD && read_sector(FULL_END - 2 + slot, cached) &&
        matches_start(cached)) {
        record(B_CACHE,slot,cached[4]);
        return load_native(slot) && startup_crc() == cached[4];
    }

    word sum = 0;
    for (word i = 0; i < BANK_SECTORS; i++) {
        if (!(i % 16)) {
            if (src) {
                if (!(i%4096)) record(B_PROGRESS,slot,i);
                progress(i);
                if (!update_block(src, FULL_SLOT(slot) + 1, i, &cursor)) return 0;
            } else if (!transfer(MMC, 18, FULL_SLOT(slot) + 1 + i, buffer)) return 0;
            sum = crc(sum);
        }
        kick();
    }
    if ((src && cursor != header[6] / 512) || sum != header[3]) return 0;
    if (!load_native(slot)) return 0;
    remember(slot);
    return 1;
}

static word good_order(word slot)
{
    if (!read_sector(FULL_SLOT(slot), header)) card_error = 1;
    else if (header[4] == OTA_GOOD && valid_header(header)) return header[13];
    return 0;
}

static int load_full(word slot)
{
    record(B_LOAD,slot,0);
    int ok=slot < 2 && good_order(slot) && verify_full(slot, 0);
    record(ok ? B_LOADED : B_FAILURE,B_LOAD,slot);
    return ok;
}

static word attempt(word slot, word next)
{
    word source = full_card ? SOURCE_CARD : SOURCE_STAGE;
    record(B_SELECT,source,next);
    if (!read_sector(FULL_SLOT(next), cached)) goto error;
    /* A torn TRIAL -> GOOD transition may have changed only one byte.
       Keep the receipt for replay suppression. Only an intact GOOD may
       ever be selected by good_order(). */
    if (cached[15] && cached[4] != OTA_GOOD) cached[4] = OTA_TRIAL;
    int prior = cached[4] && valid_header(cached);
    /* A failed trial, or a previous GOOD whose card was removed before
       cleanup, must not replay. Re-arm only on positive FAT32 absence. */
    if (prior && cached[14] == SOURCE_CARD && cached[15] &&
        fs.spc && !fs.first && !full_card) {
        cached[15] = 0;
        if (!persist(FULL_SLOT(next), cached)) goto error;
    }
    /* A blank FAT32 root re-arms a failed first install. Staging still
       requires a confirmed application and cannot seed an empty device. */
    if (slot == 2 && !full_card) return slot;
    if (!packet(0, page)) goto error;
    if (!full_card && page[0] != FULL_MAGIC) return slot;
    validating();
    if (!valid_header(page) || page[4] || (full_card && full_card != page[6])) goto error;
    if (slot == 2 && page[10] != PACK_FULL) goto error;
    if (header[14] == source && same_packet(header, page)) return slot;
    if (prior && cached[14] == source && same_packet(cached, page)) {
        if (cached[4] == OTA_TRIAL) card_error = 1;
        return slot;
    }
    if (!full_accept(page, header[2], header[3])) goto error;
    checkpoint(B_INSTALL,next,page[3]);
    word order = header[13] + 1;
    for (word j = 0; j < 128; j++) header[j] = page[j];
    if (verify_packet()) {
        log_flush();
        writing();
        header[13] = order ? order : 1;
        header[14] = source;
        header[15] = 1;
        if (verify_full(next, slot == 2 ? BANK_START : FULL_SLOT(slot) + 1)) {
            header[4] = OTA_TRIAL;
            if (persist(FULL_SLOT(next), header)) {
                checkpoint(B_TRIAL,next,header[3]);
                return next;
            }
        }
    }
    card_error = 1;
    if (slot < 2 && !load_full(slot)) stop(UNKNOWN_SLOT);
error:
    record(B_FAILURE,B_INSTALL,next);
    card_error = 1;
    return slot;
}

static void select_application(void)
{
    if (!mmc_ready && start_card(MMC) != 1) stop(IO_ERROR);
    if (speed.active && !card_error && !speed_mmc()) stop(IO_ERROR);
    word slot = 2;
    word rescue = 0, order = 0;
    record(B_MMC,MMC[WIDTH],MMC[DIV]);
    if (provision()) {
        log_attach(installation);
        checkpoint(B_ROOT,installation,provisioned);
        if (installer_crc) {
            if (!unlink_image(verify)) card_error = 1;
            installer_crc = 0;
        }
        word a = good_order(0), b = good_order(1);
        record(B_SLOT,a,b);
        word preferred = b && (!a || (int)(b-a) > 0);
        /* Reserve the rescue destination before trying either load. */
        if (a || b) {
            rescue = preferred ^ 1;
            order = preferred ? b : a;
            if (load_full(preferred)) slot = preferred;
            else {
                /* A transient read fault must never turn the last GOOD
                   application into the destination of this boot's update. */
                if (load_full(preferred ^ 1)) {
                    card_error = 1;
                    slot = preferred ^ 1;
                }
            }
        }
    }
    if (slot == 2) {
        /* Blank device or no bootable slot. Only an independent card
           packet can seed it. Never replay a staged transfer here. */
        if (!full_owned || card_error) stop(NEED_NATIVE);
        /* Stock may have already removed the bootstrap. Both copies and
           the fresh root are now verified, with no pending card writes. */
        if (provisioned && !full_card) stop(READY_FOR_CARD);
        for (word i = 0; i < 128; ++i) header[i] = 0;
        header[13] = order;
    }
    if (full_owned && !card_error) slot = attempt(slot, slot == 2 ? rescue : slot == 0);
    if (slot == 2) stop(NEED_NATIVE);
    end_update_io();
    record(B_IO_RESTORED,MMC[WIDTH],MMC[DIV]);
    if (card_error) {
        record(B_FAILURE,B_CARD,slot);
        error_led();
    }
    else if (provisioned) success_led();
    record(B_STARTUP,header[2],header[3]);
    checkpoint(B_HANDOFF,slot,header[15]);
    /* A Native trial confirms through native_ready with TIMER0 still running. */
    if (header[4] != OTA_TRIAL) {
        TIMER_CONTROL = 0;
        restore_led(original);
    }
    volatile word *boot = (volatile word *)NATIVE_HANDOFF;
    boot[0] = FULL_MAGIC;
    boot[1] = slot;
    boot[2] = header[2];
    boot[3] = header[3];
    boot[4] = installation;
    boot[5] = 0;
    boot[6] = (header[15] || installer_crc) ? OTA_TRIAL : 0;
    boot[7] = installer_crc;
    boot[48] = 0;
    enter_native(boot);
}
