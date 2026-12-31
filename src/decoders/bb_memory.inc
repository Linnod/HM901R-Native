/* Freestanding memory routines for the MP3/DSD and AAC workers.
 * Use word transfers only when aligned. Stream buffers can start or
 * end at any byte, so never read or write beyond the requested span. */
typedef uint32_t __attribute__((may_alias)) BbWord;

__attribute__((noinline)) void *memset(void *dst, int c, size_t n)
{
    uint8_t *d = dst;
    if (!((uintptr_t)d & 3)) {
        uint32_t v = (uint8_t)c * 0x01010101u;
        while (n >= 16) {
            BbWord *p = (BbWord *)d;
            p[0] = p[1] = p[2] = p[3] = v;
            d += 16;
            n -= 16;
        }
    }
    while (n--) *d++ = (uint8_t)c;
    return dst;
}

__attribute__((noinline)) void *memcpy(void *dst, const void *src, size_t n)
{
    uint8_t *d = dst;
    const uint8_t *s = src;
    if (!(((uintptr_t)d | (uintptr_t)s) & 3)) {
        while (n >= 16) {
            BbWord *p = (BbWord *)d;
            const BbWord *q = (const BbWord *)s;
            p[0] = q[0];
            p[1] = q[1];
            p[2] = q[2];
            p[3] = q[3];
            d += 16;
            s += 16;
            n -= 16;
        }
    }
    while (n--) *d++ = *s++;
    return dst;
}

void *memmove(void *dst, const void *src, size_t n)
{
    uint8_t *d = dst;
    const uint8_t *s = src;
    if (d < s) {
        while (n--) *d++ = *s++;
    } else if (d > s) {
        d += n;
        s += n;
        while (n--) *--d = *--s;
    }
    return dst;
}
