/* RKNanoD polling backend. Start SDHC/SDXC and sector-addressed eMMC at one bit.
   Bootstrap and card recovery run without interrupts or DMA. */
typedef unsigned char byte;
typedef volatile word *host;
#define REG(a) (*(volatile word *)(a))
#define SD ((host)0x60020000)
#define MMC ((host)0x60030000)
#include "watchdog.h"

enum { CTRL, POWER, DIV, SOURCE, ENABLE, TIMEOUT, WIDTH, LENGTH, BYTES,
       MASK, ARG, CMD, RESP, RAW = 17, STATUS, THRESH, FIFO = 128 };
enum { RESPONSE = 0x140, LONG = 0x1C0, OCR = 0x40, DATA = 512, WRITE = 1024,
       ERRORS = 0xBFC2, LIMIT = 1000000 };
static word page[128];
static word capacity;
static int mmc_ready, can_trim;
static void progress(word sectors);

static int idle(host h, word reg, word mask)
{
    for (word n = LIMIT; n; --n) {
        if (!(h[reg] & mask)) return 1;
        if (!(n & 255)) progress(0);
    }
    return 0;
}

static int clock_card(host h, word divider)
{
    h[ENABLE] = 0;
    for (word stage = 0; stage < 3; ++stage) {
        if (stage == 1) h[DIV] = divider;
        if (stage == 2) h[ENABLE] = 1;
        h[CMD] = 0x80202000;
        if (!idle(h, CMD, 1u << 31) || (h[RAW] & 0x1000)) return 0;
    }
    return 1;
}

static int command(host h, word flags, word arg)
{
    progress(0);
    if (!idle(h, STATUS, 512)) return 0;
    h[RAW] = ~0u;
    h[ARG] = arg;
    h[CMD] = 0xA0002000 | flags;
    for (word n = LIMIT; n; --n) {
        if (!(n & 255)) progress(0);
        word irq = h[RAW];
        if (irq & ERRORS) return 0;
        if (irq & 4) return 1;
    }
    return 0;
}

#include "full_layout.h"
static int full_owned;
static int transfer(host h, word cmd, word lba, word *p)
{
    // CMD23 supplies a finite count. Never send an open-ended write.
    int write = cmd == 24 || cmd == 25;
    word sectors = 1;
    if (cmd==18 || cmd==25) {
        if (h!=MMC || !mmc_ready) return 0;
        // The preboot alone can copy aligned mirror blocks. Sector zero
        // and its descriptors are always published via single writes.
        int mirror = MIRROR_BURSTS && lba >= BANK_START && lba < BANK_END &&
            !(lba % 16) && (!write || (lba-BANK_START) % BANK_SECTORS);
        int stage = MIRROR_BURSTS && full_owned && lba >= FULL_STAGE && lba <= FULL_END-16;
        if (!mirror && !stage && (!full_owned ||
            ((lba-FULL_A-1>=BANK_SECTORS || (lba-FULL_A-1)%16) &&
             (lba-FULL_B-1>=BANK_SECTORS || (lba-FULL_B-1)%16)))) return 0;
        sectors=16;
        if (!command(h,23|RESPONSE,16) || (h[RESP]&0xFDFFE080)) return 0;
    }
    if (write && h == SD) {
        if (!MIRROR_BURSTS || cmd != 24 || !lba || lba >= capacity || !idle(h,STATUS,512)) return 0;
    } else if (write && (h != MMC || !mmc_ready ||
        ((lba < BANK_START || lba >= BANK_END) &&
         !(full_owned && lba>=FULL_ROOT && lba<FULL_END))))
        return 0;
    h[LENGTH]=512;
    h[BYTES]=sectors*512;
    if (!command(h, cmd | RESPONSE | DATA | (write ? WRITE : 0), lba)
        || (h[RESP] & 0xFDFFE080)) return 0;
    if (MIRROR_BURSTS && sectors==16) {
        /* Service a 16-word threshold per poll at wide SDR rates. The
           final partial FIFO can arrive with DTO instead of RXDR. */
        for (word left=128*sectors, wait=LIMIT; left;) {
            word irq=h[RAW];
            if (irq&ERRORS) return 0;
            if (!write && (irq&32) && left>=16) {
                #pragma clang loop unroll(full)
                for (word j=0;j<16;++j) *p++=h[FIFO];
                h[RAW]=32;
                left-=16;
            } else if (write && (irq&16) && left>=16 && ((h[STATUS]>>17)&8191)<=16) {
                #pragma clang loop unroll(full)
                for (word j=0;j<16;++j) h[FIFO]=*p++;
                h[RAW]=16;
                left-=16;
            } else if (write && !(h[STATUS]&8)) {
                h[FIFO]=*p++;
                --left;
            } else if (!write && (irq&8) && !(h[STATUS]&4)) {
                *p++=h[FIFO];
                --left;
            } else if (!--wait) return 0;
        }
    } else for (word i=0;i<128*sectors;i++) {
        if (!idle(h, STATUS, write ? 8 : 4)) return 0;
        if (write) h[FIFO] = p[i];
        else p[i] = h[FIFO];
    }
    for (word n = LIMIT; n; --n) {
        if (!(n & 255)) progress(0);
        word irq = h[RAW];
        if (irq & ERRORS) return 0;
        if (!(irq & 8)) continue;
        if (!write) return 1;
        if (h == SD) return idle(h, STATUS, 512);
        if (!command(h, 13 | RESPONSE, 1 << 16)) return 0;
        return (h[RESP] & 0xFDFFFFC0) == 0x900;
    }
    return 0;
}

