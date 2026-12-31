// Freestanding declarations used by the FatFs size probe.
#include <stddef.h>
void *memcpy(void *, const void *, size_t);
void *memset(void *, int, size_t);
int memcmp(const void *, const void *, size_t);
char *strchr(const char *, int);
size_t strlen(const char *);
