"""Opt-in Native migration checks. Execute each matched loader on virtual media."""
import argparse
from copy import copy
from hashlib import sha256
import json
from pathlib import Path
from struct import pack_into, unpack_from
import sys

ROOT = Path(__file__).resolve().parents[1]
if __name__ == '__main__':
    sys.path[:0] = [str(ROOT), str(ROOT/'local')]

from tests.catalog_ota import BOOT as HANDOFF, Disk, arm, boot
from tests.native_ota import CODE, TEXT
from tests.recovery_image import card_image
from tools import full_ota as wire
from tools.build import build, compiler, ota, recovery
from tools.build.versions import PREBOOT, TARGET

REFERENCE_SHA = '7c6f979de41db6a01432bbca88493ebb9c272cc009d7d776005698d9dfdd0217'

# These historical identities are inputs to this one transition suite only.
REFERENCES = {
    '5B62AFBB': '82338781225b68871eabca19eeef22aaefaac0b5a865e421d4e4fd678a9ccbfc',
    'CCB6D9D5': 'd4628d0e14236a7b3e7374c9cac4698d281fd3a2e10cf53c3f0e5abd95278883',
}
SLOTS = wire.A, wire.B
STAGE = (wire.STAGE-wire.START)*512


def loader(binary, executable, version, *, reference=False):
    """Match the symbols to both load regions and the complete Stock envelope."""
    data = Path(binary).read_bytes()
    if reference:
        assert sha256(data).hexdigest() == REFERENCE_SHA
    elf = compiler.read_elf(Path(executable).read_bytes())
    rebuilt, symbols = ota.native_bootstrap(build.load_stock(), version, elf)
    assert rebuilt == data
    return data, symbols


def disk_image(image, packet, active, installation):
    """A committed selector and actual slot bytes, without a startup cache."""
    disk = Disk(image)
    root = bytearray(512)
    pack_into('<4I', root, 0, wire.MAGIC, wire.FAMILY, wire.END, installation)
    pack_into('<I', root, 508, installation ^ 0xffffffff)
    disk.io(wire.START, root)
    slot = SLOTS[active]
    selector = bytearray(packet[:512])
    pack_into('<I', selector, 16, ota.GOOD)
    pack_into('<III', selector, 52, 1, 1, 0)
    disk.io(slot, selector)
    offset = (slot+1-wire.START)*512
    disk.area[offset:offset+wire.SIZE] = wire.reconstruct(None, packet)[:-4]
    disk.writes.clear()
    return disk


class Application:
    def __init__(self, packet, elf_path=None):
        self.packet = packet
        previous, self.version, self.crc = wire.validate(packet)
        assert not previous
        self.slot = wire.reconstruct(None, packet)
        self.entry = unpack_from('<I', self.slot, 16)[0]
        self.info = dict(version=self.version, crc=f'{self.crc:08X}', sha256=sha256(packet).hexdigest())
        if elf_path:
            raw = elf_path.read_bytes()
            image = compiler.read_elf(raw).get_section_by_name('.image')
            assert unpack_from('<II', self.slot, 24) == (image['sh_addr'], image.data_size)
            assert self.slot[512:512+image.data_size] == image.data()
            self.info['elf_sha256'] = sha256(raw).hexdigest()

    def check_slot(self, disk, active, trial=False):
        selector = disk.io(SLOTS[active])
        state = ota.TRIAL if trial else ota.GOOD
        assert unpack_from('<III', selector, 8) == (self.version, self.crc, state)
        assert unpack_from('<I', selector, 60)[0] == int(trial)
        pos = (SLOTS[active]+1-wire.START)*512
        assert memoryview(disk.area)[pos:pos+wire.SIZE] == memoryview(self.slot)[:-4]


def branch(disk):
    # The boot harness forbids writes to either installer mirror. Fork only
    # the mutable application area and keep a fresh write history per trial.
    fork = copy(disk)
    fork.area = disk.area.copy()
    fork.writes = []
    return fork


