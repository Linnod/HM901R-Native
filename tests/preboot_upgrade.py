"""Replay a real Preboot 0006 replacement on virtual media, outside normal builds."""
import argparse
from hashlib import sha256
import json
from pathlib import Path
from struct import unpack_from
import sys

ROOT = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(ROOT), str(ROOT/'local')]

from tests.card_recovery import replay
from tests.catalog_ota import BOOT as HANDOFF, boot
from tests.native_preboot import replacement_checks
from tests.native_transitions import disk_image, loader
from tests.recovery_image import cold
from tools import full_ota as wire
from tools.build import build, ota, recovery
from tools.build.versions import PREBOOT, PREBOOT_NAME, TARGET, NATIVE_NAME

FROZEN_SHA = 'c8ff1f9e580b08a54f718b15bf6f4f28cc1c83f706b3ffc21c7fd214deff01c0'


def identity(image):
    return unpack_from('<I', image, recovery.START)[0]


def exercise(old, new, stock, packet, active):
    """Keep the original root, GOOD slot, startup cache and staging bytes."""
    previous, version, crc = wire.validate(packet)
    assert previous == 0
    expected = (wire.MAGIC, active, version, crc, identity(old[0]), 0, 0)
    disk = disk_image(old[0], packet, active, expected[4])
    slot = (wire.A, wire.B)[active]
    entry = unpack_from('<I', disk.io(slot+1), 16)[0] & ~1
    disk.io(wire.STAGE+1, b'P'*512)
    disk.writes.clear()
    result = dict(active='AB'[active], version=version, crc=f'{crc:08X}',
                  packet_sha256=sha256(packet).hexdigest(), boots={})

    def run(name, source, mirror, *, card=b'', vector='0B', prime=False):
        image, sym = source
        # Select a surviving copy explicitly. The preload vectors are not
        # physical mirror indices and ROM policy is not exercised here.
        assert disk.banks[mirror] == image[:-4]

        def inspect(cpu, timer):
            fields = unpack_from('<9I', cpu.mem_read(HANDOFF, 36))
            assert fields[:7] == expected and fields[8] == sym['native_ready']

        boot(image, sym, disk, card, native_stop=entry, vector=vector, handoff=inspect)
        assert disk.writes == ([wire.END-2+active] if prime else [])
        assert bool(disk.sd_writes) == bool(card)
        if card:
            assert disk.sd_writes[0] == 2048+32+1024+7*8
        result['boots'][name] = dict(mirror=mirror, vector=vector,
            installer=f'{identity(image):08X}', writes=len(disk.writes),
            sd_writes=len(disk.sd_writes), reads=disk.metrics['reads'])
        disk.writes.clear()

    run('original', old, 0, prime=True)
    before = bytes(disk.area)
    assert unpack_from('<I', disk.io(slot), 16)[0] == ota.GOOD
    # cold() restricts all writes to the two mirrors. Outside them use
    # sentinel sectors on both sides of the Stock TRIM range and inside it.
    system = {k: disk.io(k) for k in (wire.START, wire.A, wire.B, slot+1,
              wire.STAGE, wire.STAGE+1, wire.END-2, wire.END-1)}
    system.update({k: b'!'*512 for k in (0xcfff, 0xd000, 0x20000, 0x70fff, 0x71000)})
    if active:
        # Includes damaged and foreign cards, retries from the original
        # loader, and Stock recovery with cuts, I/O errors and clock fallback.
        result['matrix'] = replacement_checks(*old, new[0], stock, disk, deferred_cleanup=True)
    else:
        cuts = {}
        update = cold(*old, new[0], 'restore', banks=disk.banks, system=system,
                      self_update=True, snapshots=cuts, deferred_cleanup=True)
        result['replace'] = update
        first = update['first_commit']
        assert first*2 == update['writes'] and len(cuts) == 5
        complete = disk.banks
        retries = result['retries'] = {}
        for position, (disk.banks, saved) in sorted(cuts.items()):
            assert saved == system and disk.banks[0] == old[0][:-4]
            assert (disk.banks[1] == new[0][:-4]) == (position == first)
            run(f'cut_{position}', old, 0)
            source = old
            if position == first:
                # Both images are then complete. replacement_checks retries
                # from 0006. Also try booting and resuming from the new one.
                run('mixed_pair', new, 1)
                source = new
            retries[position] = cold(*source, new[0], 'retry', banks=disk.banks,
                                     system=saved, self_update=True, deferred_cleanup=source is old)
            assert disk.banks == complete and saved == system
        # Fail the copy after mirror 0 has already been invalidated. Only
        # the completed new mirror can service this retry.
        disk.banks = [bytearray(old[0][:-4]) for _ in range(2)]
        result['interrupted_copy'] = cold(*old, new[0], 'copy_error', banks=disk.banks,
                                          system=system, self_update=True, deferred_cleanup=True)
        run('survivor', new, 1)
        result['resume_copy'] = cold(*new, new[0], 'retry', banks=disk.banks,
                                     system=system, self_update=True)
        assert disk.banks == complete

    assert disk.banks == [new[0][:-4]]*2
    run('retire_installer', new, 0, card=new[0])
    run('repeat', new, 1)
    run('alternate_vector', new, 0, vector='0A')
    assert disk.area == before and disk.banks == [new[0][:-4]]*2
    result['preserved_ota_sha256'] = sha256(before).hexdigest()

    # Explicit Stock recovery is destructive. Check the original installer
    # can still replace both restored copies, using its real Thumb routines.
    result['stock'] = cold(*new, stock, 'restore', banks=disk.banks, system=system)
    assert disk.banks == [stock[:-4]]*2 and not any(system[wire.START])
    restored, writes = replay(stock, new[0], flash=disk.banks)
    assert restored['status'] == 0 and len(writes) == 2306
    assert disk.banks == [new[0][:-4]]*2
    result['reinstall_from_stock'] = restored
    return result


