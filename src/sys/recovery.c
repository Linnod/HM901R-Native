/* Full A/B preloader and Stock card recovery. Single production code path. */
typedef unsigned int word;
typedef void (*entry)(void);
enum { BLOCK = 8192, COUNT = 0x900000 / BLOCK, WORDS = BLOCK / 4 };
enum { MIRROR_BURSTS = 1 };
enum service { OPEN, CARD_READ, BOOT_SLOT, SLOT_READ, SLOT_WRITE, FINISH, SLOT_COMMIT };
enum result { NORMAL, RESTORED, REJECTED, IO_ERROR, UNKNOWN_SLOT, FAULT, NEED_NATIVE, READY_FOR_CARD, CARD_LEFT };
#include "firmware_banks.h"

#define VTOR (*(volatile word *)0xE000ED08)

static void save_cid(volatile word *h) { (void)h; }
#include "recovery_mmc.h"
#include "boot_record.h"
#include "recovery_fat.h"
#include "boot_led.h"

static struct pins original;
static word restoring, card_error, installer_crc;

static word io(word op, word pos, void *data, word bytes);

__attribute__((noreturn)) static void finish(enum result result)
{
    if (result!=NORMAL && result!=RESTORED) record(B_RESULT,result,restoring);
    io(FINISH, result, 0, 0);
    for (;;) __asm__ volatile ("nop");
}

static word table[256];
static word block_crc[COUNT];
static word slices[3][256] __attribute__((section(".work")));
static byte retained[COUNT] __attribute__((section(".work")));
static word saving_source, saved_slot;
static word buffer[WORDS] __attribute__((section(".scratch")));
static word verify[WORDS] __attribute__((section(".scratch")));

#include "recovery_speed.h"

static word crc(word state)
{
    /* Process four bytes per iteration in the same MSB-first order. */
    for (word i = 0; i < WORDS; ++i) {
        word x = state ^ __builtin_bswap32(buffer[i]);
        state = slices[2][x >> 24] ^ slices[1][x >> 16 & 255] ^
                slices[0][x >> 8 & 255] ^ table[x & 255];
    }
    return state;
}

static int target_block(word block)
{
    return crc(block ? block_crc[block-1] : 0) == block_crc[block];
}

static word sector(word slot, word block)
{
    return slot * BANK_SECTORS + block * (BLOCK / 512);
}

static int matches(word slot, word block)
{
    if (io(SLOT_READ, sector(slot, block), verify, BLOCK) != 1)
        finish(IO_ERROR);
    for (word i = 0; i < WORDS; ++i)
        if (buffer[i] != verify[i]) return 0;
    return 1;
}

static void write_checked(word slot, word block, enum service op)
{
    if (io(op, sector(slot, block), buffer, BLOCK) != 1 || !matches(slot, block))
        finish(IO_ERROR);
}

static void install(word dest, int from_card)
{
    checkpoint(B_MIRROR,dest,from_card);
    /* Even an unacknowledged first write may have reached flash. */
    restoring = 1;
    for (word i = 0; i < WORDS; ++i) buffer[i] = ~0u;
    write_checked(dest, 0, SLOT_WRITE);
    /* Commit block zero last. Check the source again even on the slot copy. */
    for (word i = 1; i <= COUNT; ++i) {
        progress(i * 16);
        word block = i == COUNT ? 0 : i;
        if (!(i%256)) record(B_PROGRESS,dest,i);
        if (block) {
            /* The survivor was read before we touched the other mirror.
               Check the other destination inline, with no second scan. */
            if (saved_slot == dest + 1) {
                if (retained[block]) continue;
            } else {
                if (!slot_io(sector(dest, block), buffer, SLOT_READ)) finish(IO_ERROR);
                if (target_block(block)) continue;
            }
        }
        word ok = from_card ? io(CARD_READ, block * BLOCK, buffer, BLOCK)
                            : io(SLOT_READ, sector(dest ^ 1, block), buffer, BLOCK);
        if (ok != 1 || !target_block(block))
            finish(IO_ERROR);
        write_checked(dest, block, block ? SLOT_WRITE : SLOT_COMMIT);
    }
    checkpoint(B_MIRRORED,dest,COUNT);
}

