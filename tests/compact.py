"""PC acceptance of generated images with no factory media."""
from struct import unpack_from

from tests import native_core, native_preboot as pre, recovery_image
from tools import full_ota as wire
from tools.build import compact, ota, compiler


def symbols(elf):
    return {s.name: s['st_value'] for s in elf.get_section_by_name('.symtab').iter_symbols()}


class RepairDisk(pre.Disk):
    """Allow writes only to the damaged bank and only before provisioning."""
    def __init__(self, image, bad):
        super().__init__(image)
        self.expected = image[:-4]
        self.bad = bad
        self.banks[bad][0x6000] ^= 1
        self.sectors = []
        self.cut = None
        self.snapshot = None

    def write_bank(self, lba, data):
        bank, start = divmod(lba-0x2000, wire.SECTORS)
        assert bank == self.bad and not self.writes and len(data) in (512, 8192)
        assert 0 <= start*512 <= len(self.expected)-len(data)
        for offset in range(0, len(data), 512):
            i = start + offset//512
            self.banks[bank][i*512:(i+1)*512] = data[offset:offset+512]
            self.sectors.append(i)
            if len(self.sectors) == self.cut:
                self.snapshot = self.banks[bank].copy()

    def io(self, lba, data=None):
        if data is not None and not self.writes:
            assert self.banks == [self.expected]*2
        return super().io(lba, data)


def repairs(image, sym, packet, app, segment):
    result = {}
    for delivery, card in [('kept', image), ('removed', b'')]:
        for bad in (0, 1):
            name = f'{delivery}_bank_{bad}'
            print('Checking repair', name, flush=True)
            disk = RepairDisk(image, bad)
            disk.cut = 17 if bad == 0 else 47

            def accept(disk):
                answer = native_core.acceptance(image, sym, packet, app, segment, None, disk,
                                                boot_only=True, sdsc='legacy' if card else None, delivery=card)
                assert answer['confirmed'] and unpack_from('<I', disk.io(wire.A), 16)[0] == ota.GOOD
                assert disk.banks == [image[:-4]]*2
                return answer

            result[name] = accept(disk)
            assert disk.sectors == [*range(16), *range(48, 64), *range(1, 16), 0]
            cut, snapshot = disk.cut, disk.snapshot
            assert snapshot[:512] == bytes([255])*512
            disk = RepairDisk(image, bad)
            disk.banks[bad] = snapshot
            result[name]['resumed_after'] = cut
            accept(disk)
            assert disk.sectors[-1] == 0

        # A late fault outside the rewritten block must fail the final scan.
        class LateFault(RepairDisk):
            def write_bank(self, lba, data):
                super().write_bank(lba, data)
                if self.sectors[-1] == 0 and len(self.sectors) > 1:
                    self.banks[self.bad][-1] ^= 1

        disk = LateFault(image, 0)
        pre.card_change(image, sym, disk, card, ready=False)
        assert disk.sectors[-1] == 0 and not disk.writes and not disk.sd_writes

        # A transfer error does not authorize a repair.
        disk = pre.Disk(image)
        status = pre.boot(image, sym, disk, card, fail_read=0x2000+48,
                          native_stop=sym['stop'] & ~1,
                          handoff=lambda cpu, timer: cpu.reg_read(pre.arm.UC_ARM_REG_R0))
        assert status == (6 if card else 3) and not disk.writes and not disk.sd_writes

        # No verified source, even if a valid installer is still on the card.
        disk = pre.Disk(image)
        for bank in disk.banks:
            bank[0x6000] ^= 1
        pre.card_change(image, sym, disk, card, ready=False)
        assert not disk.writes and not disk.sd_writes
    return result


def check(loader, short, installer, packet, raw):
    sym = symbols(loader)
    elf = compiler.read_elf(raw)
    app = symbols(elf)
    section = elf.get_section_by_name('.image')
    segment = section['sh_addr'], section.data(), app['native_state_end']-section['sh_addr']
    assert installer[0x6000:0x6000+len(packet)] == packet
    pinned = pre.InstalledPreboot(pre.reference.ELF.read_bytes())
    disk = pre.Disk(pinned)
    pre.card_change(pinned, pinned.sym, disk, short, ready=False)
    assert not disk.writes and not disk.sd_writes
    result = dict(rejected_by=f'{pinned.identity:08X}')
    for name, card in [('installer', installer), ('removed', b''), ('standalone', packet)]:
        print('Checking', name, flush=True)
        image = short if name == 'standalone' else installer
        disk = pre.Disk(image)
        result[name] = native_core.acceptance(image, sym, packet, app, segment, None, disk,
                                             boot_only=True, sdsc='legacy' if card else None, delivery=card)
        assert result[name]['confirmed'] and unpack_from('<I', disk.io(wire.A), 16)[0] == ota.GOOD
        assert disk.banks == [image[:-4]]*2
        entry = app['native_entry'] & ~1

        def restart(cpu, timer):
            h = unpack_from('<10I', cpu.mem_read(pre.HANDOFF, 40))
            assert h[:4] == (wire.MAGIC, 0, *wire.validate(packet)[1:]) and not h[6]

        pre.boot(image, sym, disk, vector='0A', native_stop=entry, handoff=restart)
        if name == 'installer':
            # Exercise the ordinary independent full update after initial GOOD.
            root = disk.io(wire.START)
            good = disk.io(wire.A)

            def confirm(cpu, timer):
                h = unpack_from('<10I', cpu.mem_read(pre.HANDOFF, 40))
                assert h[:4] == (wire.MAGIC, 1, *wire.validate(packet)[1:]) and h[6] == ota.TRIAL
                cpu.reg_write(pre.arm.UC_ARM_REG_R0, 0)
                cpu.reg_write(pre.arm.UC_ARM_REG_LR, entry | 1)
                cpu.emu_start(h[8] | 1, entry, count=30000000)
                assert cpu.reg_read(pre.arm.UC_ARM_REG_R0) == 1
                assert unpack_from('<I', disk.io(wire.B), 16)[0] == ota.GOOD

            pre.boot(image, sym, disk, packet, native_stop=entry, handoff=confirm)
            assert disk.io(wire.START) == root and disk.io(wire.A) == good
            system = {k: disk.io(k) for k in (wire.START, wire.A, wire.B, wire.STAGE, wire.END-1)}
            result['from_installer'] = recovery_image.cold(
                image, sym, short, 'restore', banks=disk.banks, system=system, self_update=True)
            assert disk.banks == [short[:-4] + installer[0x6000:-4]]*2

    disk = pre.Disk(installer)
    pre.card_change(installer, sym, disk, installer[:-1]+bytes([installer[-1]^1]), ready=False)
    assert not disk.writes and not disk.sd_writes
    result['repairs'] = repairs(installer, sym, packet, app, segment)
    print('Checking compact update', flush=True)
    old = compact.image(loader, version=1 if compact.PREBOOT != 1 else 2)

    def update(card, mode, **kwargs):
        return recovery_image.cold(old, sym, card, mode, self_update=True, sdsc='legacy', **kwargs)

    update(short[:-1]+bytes([short[-1]^1]), 'reject')
    snapshots = {}
    result['update'] = update(short, 'restore', snapshots=snapshots)
    for cut in (17, result['update']['first_commit']):
        banks, system = snapshots[cut]
        result[str(cut)] = update(short, 'retry', banks=banks, system=system)
    return result
