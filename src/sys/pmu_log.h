#pragma once
/* Never wake a bank just to log. Check bridge, clocks, resets and mapping. */
static inline int log_ram_ready(void)
{
    return !((REG(0x40180080)&0x2040) || (REG(0x401800a0)&1) ||
        (REG(0x40180094)&0x1c9) || (REG(0x401800cc)&0x28) ||
        (REG(0x50020010)&1) || (REG(0x50020014)&1) || (REG(0x50020080)&5) ||
        (REG(0x500100c4)&0x100));
}