#include "recovery_boot.h"

/* A different first block or installer ID rules out a completed copy.
   Only a possible resume source needs comparison with the validated card.
   The first descriptor is published last, after all payload readbacks. */
static int target_present(word slot)
{
    const word probe[] = {ID_OFFSET / BLOCK, 0};
    for (word j = 0; j < 2; ++j) {
        word i = probe[j];
        if (!slot_io(sector(slot, i), buffer, SLOT_READ)) finish(IO_ERROR);
        if (!target_block(i)) return 0;
    }
    return 1;
}

static int target_complete(word slot)
{
    for (word i = 0; i < COUNT; ++i) {
        progress(i * 16);
        if (!slot_io(sector(slot, i), buffer, SLOT_READ)) finish(IO_ERROR);
        if (!target_block(i)) return 0;
    }
    return 1;
}

/* The table is relative to IMG 200. Only startup records necessarily
   address on-chip RAM. Later records can also describe resources or DSP. */
struct preload { word offset, start, end; };

static int compatible(word duplicate, struct preload *vectors)
{
    if (duplicate % 512 || duplicate > COUNT*BLOCK-512 ||
        ((duplicate + 0x103fff) >> 20) != 9 ||
        buffer[0x1f8/4] != 0x4649485f || buffer[0x1fc/4] != 0x4e414d49 ||
        buffer[0x6c/4] != 512 || buffer[0x70/4] < 8+99*32 ||
        buffer[0x70/4] > duplicate-512 ||
        buffer[0x200/4] != 0x03060000 || buffer[0x204/4] != 99) return 0;
    word starts[9], ends[9], count = 0;
    for (word j = 0; j < 99; j++) {
        const word *d = buffer + 0x208/4 + j*8;
        for (word k = 0; k <= 6; k += 3) {
            word len = d[k == 6 ? 7 : k+2];
            if (!len) {
                if ((!j && k < 6) || (j == 1 && !k)) return 0;
                continue;
            }
            if (k < 6) {
                word off = d[k] - 0x03060000;
                if (off < 8+99*32 || off >= buffer[0x70/4] ||
                    len > buffer[0x70/4]-off) return 0;
            }
            word dst = d[k == 6 ? 6 : k+1];
            if (len > ~dst) return 0;
            if (j >= 3) continue;
            if (dst < 0x03000000 || dst+len > 0x030a0000 ||
                (!j && k < 6 && len < 8)) return 0;
            if (!j && k < 6) {
                word offset = d[k] - 0x03060000 + 512;
                if ((offset | dst) & 3) return 0;
                vectors[k/3] = (struct preload){offset, dst, dst+len};
            }
            for (word n = 0; n < count; n++)
                if (dst < ends[n] && starts[n] < dst+len) return 0;
            starts[count] = dst;
            ends[count++] = dst+len;
        }
    }
    return 1;
}

/* The address arguments are physical sectors. Use ordinary TRIM only,
   wait through DAT0 busy, then require READY_FOR_DATA and TRAN state. */
static int trim_system(void)
{
    if (!mmc_ready || !can_trim ||
        !command(MMC, 35 | RESPONSE, 0xd000) || (MMC[RESP] & 0xFDFFE080) ||
        !command(MMC, 36 | RESPONSE, 0x70fff) || (MMC[RESP] & 0xFDFFE080) ||
        !command(MMC, 38 | RESPONSE, 1) || (MMC[RESP] & 0xFDFFE080)) return 0;
    word start = TIME_LEFT;
    for (word n = 128 * LIMIT; n; n--) {
        progress(0);
        if (start - TIME_LEFT >= 60000 * MS || (MMC[RAW] & ERRORS)) break;
        if (MMC[STATUS] & 512) continue;
        if (!command(MMC, 13 | RESPONSE, 1 << 16)) break;
        word status = MMC[RESP] & 0xFDFFFFC0;
        if (status == 0x900) return 1;
        if (status != 0xe00) break;
    }
    return 0;
}

