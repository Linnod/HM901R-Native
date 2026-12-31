#pragma once
#include <stdint.h>

uint8_t *diagnostics(void);
void diagnostic_command(unsigned source);
void storage_report(int pending);
void storage_invalidate(void);
void storage_step(void);