static inline int read_group(word lba, word count, word *dst)
{
    enum { AUTO_STOP=1u<<12, STOP_DONE=1u<<14 };
    SD[LENGTH]=512;
    SD[BYTES]=count*512;
    if (!command(SD,18|RESPONSE|DATA|AUTO_STOP,lba) || (SD[RESP]&0xFDFFE080)) return 0;
    // Stock 030743A8 handles RXDR in masked interrupts. The driver keeps
    // SD interrupts masked and polls the corresponding raw bit.
    for (word left=count*128, wait=LIMIT; left;) {
        word flags=SD[RAW];
        if (flags&ERRORS) return 0;
        if ((flags&32) && left>=16) {
            #pragma clang loop unroll(full)
            for (word i=0;i<16;++i) *dst++=SD[FIFO];
            SD[RAW]=32;
            left-=16;
            continue;
        }
        if ((flags&8) && !(SD[STATUS]&4)) {
            *dst++=SD[FIFO];
            --left;
        } else if (!--wait) return 0;
    }
    for (word wait=LIMIT;wait;--wait) {
        word flags=SD[RAW];
        if (flags&ERRORS) return 0;
        if ((flags&(STOP_DONE|8))==(STOP_DONE|8)) return idle(SD,STATUS,512);
    }
    return 0;
}

/* Return 0 only for an unresponsive SD port, -1 for other failures. */
static __attribute__((section(".early"),noinline)) int start_card(host h)
{
    int sd = h == SD;
    word shift = sd ? 0 : 1;
    REG(0x40180084) = 0x01000000u << shift;
    REG(0x40180098) = 0x08000000u << shift;
    REG(0x401800C4) = 0x00020000u << shift;
    REG(0x40180030) = 0x009F0080u << (shift * 8);
    if (sd) REG(0x50010020) = 0xFC005400;
    else REG(0x50010000) = 0x00FF0055;
    h[CTRL] = 7;
    if (!idle(h, CTRL, 7)) return -1;
    h[POWER] = 1;
    h[MASK] = h[WIDTH] = h[SOURCE] = 0;
    h[THRESH] = 0x000F0010;
    h[TIMEOUT] = 0xFFFFFF40;
    h[RAW] = ~0u;
    if (!clock_card(h, 30)) return -1;
    for (volatile word i = 0; i < 100000; ++i) {}
    if (!command(h, 0x8000, 0)) return -1;
    if (sd) {
        if (!command(h, 8 | RESPONSE, 0x1AA)) return (h[RAW] & ERRORS) == 0x100 ? 0 : -1;
        if ((h[RESP] & 0xFFF) != 0x1AA) return -1;
    }
    for (word tries = 0; ; ++tries) {
        if (tries == 4096) return -1;
        if (sd && (!command(h, 55 | RESPONSE, 0) || !(h[RESP] & 32))) return -1;
        if (!command(h, (sd ? 41 : 1) | OCR, 0x40FF8000)) return -1;
        if (h[RESP] >> 31) break;
    }
    if (!(h[RESP] & (1u << 30)) || !command(h, 2 | LONG, 0)) return -1;
    if (!sd) save_cid(h);
    if (!command(h, 3 | RESPONSE, sd ? 0 : 1 << 16)) return -1;
    word rca = sd ? h[RESP] & 0xFFFF0000 : 1 << 16;
    if (!rca || !command(h, 9 | LONG, rca)) return -1;
    if (sd) {
        if (h[15] >> 30 != 1) return -1;
        capacity = ((((h[14] & 63) << 16) | (h[13] >> 16)) + 1) << 10;
        if (!capacity) return -1;
    }
    if (!command(h, 7 | RESPONSE, rca) || (h[RESP] & 0xFDFFE080)
        || !idle(h, STATUS, 512) || !clock_card(h, 2)) return -1;
    if (!sd) {
        /* EXT_CSD: exact geometry, user area, disabled volatile write cache. */
        byte *ext = (byte *)page;
        if (!transfer(h, 8, 0, page) || page[53] != 0xE90000 ||
            (ext[179] & 7) || (ext[33] & 1) || ext[61]) return -1;
        can_trim = ext[192] >= 5 && (ext[231] & 16);
        mmc_ready = 1;
    }
    return 1;
}

static int slot_io(word pos, word *p, enum service op)
{
    if (pos % 16 || pos >= 2 * BANK_SECTORS) return 0;
    if (!mmc_ready && start_card(MMC) != 1) return 0;
    if (op == SLOT_COMMIT && pos != 0 && pos != BANK_SECTORS) return 0;
    if (MIRROR_BURSTS && (op == SLOT_READ || (op != SLOT_COMMIT && pos % BANK_SECTORS)))
        return transfer(MMC, op == SLOT_READ ? 18 : 25, BANK_START + pos, p);
    for (word i = 0; i < 16; ++i) {
        /* Invalidate sector zero first. Publish it only after the descriptors. */
        word j = op == SLOT_COMMIT ? (i + 1) % 16 : i;
        word addr = BANK_START + pos + j;
        word *data = p + 128*j;
        if (!transfer(MMC, op == SLOT_READ ? 17 : 24, addr, data)) return 0;
        if (op == SLOT_COMMIT && j) {
            /* Detect a bad descriptor before the header becomes visible. */
            if (!transfer(MMC, 17, addr, page)) return 0;
            for (word k = 0; k < 128; ++k)
                if (page[k] != data[k]) return 0;
        }
    }
    return 1;
}
