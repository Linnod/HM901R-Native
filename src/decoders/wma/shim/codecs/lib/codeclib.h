#pragma once
#include "codecs.h"
#include "mdct.h"
#include "codeclib_misc.h"
#include "ffmpeg_get_bits.h"
#ifndef codec_malloc
#define codec_malloc(x) ((void *)0)
#endif
#ifndef codec_calloc
#define codec_calloc(a, b) ((void *)0)
#endif
#ifndef codec_free
#define codec_free(x) do {} while (0)
#endif