static __attribute__((section(".early"),noinline)) void recover(void)
{
    /* Keep GPIO2 A6 asserted across a long FAT check, install and Main. */
    REG(0x40180094) = 0x00100000;
    __asm__ volatile ("dsb" ::: "memory");
    REG(0x50030000) |= 64;
    REG(0x50030004) |= 64;
    REG(0x50010040) = 0x30000000;
    original = acquire();
    start_timer();
    batch.magic=BJ_MAGIC;
    batch.loader=identity;
    record(B_START,identity,TIMER_CONTROL);

    word size = io(OPEN, 0, (void *)"HM901RFW.IMG", 0);
    record(B_IMAGE,size,fs.first);
    if (size) validating();
    if (size >= (1 + FULL_MAP) * 512 && size <= FULL_MAX * 512 && !(size % 512)) {
        full_card = size;
        size = 0;
    }
    word trailer = 0;
    /* Defer fallback until the application CRC table is ready. */
    if (size && size != BLOCK * COUNT + 4) {
        card_error = 1;
        size = 0;
    }

    for (word i = 0; i < 256; ++i) {
        word v = i << 24;
        for (word j = 0; j < 8; ++j)
            v = (v << 1) ^ ((v >> 31) ? 0x04C10DB7u : 0);
        table[i] = v;
    }
    for (word i = 0; i < 256; ++i) {
        word v = table[i];
        for (word j = 0; j < 3; ++j)
            slices[j][i] = v = (v << 8) ^ table[v >> 24];
    }

    if (size || full_card) {
        update_clock();
        if (!speed_sd()) finish(IO_ERROR);
        record(B_CLOCK,speed.pll,SD[DIV]);
    }
    if (!size) finish(NORMAL);
    int lite = 0, current = 0, native_installer = 0;
    word incoming_id = 0, normalized = 0;
    struct preload vectors[2];
    word first[128], duplicate = 0;
    word state = 0;
    int same[2];
    for (word i = 0; i < COUNT; ++i) {
        if (io(CARD_READ, i * BLOCK, buffer, BLOCK) != 1) finish(IO_ERROR);
        progress(i * 16);
        if (!i) {
            duplicate = buffer[0x1f4/4];
            if (!compatible(duplicate, vectors)) finish(REJECTED);
            for (word j = 0; j < 128; j++) first[j] = buffer[j];
        }
        /* Check both SP/Thumb entry pairs even if a vector straddles
           the block boundary. Code may move within either loaded span. */
        for (word j = 0; j < 2; j++) {
            word off = vectors[j].offset;
            if (i == off/BLOCK) {
                word sp = buffer[off%BLOCK/4];
                if ((sp & 3) || sp <= 0x03000000 || sp > 0x030a0000) finish(REJECTED);
            }
            if (i == (off+4)/BLOCK) {
                word pc = buffer[(off+4)%BLOCK/4];
                if (!(pc & 1) ||
                    !((pc >= vectors[0].start && pc < vectors[0].end) ||
                      (pc >= vectors[1].start && pc < vectors[1].end))) finish(REJECTED);
            }
        }
        if (i == duplicate / BLOCK) {
            for (word j = 0; j < 128; j++)
                if (first[j] != buffer[duplicate % BLOCK / 4 + j]) finish(REJECTED);
        }
        // Reject historical Lite labels and OTA markers on the destructive Stock path.
        if (i == OTA_META/16 && buffer[(OTA_META%16)*128] == OTA_MAGIC)
            lite = 1;
        if (i == 0x338e4/BLOCK) {
            const byte *label = (byte *)buffer + 0x338e4%BLOCK;
            if (le32(label) == 0x30394d48 && le16(label+4) == 0x5231 &&
                label[6] == ' ' && (le32(label+7) == 0x6574694c ||
                le32(label+7) == 0x2041544f))
                lite = 1;
        }
        if (i == OTA_META/16) {
            const word *meta = buffer + (OTA_META%16)*128;
            native_installer = meta[0] == OTA_MAGIC && meta[1] == 0x3242504e &&
                meta[2] == OTA_BOARD && meta[3] == FULL_FAMILY && meta[4] == FULL_END;
        }
        if (i == ID_OFFSET/BLOCK) {
            incoming_id = buffer[ID_OFFSET%BLOCK/4];
            current = incoming_id == identity;
            buffer[ID_OFFSET%BLOCK/4] = 0;
            normalized = crc(state);
            buffer[ID_OFFSET%BLOCK/4] = incoming_id;
        } else if (i > ID_OFFSET/BLOCK) normalized = crc(normalized);
        block_crc[i] = state = crc(state);
    }
    /* Read the trailer in sequence instead of walking the FAT chain twice. */
    if (io(CARD_READ, BLOCK * COUNT, &trailer, 4) != 1) finish(IO_ERROR);
    if (state != trailer) finish(REJECTED);
    if (lite) {
        if (!native_installer || !incoming_id || normalized != incoming_id) finish(REJECTED);
    } else {
        /* Only the verified Stock release may enter destructive recovery. */
        if (trailer != 0xceacf972u) finish(REJECTED);
    }
    if (start_card(MMC) != 1 || !speed_mmc()) finish(IO_ERROR);
    record(B_MMC,MMC[WIDTH],MMC[DIV]);
    /* Self-update may reset without ever entering select_application. */
    if (read_sector(FULL_ROOT,page) && root_valid(page)) log_attach(page[3]);
    checkpoint(B_VERIFIED,incoming_id,trailer);
    same[0] = target_present(0);
    same[1] = target_present(1);
    record(B_SELECT,same[0],same[1]);
    if (same[0] && same[1] && native_installer && current) {
        /* Stock installation or reset before cleanup. Keep the remaining
           installer until provisioning has also succeeded. */
        installer_crc = trailer;
        finish(NORMAL);
    }
    for (word i = 0; i < 2; ++i)
        if (same[i]) same[i] = target_complete(i);
    if (same[0] && same[1]) finish(REJECTED);
    word source = same[0] || same[1] ? 0 : io(BOOT_SLOT, 0, 0, 0);
    if (source > 1) finish(UNKNOWN_SLOT);
    restoring = 1;
    checkpoint(B_INSTALL,incoming_id,source);
    writing();
    if (!native_installer) {
        checkpoint(B_TRIM,0xd000,0x70fff);
        if (!trim_system()) finish(IO_ERROR);
        checkpoint(B_TRIMMED,0xd000,0x70fff);
    }
    if (same[0] || same[1]) {
        install(same[0] ? 1 : 0, 0);
    } else {
        install(source ^ 1, 1);
        install(source, 0);
    }
    /* Both mirrors are committed and verified. Retire the validated file
       in this session so the next boot need not read it again. */
    if (!unlink_image(verify)) finish(CARD_LEFT);
    finish(RESTORED);
}

extern volatile word bss_start[], bss_end[];
extern const word resident_src[];
extern volatile word resident_start[], resident_end[];

void Reset_Handler(void)
{
    /* Leave interrupts masked through relocation and the Native handoff. */
    __asm__ volatile ("cpsid i" ::: "memory");
    const word *src = resident_src;
    for (volatile word *p = resident_start; p < resident_end; ++p) *p = *src++;
    __asm__ volatile ("dsb\n isb" ::: "memory");
    for (volatile word *p = bss_start; p < bss_end; ++p) *p = 0;
    boot_init();
    __asm__ volatile ("dsb\n isb" ::: "memory");
    recover();
}
