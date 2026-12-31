#pragma once
#include <stdint.h>

#define TAG(a, b, c) ((uint32_t)(a) | (b) << 8 | (c) << 16)
#define FOUR(a, b, c, d) (TAG(a, b, c) | (uint32_t)(d) << 24)
// Headers may start at any byte in a sector.
static inline uint32_t le32(const uint8_t *p) {
    uint32_t w;
    __builtin_memcpy(&w, p, sizeof(w));
    return w;
}

static inline uint32_t be32(const uint8_t *p) {
    return __builtin_bswap32(le32(p));
}
