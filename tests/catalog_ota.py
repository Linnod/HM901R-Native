"""Virtual A/B storage and Thumb handoff for the Native preboot."""
from collections import Counter
from struct import pack_into
from time import perf_counter

from tests.recovery_image import InstalledPreboot, MMC, WORD, arm, uc, card_bursts, machine_model, update_clocks
from tools import full_ota as wire
from tools.full_ota import A, B, STAGE, START, END


class Disk:
    def __init__(self,image):
        self.boot_log = {}
        self.area = bytearray((END-START)*512)
        self.writes = []
        self.fail = None
        if isinstance(image, InstalledPreboot):
            # Already provisioned. The eMMC speed probe repeats one sector read.
            self.banks = [bytes(range(256))*2]*2
            pack_into('<4I', self.area, 0, wire.MAGIC, wire.FAMILY, END, image.identity)
            pack_into('<I', self.area, 508, image.identity ^ 0xffffffff)
        else:
            self.banks = [bytearray(image[:-4]),bytearray(image[:-4])]

    def io(self,lba,data=None):
        assert START<=lba<END,hex(lba)
        pos = (lba-START)*512
        if data is not None:
            assert len(data)==512
            self.writes.append(lba)
            self.area[pos:pos+512] = data
            if lba==self.fail:
                self.area[pos] ^= 1
        return bytes(self.area[pos:pos+512])


RED, GREEN = 1 << 23, 1 << 25
LEDS = RED | GREEN
BOOT = 0x0301de00