def launch(preboot, disk, app, active, card=b'', *, trial=False):
    """Stop at the real entry. Invoke the loader's confirmation callback on trial."""
    image, symbols = preboot
    installation = unpack_from('<I', disk.io(wire.START), 12)[0]
    fixture = card_image(card, 'ok') if card else None

    def inspect(cpu, timer):
        assert cpu.reg_read(arm.UC_ARM_REG_R0) == HANDOFF
        words = unpack_from('<9I', cpu.mem_read(HANDOFF, 36))
        assert words[:7] == (wire.MAGIC, active, app.version, app.crc, installation, 0,
                            ota.TRIAL if trial else 0), words
        assert words[8] == symbols['native_ready']
        pos = 512
        for index in range(unpack_from('<I', app.slot, 12)[0]):
            address, size, memory = unpack_from('<III', app.slot, 24+12*index)
            assert cpu.mem_read(address, size) == app.slot[pos:pos+size]
            assert not any(cpu.mem_read(address+size, memory-size))
            pos += size
        app.check_slot(disk, active, trial)
        if not trial:
            return
        interrupted = branch(disk)
        cpu.reg_write(arm.UC_ARM_REG_R0, 0)
        cpu.reg_write(arm.UC_ARM_REG_LR, app.entry)
        cpu.emu_start(words[8] | 1, app.entry & ~1, count=30000000)
        assert cpu.reg_read(arm.UC_ARM_REG_PC) == app.entry & ~1
        assert cpu.reg_read(arm.UC_ARM_REG_R0) == 1
        assert not any(cpu.mem_read(HANDOFF+24, 4))
        app.check_slot(disk, active)
        if card:
            # Standard sparse FAT32 fixture, second root cluster, file after alias.
            assert fixture[2048+32+1024+7*8][32] == 0xe5
        else:
            assert not any(disk.area[STAGE:STAGE+unpack_from('<I', disk.io(SLOTS[active]), 24)[0]])
        return interrupted

    root = disk.io(wire.START)
    disk.writes.clear()
    cut = boot(image, symbols, disk, card, fixture=fixture, native_stop=app.entry & ~1, handoff=inspect)
    assert disk.io(wire.START) == root
    return cut


def rejected_bases(preboot, disk, active, source, delta):
    results = []
    for field, offset, value in (('version', 28, source.version % 9999 + 1), ('crc', 36, source.crc ^ 1)):
        altered = bytearray(delta)
        pack_into('<I', altered, offset, value)
        pack_into('<I', altered, 48, wire.rock(altered[:48]))
        packet = bytes(altered)
        wire.validate(packet)  # Only the base should be wrong.
        try:
            wire.reconstruct(source.slot, packet, base_version=source.version)
        except ValueError as exc:
            assert str(exc) == ('Wrong base version' if field == 'version' else 'Wrong base CRC')
        else:
            raise AssertionError('Accepted mismatched delta '+field)
        bad = branch(disk)
        bad.area[STAGE:STAGE+len(packet)] = packet
        launch(preboot, bad, source, active)
        assert not bad.writes and bad.io(SLOTS[active]) == disk.io(SLOTS[active])
        results.append(field)
    return results


def transition(preboot, original, active, source, target, delta, *, faults=False):
    disk = branch(original)
    other = active ^ 1
    card = b'' if delta else target.packet
    if delta:
        disk.area[STAGE:STAGE+len(delta)] = delta
    result = dict(source_slot='AB'[active], target_slot='AB'[other],
                  delivery='staged delta' if delta else 'card full',
                  packet_bytes=len(delta or card), sha256=sha256(delta or card).hexdigest())
    if faults:
        # Interrupt the first destination burst with a readback error. A new
        # reset with the delivery still present must retry from the old GOOD.
        disk.fail = SLOTS[other] + 1
        launch(preboot, disk, source, active, card)
        assert disk.fail in disk.writes
        assert disk.io(SLOTS[other]) == bytes(512)
        assert original.io(SLOTS[active]) == disk.io(SLOTS[active])
        disk.fail = None
        result['write_failure_preserved_good'] = True

    cut = launch(preboot, disk, target, other, card, trial=True)
    source.check_slot(disk, active)
    assert disk.io(SLOTS[active]) == original.io(SLOTS[active])
    result.update(trial=True, confirmed=True, slot_bytes_matched=True, writes=len(disk.writes))
    launch(preboot, disk, target, other)
    assert not disk.writes
    result['cold_restart'] = True

    # Drop power before the callback and replay the pending card or stage.
    launch(preboot, cut, source, active, card)
    assert not cut.writes and cut.io(SLOTS[active]) == original.io(SLOTS[active])
    target.check_slot(cut, other, trial=True)
    result['trial_rollback'] = 'AB'[active]
    if faults:
        # After GOOD the owner can still return using a complete previous IMG.
        launch(preboot, disk, source, active, source.packet, trial=True)
        target.check_slot(disk, other)
        launch(preboot, disk, source, active)
        assert not disk.writes
        result['previous_full_return'] = 'AB'[active]
    return result


