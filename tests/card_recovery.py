"""PC-only Stock module 8 replay with a virtual card and two in-memory firmware slots."""
from pathlib import Path
import struct
import sys

ROOT = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(ROOT), str(ROOT/'local')]
import unicorn as uc
from unicorn import arm_const as arm
from tools.build.stock_modules import parse_modules

SECTOR = 512
CHUNK = 8192
SLOT = 0x4800                 # sectors relative to volume 30000
BASE = 0x03086D3C             # Start of 1A and 5A
RETURN = 0x03050000
R0, R1, R2, R3 = (arm.UC_ARM_REG_R0, arm.UC_ARM_REG_R1, arm.UC_ARM_REG_R2, arm.UC_ARM_REG_R3)


def replay(current, card, failure=None, *, flash=None):
    """Run the card verifier before and after the 5A load, then the 8A installer."""
    u = uc.Uc(uc.UC_ARCH_ARM, uc.UC_MODE_THUMB | uc.UC_MODE_MCLASS)
    u.mem_map(0x03000000, 0xA0000)
    modules = parse_modules(current)

    def load(index):
        mod = modules[index]
        for offset, addr, size in ((mod.a_img, mod.a_dst, mod.a_len),
                                   (mod.b_img, mod.b_dst, mod.b_len)):
            if size:
                u.mem_write(addr, current[offset:offset+size])
                u.ctl_remove_cache(addr, addr + size)
        if mod.c_len:
            u.mem_write(mod.c_dst, bytes(mod.c_len))

    load(1)
    u.mem_write(0x03008064, struct.pack('<I', SLOT))
    u.reg_write(arm.UC_ARM_REG_SP, 0x03004000)
    old = current[:-4]
    new = card[:-4]
    if flash is None:
        flash = [bytearray(old), bytearray(old)]
    else:
        assert flash == [old, old]
    offset = 0
    writes, checks, cuts = [], [], []
    selected = False
    cleanup = False
    opens = 0
    services = set()

    def snapshot():
        return ['old' if buf == old else 'new' if buf == new else 'partial' for buf in flash]

    def service(cpu, pc, size, ctx):
        nonlocal offset, selected, cleanup, opens
        services.add(pc)
        a, b, c, d = cpu.reg_read_batch([R0, R1, R2, R3])
        result = 0
        if pc == 0x0306B770:  # file open
            assert bytes(cpu.mem_read(b, 11)) == b'HM901RFWIMG'
            offset = 0
            opens += 1
            result = 0xFFFFFFFF if failure == ('missing', opens) else 1
        elif pc == 0x0306BDD8:
            result = len(card)
        elif pc == 0x0306BE3A:
            offset = a
        elif pc == 0x0306B9BE:
            assert c == 1 and b in (SECTOR, CHUNK)
            if not (failure == 'card_read' and offset == CHUNK):
                data = card[offset:offset+b]
                cpu.mem_write(a, data)
                result = len(data)
                offset += result
        elif pc == 0x03066D4E:
            result = int(cpu.mem_read(a, c) != cpu.mem_read(b, c))
        elif pc == 0x03066D04:
            assert b == CHUNK and c == 255
            cpu.mem_write(a, bytes([c])*b)
        elif pc == 0x03074230:
            assert a in (0x444E414E, 0)
            selected = bool(a)
        elif pc in (0x0307EEE6, 0x0307EF16):
            assert a == 0x30000 and c == CHUNK // SECTOR
            slot, pos = divmod(b, SLOT)
            pos *= SECTOR
            assert slot < 2 and pos % CHUNK == 0 and pos + CHUNK <= len(old)
            if pc == 0x0307EF16:
                assert selected
                data = cpu.mem_read(d, CHUNK)
                if not pos and b not in writes:
                    assert data == bytes([255]) * CHUNK
                else:
                    assert data == new[pos:pos+CHUNK]
                flash[slot][pos:pos+CHUNK] = data
                writes.append(b)
                if not pos:
                    cuts.append(dict(after=len(writes), slots=snapshot()))
            else:
                data = bytes(flash[slot][pos:pos+CHUNK])
                if selected:
                    checks.append(b)
                    if failure == ('readback', len(writes)):
                        data = bytes([data[0] ^ 1]) + data[1:]
                cpu.mem_write(d, data)
        elif pc == 0x03072BFC:
            cleanup = True
        elif pc not in (0x0306C9F0, 0x03077B7C, 0x0306B91A, 0x03063008, 0x03080C58):
            raise AssertionError(f'Unexpected SYS call {pc:08X}')
        cpu.reg_write(R0, result)
        cpu.reg_write(arm.UC_ARM_REG_PC, cpu.reg_read(arm.UC_ARM_REG_LR))

    u.hook_add(uc.UC_HOOK_CODE, service, begin=0x03060000, end=BASE-1)
    for attempt in (1, 2):
        if attempt == 2:
            load(5)
        u.reg_write(arm.UC_ARM_REG_LR, RETURN | 1)
        u.emu_start(0x0308792B, RETURN, count=10000)
        assert u.reg_read(arm.UC_ARM_REG_PC) == RETURN and not writes
        if u.reg_read(R0):
            break
    else:
        # Skip the UI and task scheduler. Run the actual BL in 5A after loading 8.
        load(8)
        call = BASE + 0x5E400 - modules[5].a_img
        u.emu_start(call | 1, call + 4, count=2_000_000)
        assert u.reg_read(arm.UC_ARM_REG_PC) == call+4 and not selected
    assert writes == checks
    return dict(status=u.reg_read(R0), writes=len(writes), slots=snapshot(), opens=opens,
                transitions=cuts, cleanup_call=cleanup,
                services=[f'{pc:08X}' for pc in sorted(services)]), writes


def installer_faults(stock, preboot):
    """Inject Stock installer failures before each open and on both mirrors."""
    order = []
    for base in (SLOT, 0):
        order.extend(range(base, base + 0x4800, CHUNK // SECTOR))
        order.append(base)
    assert len(order) == 2306
    cases = {}
    for name, card, fault, opens, count in (
        ('missing', preboot, ('missing', 1), 1, 0),
        ('removed_before_recheck', preboot, ('missing', 2), 2, 0),
        ('removed_before_install', preboot, ('missing', 3), 3, 0),
        ('truncated', preboot[:-512], None, 1, 0),
        ('card_read_error', preboot, 'card_read', 3, 1),
        ('second_slot_readback', preboot, ('readback', 2), 3, 2),
        ('first_slot_readback', preboot, ('readback', 1155), 3, 1155),
    ):
        result, writes = replay(stock, card, fault)
        assert result['opens'] == opens and writes == order[:count]
        assert result['cleanup_call'] == bool(count)
        assert result['status'] == 0xFFFFFFFF
        expected = [(1, ['old', 'partial']), (1153, ['old', 'new']),
                    (1154, ['partial', 'new'])]
        assert result['transitions'] == [dict(after=n, slots=s) for n, s in expected if n <= count]
        assert result['slots'] == (result['transitions'][-1]['slots'] if count else ['old', 'old'])
        cases[name] = count
    return cases
