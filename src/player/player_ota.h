#pragma once
#include <stdint.h>

enum { OTA_IDLE, OTA_RECEIVING, OTA_STAGED };
unsigned ota_state(void);
int stage_status(void);
void stage_poll(void);
void ota_block(const uint8_t *p,unsigned n,unsigned offset,unsigned total);
void ota_command(unsigned op,const uint8_t *p);
void ota_disconnect(void);
