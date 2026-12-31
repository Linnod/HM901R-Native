"""Exercise interrupted Native updates with the current ARM loader on virtual media."""
import argparse
from hashlib import sha256
import json
from pathlib import Path
from struct import pack_into, unpack_from
import sys

ROOT = Path(__file__).resolve().parents[1]
if __name__ == '__main__':
    sys.path[:0] = [str(ROOT), str(ROOT/'local')]

from tests.native_ota import CODE, TEXT
from tests.native_transitions import Application, SLOTS, STAGE, branch, disk_image, launch, loader, transition
from tools import full_ota as wire
from tools.build import ota, recovery
from tools.build.versions import PREBOOT, TARGET


class PowerLoss(Exception):
    """Leave exactly the emulated bytes written before a cold reset."""


def deliver(disk, target, delta):
    if not delta:
        return target.packet
    disk.area[STAGE:STAGE+len(delta)] = delta
    return b''


def interrupt(preboot, original, active, source, target, delta, prefix, *, payload=False):
    disk = branch(original)
    card = deliver(disk, target, delta)
    slot = SLOTS[active ^ 1]
    sector = slot + int(payload)
    before = disk.io(sector)
    io = disk.io
    submitted = []

    def short(lba, data=None):
        if data is not None and lba == sector:
            submitted.append(data)
            data = data[:prefix] + before[prefix:]
            io(lba, data)
            raise PowerLoss
        return io(lba, data)

    disk.io = short
    try:
        launch(preboot, disk, source, active, card)
        raise AssertionError('Expected an interrupted write')
    except PowerLoss:
        pass
    finally:
        del disk.io
    assert len(submitted) == 1
    if payload:
        assert submitted[0] == target.slot[:512] and submitted[0][:prefix] != before[:prefix]
    else:
        assert submitted[0] == bytes(512)
    assert disk.io(sector) == submitted[0][:prefix] + before[prefix:]
    assert disk.writes[-1] == sector and all(lba == slot for lba in disk.writes[:-1])
    assert disk.io(wire.START) == original.io(wire.START)
    assert disk.io(SLOTS[active]) == original.io(SLOTS[active])
    if delta:
        assert disk.area[STAGE:STAGE+len(delta)] == delta
    source.check_slot(disk, active)
    return disk


def trial_cuts(candidate, seed, active, source, target, packet):
    """Capture the actual second selector write, then cut it at four offsets."""
    disk = branch(seed)
    card = deliver(disk, target, packet)
    other = active ^ 1
    slot = SLOTS[other]
    cache = wire.END - 2 + other
    io = disk.io

    def stop(lba, data=None):
        if lba == slot and data is not None and slot in disk.writes:
            raise PowerLoss(data)
        return io(lba, data)

    disk.io = stop
    try:
        launch(candidate, disk, source, active, card)
        raise AssertionError('No TRIAL selector write')
    except PowerLoss as cut:
        trial, = cut.args
    finally:
        del disk.io
    assert disk.io(wire.START) == seed.io(wire.START)
    assert disk.io(SLOTS[active]) == seed.io(SLOTS[active])
    source.check_slot(disk, active)
    if packet:
        assert disk.area[STAGE:STAGE+len(packet)] == packet
    marker = disk.io(slot)
    assert marker == bytes(512)
    assert cache in disk.writes and disk.writes.count(slot) == 1
    expected = bytearray((packet or card)[:512])
    pack_into('<I', expected, 16, ota.TRIAL)
    pack_into('<III', expected, 52, unpack_from('<I', disk.io(SLOTS[active]), 52)[0]+1,
              2 if packet else 1, 1)
    assert trial == expected

    rows = []
    for prefix in (12, 32, 48, 51):
        torn = branch(disk)
        torn.io(slot, trial[:prefix] + marker[prefix:])
        row = dict(trial_selector_bytes=prefix,
                   candidate=transition(candidate, torn, active, source, target, packet))
        rows.append(row)
    return rows


def compare(candidate, installation, active, older, source, target):
    delta = wire.exact_delta(source.packet, target.packet)
    assert wire.reconstruct(source.slot, delta, base_version=source.version) == target.slot
    seed = disk_image(candidate[0], older.packet, active ^ 1, installation)
    launch(candidate, seed, older, active ^ 1)
    launch(candidate, seed, source, active, source.packet, trial=True)
    launch(candidate, seed, source, active)
    older.check_slot(seed, active ^ 1)
    assert not seed.writes
    rows = []
    for packet in (None, delta):
        rows += trial_cuts(candidate, seed, active, source, target, packet)
        for prefix in (0, 1, 32, 512):
            cut = interrupt(candidate, seed, active, source, target, packet, prefix)
            rows.append(dict(marker_bytes=prefix,
                             candidate=transition(candidate, cut, active, source, target, packet)))
            if prefix == 32:
                twice = interrupt(candidate, cut, active, source, target, packet, 32, payload=True)
                rows.append(dict(first_marker_bytes=prefix, second_payload_bytes=32,
                                 candidate=transition(candidate, twice, active, source, target, packet)))
    print('GOOD', 'AB'[active], source.info['crc'], '->', target.info['crc'],
          len(rows), 'retries', flush=True)
    return dict(active='AB'[active], source=source.info, inactive=older.info, retries=rows)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--preboot', type=Path, required=True)
    parser.add_argument('--preboot-elf', type=Path, required=True)
    parser.add_argument('--application', type=Path, required=True)
    parser.add_argument('--application-elf', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    if not __debug__:
        parser.error('Assertions required')
    output = args.output/'checks.json'
    if output.exists():
        parser.error('Choose a new report directory')
    candidate = loader(args.preboot, args.preboot_elf, PREBOOT)
    installation = unpack_from('<I', candidate[0], recovery.START)[0]
    source = Application(args.application.read_bytes(), args.application_elf)
    assert source.version == TARGET

    # Only the supplied application is a deployable artifact. The two
    # distinct Thumb fixtures stay in memory and exercise version changes.
    def fixture(offset):
        code = CODE + bytes(4 * offset)
        slot = wire.native_image([(TEXT, code, len(code))], TEXT+1)
        return Application(wire.make(None, slot, 0, (source.version + offset - 1) % 9999 + 1))

    older, target = fixture(0), fixture(1)
    cases = [compare(candidate, installation, active, older, source, target)
             for active in (0, 1)]
    # Disk.io rejects any request outside the OTA interval (except mirror
    # reads). This covers all sectors of the stored data, including these LBAs.
    protected = dict(settings=0x22004, queue=0x28030, library=0x60000)
    assert wire.END <= min(protected.values())
    summary = dict(scope='ARM loader, Native entry and confirmation callback. Virtual OTA only. '
                         'The controller forbids writes to mirrors and outside OTA.',
                   protected_lbas=protected, ota_end_exclusive=wire.END,
                   preboot=sha256(candidate[0]).hexdigest(), installation=f'{installation:08X}', target=target.info, cases=cases)
    output.parent.mkdir(parents=True, exist_ok=True)
    with output.open('x', encoding='utf8') as stream:
        json.dump(summary, stream, indent=2)
        stream.write('\n')


if __name__ == '__main__':
    main()
