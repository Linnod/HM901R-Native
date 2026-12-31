#pragma once

// The resident driver owns the SD session even while the USB overlay runs.
typedef enum { SD_1BIT_6, SD_1BIT_24, SD_4BIT_24, SD_4BIT_48 } SdMode;
typedef struct {
    unsigned rca;
    SdMode mode;
} SdBus;

// After a width or clock failure the card must be selected again.
typedef enum { SD_PROBE_OK, SD_READ_FAILED, SD_WIDTH_FAILED, SD_CLOCK_FAILED } SdProbeResult;

enum { CARD_OSC=0x80, CARD_ERRORS=0xfdffe080u };
