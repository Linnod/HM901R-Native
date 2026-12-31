"""Selected RKNanoD registers for early Stock boot.

Addresses, fields and reset values follow local TRM v1.0, chapters 3–5, 15, 17,
19, 20 and 23. These initialize the model. The actual state after ROM is unknown.
Assume zero PLL lock and ADC conversion time. Track power rail
states without modeling core shutdown.
"""
from .timing import Clock

CRU, GRF, PMU = 0x40180000, 0x50010000, 0x50020000
GPIO0, GPIO1, GPIO2 = 0x40160000, 0x40170000, 0x50030000
ADC, WDT, UART1 = 0x400D0000, 0x40120000, 0x400B0000
USB_STATUS, VOP_TIMING = GRF + 0xE8, 0x60070008
WDT_GATE, WDT_RESET = CRU + 0xA0, CRU + 0xC4

# Name, initial value and writable bits. For this group, the high half
# of the written word enables changes to the low half.
_MASKED = {
    CRU: ('CRU_APLL_CON0', 0x4064, 0xFFFF),
    CRU + 4: ('CRU_APLL_CON1', 0x1042, 0xD1FF),
    CRU + 0x10: ('CRU_MODE_CON', 0, 0x3F31),
    CRU + 0x14: ('CRU_CLKSEL0_CON', 0x331, 0xF77F),
    CRU + 0x18: ('CRU_CLKSEL1_CON', 0x100, 0x300),
    CRU + 0x2C: ('CRU_CLKSEL6_CON', 0x1F, 0xFF),
    CRU + 0x38: ('CRU_CLKSEL9_CON', 0x707, 0xBFFF),
    GRF + 0x98: ('GRF_USBPHY_CON6', 4, 0xFFFC),
    GRF + 0xB4: ('GRF_UOC_CON1', 0, 0x067F),
    GRF + 0xB8: ('GRF_UOC_CON2', 0, 0x007F),
    GRF + 0xBC: ('GRF_IOMUX_CON', 0, 0x1EFF),
    GRF + 0xC4: ('GRF_INTER_CON0', 1, 0xF163),
    GRF + 0xCC: ('GRF_VREF_CON', 0x18, 0x7F),
}
for i, bits in enumerate((0x7DDF, 0xFFFF, 7, 0x3FF, 0x1F0F,
                          0x5F9, 0xFFFF, 0xFFFF, 0xFFFF, 0x1FF)):
    _MASKED[CRU + 0x80 + 4*i] = (f'CRU_CLKGATE{i}_CON', 0, bits)
for i, bits in enumerate((0xFFFF, 0xFFFF, 0x3EF, 0xEF)):
    _MASKED[CRU + 0xC0 + 4*i] = (f'CRU_SOFTRST{i}_CON', 4 if i == 3 else 0, bits)
for port in range(3):
    for i, letter in enumerate('ABCD'):
        base = GRF + port * 0x20 + i * 4
        _MASKED[base] = (f'GRF_GPIO{port}{letter}_IOMUX', 0, 0xFFFF)
        _MASKED[base + 0x10] = (f'GRF_GPIO{port}{letter}_PULL', 0, 0xFF)

# The remaining registers do not use high bits as a write mask.
_REGS = {
    **_MASKED,
    CRU + 8: ('CRU_APLL_CON2', 1, 0x0FFFFFFF),
    PMU + 0x0C: ('PMU_PWRDN_CON', 0, 2),
    USB_STATUS: ('GRF_SOC_USB_STATUS', 0, 0),
    VOP_TIMING: ('VOP_MCU_TIMING', 0, 0xF7FF),
    ADC: ('SARADC_DATA', 0, 0),
    ADC + 4: ('SARADC_STAS', 0, 0),
    ADC + 8: ('SARADC_CTRL', 0, 0x7F),
    WDT: ('WDT_CR', 0x0A, 0x1F),
    WDT + 4: ('WDT_TORR', 0, 0xF),
    WDT + 8: ('WDT_CCVR', 0, 0),
    WDT + 12: ('WDT_CRR', 0, 0xFF),
}
for i, base in enumerate((GPIO0, GPIO1, GPIO2)):
    _REGS[base] = (f'GPIO{i}_SWPORT_DR', 0, 0xFFFFFFFF)
    _REGS[base + 4] = (f'GPIO{i}_SWPORT_DDR', 0, 0xFFFFFFFF)
    _REGS[base + 0x50] = (f'GPIO{i}_EXT_PORT', 0, 0)


