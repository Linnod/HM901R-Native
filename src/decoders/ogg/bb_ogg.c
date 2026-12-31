/* Bare-metal Cortex-M3 #1 (BB/CAL) runtime for Xiph Tremor (lowmem branch).
   Uses ~38-95 KiB arena even on real 4-min Conway Bay q0..q10 & 96 kHz tracks. */
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "ivorbisfile.h"
#include "tlsf.h"
#include "bb_ogg.h"
#include "../../core/bb_load.h"

extern uint32_t __bss_start;
extern uint32_t __bss_end;
volatile uint32_t g_ogg_diag = 0;

/* 192 KiB arena: 2x headroom over real Conway Bay q10 (95.4 KiB peak). */
static uint8_t g_arena[192 * 1024] __attribute__((aligned(8)));
static OggVorbis_File g_vf;
static int16_t g_pcm16[OGG_BB_MAX_FRAMES * 2];
static int g_open;
static int g_bitstream;

/* Route Tremor lowmem _ogg_* macros to our coalescing arena. */
void *lm_malloc(size_t n) { return tlsf_malloc(n); }
void *lm_calloc(size_t nm, size_t n) { return tlsf_calloc(nm, n); }
void *lm_realloc(void *p, size_t n) { return tlsf_realloc(p, n); }
void  lm_free(void *p) { tlsf_free(p); }

void *memset(void *dst, int c, size_t n) {
    uint8_t *p = (uint8_t *)dst;
    uint8_t v = (uint8_t)c;
    if (((uintptr_t)p & 3u) == 0u && n >= 16u) {
        uint32_t w = (uint32_t)v | ((uint32_t)v << 8) | ((uint32_t)v << 16) | ((uint32_t)v << 24);
        uint32_t *wp = (uint32_t *)p;
        while (n >= 4u) { *wp++ = w; n -= 4u; }
        p = (uint8_t *)wp;
    }
    while (n--) *p++ = v;
    return dst;
}

void *memcpy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    if ((((uintptr_t)d | (uintptr_t)s) & 3u) == 0u && n >= 16u) {
        uint32_t *wd = (uint32_t *)d;
        const uint32_t *ws = (const uint32_t *)s;
        while (n >= 4u) { *wd++ = *ws++; n -= 4u; }
        d = (uint8_t *)wd;
        s = (const uint8_t *)ws;
    }
    while (n--) *d++ = *s++;
    return dst;
}

void *memmove(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    if (d == s || n == 0u) return dst;
    if (d < s) return memcpy(dst, src, n);
    d += n;
    s += n;
    while (n--) *--d = *--s;
    return dst;
}

int memcmp(const void *a, const void *b, size_t n) {
    const uint8_t *pa = (const uint8_t *)a;
    const uint8_t *pb = (const uint8_t *)b;
    while (n--) {
        if (*pa != *pb) return (int)*pa - (int)*pb;
        pa++; pb++;
    }
    return 0;
}

void *memchr(const void *s, int c, size_t n) {
    const uint8_t *p = (const uint8_t *)s;
    while (n--) {
        if (*p == (uint8_t)c) return (void *)p;
        p++;
    }
    return 0;
}

long labs(long x) { return x < 0 ? -x : x; }
int errno = 0;

void __aeabi_memclr8(void *p, size_t n) { memset(p, 0, n); }

static uint64_t udiv64(uint64_t n, uint64_t d, uint64_t *rem) {
    uint64_t q = 0, r = 0;
    for (int i = 63; i >= 0; i--) {
        r = (r << 1) | ((n >> i) & 1u);
        if (r >= d) { r -= d; q |= 1ull << i; }
    }
    if (rem) *rem = r;
    return q;
}

__attribute__((used))
void ogg_ldivmod_c(int64_t n, int64_t d, int64_t *q_out, int64_t *r_out) {
    int neg_q = (n < 0) ^ (d < 0);
    int neg_r = (n < 0);
    uint64_t un = n < 0 ? (uint64_t)(-(n + 1)) + 1u : (uint64_t)n;
    uint64_t ud = d < 0 ? (uint64_t)(-(d + 1)) + 1u : (uint64_t)d;
    uint64_t ur = 0;
    uint64_t uq = ud ? udiv64(un, ud, &ur) : 0u;
    *q_out = neg_q ? -(int64_t)uq : (int64_t)uq;
    *r_out = neg_r ? -(int64_t)ur : (int64_t)ur;
}

