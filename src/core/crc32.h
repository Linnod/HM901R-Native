#pragma once
_Static_assert(sizeof(unsigned)==4,"32-bit CRC words");

static unsigned ieee_crc32_update(unsigned crc, const void *data, unsigned bytes)
{
    // Reflected IEEE CRC32, four bits per lookup to bound a verification turn.
    static const unsigned nibble[] = {
        0,0x1db71064,0x3b6e20c8,0x26d930ac,0x76dc4190,0x6b6b51f4,0x4db26158,0x5005713c,
        0xedb88320,0xf00f9344,0xd6d6a3e8,0xcb61b38c,0x9b64c2b0,0x86d3d2d4,0xa00ae278,0xbdbdf21c
    };
    const unsigned char *p = data;
    while (bytes--) {
        crc ^= *p++;
        crc = (crc >> 4) ^ nibble[crc & 15];
        crc = (crc >> 4) ^ nibble[crc & 15];
    }
    return crc;
}
