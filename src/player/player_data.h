#pragma once
#include <stdint.h>
#include "string.h"
#include "../sys/ota_layout.h"
#include "../core/crc32.h"

// Persistent and transport records have little-endian, potentially unaligned fields.
typedef uint8_t BYTE;
typedef uint16_t WORD;
static inline unsigned ld_16(const BYTE *p) { uint16_t v; memcpy(&v,p,2); return v; }
static inline unsigned ld_32(const BYTE *p) { uint32_t v; memcpy(&v,p,4); return v; }

static inline int blank_page(const unsigned *p)
{
    if (*p && *p!=~0u) return 0;
    for (unsigned j=1;j<128;++j) if (p[j]!=*p) return 0;
    return 1;
}

static const volatile unsigned *const handoff=(const volatile unsigned *)NATIVE_HANDOFF;
