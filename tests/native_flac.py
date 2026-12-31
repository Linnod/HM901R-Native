"""Second Cortex-M3 for Native FLAC. Execute the loaded image, model only DMA and LPC."""
from struct import pack, unpack_from

from tests.catalog_ota import arm, uc

BASE, SHARED = 0x01000000, 0x01004000
ACC, DMA = 0x01060000, 0x01070000
BB_LOAD = 0x0105ff80
SPAN_CYCLES = 144000


def bb_cpu():
    """Model the private SysTick with a fixed cost per completed span."""
    bb=uc.Uc(uc.UC_ARCH_ARM,uc.UC_MODE_THUMB|uc.UC_MODE_MCLASS)
    control=reload=0
    def write(u,off,n,v,ctx):
        nonlocal control,reload
        assert n==4
        if off==16:
            assert v==5 and reload==0xffffff
            control=v
        elif off==20: reload=v
        else: assert off==24 and v==0
    def read(u,off,n,ctx):
        assert control==5 and n==4 and off in (16,24)
        return control if off==16 else (-SPAN_CYCLES)&reload
    bb.mmio_map(0xe000e000,4096,read,None,write,None)
    return bb


def word(cpu, addr):
    return unpack_from('<I', cpu.mem_read(addr, 4))[0]


class FlacBB:
    def __init__(self, cpu):
        self.cpu = cpu
        self.bb = None
        self.fault = None
        cpu.hook_add(uc.UC_HOOK_MEM_READ, self.schedule, begin=SHARED, end=SHARED+32)

    def start(self):
        bb = self.bb = bb_cpu()
        bb.mem_map(0, 0x4000)
        bb.mem_write(0, bytes(self.cpu.mem_read(BASE, 0x4000)))
        bb.mem_map(SHARED, ACC-SHARED)
        bb.mem_map(ACC, 0x11000)
        sp, entry = unpack_from('<II', bb.mem_read(0, 8))
        assert sp == 0x0105ff80 and entry & 1 and entry < 0x4000
        bb.reg_write(arm.UC_ARM_REG_SP, sp)
        bb.reg_write(arm.UC_ARM_REG_PC, entry)
        for offset in (4, 28, 36):
            bb.hook_add(uc.UC_HOOK_MEM_READ, self.wait, begin=SHARED+offset, end=SHARED+offset)
        bb.hook_add(uc.UC_HOOK_MEM_WRITE, self.dma, begin=DMA+0x3a4, end=DMA+0x3a4)
        self.run()
        assert word(self.cpu, SHARED) == 0x31434c46

    def wait(self, bb, kind, addr, size, value, ctx):
        # Yield to SYS on idle, starvation or back pressure.
        if addr == SHARED+4:
            if word(bb, addr) == word(bb, SHARED+8):
                bb.emu_stop()
        elif not word(bb, SHARED+12):
            if addr == SHARED+28:
                if not word(bb, addr) and word(bb, SHARED+20)==word(bb, SHARED+24):
                    bb.emu_stop()
            else:
                slots = 2 if word(bb, SHARED+64) <= 18432 else 1
                if word(bb, SHARED+32)-word(bb, addr) >= slots:
                    bb.emu_stop()

    def schedule(self, cpu, kind, addr, size, value, ctx):
        if not self.bb or self.fault == 'stalled' or addr not in (SHARED+8, SHARED+32):
            return
        if word(cpu, SHARED+4) != word(cpu, SHARED+8):
            self.run()

    def run(self):
        bb = self.bb
        bb.mem_write(SHARED, bytes(self.cpu.mem_read(SHARED, ACC-SHARED)))
        bb.emu_start(bb.reg_read(arm.UC_ARM_REG_PC) | 1, 0x4000, count=20000000)
        self.cpu.mem_write(SHARED, bytes(bb.mem_read(SHARED, ACC-SHARED)))

    def dma(self, bb, kind, addr, size, value, ctx):
        enabled = word(bb, DMA+0x3a0)
        if enabled != 0x101 or self.fault == 'timeout':
            return
        n = word(bb, DMA+28)
        src, dst = word(bb, DMA+0x58), word(bb, DMA+8)
        assert word(bb, DMA) == ACC+0xa0 and word(bb, DMA+0x60) == ACC+0x40
        assert word(bb, DMA+0x74) == n and 0 < n <= 4088
        assert 0x01010000 <= src <= 0x01058000-n*4 and dst == 0x01058000
        assert word(bb, ACC+12) == 0xa0000003 | (n << 15)
        assert word(bb, ACC) == 0x01080108 and word(bb, ACC+4) & 0x8000
        cfg = word(bb, ACC+0x2c)
        order, shift = cfg >> 16, (cfg >> 8) & 255
        assert 3 <= order <= 32 and shift <= 15
        taps = unpack_from(f'<{order}i', bb.mem_read(ACC+0xb000, order*4))
        samples = list(unpack_from(f'<{n}i', bb.mem_read(src, n*4)))
        for i in range(order, n):
            pred = sum(a*b for a, b in zip(taps, samples[i-order:i])) >> shift
            samples[i] = ((samples[i]+pred+2**31) % 2**32)-2**31
        if self.fault == 'mismatch':
            samples[n//2] ^= 1
        bb.mem_write(dst, pack(f'<{n}i', *samples))
        bb.mem_write(DMA+0x3a0, bytes(4))
        bb.mem_write(ACC+8, pack('<I', 0x8000))
