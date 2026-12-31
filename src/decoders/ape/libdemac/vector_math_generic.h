/* Modified for HM901R on 2026-12-26. Fuse vector operations using paired samples. */
/*

libdemac - A Monkey's Audio decoder


Copyright (C) Dave Chapman 2007

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with this program; if not, write to the Free Software
Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110, USA

*/

#include "demac_config.h"

static inline void vector_add(filter_int* v1, filter_int* v2)
{
#if ORDER > 32
    int order = (ORDER >> 5);
    while (order--)
#endif
    {
        *v1++ += *v2++;
        *v1++ += *v2++;
        *v1++ += *v2++;
        *v1++ += *v2++;
        *v1++ += *v2++;
        *v1++ += *v2++;
        *v1++ += *v2++;
        *v1++ += *v2++;
        *v1++ += *v2++;
        *v1++ += *v2++;
        *v1++ += *v2++;
        *v1++ += *v2++;
        *v1++ += *v2++;
        *v1++ += *v2++;
        *v1++ += *v2++;
        *v1++ += *v2++;
#if ORDER > 16
        *v1++ += *v2++;
        *v1++ += *v2++;
        *v1++ += *v2++;
        *v1++ += *v2++;
        *v1++ += *v2++;
        *v1++ += *v2++;
        *v1++ += *v2++;
        *v1++ += *v2++;
        *v1++ += *v2++;
        *v1++ += *v2++;
        *v1++ += *v2++;
        *v1++ += *v2++;
        *v1++ += *v2++;
        *v1++ += *v2++;
        *v1++ += *v2++;
        *v1++ += *v2++;
#endif
    }
}

static inline void vector_sub(filter_int* v1, filter_int* v2)
{
#if ORDER > 32
    int order = (ORDER >> 5);
    while (order--)
#endif
    {
        *v1++ -= *v2++;
        *v1++ -= *v2++;
        *v1++ -= *v2++;
        *v1++ -= *v2++;
        *v1++ -= *v2++;
        *v1++ -= *v2++;
        *v1++ -= *v2++;
        *v1++ -= *v2++;
        *v1++ -= *v2++;
        *v1++ -= *v2++;
        *v1++ -= *v2++;
        *v1++ -= *v2++;
        *v1++ -= *v2++;
        *v1++ -= *v2++;
        *v1++ -= *v2++;
        *v1++ -= *v2++;
#if ORDER > 16
        *v1++ -= *v2++;
        *v1++ -= *v2++;
        *v1++ -= *v2++;
        *v1++ -= *v2++;
        *v1++ -= *v2++;
        *v1++ -= *v2++;
        *v1++ -= *v2++;
        *v1++ -= *v2++;
        *v1++ -= *v2++;
        *v1++ -= *v2++;
        *v1++ -= *v2++;
        *v1++ -= *v2++;
        *v1++ -= *v2++;
        *v1++ -= *v2++;
        *v1++ -= *v2++;
        *v1++ -= *v2++;
#endif
    }
}

#define FUSED_VECTOR_MATH

static inline uint32_t load_u32_unaligned(const void* p)
{
    uint32_t v;
    __builtin_memcpy(&v, p, 4);
    return v;
}

static inline void store_u32_unaligned(void* p, uint32_t v)
{
    __builtin_memcpy(p, &v, 4);
}

static inline int32_t vector_sp_add(filter_int* v1, filter_int* v2, filter_int* s1)
{
    int32_t res = 0;
    int pairs = (ORDER >> 1);
    while (pairs--) {
        uint32_t cw = load_u32_unaligned(v1);
        uint32_t dw = load_u32_unaligned(v2);
        uint32_t aw = load_u32_unaligned(s1);
        int32_t c0 = (int16_t)cw, c1 = (int32_t)cw >> 16;
        int32_t d0 = (int16_t)dw, d1 = (int32_t)dw >> 16;
        int32_t a0 = (int16_t)aw, a1 = (int32_t)aw >> 16;
        res += c0 * d0 + c1 * d1;
        store_u32_unaligned(v1, (uint32_t)(uint16_t)(c0 + a0) | ((uint32_t)(uint16_t)(c1 + a1) << 16));
        v1 += 2; v2 += 2; s1 += 2;
    }
    return res;
}

static inline int32_t vector_sp_sub(filter_int* v1, filter_int* v2, filter_int* s1)
{
    int32_t res = 0;
    int pairs = (ORDER >> 1);
    while (pairs--) {
        uint32_t cw = load_u32_unaligned(v1);
        uint32_t dw = load_u32_unaligned(v2);
        uint32_t aw = load_u32_unaligned(s1);
        int32_t c0 = (int16_t)cw, c1 = (int32_t)cw >> 16;
        int32_t d0 = (int16_t)dw, d1 = (int32_t)dw >> 16;
        int32_t a0 = (int16_t)aw, a1 = (int32_t)aw >> 16;
        res += c0 * d0 + c1 * d1;
        store_u32_unaligned(v1, (uint32_t)(uint16_t)(c0 - a0) | ((uint32_t)(uint16_t)(c1 - a1) << 16));
        v1 += 2; v2 += 2; s1 += 2;
    }
    return res;
}

static inline int32_t scalarproduct(filter_int* v1, filter_int* v2)
{
    int32_t res = 0;
    int pairs = (ORDER >> 1);
    while (pairs--) {
        uint32_t cw = load_u32_unaligned(v1);
        uint32_t dw = load_u32_unaligned(v2);
        res += (int32_t)(int16_t)cw * (int32_t)(int16_t)dw;
        res += ((int32_t)cw >> 16) * ((int32_t)dw >> 16);
        v1 += 2; v2 += 2;
    }
    return res;
}
