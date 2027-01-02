#pragma once
#include <stdint.h>

enum { HISTORY_IDLE=1u<<16, HISTORY_BUFFERED=1u<<17 };
unsigned history_flags(void);
int history_clearing(void);
void history_poll(unsigned now,int close);
void history_command(unsigned op,const uint8_t *p);
unsigned history_utc(unsigned now);