def compare(loaders, installation, source, target, *, historical):
    delta = wire.exact_delta(source.packet, target.packet)
    assert wire.validate(delta) == (source.version, target.version, target.crc)
    assert wire.reconstruct(source.slot, delta, base_version=source.version) == target.slot
    rows = []
    for name, preboot in loaders.items():
        for active in range(2 if historical else 1):
            disk = disk_image(preboot[0], source.packet, active, installation)
            launch(preboot, disk, source, active)
            assert disk.writes == [wire.END-2+active]
            rejected = rejected_bases(preboot, disk, active, source, delta) if historical else []
            trials = [transition(preboot, disk, active, source, target, packet, faults=historical)
                      for packet in (None, delta)]
            rows.append(dict(loader=name, active='AB'[active], rejected_bases=rejected, transitions=trials))
            print(name, source.info['crc'], source.version, '->', target.info['crc'],
                  target.version, 'from', 'AB'[active], 'full/delta passed', flush=True)
    return dict(source=source.info, target=target.info, installation_id=f'{installation:08X}',
                delta_bytes=len(delta), delta_smaller=len(delta)<len(target.packet), runs=rows)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--reference-dir', type=Path, required=True)
    parser.add_argument('--preboot', type=Path, required=True)
    parser.add_argument('--preboot-elf', type=Path, required=True)
    parser.add_argument('--application', type=Path, required=True)
    parser.add_argument('--application-elf', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    if not __debug__:
        parser.error('Assertions required')
    if args.output.exists():
        parser.error('Choose a new report directory')
    refs = args.reference_dir
    old = loader(refs/'preboot-0006.bin', refs/'preboot-0006.elf', 6, reference=True)
    new = loader(args.preboot, args.preboot_elf, PREBOOT)
    installation = unpack_from('<I', old[0], recovery.START)[0]
    assert installation and old[0] != new[0]
    loaders = {'reference': old, 'candidate': new}
    target = Application(args.application.read_bytes(), args.application_elf)
    assert target.version == TARGET
    scenarios = {}
    for crc, digest in REFERENCES.items():
        directory = refs/crc
        source = Application((directory/'HM901RFW.IMG').read_bytes(), directory/'native-0005.elf')
        assert source.version == 5 and source.info['crc'] == crc and source.info['sha256'] == digest
        scenarios[crc] = compare(loaders, installation, source, target, historical=True)

    # These synthetic packets never leave the emulator. A minimal Thumb image
    # needs two literal sectors even as a delta. Exercise the no-saving case.
    fixture = wire.native_image([(TEXT, CODE, len(CODE))], TEXT+1)
    following = TARGET % 9999 + 1
    for name, content, version in (('identical', target.slot, TARGET),
                                   ('same_number', fixture, TARGET),
                                   ('next_number', fixture, following),
                                   ('metadata_only', target.slot, following)):
        other = Application(wire.make(None, content, 0, version))
        assert (other.packet == target.packet) == (name == 'identical')
        assert (other.crc == target.crc) == (name in ('metadata_only', 'identical'))
        result = compare(loaders, installation, target, other, historical=False)
        if name in ('metadata_only', 'identical'):
            assert result['delta_bytes'] == 5120
        else:
            assert not result['delta_smaller']
        scenarios[name] = result

    args.output.mkdir(parents=True, exist_ok=False)
    summary = dict(scope='ARM loader and its confirmation callback on virtual media. '
                         'Application entry is the stopping point. No real device or radio.',
                   preboot=dict(reference=sha256(old[0]).hexdigest(), candidate=sha256(new[0]).hexdigest()),
                   target=target.info, scenarios={})
    for key, result in scenarios.items():
        data = (json.dumps(result, indent=2)+'\n').encode()
        (args.output/(key+'.json')).write_bytes(data)
        summary['scenarios'][key] = sha256(data).hexdigest()
    (args.output/'checks.json').write_text(json.dumps(summary, indent=2)+'\n', encoding='utf8')


if __name__ == '__main__':
    main()
