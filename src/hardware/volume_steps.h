#pragma once
#include <stdint.h>
enum { VOLUME_MAX = 64 };

// Keep every Stock register
// code at an even level and round the intermediate steps down.
__attribute__((section(".volume_steps")))
static const uint8_t stock_steps[] = {
    151, 154, 157, 160, 163, 166, 169, 172, 175, 178, 181,
    184, 186, 189, 192, 195, 198, 201, 204, 207, 210, 213,
    216, 219, 222, 225, 228, 231, 234, 237, 240, 243, 247
};
_Static_assert(VOLUME_MAX == 2 * (sizeof(stock_steps) - 1), "Volume scale mismatch");

static inline unsigned volume_code(unsigned level)
{
    return (stock_steps[level / 2] + stock_steps[(level + 1) / 2]) / 2;
}
