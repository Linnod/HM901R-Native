#pragma once
static void kick(void)
{
    if (!(REG(0x401800A0) & 0x8000) && !(REG(0x40180080) & 0x10) &&
        !(REG(0x401800C4) & 0x8000) && (REG(0x40120000) & 1))
        REG(0x4012000C) = 0x76;
}
