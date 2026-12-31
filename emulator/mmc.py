"""Internal MMC1 for the early Stock boot path. All sectors reside in memory only."""
import struct

SD, MMC = 0x60020000, 0x60030000
PREFIX, HALF = 0x2000, 0x4800
SAVE = PREFIX + 2 * HALF
REGS = {
    0: 'CTRL', 4: 'PWREN', 8: 'CLKDIV', 12: 'CLKSRC', 16: 'CLKENA', 20: 'TMOUT',
    24: 'CTYPE', 28: 'BLKSIZ', 32: 'BYTCNT', 36: 'INTMASK', 40: 'CMDARG', 44: 'CMD',
    48: 'RESP0', 52: 'RESP1', 56: 'RESP2', 60: 'RESP3', 64: 'MINTSTS', 68: 'RINTSTS',
    72: 'STATUS', 76: 'FIFOTH', 0x64: 'DEBNCE', 0x200: 'FIFO',
}


class EmptySD:
    """Controller setup only. No external card or card commands."""
    pages = (SD,)

    def __init__(self):
        self.reg = dict.fromkeys(REGS, 0)
        self.reg[72] = 4

    def name(self, addr):
        return 'SD_' + REGS[addr-SD]

    def check(self, addr, size, write, value=0):
        if size != 4 or addr-SD not in REGS or addr-SD >= 0x200:
            return 'unsupported-sd'
        if write and addr-SD == 44 and not value & (1 << 21):
            return 'command-without-card'
        if write and 48 <= addr-SD <= 72 and addr-SD != 68:
            return 'read-only'

    def read(self, addr, size):
        return self.reg[addr-SD]

    def write(self, addr, value, size):
        off = addr-SD
        if off == 0:
            value &= ~7
        elif off == 44:
            value &= 0x7FFFFFFF
        elif off == 68:
            value = self.reg[68] & ~value
        self.reg[off] = value


