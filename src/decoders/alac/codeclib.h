/* Minimal shim for Rockbox libalac (David Hammerton, MIT). */
#pragma once
#include <stdint.h>
#include <string.h>

#ifndef IBSS_ATTR
#define IBSS_ATTR
#endif
#ifndef ICODE_ATTR
#define ICODE_ATTR
#endif
#ifndef ICODE_ATTR_ALAC
#define ICODE_ATTR_ALAC
#endif
#ifndef LIKELY
#define LIKELY(x) __builtin_expect(!!(x), 1)
#endif
#ifndef UNLIKELY
#define UNLIKELY(x) __builtin_expect(!!(x), 0)
#endif

/* Rockbox bs_generic / bs_log2_tab shims using compiler intrinsics (single-cycle CLZ on Cortex-M3). */
#define BS_CLZ   1
#define BS_LOG2  2
#define BS_SHORT 4

/* Enable Rockbox's CLZ path for the Cortex-M3 worker. */
#if defined(ALAC_BB_TARGET)
#define CPU_ARM 1
#define ARM_ARCH __ARM_ARCH
#elif defined(ALAC_HOST_TEST)
static const uint8_t bs_log2_tab[256] = {
    0,0,1,1,2,2,2,2,3,3,3,3,3,3,3,3,4,4,4,4,4,4,4,4,4,4,4,4,4,4,4,4,
    5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,5,
    6,6,6,6,6,6,6,6,6,6,6,6,6,6,6,6,6,6,6,6,6,6,6,6,6,6,6,6,6,6,6,6,
    6,6,6,6,6,6,6,6,6,6,6,6,6,6,6,6,6,6,6,6,6,6,6,6,6,6,6,6,6,6,6,6,
    7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,
    7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,
    7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,
    7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7,7
};
#endif

static inline int bs_generic(uint32_t x, int flags)
{
    if (flags & BS_CLZ) return x ? __builtin_clz(x) : 32;
    return x ? (31 - __builtin_clz(x)) : 0;
}
