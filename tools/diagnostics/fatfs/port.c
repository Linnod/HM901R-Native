// PC-only Thumb probe. No Rockchip MMIO or physical media.
#include "ff.h"
#include "diskio.h"
#include "string.h"

#ifndef MEDIA_FATFS
FATFS volume;
FIL files[3];
DIR directory;
FILINFO info;

DSTATUS disk_initialize(BYTE drive) { return drive ? STA_NOINIT : 0; }
DSTATUS disk_status(BYTE drive) { return drive ? STA_NOINIT : 0; }

// Unicorn supplies sectors at this entry. Fail closed without the hook.
DRESULT disk_read(BYTE drive, BYTE *dst, LBA_t lba, UINT count) {
    (void)drive;
    (void)dst;
    (void)lba;
    (void)count;
    return RES_ERROR;
}
#endif

void *memcpy(void *dst, const void *src, size_t count) {
    unsigned char *p = dst;
    const unsigned char *q = src;
    while (count--) *p++ = *q++;
    return dst;
}

void *memset(void *dst, int value, size_t count) {
    unsigned char *p = dst;
    while (count--) *p++ = (unsigned char)value;
    return dst;
}

int memcmp(const void *p, const void *q, size_t count) {
    const unsigned char *a = p, *b = q;
    while (count--) {
        if (*a != *b) return *a - *b;
        ++a;
        ++b;
    }
    return 0;
}

char *strchr(const char *s, int c) {
    do {
        if (*s == (char)c) return (char *)s;
    } while (*s++);
    return NULL;
}

size_t strlen(const char *s) {
    const char *end = s;
    while (*end) ++end;
    return (size_t)(end - s);
}
