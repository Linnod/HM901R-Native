#pragma once

// I2C1 is foreground-only. Addresses are the even address bytes on the wire.
enum { I2C_VOLUME=0x88, I2C_NACK=64 };
unsigned i2c1_blocked(void);

// Null readback requests a write. Return zero or a controller error mask.
// The startup sequence retains the raw completion flags for diagnostics.
unsigned i2c1_transfer(unsigned address, unsigned index, unsigned code,
                       unsigned *readback, unsigned *data_flags);
