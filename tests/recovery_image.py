"""Cold recovery entry, virtual eMMC and FAT32 media. No host disk access."""
from pathlib import Path
import struct
import sys

ROOT = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(ROOT), str(ROOT/'local')]
import unicorn as uc
from unicorn import arm_const as arm
from emulator.mmc import SD, MMC, PREFIX
from tests.card_recovery import SLOT
from tools.build import ota
from tools.build.stock_modules import preload_layout

SIZE = 0x900000
SECTORS = SIZE // 512
assert PREFIX == 0x2000 and SLOT == SECTORS == 0x4800
WORD = struct.Struct('<I')


def card_image(data, mode, *, spc=8, partition=True, copies=1, active=0, busy_root=False):
    """Sparse FAT32 with two discontinuous root clusters and a strided file."""
    base = 0 if mode == 'super' or not partition else 2048
    total, fat = 0x20000*spc, 1024
    if busy_root and spc>=8:
        total = 0x1e00000
        fat = total//spc//128
    first = base + 32 + copies*fat
    boot = bytearray(512)
    boot[510:] = b'\x55\xaa'
    sectors = {}
    if base:
        mbr = boot.copy()
        struct.pack_into('<B3xII', mbr, 450, 12, base, total)
        sectors[0] = mbr
    if mode == 'unsupported':
        sectors[0][450] = 7
        return sectors
    boot[0] = 0xEB
    sectors[base] = boot
    struct.pack_into('<HBHB', boot, 11, 512, spc, 32, copies)
    struct.pack_into('<IIHHI', boot, 32, total, fat, 128 | active if active else 0, 0, 2)

    def link(c, nxt):
        sector = sectors.setdefault(base+32+active*fat+c//128, bytearray(512))
        WORD.pack_into(sector, c % 128 * 4, nxt)

    link(0, 0xFFFFFF8)
    link(1, 0xFFFFFFF)
    roots = [2,9]
    if busy_root:
        roots[1:1] = range(70000,70000+256//spc)
    for c,nxt in zip(roots,roots[1:]):
        link(c,nxt)
        for i in range(spc):
            sectors[first+(c-2)*spc+i] = (b'FILE    MP3'+bytes(21))*16 if busy_root else b'\xe5'*512
    link(9, 0xFFFFFFF)
    root = sectors[first+7*spc] = bytearray(512)
    if mode in ('empty', 'super'):
        return sectors
    root[:11] = b'HM901RFWIMG'
    root[11] = 0x10
    root[32:43] = root[:11]
    root[43] = 32
    struct.pack_into('<HI', root, 58, 12, len(data))
    cluster = spc*512
    for pos in range(0, len(data), cluster):
        c = 12 + 3 * (pos // cluster)
        link(c, c+3 if pos+cluster < len(data) else 0xFFFFFFF)
        for i in range(spc):
            off = pos + 512*i
            sectors[first+(c-2)*spc+i] = data[off:off+512].ljust(512, b'\0')
    if mode == 'cycle':
        link(15, 12)
    return sectors


class Port:
    """Immediate completion model. One FIFO word per CPU access."""
    def __init__(self, cpu, addr, storage, mode):
        self.sd = addr == SD
        self.sdsc = None
        if not self.sd:
            # One millisecond per TIMER0 sample, independently of host CPU time.
            self.ticks = 0
            self.release_at = None
            self.trim = []
            self.busy = 0
            self.trimmed = False
            cpu.mem_map(0x400e0000, 4096)
            cpu.hook_add(uc.UC_HOOK_MEM_READ, self.timer, begin=0x400e0008, end=0x400e0008)
        self.storage = storage
        self.mode = mode
        self.reg = [0]*256
        self.trace = None
        self.commands = []
        self.writes = []
        self.prefill = bytearray()
        self.index = self.words = 128
        self.block_count = None
        self.pending = None
        self.after_write = None
        self.selected = False
        self.width = self.high = self.source = 0
        self.profile = ''
        self.modes = set()
        cpu.mmio_map(addr, 4096, self.read, None, self.write, None)

    def timer(self, cpu, access, addr, size, value, ctx):
        assert WORD.unpack(cpu.mem_read(0x400e0010, 4))[0] == 1
        if not self.ticks:
            assert cpu.mem_read(0x400e0000, 8) == b'\xff'*8
            assert cpu.mem_read(0x4018001c, 4) == WORD.pack(0x009f0000)
            assert cpu.mem_read(0x40180080, 4) == WORD.pack(1 << 27)
            assert cpu.mem_read(0x401800a0, 4) == WORD.pack(1 << 30)
        self.ticks += 1
        if self.ticks == self.release_at:
            self.card.reg[18] &= ~512
        cpu.mem_write(addr, WORD.pack(~(self.ticks * 24000) & 0xffffffff))

    def read(self, cpu, off, size, ctx):
        if not self.sd and off == 72 and self.busy:
            self.busy -= 1
            return 512
        if off != 512:
            return self.reg[off//4]
        assert self.index < self.words and self.cmd in (6, 8, 17, 18)
        value = WORD.unpack_from(self.data, self.index*4)[0]
        self.index += 1
        if self.index == self.words:
            self.reg[17] |= 8
            if self.sd and self.cmd==18:
                self.reg[17] |= 1<<14
            self.reg[18] = 4
            if self.sdsc=='reject_prefill' and self.arg==2049 and 24 not in self.commands:
                # One stale word before the first FSInfo write.
                self.prefill += WORD.pack(0xdeadbeef)
                self.reg[18] = 1<<17
        return value

    def write(self, cpu, off, size, value, ctx):
        if off == 512:
            if self.sdsc and self.index == self.words:
                assert self.sd and self.retire and len(self.prefill) < 128
                self.prefill += WORD.pack(value)
                self.reg[18] = (len(self.prefill)//4 << 17) | (8 if len(self.prefill)==128 else 0)
                return
            assert self.index < self.words and self.cmd in (24,25)
            if self.sdsc:
                assert self.reg[17] & 16 and self.index < self.tx_limit
            WORD.pack_into(self.data, self.index*4, value)
            self.index += 1
            if self.index == self.words:
                self.reg[17] |= 8
                if self.sd:
                    assert self.cmd==24 and self.retire and self.arg in self.storage
                    self.reg[18] = 4
                    if self.arg==self.fail_write:
                        if self.sdsc == 'slow_cleanup':
                            self.fail_write = None
                        self.reg[17] |= 0x80
                        return
                    self.storage[self.arg]=bytes(self.data)
                    self.writes.append(self.arg)
                    if self.sdsc in ('late_dat0', 'stuck_dat0'):
                        # The promotion timer must still be running at DTO,
                        # before sdsc_ready takes its first timestamp.
                        assert WORD.unpack(cpu.mem_read(0x400e0010, 4))[0] == 1
                    if self.sdsc in ('late_dat0', 'stuck_dat0') and len(self.writes)==3:
                        self.reg[18] = 0xc306
                        self.clock.busy_start = self.clock.ticks
                        if self.sdsc == 'late_dat0':
                            self.clock.release_at = self.clock.ticks + 10000
                    return
                if self.cmd==25 or getattr(self,'single_write',False):
                    self.pending=self.arg
                    self.put_blocks(self.arg,bytes(self.data))
                    self.writes.extend(range(self.arg,self.arg+self.words//128))
                    return
                if hasattr(self, 'journal') and self.arg in self.journal:
                    self.journal[self.arg] = bytes(self.data)
                else:
                    self.storage[self.slot][self.pos:self.pos+512] = self.data
                self.writes.append(self.arg)
                self.pending = self.arg
                if self.after_write:
                    self.after_write(self.slot, self.pos, len(self.writes))
            return
        assert size == 4
        r = self.reg
        if self.sdsc and off == 0 and value & 2:
            self.prefill.clear()
            r[18] = 4
        if off == 68:
            r[17] &= ~value
            if self.sdsc and value==16 and self.cmd==24:
                assert self.index == self.tx_limit
                if self.index < self.words:
                    self.tx_limit += 16
                    r[17] |= 16
            if value==32 and self.cmd==18 and self.index<self.words:
                r[17]|=32 if self.words-self.index>16 else 8
            if value==16 and self.cmd==25 and self.index<self.words:
                r[17]|=16
            return
        r[off//4] = value if off else value & ~7
        if off != 44:
            return
        r[11] = value & 0x7FFFFFFF
        if value & (1 << 21):
            return
        assert r[1] == r[4] == 1 and self.index == self.words
        cmd, arg = self.cmd, self.arg = value & 63, r[10]
        if self.sdsc in ('late_dat0', 'stuck_dat0'):
            assert not r[18] & 512
        if self.sdsc and cmd in (17, 18, 24):
            assert self.block_len == 512 and arg % 512 == 0
            assert arg + r[8] <= 1 << 30 and not self.width and not self.high
            arg = self.arg = arg // 512
        if cmd:
            assert r[6] == self.width
        if self.width and cmd in (8, 17, 18, 24, 25):
            assert r[2] in (0, 2)
            rate = 48 if self.source in (2,5) else 24
            assert rate == 24 or self.high
            self.modes.add((8 if self.width == 65536 else 4, rate))
        if not self.sd and self.trace and cmd in (17, 18, 24, 25):
            self.trace(cmd, arg, r[8])
        self.commands.append(cmd)
        r[17], r[12] = 4, 0x900
        if self.block_count is not None:
            assert cmd in (18,25)
        if cmd == 0:
            assert value & 0x8000 and r[2] == 30
            self.width = self.high = 0
            self.block_len = None
            self.selected = False
        elif cmd == 6:
            assert self.selected and not self.pending
            if self.sd:
                if value & 512:
                    assert arg in (0x00fffff1, 0x80fffff1) and r[7]==r[8]==64
                    self.index, self.words, self.data, r[18] = 0, 16, bytearray(64), 0
                    if self.profile != 'standard':
                        self.data[13] = 2
                    if arg >> 31:
                        self.high = self.data[16] = int(self.profile != 'bad_hs')
                else:
                    assert self.commands[-2] == 55 and arg in (0, 2)
                    if arg and self.profile == 'narrow':
                        r[12] |= 1<<22
                    else:
                        self.width = arg//2
                        if arg and self.profile == 'lost_width_ack':
                            r[17] |= 0x100
            else:
                assert arg >> 24 == 3 and not arg & 255
                index, field = (arg>>16)&255, (arg>>8)&255
                if index == 183:
                    assert field in (0,1,2)
                    if (field and self.profile=='narrow') or (field==2 and self.profile=='four'):
                        r[12] |= 1<<22
                        return
                    self.width = 65536 if field==2 else field
                else:
                    assert index==185 and field in (0,1)
                    if field and self.profile=='bad_hs':
                        r[12] |= 1<<22
                        return
                    self.high=field
                self.pending='switch'
        elif cmd == 8 and self.sd:
            assert arg == 0x1AA
            if self.mode in ('absent', 'fallback', 'no_probe') or self.sdsc == 'legacy':
                r[17] = 0x104
            else:
                r[12] = arg
        elif cmd == 55:
            assert self.sd
            r[12] = 32
            if self.mode in ('absent', 'fallback', 'no_probe'):
                r[17] = 0x104
        elif cmd in (1, 41):
            assert (cmd == 41) == self.sd
            if self.sd:
                assert self.commands[-2] == 55
            r[12] = 0xC0FF8000
            if self.sdsc:
                assert arg == (0x00FF8000 if self.sdsc == 'legacy' else 0x40FF8000)
                r[12] = 0x80FF8000
        elif cmd == 16:
            assert self.sdsc and self.selected and arg == 512
            self.block_len = arg
            if self.sdsc == 'bad_length':
                r[12] |= 1 << 29
        elif cmd == 3:
            r[12] = 0x12340000 if self.sd else 0x900
        elif cmd in (7, 9):
            assert arg == (0x12340000 if self.sd else 0x10000)
            self.selected = cmd == 7
            capacity = getattr(self,'sd_capacity',0x200000)//1024-1
            r[15], r[14], r[13] = 1 << 30, capacity >> 16, (capacity & 65535) << 16
            if self.sdsc and cmd == 9:
                # 1 GiB CSD v1 with 1024-byte native blocks, or 512 for SD 2.0.
                length = 10 if self.sdsc == 'legacy' else 9
                size = (1 << (30 - length - 9)) - 1
                csd = (length << 80) | (size << 62) | (7 << 47)
                r[12:16] = struct.unpack('<4I', csd.to_bytes(16, 'little'))
                if self.sdsc == 'bad_csd':
                    r[15] = 1 << 30
        elif cmd in (35, 36, 38):
            assert not self.sd and self.selected and not self.pending and not self.writes
            pair = (cmd, arg)
            assert pair == ((35, 0xd000), (36, 0x70fff), (38, 1))[len(self.trim)]
            self.trim.append(pair)
            if self.mode == f'r1_{cmd}':
                r[12] |= 1 << 22
            elif self.mode == 'trim_irq' and cmd == 38:
                r[17] |= 0x80
            elif cmd == 38:
                self.busy = 70000 if self.mode == 'trim_timeout' else 800
                self.pending = 'trim'
                if hasattr(self, 'on_trim'):
                    self.on_trim(cpu)
        elif cmd==13 and self.sd:
            assert self.selected and arg==0x12340000 and not self.pending
            if self.mode in ('absent','replaced') or (self.sdsc == 'lost_session' and self.commands.count(13)==1):
                r[17]=0x104
            elif self.sdsc == 'slow_cleanup' and self.commands[-2] == 24:
                r[12] = 0xe00  # Still programming after DTO.
            elif self.sdsc == 'delayed_status' and self.writes:
                # The sector is already on the card. Do not repeat CMD24.
                if self.commands[-2] == 24:
                    r[17] = 0x104 if len(self.writes) == 1 else 0x44
                elif self.commands[-3] == 24:
                    r[12] = 0x800  # TRAN without READY_FOR_DATA
            elif self.sdsc == 'stuck_program' and self.writes:
                r[12] = 0xe00
            elif self.sdsc == 'protected' and self.writes:
                r[12] |= 1 << 26  # WP_VIOLATION
        elif cmd==23:
            assert self.selected and not self.sd and not self.pending
            assert arg in (16,0x80000001)
            if self.mode=='reject_count':
                r[12]|=1<<22
            else:
                self.block_count=arg
        elif self.sd and cmd==18:
            assert self.selected and (getattr(self,'native_sd',False) and r[2]==0 or
                                      getattr(self,'installer_sd',False) and r[2]==(0 if self.width else 2))
            assert (value&0x1600)==0x1200 and r[7]==512 and 1024<=r[8]<=16384 and not r[8]%512
            self.max_sd_read=max(getattr(self,'max_sd_read',0),r[8])
            if self.profile=='bad_hs_burst' and self.source==5:
                r[17]|=0x80
                return
            if getattr(self,'reject_burst',False):
                r[17]|=0x80
                self.reject_burst=False
                return
            self.words=r[8]//4
            self.index=0
            r[18]=0
            r[17]|=32
            self.data=b''.join(self.storage.get(arg+i,bytes(512)) for i in range(r[8]//512))
        elif cmd in (18,25):
            assert not self.sd and self.commands[-2]==23
            count=self.block_count
            self.block_count=None
            assert count==16 or (cmd==25 and count==0x80000001)
            assert not (value & (1<<12)) and value & 512
            assert bool(value & 1024)==(cmd==25)
            assert r[2]==(0 if self.width else 2) and r[7]==512 and r[8]==512*(count&65535)
            self.words=r[8]//4
            self.index=r[18]=0
            r[17] |= 32 if cmd==18 else 16
            self.data=self.get_blocks(arg,16) if cmd==18 else bytearray(r[8])
            assert len(self.data)==r[8]
        elif cmd in (8, 17, 24):
            self.words=128
            assert self.selected and (r[2]==2 or (not r[2] and
                   (self.width or (self.sd and getattr(self,'native_sd',False)))))
            assert r[7] == r[8] == 512 and value & 512
            assert bool(value & 1024) == (cmd == 24)
            self.index = 0
            r[18] = 0
            if self.sd:
                assert cmd == 17 or (cmd == 24 and getattr(self,'retire',False))
                if self.sdsc == 'slow_cleanup' and cmd == 17 and self.commands[-3:] == [13,13,17]:
                    self.index = self.words
                    r[17] = 0x84  # First readback fails.
                    return
                self.data = self.storage[arg] if cmd==17 else bytearray(512)
                if self.sdsc and cmd==24:
                    assert len(self.prefill)==128 and value==0xa0002758
                    if self.sdsc=='reject_prefill' and self.commands.count(24)==1:
                        self.index = self.words
                        r[18] = (32<<17) | 8
                        r[17] = 0x104
                        return
                    self.data[:128] = self.prefill
                    self.prefill.clear()
                    self.index, self.tx_limit = 32, 48
                    r[18] = 16<<17
                    r[17] |= 16
                elif self.sdsc and cmd==17:
                    assert not self.prefill
                if self.width and cmd==17 and (self.profile=='bad_wide_data' or
                                               self.profile=='bad_hs_data' and self.source==5):
                    self.data=bytes([self.data[0]^1])+self.data[1:]
            elif cmd == 8:
                self.data = bytearray(512)
                WORD.pack_into(self.data, 212, 0xE90000 if self.mode != 'capacity' else 0x100000)
                self.data[33] = int(self.mode == 'cache')
                self.data[192] = 7
                self.data[185] = self.high
                self.data[196] = 0 if self.profile=='standard' else 2
                self.data[231] = 0 if self.mode == 'unsupported_trim' else 0x55
                for i,x in getattr(self,'ext_csd',{}).items():
                    self.data[i]=x
            elif cmd==24 and getattr(self,'single_write',False):
                self.data=bytearray(512)
            elif hasattr(self,'journal') and arg in self.journal:
                self.data = bytearray(self.journal[arg])
            elif arg >= PREFIX + 2*SLOT and hasattr(self, 'scan_read'):
                assert cmd == 17
                self.data = self.scan_read(arg)
                if self.data is None:
                    self.index = 128
                    r[17] |= 0x80
            else:
                self.slot, sector = divmod(arg - PREFIX, SLOT)
                assert self.slot in (0, 1) and sector < SECTORS
                self.pos = sector*512
                self.data = self.storage[self.slot][self.pos:self.pos+512]
                if cmd == 24 and self.mode == 'write_error':
                    self.index = 128
                    r[17] |= 0x80
        else:
            assert cmd in (2, 13)
            if cmd == 13:
                assert self.pending is not None and arg == 1 << 16
                if self.pending == 'trim':
                    assert not self.busy
                    if self.mode == 'trim_status':
                        r[12] |= 1 << 19
                    else:
                        self.trimmed = True
                self.pending = None


RED, GREEN = 1 << 23, 1 << 25
TRIM = [(35, 0xd000), (36, 0x70fff), (38, 1)]


def card_bursts(cpu, sd, sym, record):
    """Run the first auto-stop through the FIFO, accelerate subsequent reads."""
    if 'card_group' not in sym:
        return
    sd.installer_sd = True
    def group(u, address, size, ctx):
        lba, count, ptr = u.reg_read_batch((arm.UC_ARM_REG_R0, arm.UC_ARM_REG_R1, arm.UC_ARM_REG_R2))
        assert 1 < count <= 16
        record(count)
        if not getattr(sd, 'max_sd_read', 0):
            return
        data = b''.join(sd.storage.get(lba+i, b'') for i in range(count))
        if len(data) == count*512:
            u.mem_write(ptr, data)
        u.reg_write(arm.UC_ARM_REG_R0, int(len(data) == count*512))
        u.reg_write(arm.UC_ARM_REG_PC, u.reg_read(arm.UC_ARM_REG_LR))
    addr = sym['card_group'] & ~1
    cpu.hook_add(uc.UC_HOOK_CODE, group, begin=addr, end=addr)


def update_clocks(cpu, sd, mmc, profile):
    """Drive TIMER0 and SysTick independently and check both masked CLKSEL fields."""
    sd.profile = mmc.profile = profile
    counts = iter((0xffffff, 0xffffff-48000, 0xffffff, 0xffffff-288000))
    def clock(u, access, addr, n, value, ctx):
        if addr == 0xe000e018:
            u.mem_write(addr, WORD.pack(next(counts)))
        elif addr == 0x40180004:
            if profile != 'no_lock':
                assert u.mem_read(0x40180000,4)==WORD.pack(0xffff1090)
                u.mem_write(addr,WORD.pack(0x11ff1486))
        else:
            assert value >> 16 in (0x9f,0x9f00)
            port = sd if value >> 16 == 0x9f else mmc
            port.source = (value >> (0 if port.sd else 8)) & 255
            assert port.source in (5,128)
            if port.source == 5:
                assert port.high and port.width and not port.reg[4]
                assert u.mem_read(0x40180010,4)==WORD.pack(0x10001)
                assert u.mem_read(0x40180014,4)==WORD.pack(0xffff1001)
                assert port.sd or port.width in (1,65536)
    return [cpu.hook_add(uc.UC_HOOK_MEM_WRITE if addr==0x40180030 else uc.UC_HOOK_MEM_READ,
                         clock,begin=addr,end=addr)
            for addr in (0x40180030,0x40180004,0xe000e018)]


class InstalledPreboot:
    """Recreate the preload state of an installed Native ELF, without an IMG."""

    def __init__(self, raw):
        from tests.native_reference import LOADER, verify_loader
        from tools.build import compiler
        verify_loader(LOADER, raw)
        elf = compiler.read_elf(raw)
        self.sym = {s.name: s['st_value'] for s in elf.get_section_by_name('.symtab').iter_symbols()}
        self.identity = LOADER['identity']
        stub = elf.get_section_by_name('.text')
        assert self.sym['identity'] == stub['sh_addr'] and stub.data()[:4] == bytes(4)
        self.stub = WORD.pack(self.identity) + stub.data()[4:]
        self.resident = elf.get_section_by_name('.resident').data()

    def preload(self, cpu):
        sp, pc = 0x03004000, self.sym['Reset_Handler']
        cpu.mem_write(self.sym['identity'], self.stub)
        cpu.mem_write(self.sym['resident_src'], self.resident)
        cpu.mem_write(sp, struct.pack('<57I', sp, pc, *([self.sym['early_fault']]*55)))
        return sp, pc, sp


def machine_model(image, slots, card, vector, mode):
    u = uc.Uc(uc.UC_ARCH_ARM, uc.UC_MODE_THUMB | uc.UC_MODE_MCLASS)
    u.mem_map(0x03000000, 0xA0000)
    for addr in (0xE000E000, 0x40120000, 0x40180000, 0x50010000, 0x50020000):
        u.mem_map(addr, 4096, uc.UC_PROT_READ | uc.UC_PROT_WRITE)
    if isinstance(image, InstalledPreboot):
        assert vector == '0B'
        sp, pc, vtor = image.preload(u)
    else:
        layout = preload_layout(image, compact=len(image) == 0x6004)
        for span in layout['spans'].values():
            start, off = span['ram'], span['img']
            n = span['end'] - start
            u.mem_write(start, b'\xA5'*n if off is None else image[off:off+n])
        sp, pc = layout['vectors'][vector].values()
        vtor = layout['spans'][vector]['ram']
    u.mem_write(0x40120000, WORD.pack(1))
    sd = Port(u, SD, card_image(card, mode), mode if card else 'absent')
    mmc = Port(u, MMC, slots, mode)
    sd.clock, mmc.card = mmc, sd
    u.reg_write(arm.UC_ARM_REG_SP, sp)
    u.mem_write(0xE000ED08, WORD.pack(vtor))
    return u, sd, mmc, sp, pc


def cold(image, sym, card, mode, *, banks=None, snapshots=None, system=None, self_update=False,
         profile='normal', sdsc=None, deferred_cleanup=False, card_after=None, legacy_led=False):
    """Run Reset_Handler with fresh RAM. Accelerate bulk 512-byte I/O only.
    Start, busy, TRIM, status and selected descriptor commands use the FIFO.
    """
    from tools.full_ota import START, END
    from time import perf_counter

    if banks is None:
        banks = [bytearray(image[:-4]) for _ in range(2)]
    if system is None:
        system = {k: b'!'*512 for k in (0xcfff, 0xd000, START, END-1, 0x70fff, 0x71000, 0xe8ffff)}
    if mode == 'no_source':
        for bank in banks:
            bank[ota.recovery.START] ^= 1
    original = list(map(bytes, banks))
    before = system.copy()
    cpu, sd, mmc, sp, pc = machine_model(image, banks, card, '0A' if mode == 'other' else '0B', mode)
    sd.sdsc = sdsc
    assert 'resident_start' in sym
    update_clocks(cpu,sd,mmc,profile)
    directory = 2048+32+1024+7*8
    sd.retire = not deferred_cleanup
    sd.fail_write = directory if mode == 'cleanup_error' else None
    assert pc == sym['Reset_Handler']
    for addr in (0x50030000, 0x40160000):
        cpu.mem_map(addr, 4096)
    unrelated = 0x81002041
    cpu.mem_write(0x40160000, WORD.pack(unrelated | RED | GREEN))
    cpu.mem_write(0x40160004, WORD.pack(unrelated))
    events, leds, reads, writes = [], [], [0, 0], []
    kicks = 0
    target = card[:-4]
    # A compact update owns only the prefix. Check every preserved tail byte.
    targets = [target + b[len(target):] for b in original]
    state = ['lite' if b.startswith(image[:-4]) else 'target' if b == t else 'incomplete'
             for b, t in zip(banks, targets)]
    changed = [[i for i in range(16, len(target)//512, 16)
                if b[512*i:512*i+8192] != target[512*i:512*i+8192]] for b in original]
    first_commit = 32 + 16*len(changed[1])
    checkpoints = (1, 17, first_commit-15, first_commit-1, first_commit)

    def watch(u, access, addr, size, value, ctx):
        nonlocal kicks
        if addr == 0x50030000:
            if not (value & 64):
                assert events == [8] and not leds[-1][1]
                events.append('off')
                u.emu_stop()
        elif addr == 0x4012000c:
            assert value == 0x76
            kicks += 1
        elif addr == 0x40160000:
            assert value & ~(RED | GREEN) == unrelated
            leds.append((mmc.ticks, ~value & (RED | GREEN)))
        elif addr == 0xe000ed0c:
            if value != 0x05fa0004:
                return
            events.append('reset')
            u.emu_stop()
        elif value:
            events.append(value)
            if value not in (1, 8):
                u.emu_stop()

    for addr in (0x4012000c, 0x40160000, sym['outcome'], 0xe000ed0c, 0x50030000):
        cpu.hook_add(uc.UC_HOOK_MEM_WRITE, watch, begin=addr, end=addr)

    def cut(u):
        events.append('cut')
        u.emu_stop()

    def trim(u):
        assert not self_update, 'preboot updates must never trim Lite Storage'
        assert mmc.trim == TRIM and not writes and banks == original
        assert reads[0] >= SECTORS and reads[1] >= (len(image)-4)//512  # Both a complete file and a surviving bank.
        # A cut during busy may lose only a subset. This is ordinary
        # TRIM with the tested zero read value, never secure erasure.
        for key in system:
            if 0xd000 <= key < 0x71000:
                system[key] = bytes(512)
                if mode == 'during' and key == START:
                    return cut(u)
    mmc.on_trim = trim

    def check_write():
        if self_update:
            assert not mmc.trimmed and not mmc.trim and 38 not in mmc.commands
        else:
            assert mmc.trimmed and mmc.trim == TRIM
        if not writes and mode not in ('reject', 'repeat'):
            fast = profile not in ('standard','bad_hs','no_lock','narrow')
            assert sd.reg[6] == (0 if sdsc or profile=='narrow' else 1)
            assert mmc.reg[6] == (0 if profile=='narrow' else 1 if profile=='four' else 65536)
            assert mmc.source == (5 if fast else 128)
            assert sd.source == (128 if sdsc else mmc.source)

    def written(slot, pos, number):
        check_write()
        assert state[slot ^ 1] in ('lite', 'target')
        writes.append(PREFIX + slot*SLOT + pos//512)
        if mode == 'descriptor_error' and len(writes) == first_commit-15:
            assert slot == 1 and pos == 512
            banks[slot][pos] ^= 1
        if pos:
            assert state[slot] == 'incomplete'
        elif banks[slot][:512] == b'\xff'*512:
            state[slot] = 'incomplete'
        else:
            assert banks[slot] == targets[slot]
            state[slot] = 'target'
        if snapshots is not None and len(writes) in checkpoints:
            snapshots[len(writes)] = ([b.copy() for b in banks], system.copy())

    mmc.after_write = written
    regs = (arm.UC_ARM_REG_R0, arm.UC_ARM_REG_R1, arm.UC_ARM_REG_R2, arm.UC_ARM_REG_R3)
    bursts = [0, 0]
    before_first_write = []
    card_groups = 0
    def record(count):
        nonlocal card_groups
        card_groups += 1
        reads[0] += count
    card_bursts(cpu, sd, sym, record)

    def mirror_block(lba, count, data=None):
        slot, sector = divmod(lba - PREFIX, SLOT)
        assert slot in (0, 1) and count == 16 and sector % count == 0
        pos = sector*512
        if data is None:
            reads[1] += count
            bursts[0] += 1
            chunk = bytes(banks[slot][pos:pos+8192])
            if mode == 'copy_error' and slot == 1 and sector == changed[0][0] and state[0] == 'incomplete':
                chunk = bytes([chunk[0] ^ 1])+chunk[1:]
            return chunk
        check_write()
        assert sector and len(data) == 8192
        bursts[1] += 1
        banks[slot][pos:pos+8192] = data
        for i in range(count):
            written(slot, pos+i*512, len(writes)+1)

    mmc.get_blocks = mirror_block
    mmc.put_blocks = lambda lba, data: mirror_block(lba, 16, data)

    boot_log = {}
    def transfer(u, addr, n, ctx):
        host, cmd, lba, ptr = u.reg_read_batch(regs)
        if cmd in (18, 25):
            assert host == MMC and PREFIX <= lba < PREFIX + 2*SLOT
            # Run the first read and write through the controller FIFO.
            if not bursts[cmd == 25]:
                return
            if cmd == 18:
                u.mem_write(ptr, mirror_block(lba, 16))
            else:
                mirror_block(lba, 16, bytes(u.mem_read(ptr, 8192)))
            u.reg_write(arm.UC_ARM_REG_R0, 1)
            u.reg_write(arm.UC_ARM_REG_PC, u.reg_read(arm.UC_ARM_REG_LR))
            return
        if cmd not in (17, 24):
            return
        ok = 1
        if host == SD:
            if cmd == 24:
                assert sd.retire and banks == targets and not events
                assert mmc.trimmed == (not self_update)
                return
            assert cmd == 17
            reads[0] += 1
            if (mode == 'card_read' and reads[0] == 3000) or lba not in sd.storage:
                ok = 0
            else:
                u.mem_write(ptr, bytes(sd.storage[lba]))
        elif 0xe7e000 <= lba < 0xe80000:
            assert cmd in (17,24)
            if cmd==24:
                assert int.from_bytes(u.mem_read(sym["journal_target"],4),"little")==lba
                boot_log[lba]=bytes(u.mem_read(ptr,512))
            else:
                u.mem_write(ptr,boot_log.get(lba,bytes(512)))
        elif lba >= START:
            assert START <= lba < END and cmd == 17
            u.mem_write(ptr, system.get(lba, bytes(512)))
        else:
            slot, sector = divmod(lba - PREFIX, SLOT)
            assert slot in (0, 1)
            pos = sector * 512
            if cmd == 17:
                reads[1] += 1
                if mode == 'mirror_read' and reads[1] == 400:
                    ok = 0
                else:
                    data = bytes(banks[slot][pos:pos+512])
                    if mode == 'copy_error' and slot == 1 and sector == 16 and state[0] == 'incomplete':
                        data = bytes([data[0] ^ 1])+data[1:]
                    u.mem_write(ptr, data)
            else:
                check_write()
                if not writes:
                    before_first_write.append(reads[1])
                if mode == 'after':
                    return cut(u)
                if mode == 'write_error' or sector < 16:
                    # Include real on-controller descriptor writes and CMD13.
                    return
                banks[slot][pos:pos+512] = u.mem_read(ptr, 512)
                written(slot, pos, len(writes)+1)
        u.reg_write(arm.UC_ARM_REG_R0, ok)
        u.reg_write(arm.UC_ARM_REG_PC, u.reg_read(arm.UC_ARM_REG_LR))

    addr = sym['transfer'] & ~1
    cpu.hook_add(uc.UC_HOOK_CODE, transfer, begin=addr, end=addr)
    if mode == 'before':
        addr = 0x6003002c
        def before_trim(u, access, addr, size, value, ctx):
            if value & 63 == 36:
                cut(u)
        cpu.hook_add(uc.UC_HOOK_MEM_WRITE, before_trim, begin=addr, end=addr)

    start = perf_counter()
    cpu.emu_start(pc, 0x0307a606, timeout=180000000)
    assert kicks and bool(cpu.mem_read(0x50030000, 1)[0] & 64) == (mode!='cleanup_error')
    if card_after is not None:
        card_after.update(sd.storage)
    if sd.retire and mode in ('restore', 'other', 'retry'):
        assert sd.writes[0] == directory and sd.storage[directory][32] == 0xe5
        assert not any(WORD.unpack_from(sd.storage[2080+c//128], c%128*4)[0]
                       for c in range(12, 12+3*((len(card)+4095)//4096), 3))
    else:
        assert not sd.writes
    assert all(system[k] == v for k, v in before.items() if not 0xd000 <= k < 0x71000)
    colors = [v for _, v in leds]
    assert colors[0] == 0
    if self_update:
        check_write()
        assert system == before
    if self_update and mode in ('reject', 'repeat'):
        assert events == [6] and not writes and banks == original, (mode, events)
    elif mode in ('restore', 'other', 'retry'):
        assert events == [1, 'reset'] and banks == targets
        assert not sd.width and not mmc.width and not mmc.high
        assert sd.source == mmc.source == 128 and sd.reg[2]==mmc.reg[2]==2
        assert not WORD.unpack(cpu.mem_read(0x40180010,4))[0]&1
        if not self_update:
            assert mmc.trim == TRIM and mmc.trimmed
            assert all(not any(v) for k, v in system.items() if 0xd000 <= k < 0x71000)
        expected = []
        for slot in (1, 0):
            if original[slot] != targets[slot]:
                first = PREFIX + slot*SLOT
                expected.extend(range(first, first+16))
                for sector in changed[slot]:
                    expected.extend(range(first+sector, first+sector+16))
                expected.extend(range(first+1, first+16))
                expected.append(first)
        assert writes == expected
        i = colors.index(RED)
        if len(card) == 0x6004:
            assert self_update and colors[1] == GREEN and colors[i+1] == GREEN
        else:
            assert colors[1:4] == [GREEN, 0, GREEN]
            assert colors[i:i+4] == [RED, GREEN, RED, GREEN]
        if legacy_led or deferred_cleanup:
            assert colors[-1] == GREEN and 2000 <= mmc.ticks-leds[-1][0] <= 2001
        else:
            assert colors[-2:] == [GREEN, 0]
            assert 2000 <= leds[-1][0]-leds[-2][0] <= 2001
    elif mode == 'cleanup_error':
        assert events == [8, 'off'] and colors[-9:] == [RED, 0]*4+[0]
        assert 2000 <= leds[-8][0]-leds[-9][0] <= 2002
        assert banks == targets and sd.storage[directory][32:43] == b'HM901RFWIMG'
    elif mode == 'descriptor_error':
        assert events == [3] and colors[-6:] == [RED, 0]*3
        assert banks[0] == original[0] and banks[1][:512] == bytes([255])*512
        assert len(writes) == first_commit-15
    elif mode == 'copy_error':
        assert events == [3] and colors[-6:] == [RED, 0]*3
        assert banks[1] == targets[1] and banks[0][:512] == bytes([255])*512
        assert len(writes) == first_commit + 16
    elif mode in ('before', 'during', 'after'):
        assert events == ['cut']
        assert mmc.trimmed == (mode == 'after')
        assert (38 in mmc.commands) == (mode != 'before')
        assert not writes and banks == original
    elif mode.startswith('r1_') or mode.startswith('trim_') or mode in ('unsupported_trim', 'write_error'):
        assert events == [3] and colors[-6:] == [RED, 0]*3
        if mode == 'unsupported_trim':
            assert not mmc.trim
        elif mode.startswith('r1_'):
            assert mmc.trim[-1][0] == int(mode[3:])
        else:
            assert mmc.trim == TRIM
        assert mmc.trimmed == (mode == 'write_error')
        assert not writes and banks == original
        if mode == 'trim_timeout':
            assert mmc.ticks >= 60000 and kicks >= 29000 and colors.count(RED) > 40
    else:
        assert not events and cpu.reg_read(arm.UC_ARM_REG_PC) == 0x0307a606, (mode, events)
        assert cpu.mem_read(0x0307a672, 2) == b'\x02\xe0'
        assert cpu.mem_read(0x40160004, 4) == WORD.pack(unrelated)
        assert not mmc.trim and not writes and banks == original and system == before
        assert colors[-7:] == [RED, 0]*3 + [0], (mode, leds[-10:])
        for i in range(-7, -2):
            assert 80 <= leds[i+1][0]-leds[i][0] <= 82
        events.append('main')
    return dict(events=events, trim=mmc.trim, writes=len(writes), reads=reads,
                sd_modes=sorted(sd.modes),mmc_modes=sorted(mmc.modes),
                sd_writes=len(sd.writes), first_commit=first_commit,
                transfer_bytes=512*(sum(reads)+len(writes)+len(sd.writes)),
                mirror_blocks=bursts, before_first_write=before_first_write, card_groups=card_groups,
                watchdog=kicks, led_events=len(leds), host_seconds=round(perf_counter()-start, 3))