def boot(image, sym, disk, card=b'', *, fixture=None, fail_sd=None, sdsc=None,
         fail_read=None, handoff, vector='0B', native_stop, fifo=False, retained=None, retained_addr=0x0301dc00, fail_sd_write=None, pending_log=None):
    """Cold entry. Run FAT, CRC, selection, reconstruction and handoff in Thumb.
    Only the block transfer boundary is accelerated for repeated cold cuts.
    fifo=True also exercises CMD23, CMD18, CMD25 and write status in the controller.
    """
    u, sd, mmc, sp, pc = machine_model(image, disk.banks, card, vector, 'ok')
    sd.sdsc = sdsc
    if pending_log is not None:
        u.mem_write(0x0309ee00, pending_log)
    if retained is not None:
        u.mem_write(retained_addr,retained)
    u.mem_map(0x50030000, 4096)
    u.mem_map(0x40160000, 4096)
    if fixture is not None:
        sd.storage = fixture
        sd.sd_capacity = 0x2000000
    assert "resident_start" in sym
    sd.retire = True
    clocks = update_clocks(u,sd,mmc,'normal')
    sd.fail_write = fail_sd_write
    lights, watchdog = [], 0
    disk.led_trace = []
    sentinel = 0x10045
    u.mem_write(0x40160000, WORD.pack(LEDS | sentinel))

    def led(cpu, access, addr, size, value, ctx):
        assert value & ~LEDS == sentinel
        lights.append(LEDS ^ (value & LEDS))
        disk.led_trace.append((mmc.ticks, lights[-1]))

    def kick(cpu, access, addr, size, value, ctx):
        nonlocal watchdog
        assert value == 0x76
        watchdog += 1

    u.hook_add(uc.UC_HOOK_MEM_WRITE, led, begin=0x40160000, end=0x40160000)
    u.hook_add(uc.UC_HOOK_MEM_WRITE, kick, begin=0x4012000c, end=0x4012000c)
    before = len(disk.writes)
    reads = Counter()
    card_bursts(u, sd, sym, lambda count: reads.update(sd=count))

    def blocks(lba, count, data=None):
        assert count in (1, 16)
        if lba < START:
            bank, i = divmod(lba-0x2000, wire.SECTORS)
            assert bank in (0, 1) and data is None and not i%count
            if isinstance(image, InstalledPreboot):
                assert bank == i == 0 and count == 1, 'Unexpected access to installed Preboot'
            reads['mirror'] += count
            return bytes(disk.banks[bank][i*512:(i+count)*512])
        if count == 16:
            assert (sd.retire and STAGE < lba <= END-count) or any(0 <= lba-base-1 <= wire.SECTORS-count and not (lba-base-1) % 16
                       for base in (A, B)), hex(lba)
        if data is None:
            reads['slot' if A < lba < B or B < lba < STAGE else 'metadata'] += count
        return b''.join(disk.io(lba+i, None if data is None else data[512*i:512*i+512])
                        for i in range(count))

    def io(cpu, addr, n, ctx):
        host, cmd, lba, ptr = cpu.reg_read_batch((arm.UC_ARM_REG_R0, arm.UC_ARM_REG_R1, arm.UC_ARM_REG_R2, arm.UC_ARM_REG_R3))
        if cmd not in (17, 18, 24, 25) or (fifo and cmd in (18, 25)):
            return
        ok = 1
        count = 16 if cmd in (18, 25) else 1
        if host != MMC:
            if cmd==24:
                assert sd.retire
                return  # execute the actual SD controller FIFO writes
            assert cmd==17
            if sdsc:
                return  # Exercise byte addressing on the SD controller.
            if lba == fail_sd or lba not in sd.storage:
                ok = 0
            else:
                reads["sd"] += 1
                cpu.mem_write(ptr, bytes(sd.storage[lba]))
        elif 0xe7e000 <= lba < 0xe80000:
            assert cmd in (17,24)
            if cmd==24:
                assert int.from_bytes(cpu.mem_read(sym["journal_target"],4),"little")==lba
                disk.boot_log[lba]=bytes(cpu.mem_read(ptr,512))
            else:
                cpu.mem_write(ptr,disk.boot_log.get(lba,bytes(512)))
        elif lba < START:
            if cmd in (17, 18):
                if lba == fail_read:
                    ok = 0
                else:
                    cpu.mem_write(ptr, blocks(lba, count))
            else:
                # Ordinary application disks deliberately have no bank writer.
                disk.write_bank(lba, bytes(cpu.mem_read(ptr, 512*count)))
        elif cmd in (17, 18):
            if lba == fail_read:
                ok = 0
            else:
                cpu.mem_write(ptr, blocks(lba, count))
        else:
            assert count == 16 or lba in (START, A, B, STAGE, END-2, END-1) or (
                sd.retire and STAGE<lba<END), hex(lba)
            blocks(lba, count, bytes(cpu.mem_read(ptr, 512*count)))
        cpu.reg_write(arm.UC_ARM_REG_R0, ok)
        cpu.reg_write(arm.UC_ARM_REG_PC, cpu.reg_read(arm.UC_ARM_REG_LR))

    mmc.get_blocks = blocks
    mmc.put_blocks = lambda lba, data: blocks(lba, 16, data)
    addr = sym['transfer'] & ~1
    u.hook_add(uc.UC_HOOK_CODE, io, begin=addr, end=addr)
    stop = native_stop
    start = perf_counter()
    u.emu_start(pc, stop, timeout=120000000)
    for hook in clocks:
        u.hook_del(hook)
    if sd.retire and stop != sym['stop'] & ~1:
        assert not mmc.width and not sd.width and not mmc.high
        assert not WORD.unpack(u.mem_read(0x40180010,4))[0]&1
    assert u.reg_read(arm.UC_ARM_REG_PC) == stop, hex(u.reg_read(arm.UC_ARM_REG_PC))
    if sdsc in ('legacy', 'v2'):
        assert WORD.unpack(u.mem_read(sym['capacity'], 4))[0] == 1 << 21
        assert 16 in sd.commands and 17 in sd.commands
        # The bootstrap uses multi-block reads. Native packets use single sectors.
        if card == image and fixture is None:
            assert 18 in sd.commands
    disk.metrics = dict(host_seconds=round(perf_counter()-start, 4), reads=dict(reads),
                        read_bytes=sum(reads.values())*512, writes=len(disk.writes)-before,
                        watchdog=watchdog, led_events=len(lights))
    disk.lights = lights
    disk.commands = Counter(mmc.commands)
    disk.sd_commands = Counter(sd.commands)
    disk.sd_writes = list(sd.writes)
    assert watchdog and not mmc.pending and mmc.block_count is None
    if fifo:
        assert disk.commands[23] == disk.commands[18] + disk.commands[25]
        assert disk.commands[13] == disk.commands[25] + disk.commands[6]
        assert mmc.writes == [x for x in disk.writes[before:] if A < x < B or B < x < STAGE]
    if retained is not None:
        assert u.mem_read(retained_addr,512)==retained
    return handoff(u, mmc)