class Mmc:
    pages = (MMC,)
    capacity = 0x100000

    def __init__(self, board, image):
        self.board = board
        self.image = image
        self.reg = dict.fromkeys(REGS, 0)
        self.trace = None
        self.commands = []
        self.cmd = None
        self.fifo = b''
        self.position = 0
        self.output = bytearray()
        self.blocks = {}
        self.reads = []
        self.writes = []
        nano = bytearray(1024)
        struct.pack_into('<I', nano, 0, 0xFCDC8C3B)
        struct.pack_into('<H', nano, 0x202, 18)
        nano[0x20A:0x20E] = b'NANO'
        self.blocks[0x40], self.blocks[0x41] = bytes(nano[:512]), bytes(nano[512:])

    def name(self, addr):
        return 'MMC1_' + REGS[addr-MMC]

    def check(self, addr, size, write, value=0):
        off = addr-MMC
        if off not in REGS:
            return 'unknown-mmc'
        if size != 4:
            return 'bad-mmc-width'
        if write and off in (48, 52, 56, 60, 64, 72):
            return 'read-only'

    def sector(self, lba):
        if not 0 <= lba < self.capacity:
            raise ValueError(f'Outside MMC {lba:X}')
        if lba in self.blocks:
            return self.blocks[lba]
        if PREFIX <= lba < SAVE:
            off = ((lba-PREFIX) % HALF)*512
            return self.image[off:off+512]
        return b'\xFF'*512

    def read(self, addr, size=4):
        off = addr-MMC
        if off == 0x200:
            word, = struct.unpack_from('<I', self.fifo, self.position)
            self.position += 4
            return word
        if off == 0x48:
            return 4 if self.position == len(self.fifo) else 0
        if off == 0x40:
            return self.reg[0x44] & self.reg[0x24]
        return self.reg[off]

    def _signal(self, status):
        self.reg[0x44] |= status
        if self.reg[0] & 16 and self.reg[0x24] & status:
            self.board.request_irq(3)

    def _next(self):
        if self.position < len(self.fifo):
            self._signal(0x20 if len(self.fifo)-self.position > 64 else 8)
        elif self.cmd in (19, 24, 25):
            self._signal(16 if len(self.output) < self.reg[32] else 8)

    def _command(self, value):
        self.reg[44] = value & 0x7FFFFFFF
        if value & (1 << 21):  # update clocks without a card command
            return
        cmd, arg, size = value & 63, self.reg[40], self.reg[32]
        if self.trace and cmd in (17, 18, 24, 25):
            self.trace(cmd, arg, size)
        self.commands.append((cmd, arg))
        self.cmd = cmd
        self.reg[48] = 0xC0FF8000 if cmd == 1 else 0x920
        self.reg[60] = 0x10000032 if cmd == 9 else 0
        self.position, self.fifo = 0, b''
        if cmd == 8:
            data = bytearray(512)
            struct.pack_into('<I', data, 212, self.capacity)
            data[196] = 2
            for index,byte in getattr(self,'ext_csd',{}).items():
                data[index]=byte
            self.fifo = bytes(data)
        elif cmd == 14:
            self.fifo = b'\xAA\x55' + bytes(size-2)
        elif cmd in (17, 18):
            if size % 512 or size > 65536 or not size:
                raise ValueError(f'MMC size {size}')
            self.reads.append((arg, size//512))
            self.fifo = b''.join(self.sector(arg+i) for i in range(size//512))
        elif cmd not in (0, 1, 2, 3, 6, 7, 9, 12, 13, 16, 19, 24, 25):
            raise ValueError(f'MMC CMD{cmd} {arg:X}')
        self.board.clock.schedule(self.board.clock.now+512, lambda: self._signal(4))

    def write(self, addr, value, size=4):
        off = addr-MMC
        if off == 0:
            self.reg[0] = value & ~7
            if value & 2:
                self.position, self.fifo = 0, b''
                self.output.clear()
        elif off == 44:
            self._command(value)
        elif off == 0x44:
            ack = self.reg[off] & value
            self.reg[off] &= ~value
            if ack & (4 | 16 | 32) and (self.fifo or self.cmd in (19, 24, 25)):
                self.board.clock.schedule(self.board.clock.now+512, self._next)
            if ack & 8 and self.cmd in (19, 24, 25):
                if len(self.output) != self.reg[32]:
                    raise ValueError('Incomplete block on MMC')
                if self.cmd != 19:
                    lba = self.reg[40]
                    if not self.output or len(self.output) % 512 or lba + len(self.output)//512 > self.capacity:
                        raise ValueError('Invalid write bounds on MMC')
                    self.writes.append((lba, len(self.output)//512))
                    for i in range(0, len(self.output), 512):
                        self.blocks[lba+i//512] = bytes(self.output[i:i+512])
                self.output.clear()
        elif off == 0x200:
            # The driver starts filling the FIFO before issuing the write command.
            if len(self.output) >= 65536:
                raise ValueError('Excess write to FIFO')
            self.output.extend(struct.pack('<I', value))
        else:
            self.reg[off] = value


class EmmcTrace:
    """Ordered command attempts, independent of completion and logical dispatch."""
    system = (0xD000, 0x71000)  # paired player, not the default 18 MiB fixture

    def __init__(self, port, cpu, emit, *, phase, resolve=None, protected=None):
        self.cpu, self.emit = cpu, emit
        self.phase, self.resolve, self.protected = phase, resolve, protected
        self.hooks = []
        self.port = port
        if port.trace is not None:
            raise ValueError('MMC trace already installed')
        port.trace = self.command

    def close(self):
        for handle in self.hooks:
            self.cpu.hook_del(handle)
        self.hooks.clear()
        self.port.trace = None

    def location(self, pc):
        if self.resolve:
            try:
                section, img = self.resolve(pc)
                return dict(ram=pc, section=section, img=img)
            except ValueError:
                pass  # An unmapped return address must not acquire a guessed owner.
        return dict(ram=pc)

    def event(self, **fields):
        from unicorn.arm_const import UC_ARM_REG_PC, UC_ARM_REG_LR
        pc, lr = self.cpu.reg_read_batch([UC_ARM_REG_PC, UC_ARM_REG_LR])
        self.emit(dict(phase=self.phase, pc=self.location(pc),
                       resume=self.location(lr & ~1), **fields))

    def command(self, cmd, lba, size):
        count = (size + 511) // 512
        self.event(layer='MMC1', cmd=cmd, op='read' if cmd in (17, 18) else 'write',
                   lba=lba, count=count, size=size)
        if self.protected:
            lo, hi = self.protected
            if count and lba < hi and lba + count > lo:
                raise RuntimeError(f'Protected MMC1 range hit by CMD{cmd} at {lba:X}+{count:X}')

    def watch(self, pc, label):
        import unicorn as uc
        from unicorn.arm_const import UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3

        def entry(cpu, address, width, data):
            args = cpu.reg_read_batch([UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3])
            self.event(layer='entry', name=label, args=args)

        self.hooks.append(self.cpu.hook_add(uc.UC_HOOK_CODE, entry, begin=pc, end=pc))


def directory_entry(short, cluster, attr=16, size=0):
    b = bytearray(32)
    b[:11] = short.ljust(11, b' ')
    b[11] = attr
    struct.pack_into('<H', b, 20, cluster>>16)
    struct.pack_into('<HI', b, 26, cluster&65535, size)
    return bytes(b)


def long_name(txt, short):
    checksum = 0
    for ch in short:
        checksum = (((checksum&1)<<7)+(checksum>>1)+ch)&255
    txt += '\0'
    n = (len(txt)+12)//13
    raw = txt.ljust(n*13, '\uffff').encode('utf-16le')
    return b''.join(struct.pack('<B10sBBB12sH4s', i+1+(64 if i == n-1 else 0), raw[26*i:26*i+10],
                    15, 0, checksum, raw[26*i+10:26*i+22], 0, raw[26*i+22:26*i+26]) for i in reversed(range(n)))
