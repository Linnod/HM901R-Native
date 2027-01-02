#pragma once
#include <stdint.h>

uint8_t *diagnostics(void);
void diagnostic_command(unsigned source,unsigned cursor);
void journal_poll(unsigned now);
void storage_report(int pending);
void storage_invalidate(void);
void storage_step(void);
