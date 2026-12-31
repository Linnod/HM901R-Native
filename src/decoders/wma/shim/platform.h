#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include "codecs.h"
#ifndef AV_RN32
static inline uint32_t wma_u32_unaligned(const void *p) {
    uint32_t v;
    __builtin_memcpy(&v, p, 4);
    return v;
}
static inline uint16_t wma_u16_unaligned(const void *p) {
    uint16_t v;
    __builtin_memcpy(&v, p, 2);
    return v;
}
#define AV_RN32(p) wma_u32_unaligned(p)
#define AV_RN16(p) wma_u16_unaligned(p)
#endif
#define RB32(p) __builtin_bswap32(wma_u32_unaligned(p))
#define RB16(p) __builtin_bswap16(wma_u16_unaligned(p))
#define RL32(p) wma_u32_unaligned(p)
#define RL16(p) wma_u16_unaligned(p)
#define av_bswap32(x) __builtin_bswap32(x)
#define av_bswap16(x) __builtin_bswap16(x)
#ifndef TRUE
#define TRUE 1
#endif
#ifndef FALSE
#define FALSE 0
#endif
#ifndef bool
#include <stdbool.h>
#endif
