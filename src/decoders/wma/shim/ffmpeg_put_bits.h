#pragma once
#include <stddef.h>
#include <stdint.h>
typedef struct PutBitContext { uint8_t *buf_ptr; } PutBitContext;
static inline int put_bits_count(PutBitContext *s) { (void)s; return 0; }
static inline void put_bits(PutBitContext *s, int n, unsigned int v) { (void)s; (void)n; (void)v; }
static inline void flush_put_bits(PutBitContext *s) { (void)s; }
static inline uint8_t *put_bits_ptr(PutBitContext *s) { return s->buf_ptr; }
static inline void skip_put_bytes(PutBitContext *s, int n) { (void)s; (void)n; }
