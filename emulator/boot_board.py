"""Peripherals for continuous Stock boot using virtual registers only."""
from collections import Counter

from .rockchip import Board, CRU, GPIO0, GPIO2, UART1

UART2, I2C, CODEC, TIMER, VOP = 0x400C0000, 0x40050000, 0x40090000, 0x400E0000, 0x60070000
PORTS = (UART1, UART2)


class BootBoard(Board):
    pages = Board.pages + PORTS + (CODEC, TIMER)

    def __init__(self):
        super().__init__()
        self.tx = {p: bytearray() for p in PORTS}
        self.extra = {}
        # Mirror only the registers in use. No display output, audio samples,,
        # external GPIO transitions or TIMER0 events.
        for base, offsets in (
            (VOP, (0, 12, 0x28, 0x2C)),
            (CRU, (0x1C, 0x30, 0x3C)),
            (TIMER, (0, 4, 16)),
            (CODEC, (0x54, 0x84, 0x88, 0x148, 0x14C, 0x160, 0x1C4, 0x1D0, 0x214)),
            *((p, (0x30, 0x38, 0x3C)) for p in (GPIO0, GPIO2)),
            *((p, (0, 4, 8, 12, 16, 0x7C, 0x88, 0x98, 0x9C, 0xA0, 0xA8)) for p in PORTS),
        ):
            self.extra.update((base+i, 0) for i in offsets)
        for port in PORTS:
            self.extra[port+8] = 0xC1  # no input character or request
            self.extra[port+0x7C] = 6  # TX is always ready

    def name(self, addr):
        if addr in PORTS and not self.extra[addr+12] & 128:
            return f'UART{PORTS.index(addr)+1}_THR'
        if addr == UART1 + 0x7C:
            return 'UART1_USR'
        return f'{addr:08X}' if addr in self.extra else super().name(addr)

    def check(self, addr, size, write, value=0):
        if addr not in self.extra:
            return super().check(addr, size, write, value)
        if size != 4:
            return 'unsupported-width'
        if write and addr & ~4095 in PORTS and addr & 4095 in (8, 0x7C):
            return 'read-only'
        if not write and addr in PORTS and not self.extra[addr+12] & 128:
            return 'no-rx'

    def read(self, addr, size=4):
        if addr in self.extra:
            return self.extra[addr]
        value = super().read(addr, size)
        if addr == GPIO0 + 0x50 and not self._reg[GPIO0+4] & 0x800:
            value |= 0x800  # SD is absent
        return value

    def write(self, addr, value, size=4):
        if addr not in self.extra:
            return super().write(addr, value, size)
        if addr in PORTS and not self.extra[addr+12] & 128:
            self.tx[addr].append(value & 255)
            return
        if addr in (CRU+0x1C, CRU+0x30, CRU+0x3C):
            mask = value >> 16
            value = (self.extra[addr] & ~mask) | (value & mask)
        elif addr == CODEC+0x54:
            value = 0  # reset complete
        elif addr in (UART1+0x88, UART2+0x88):
            if value & 1:
                for off in (0, 4, 12, 16, 0x98, 0x9C, 0xA0, 0xA8):
                    self.extra[addr-0x88+off] = 0
            value = 0
        self.extra[addr] = value


class I2c:
    """IRQ30. External targets acknowledge transfers and retain register bytes."""

    pages = (I2C,)
    initial = {0x0420, 0x0520, 0x0620, 0x0820, 0x1020, 0x7020,
               0x0142, 0x0146, 0x014A, 0x216C}

    def __init__(self, board):
        self.board = board
        self.reg = dict.fromkeys((0, 4, 8, 12, 16, 20, 24, 28, 0x100, 0x200), 0)
        self.data = {}
        self.ops = Counter()
        self.initial_reads = set()

    def name(self, addr):
        return f'I2C1+{addr-I2C:03X}'

    def _offset(self, addr, size):
        # UC_HOOK_MEM_WRITE on IPD disrupts execution after ITT in the ISR
        # (LDR at 2FCBC is skipped). Check the transaction in MMIO itself.
        if addr-I2C not in self.reg or size != 4:
            raise ValueError(f'Outside I2C1 {addr:08X}/{size}')
        return addr-I2C

    def read(self, addr, size):
        return self.reg[self._offset(addr, size)]

    def _irq(self, flag):
        self.reg[28] |= flag
        if self.reg[24] & flag:
            self.board.request_irq(30)

    def write(self, addr, value, size):
        off = self._offset(addr, size)
        flag = 0
        if off == 28:
            value = self.reg[28] & ~value
        elif off == 0:
            flag = 16 if value & 8 else 32 if value & 16 else 0
        elif off == 16:
            word = self.reg[0x100]
            if word & 255 == 0x6C:
                if value != 4 or word & 0xFFFF != 0x1D6C:
                    raise ValueError(f'Unexpected gauge TX {value} {word:08X}')
            elif value not in (2, 3, 4) or word & 255 not in (0x20, 0x42, 0x46, 0x4A, 0x88):
                raise ValueError(f'I2C1 TX {value} {word:08X}')
            key = word & 0xFFFF
            self.ops[f'W{key & 255:02X}'] += 1
            self.data[key] = (word >> 16) & ((1 << (8*(value-2)))-1)
            flag = 4
        elif off == 20:
            if value != 2:
                raise ValueError(f'I2C1 RX {value}')
            key = (self.reg[8] & 254) | ((self.reg[12] & 255) << 8)
            self.ops[f'R{key & 255:02X}'] += 1
            if key not in self.data:
                if key not in self.initial:
                    raise ValueError(f'Missing initial value for I2C1 {key:04X}')
                self.initial_reads.add(f'{key & 255:02X}/{key >> 8:02X}')
            self.reg[0x200] = self.data.get(key, 0)
            flag = 8
        elif off == 0x200:
            raise ValueError('Write to RX I2C1')
        self.reg[off] = value
        if flag:
            self.board.clock.schedule(self.board.clock.now+512, lambda: self._irq(flag))
