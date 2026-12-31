#ifndef _SHIM_STDIO_H
#define _SHIM_STDIO_H
#include <stddef.h>
typedef struct { int dummy; } FILE;
#ifndef SEEK_SET
#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2
#endif
#ifndef EOF
#define EOF (-1)
#endif
#define stderr ((FILE *)0)
#define fprintf(...) ((void)0)
#define fread  ((size_t (*)(void *, size_t, size_t, void *))0)
#define fclose ((int (*)(void *))0)
#define ftell  ((long (*)(void *))0)
#endif
