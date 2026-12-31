#include "tlsf.h"
#include <stdint.h>
#include <string.h>

typedef struct Block {
    size_t size; /* payload bytes, 8-byte aligned */
    int free;
    struct Block *next;
    size_t pad;  /* keep sizeof(Block) a multiple of 8 on 32-bit targets */
} Block;

static Block *g_head = 0;
static size_t g_cap = 0;
static size_t g_used = 0;
static size_t g_peak = 0;

static size_t align8(size_t n) { return (n + 7u) & ~7u; }

void init_memory_pool(size_t size, void *pool) {
    uintptr_t p = (uintptr_t)pool;
    uintptr_t aligned = (p + 7u) & ~7u;
    size_t diff = aligned - p;
    if (size <= diff + sizeof(Block)) { g_head = 0; g_cap = 0; g_used = 0; g_peak = 0; return; }
    g_head = (Block *)aligned;
    g_cap = (size - diff) & ~7u;
    g_head->size = g_cap - sizeof(Block);
    g_head->free = 1;
    g_head->next = 0;
    g_used = 0;
    g_peak = 0;
}

void destroy_memory_pool(void *pool) { (void)pool; g_head = 0; g_cap = 0; g_used = 0; }

size_t ogg_arena_used(void) { return g_used; }
size_t ogg_arena_peak(void) { return g_peak; }
size_t ogg_arena_capacity(void) { return g_cap; }

static void coalesce(void) {
    Block *b = g_head;
    while (b && b->next) {
        if (b->free && b->next->free) {
            b->size += sizeof(Block) + b->next->size;
            b->next = b->next->next;
        } else {
            b = b->next;
        }
    }
}

void *tlsf_malloc(size_t size) {
    if (size == 0) size = 8;
    size = align8(size);
    Block *b = g_head;
    while (b) {
        if (b->free && b->size >= size) {
            if (b->size >= size + sizeof(Block) + 16) {
                Block *n = (Block *)((uint8_t *)(b + 1) + size);
                n->size = b->size - size - sizeof(Block);
                n->free = 1;
                n->next = b->next;
                b->size = size;
                b->next = n;
            }
            b->free = 0;
            g_used += b->size + sizeof(Block);
            if (g_used > g_peak) g_peak = g_used;
            return (void *)(b + 1);
        }
        b = b->next;
    }
    return 0;
}

void *tlsf_calloc(size_t nmemb, size_t size) {
    if (nmemb && size > ((size_t)-1) / nmemb) return 0;
    size_t total = nmemb * size;
    void *p = tlsf_malloc(total);
    if (p) memset(p, 0, total);
    return p;
}

void tlsf_free(void *ptr) {
    if (!ptr) return;
    Block *b = ((Block *)ptr) - 1;
    if (!b->free) {
        b->free = 1;
        g_used -= b->size + sizeof(Block);
        coalesce();
    }
}

void *tlsf_realloc(void *ptr, size_t size) {
    if (!ptr) return tlsf_malloc(size);
    if (size == 0) { tlsf_free(ptr); return 0; }
    size = align8(size);
    Block *b = ((Block *)ptr) - 1;
    if (b->size >= size) return ptr;
    if (b->next && b->next->free && b->size + sizeof(Block) + b->next->size >= size) {
        Block *nxt = b->next;
        g_used += sizeof(Block) + nxt->size;
        b->size += sizeof(Block) + nxt->size;
        b->next = nxt->next;
        if (b->size >= size + sizeof(Block) + 16) {
            Block *n = (Block *)((uint8_t *)(b + 1) + size);
            n->size = b->size - size - sizeof(Block);
            n->free = 1;
            n->next = b->next;
            g_used -= n->size + sizeof(Block);
            b->size = size;
            b->next = n;
        }
        if (g_used > g_peak) g_peak = g_used;
        return ptr;
    }
    void *np = tlsf_malloc(size);
    if (!np) return 0;
    memcpy(np, ptr, b->size);
    tlsf_free(ptr);
    return np;
}