def main():
    if not __debug__:
        raise ValueError('Preboot upgrade checks require assertions')
    out = ROOT/'out/native-1.0'
    candidate = ROOT/'out/native-preboot'
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--reference-dir', type=Path, default=out/'baseline')
    parser.add_argument('--frozen-dir', type=Path, default=out/'frozen')
    parser.add_argument('--binary', type=Path, default=candidate/f'preboot-{PREBOOT_NAME}.bin')
    parser.add_argument('--elf', type=Path, default=candidate/f'preboot-{PREBOOT_NAME}.elf')
    parser.add_argument('--application', type=Path, default=candidate/f'native-{NATIVE_NAME}.bin')
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    base = args.reference_dir
    report = args.output
    if report.exists():
        parser.error('Choose a new report file')
    report.parent.mkdir(parents=True, exist_ok=True)
    old = loader(base/'preboot-0006.bin', base/'preboot-0006.elf', 6, reference=True)
    new = loader(args.binary, args.elf, PREBOOT)
    assert identity(old[0]) != identity(new[0])
    previous_build = args.frozen_dir
    frozen = loader(previous_build/'Preboot-1.0/HM901RFW.IMG', previous_build/'preboot-1.0.elf', 1)
    assert sha256(frozen[0]).hexdigest() == FROZEN_SHA and identity(frozen[0]) != identity(new[0])
    stock = build.load_stock()
    build.validate_image(stock)
    results = dict(scope='PC Thumb emulation. Explicit mirror selection, no ROM or power model.',
                   stock_sha256=sha256(stock).hexdigest(),
                   installation=f'{identity(old[0]):08X}', new_identity=f'{identity(new[0]):08X}',
                   old_sha256=sha256(old[0]).hexdigest(), new_sha256=sha256(new[0]).hexdigest(),
                   preboot_version=PREBOOT)
    for active, path in enumerate((args.application, base/'CCB6D9D5/HM901RFW.IMG')):
        packet = path.read_bytes()
        previous, version, crc = wire.validate(packet)
        assert previous == 0 and version == (5 if active else TARGET)
        if active:
            assert crc == 0xCCB6D9D5
            assert sha256(packet).hexdigest() == 'd4628d0e14236a7b3e7374c9cac4698d281fd3a2e10cf53c3f0e5abd95278883'
        app = '0005' if active else NATIVE_NAME
        print(f'Preboot 0006 to {PREBOOT_NAME} ({PREBOOT}) with GOOD Native {app} CRC {crc:08X}')
        results['AB'[active]] = exercise(old, new, stock, packet, active)
    print('Replacing a different 1.0 build with the same version number')
    results['same_version'] = dict(source_sha256=FROZEN_SHA, installation=f'{identity(frozen[0]):08X}',
                                   checks=exercise(frozen, new, stock, args.application.read_bytes(), 0))
    with report.open('x', encoding='utf8') as stream:
        json.dump(results, stream, indent=2)
        stream.write('\n')
    print('Passed:', report)


if __name__ == '__main__':
    main()