/* ARM EABI __aeabi_ldivmod returns quot in r0:r1 and rem in r2:r3 (no sret!). */
__attribute__((naked, used))
void __aeabi_ldivmod(void) {
    __asm__ volatile(
        "push {r4, lr}\n"
        "sub sp, sp, #24\n"
        "add r12, sp, #8\n"      /* &q_out */
        "str r12, [sp, #0]\n"
        "add r12, sp, #16\n"     /* &r_out */
        "str r12, [sp, #4]\n"
        "bl ogg_ldivmod_c\n"
        "ldr r0, [sp, #8]\n"
        "ldr r1, [sp, #12]\n"
        "ldr r2, [sp, #16]\n"
        "ldr r3, [sp, #20]\n"
        "add sp, sp, #24\n"
        "pop {r4, pc}\n"
    );
}

static inline void dmb(void) { __asm__ volatile("dmb" ::: "memory"); }

static int32_t rpc_call(uint32_t op, int32_t arg, int32_t whence) {
    OggBbShared *s = OGG_BB;
    uint32_t next = s->io_req_seq + 1u;
    s->io_op = op;
    s->io_arg = arg;
    s->io_whence = whence;
    s->io_ret = 0;
    dmb();
    bb_end();
    s->io_req_seq = next;
    dmb();
    while (s->io_ack_seq != next) {
        __asm__ volatile("nop");
    }
    dmb();
    bb_begin();
    return s->io_ret;
}

static size_t cb_read(void *ptr, size_t sz, size_t nm, void *ds) {
    (void)ds;
    size_t total = sz * nm;
    if (!total || !ptr) return 0u;
    uint8_t *dst = (uint8_t *)ptr;
    size_t done = 0u;
    while (done < total) {
        size_t chunk = total - done;
        if (chunk > OGG_BB_IO_BYTES) chunk = OGG_BB_IO_BYTES;
        int32_t got = rpc_call(OGG_BB_IO_READ, (int32_t)chunk, 0);
        if (got <= 0) break;
        memcpy(dst + done, OGG_BB->io_buf, (size_t)got);
        done += (size_t)got;
        if ((size_t)got < chunk) break;
    }
    return sz ? (done / sz) : 0u;
}

static int cb_seek(void *ds, ogg_int64_t off, int whence) {
    (void)ds;
    return (int)rpc_call(OGG_BB_IO_SEEK, (int32_t)off, (int32_t)whence);
}

static int cb_close(void *ds) { (void)ds; return 0; }

static long cb_tell(void *ds) {
    (void)ds;
    return (long)rpc_call(OGG_BB_IO_TELL, 0, 0);
}

void __attribute__((noreturn)) bb_fault(void) {
    OggBbShared *s = OGG_BB;
    s->state = OGG_BB_ST_ERR;
    s->err = 0xdead0001u;
    dmb();
    for (;;) __asm__ volatile("wfi");
}

