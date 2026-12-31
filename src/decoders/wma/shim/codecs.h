#pragma once
#include <stddef.h>
#include <stdint.h>
#include <inttypes.h>
#include <string.h>
#include <stdlib.h>

#define IBSS_ATTR
#define ICODE_ATTR
#define ICONST_ATTR
#define MEM_ALIGN_ATTR __attribute__((aligned(4)))
#define LIKELY(x)   __builtin_expect(!!(x), 1)
#define UNLIKELY(x) __builtin_expect(!!(x), 0)
#define DEBUGF(...) do {} while (0)
#define LOGF(...)   do {} while (0)

#ifndef MIN
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#endif
#ifndef MAX
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#endif

#ifndef ROCKBOX_LITTLE_ENDIAN
#define ROCKBOX_LITTLE_ENDIAN 1
#endif
#define SWAP_16(x) __builtin_bswap16(x)
#define SWAP_32(x) __builtin_bswap32(x)
#define letoh16(x) (x)
#define letoh32(x) (x)
#define betoh16(x) __builtin_bswap16(x)
#define betoh32(x) __builtin_bswap32(x)

/* Check for AV_RL/AV_RB helpers if needed */
#ifndef AV_RL32
#define AV_RL32(x) (*(const uint32_t *)(x))
#endif
#ifndef AV_RB32
#define AV_RB32(x) __builtin_bswap32(*(const uint32_t *)(x))
#endif
#ifndef AV_RL16
#define AV_RL16(x) (*(const uint16_t *)(x))
#endif
#ifndef AV_RB16
#define AV_RB16(x) __builtin_bswap16(*(const uint16_t *)(x))
#endif

#define av_cold
#define av_unused __attribute__((unused))
#define av_const __attribute__((const))

static inline int av_log2(unsigned int v) {
    return v ? 31 - __builtin_clz(v) : 0;
}

#define CONFIG_CPU 0
#define PP5022 1
#define PP5024 2
#define MCF5250 3
#define S5L8702 4
