#pragma once
/* MAX17262R registers exported in the Player API v1 battery report. */

enum {
    MAX_STATUS = 0x00, MAX_REPCAP = 0x05, MAX_REPSOC = 0x06,
    MAX_AGE = 0x07, MAX_TEMP = 0x08, MAX_VCELL = 0x09,
    MAX_CURRENT = 0x0a, MAX_AVGCURRENT = 0x0b, MAX_FULLCAPREP = 0x10,
    MAX_TTE = 0x11, MAX_FULLSOCTHR = 0x13, MAX_CYCLES = 0x17,
    MAX_DESIGNCAP = 0x18,
    MAX_AVGVCELL = 0x19, MAX_CONFIG = 0x1d, MAX_ICHGTERM = 0x1e,
    MAX_TTF = 0x20, MAX_DEVNAME = 0x21, MAX_FULLCAPNOM = 0x23,
    MAX_DIETEMP = 0x34,
    MAX_VEMPTY = 0x3a, MAX_FSTAT = 0x3d, MAX_TIMER = 0x3e, MAX_TIMERH = 0xbe, MAX_QH = 0x4d,
    MAX_VFOCV = 0xfb, MAX_VFSOC = 0xff,
};

extern const unsigned char battery_registers[25];

/* Return a raw word or a negative I2C error mask. */
int gauge_word(unsigned reg);

/* Call only on a ready gauge from the foreground battery poll. */
void gauge_temperature_start(void);
