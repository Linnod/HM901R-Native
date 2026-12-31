#ifndef _SHIM_TLSF_H
#define _SHIM_TLSF_H
#include <stddef.h>
void init_memory_pool(size_t size, void *pool);
void destroy_memory_pool(void *pool);
void *tlsf_malloc(size_t size);
void *tlsf_calloc(size_t nmemb, size_t size);
void *tlsf_realloc(void *ptr, size_t size);
void tlsf_free(void *ptr);
size_t ogg_arena_used(void);
size_t ogg_arena_peak(void);
size_t ogg_arena_capacity(void);
#endif
