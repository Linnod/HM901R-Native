#pragma once
#include <stdint.h>
#include "platform.h"
#ifndef AV_RB16
#define AV_RB16(x) RB16(x)
#endif
#ifndef AV_RL16
#define AV_RL16(x) RL16(x)
#endif
#ifndef AV_RB32
#define AV_RB32(x) RB32(x)
#endif
#ifndef AV_RL32
#define AV_RL32(x) RL32(x)
#endif
#ifndef AV_RN16
#define AV_RN16(x) RL16(x)
#endif
#ifndef AV_RN32
#define AV_RN32(x) RL32(x)
#endif
#ifndef AV_WN32
static inline void AV_WN32(void *p, uint32_t v) { __builtin_memcpy(p, &v, 4); }
#endif
#ifndef AV_WN16
static inline void AV_WN16(void *p, uint16_t v) { __builtin_memcpy(p, &v, 2); }
#endif
#ifndef AV_RB24
static inline uint32_t AV_RB24(const void *p) {
    const uint8_t *b = (const uint8_t *)p;
    return ((uint32_t)b[0] << 16) | ((uint32_t)b[1] << 8) | b[2];
}
#endif
#ifndef AV_RL24
static inline uint32_t AV_RL24(const void *p) {
    const uint8_t *b = (const uint8_t *)p;
    return ((uint32_t)b[2] << 16) | ((uint32_t)b[1] << 8) | b[0];
}
#endif
#define NEG_USR32(a, s) (((uint32_t)(a)) >> (32 - (s)))
#define NEG_SSR32(a, s) (((int32_t)(a)) >> (32 - (s)))