void __attribute__((noreturn)) bb_reset(void) {
    for (uint32_t *p = &__bss_start; p < &__bss_end; p++) *p = 0u;
    g_open = 0;
    g_bitstream = 0;

    OggBbShared *s = OGG_BB;
    s->state = OGG_BB_ST_BOOT;
    s->err = 0u;
    s->io_ack_seq = s->io_req_seq;
    // The host can post its first command as soon as magic is visible.
    uint32_t seen = s->cmd_seq;
    s->ack_seq = seen;
    dmb();
    bb_clock_init();
    s->magic = OGG_BB_MAGIC;
    dmb();

    int fresh = 0;
    for (;;) {
        uint32_t seq = s->cmd_seq;
        if (seq == seen) {
            __asm__ volatile("nop");
            continue;
        }
        seen = seq;
        dmb();
        bb_begin();
        uint32_t cmd = s->cmd;
        s->state = OGG_BB_ST_BUSY;
        s->err = 0u;

        if (cmd == OGG_BB_CMD_OPEN) {
            if (g_open) {
                ov_clear(&g_vf);
                g_open = 0;
            }
            g_open = 0;
            g_ogg_diag = 0;
            memset(&g_vf, 0, sizeof(g_vf));
            g_bitstream = 0;
            init_memory_pool(sizeof(g_arena), g_arena);
            ov_callbacks cb = { cb_read, cb_seek, cb_close, cb_tell };
            int rc = ov_open_callbacks((void *)1, &g_vf, 0, 0, cb);
            if (rc != 0) {
                s->state = OGG_BB_ST_ERR;
                s->err = (g_ogg_diag << 16) | ((uint32_t)(-rc) & 0xffffu);
            } else {
                vorbis_info *vi = ov_info(&g_vf, -1);
                if (!vi || vi->channels < 1 || vi->channels > 2 || vi->rate <= 0) {
                    ov_clear(&g_vf);
                    s->state = OGG_BB_ST_ERR;
                    s->err = 0x100u;
                } else {
                    ogg_int64_t total = ov_pcm_total(&g_vf, -1);
                    s->rate = (uint32_t)vi->rate;
                    s->channels = (uint32_t)vi->channels;
                    s->total_frames = total > 0 ? (uint32_t)total : 0u;
                    s->out_frames = 0u;
                    s->eof = 0u;
                    g_open = 1;
                    fresh = 1;
                    s->state = OGG_BB_ST_READY;
                }
            }
        } else if (cmd == OGG_BB_CMD_DECODE) {
            fresh = 0;
            if (!g_open) {
                s->state = OGG_BB_ST_ERR;
                s->err = 0x200u;
            } else {
                uint32_t got_total = 0u;
                uint32_t eof = 0u;
                int ch = (int)s->channels;
                int frame_bytes = ch * 2;
                while (got_total < OGG_BB_MAX_FRAMES) {
                    int want = (int)(OGG_BB_MAX_FRAMES - got_total) * frame_bytes;
                    long n = ov_read(&g_vf, (char *)g_pcm16, want, &g_bitstream);
                    if (n == 0) { eof = 1u; break; }
                    if (n < 0) continue; /* skip corrupt hole */
                    uint32_t frames = (uint32_t)n / (uint32_t)frame_bytes;
                    if (ch == 1) {
                        for (uint32_t i = 0; i < frames; i++) {
                            uint32_t v = ((uint32_t)(int32_t)g_pcm16[i]) << 16;
                            s->out_pcm[got_total + i][0] = v;
                            s->out_pcm[got_total + i][1] = v;
                        }
                    } else {
                        for (uint32_t i = 0; i < frames; i++) {
                            s->out_pcm[got_total + i][0] = ((uint32_t)(int32_t)g_pcm16[i * 2u]) << 16;
                            s->out_pcm[got_total + i][1] = ((uint32_t)(int32_t)g_pcm16[i * 2u + 1u]) << 16;
                        }
                    }
                    got_total += frames;
                }
                s->out_frames = got_total;
                s->eof = eof;
                s->state = OGG_BB_ST_READY;
            }
        } else if (cmd == OGG_BB_CMD_SEEK) {
            if (!g_open) {
                s->state = OGG_BB_ST_ERR;
                s->err = 0x300u;
            } else {
                /* A seekable open normally already positioned us at sample zero.
                   Never elide a later rewind or a seek into trimmed material. */
                int at_start = fresh && !s->seek_target && ov_pcm_tell(&g_vf) == 0;
                fresh = 0;
                int rc = at_start ? 0 : ov_pcm_seek(&g_vf, (ogg_int64_t)s->seek_target);
                if (rc != 0) {
                    s->state = OGG_BB_ST_ERR;
                    s->err = (uint32_t)(-rc);
                } else {
                    s->out_frames = 0u;
                    s->eof = 0u;
                    s->state = OGG_BB_ST_READY;
                }
            }
        } else if (cmd == OGG_BB_CMD_STOP) {
            if (g_open) {
                ov_clear(&g_vf);
                g_open = 0;
            }
            s->state = OGG_BB_ST_READY;
        } else {
            s->state = OGG_BB_ST_ERR;
            s->err = 0x999u;
        }

        bb_end();
        dmb();
        s->ack_seq = seen;
        dmb();
    }
}

__attribute__((section(".vectors"), used))
const uint32_t vectors[16] = {
    OGG_BB_STACK_TOP,
    (uint32_t)bb_reset,
    (uint32_t)bb_fault, (uint32_t)bb_fault,
    (uint32_t)bb_fault, (uint32_t)bb_fault, (uint32_t)bb_fault,
    0, 0, 0, 0,
    (uint32_t)bb_fault, (uint32_t)bb_fault, 0, (uint32_t)bb_fault, (uint32_t)bb_fault,
};