class WdtExpired(RuntimeError):
    """Stop the model at the first expiration without forcing a SYS reset."""


class Board:
    pages = tuple(sorted({addr & ~0xFFF for addr in _REGS}))

    def __init__(self, pressed=False, usb=False, adc=800):
        if not 0 <= adc <= 1023:
            raise ValueError('ADC expects a 10-bit sample')
        self.pressed, self.usb, self.adc = pressed, usb, adc
        self._reg = {addr: reset for addr, (_, reset, _) in _REGS.items()}
        self.clock = Clock()
        self.request_irq = None
        self.wdt_restarts = 0
        self._wdt_deadline = None
        self._wdt_generation = 0

    def name(self, addr):
        return _REGS[addr][0]

    def check(self, addr, size, write, value=0):
        if addr not in _REGS:
            return 'unknown-register'
        if size != 4:
            return 'unsupported-width'
        if write and not _REGS[addr][2]:
            return 'read-only'
        if WDT <= addr <= WDT + 12:
            if self._reg[WDT_GATE] & 0x8000 or self._reg[CRU + 0x80] & 0x10:
                return 'clock-gated'
            if self._reg[WDT_RESET] & 0x8000:
                return 'in-reset'
        return None

    @property
    def powerhold(self):
        # A6 controls power when configured as an output on GPIO2.
        gpio = not self._reg[GRF + 0x40] & 0x3000
        return gpio and bool(self._reg[GPIO2] & self._reg[GPIO2 + 4] & 0x40)

    @property
    def pll_hz(self):
        """APLL divider output frequency with a 24 MHz reference."""
        con0, con1, con2 = (self._reg[CRU + i] for i in (0, 4, 8))
        post1, post2, ref = (con0 >> 12) & 7, (con1 >> 6) & 7, con1 & 63
        if con1 & 0x4000 or not (post1 and post2 and ref):
            return 0
        frac = 0 if con1 & 0x1000 else con2 & 0xFFFFFF
        mult = ((con0 & 0xFFF) << 24) + frac
        return (24_000_000 * mult) // (ref * post1 * post2 << 24)

    def _wdt_current(self):
        if self._wdt_deadline is None:
            return self._reg[WDT + 8]
        # One PCLK tick takes 1, 2, 4 or 8 SYS cycles. See TRM,
        # figures 3-2 and 3-4 and p. 30. Track the number of full ticks remaining.
        left = self._wdt_deadline - self.clock.now
        return (left + self._wdt_div - 1) // self._wdt_div

    def _arm_wdt(self, count):
        self._wdt_generation += 1
        generation = self._wdt_generation
        self._wdt_deadline = None
        self._reg[WDT + 8] = count
        if not count or not self._reg[WDT] & 1 or self.check(WDT, 4, False):
            return
        self._wdt_div = 1 << ((self._reg[CRU + 0x18] >> 8) & 3)
        self._wdt_deadline = self.clock.now + count * self._wdt_div

        def expire():
            if generation == self._wdt_generation:
                self._reg[WDT + 8] = 0
                self._wdt_deadline = None
                action = 'IRQ 8' if self._reg[WDT] & 2 else 'reset'
                raise WdtExpired(f'WDT, cycle {self.clock.now}: required action {action}')

        self.clock.schedule(self._wdt_deadline, expire)

    def read(self, addr, size=4):
        if reason := self.check(addr, size, False):
            raise ValueError(f'{addr:#010x}: {reason}')
        if addr == USB_STATUS:
            return 2 if self.usb else 0
        if addr == WDT + 8:
            return self._wdt_current()
        if addr in (GPIO0 + 0x50, GPIO1 + 0x50, GPIO2 + 0x50):
            port = addr - 0x50
            outputs = self._reg[port + 4]
            a5_gpio = not self._reg[GRF + 0x40] & 0x0C00
            inputs = 0x20 if port == GPIO2 and a5_gpio and self.pressed else 0
            return (self._reg[port] & outputs) | (inputs & ~outputs)
        return self._reg[addr]

    def write(self, addr, value, size=4):
        if reason := self.check(addr, size, True, value):
            raise ValueError(f'{addr:#010x}: {reason}')
        bits = _REGS[addr][2]
        if addr in _MASKED:
            bits &= value >> 16
        old = self._reg[addr]
        new = (old & ~bits) | (value & bits)
        self._reg[addr] = new
        if addr in (CRU, CRU + 4, CRU + 8) and new != old:
            # LOCK only for an active APLL. Keep the loop at IMG 0x31404 intact.
            self._reg[CRU + 4] &= ~0x400
            if self.pll_hz:
                self._reg[CRU + 4] |= 0x400
        elif addr == ADC + 8:
            # Sample on enable or START. All channels receive the same
            # synthetic sample. Clear status by writing zero to bit 6.
            self._reg[addr] = (new & 0x2F) | (new & old & 0x40)
            if new & 8 and (not old & 8 or new & 0x10):
                self._reg[ADC] = self.adc
                self._reg[addr] |= 0x40
            # SARADC_CTRL.INT_STATUS and INT_EN, TRM p. 313. NVIC latches
            # requests even when the core cannot currently accept them.
            if self.request_irq and self._reg[addr] & 0x60 == 0x60 and old & 0x60 != 0x60:
                self.request_irq(20)
        elif addr == WDT_RESET and new & 0x8000:
            for reg in (WDT, WDT + 4, WDT + 8, WDT + 12):
                self._reg[reg] = _REGS[reg][1]
            self._arm_wdt(0)
        elif addr == WDT + 12:
            self._reg[addr] = 0
            if new == 0x76:
                self.wdt_restarts += 1
                self._arm_wdt((1 << (16 + self._reg[WDT + 4])) - 1)
        elif addr == WDT and (new ^ old) & 1:
            count = self._wdt_current()
            self._arm_wdt(count or (1 << (16 + self._reg[WDT + 4])) - 1)
        elif ((addr == WDT_GATE and (new ^ old) & 0x8000)
              or (addr == CRU + 0x80 and (new ^ old) & 0x10)
              or (addr == CRU + 0x18 and new != old)):
            # Switching the divider or clock input starts a full period.
            self._arm_wdt(self._wdt_current())


class DebugUart:
    """Immediate sink for early UART1 output. No RX, FIFO or physical line."""

    pages = (UART1,)

    def __init__(self):
        self.tx = bytearray()

    def name(self, addr):
        return {UART1: 'UART1_THR', UART1 + 0x7C: 'UART1_USR'}[addr]

    def check(self, addr, size, write, value=0):
        if addr not in (UART1, UART1 + 0x7C):
            return 'unknown-register'
        if size != 4:
            return 'unsupported-width'
        if addr == UART1 and not write:
            return 'unsupported-rx'
        if addr == UART1 + 0x7C and write:
            return 'read-only'
        return None

    def read(self, addr, size=4):
        if reason := self.check(addr, size, False):
            raise ValueError(f'{addr:#010x}: {reason}')
        return 6  # TFE | TFNF. The sink has already consumed the previous byte.

    def write(self, addr, value, size=4):
        if reason := self.check(addr, size, True, value):
            raise ValueError(f'{addr:#010x}: {reason}')
        self.tx.append(value & 0xFF)
