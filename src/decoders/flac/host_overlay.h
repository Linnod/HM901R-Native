#pragma once
#include "../host.h"
#include "shared.h"

typedef struct {
    int (*open)(const HostServices *, unsigned *, unsigned *, unsigned *);
    int (*stop)(void);
    int (*seek_step)(unsigned target);
    int (*pump)(void);
    int (*next)(unsigned target, unsigned *available);
    void (*pcm)(uint32_t *dst, unsigned n);
} FlHostApi;

_Static_assert(sizeof(FlHostApi)==24,"FLAC SYS overlay ABI");
