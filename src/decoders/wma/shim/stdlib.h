#pragma once
#include <stddef.h>
#include <stdint.h>
static inline void *malloc(size_t n) { (void)n; return 0; }
static inline void free(void *p) { (void)p; }
static inline void qsort(void *base, size_t nmemb, size_t size,
                         int (*compar)(const void *, const void *)) {
    uint8_t *b = (uint8_t *)base;
    uint8_t tmp[32];
    if (size > sizeof(tmp)) return;
    for (size_t i = 1; i < nmemb; i++) {
        __builtin_memcpy(tmp, b + i * size, size);
        size_t j = i;
        while (j > 0 && compar(b + (j - 1) * size, tmp) > 0) {
            __builtin_memcpy(b + j * size, b + (j - 1) * size, size);
            j--;
        }
        __builtin_memcpy(b + j * size, tmp, size);
    }
}
static inline int abs(int x) { return x < 0 ? -x : x; }
