"""Replay Stock installation and the first Native card on virtual media only."""
import argparse
from collections import Counter
from contextlib import contextmanager
from hashlib import sha256
import json
from pathlib import Path
from struct import unpack_from
import sys
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
if __name__ == '__main__':
    sys.path[:0] = [str(ROOT), str(ROOT/'local')]

from tests import catalog_ota
from tests.card_recovery import CHUNK, replay
from tests.catalog_ota import Disk, MMC, arm, uc
from tests.native_preboot import INITIAL_WRITES, card_change
from tests.native_transitions import Application, SLOTS, branch, launch, loader
from tests.recovery_image import card_image, cold, machine_model
from tools import full_ota as wire
from tools.build import build, recovery
from tools.build.versions import PREBOOT, TARGET

RESIDUE = 0x145678
LBA = wire.START + RESIDUE//512
assert LBA == 0x10A2B and wire.A < LBA < wire.B


@contextmanager
def counters(preboot, disk, fail_read=None):
    """Count sectors at the ARM transfer boundary through native_ready.

    The ordinary boot metrics stop at the application entry, before GOOD and
    before the callback removes the card file. Observe both phases here.
    """
    symbols = preboot[1]
    counts = Counter(sd_read=0, sd_write=0, mirror_read=0, ota_read=0, ota_write=0)
    ports = []
    failed = []

    def transfer(cpu, address, size, ctx):
        host, cmd, lba = cpu.reg_read_batch((arm.UC_ARM_REG_R0, arm.UC_ARM_REG_R1, arm.UC_ARM_REG_R2))
        if cmd in (17, 18, 24, 25):
            medium = 'sd' if host != MMC else 'mirror' if lba < wire.START else 'ota'
            sectors = 16 if cmd in (18, 25) else 1
            counts[medium + ('_read' if cmd < 24 else '_write')] += sectors
            if medium == 'ota' and cmd < 24 and lba == fail_read:
                failed.append(sectors)

    def group(cpu, address, size, ctx):
        counts['sd_read'] += cpu.reg_read(arm.UC_ARM_REG_R1)

    def observe(*args):
        state = machine_model(*args)
        ports.extend(state[1:3])
        for symbol, hook in (('transfer', transfer), ('card_group', group)):
            address = symbols[symbol] & ~1
            state[0].hook_add(uc.UC_HOOK_CODE, hook, begin=address, end=address)
        return state

    disk.writes.clear()
    with patch.object(catalog_ota, 'machine_model', observe):
        yield counts
    sd, mmc = ports
    assert not mmc.trim and not counts['mirror_write']
    assert counts['ota_write'] == len(disk.writes) and counts['sd_write'] == len(sd.writes)
    assert counts['mirror_read'] == disk.metrics['reads'].get('mirror', 0)
    assert bool(failed) == (fail_read is not None)
    if not disk.metrics['writes'] or disk.writes == INITIAL_WRITES:
        read = counts['sd_read'] + counts['mirror_read'] + counts['ota_read']
        assert read == disk.metrics['read_bytes']//512 + sum(failed)


def factory(stock, preboot):
    class Bank(bytearray):
        reads = 0

        def __getitem__(self, key):
            data = super().__getitem__(key)
            assert len(data) == CHUNK
            self.reads += 1
            return data

    class Card(bytes):
        read_bytes = 0

        def __getitem__(self, key):
            data = super().__getitem__(key)
            # replay also takes a complete copy without the trailing CRC.
            if key != slice(None, -4):
                assert key.stop - key.start in (512, CHUNK)
                self.read_bytes += len(data)
            return data

    image = preboot[0]
    disk = Disk(stock)
    banks = [Bank(bank) for bank in disk.banks]
    card = Card(image)
    status, writes = replay(stock, card, flash=banks)
    assert status['status'] == 0 and banks == [image[:-4]]*2
    disk.banks = list(map(bytearray, banks))
    assert status['writes'] == len(writes) == 2306
    # replay checks the readback of every 8 KiB Stock module 8 write.
    assert card.read_bytes >= len(image) and card.read_bytes % 512 == 0
    return disk, dict(sd_file_read=card.read_bytes//512, write_ops=len(writes),
                      mirror_read=sum(bank.reads for bank in banks)*CHUNK//512,
                      mirror_write=len(writes)*CHUNK//512, of_reads_readback=len(writes)*CHUNK//512)


def refuse(preboot, disk, packet, **fault):
    before = bytes(disk.area)
    with counters(preboot, disk, fault.get('fail_read')) as io:
        card_change(*preboot, disk, packet, ready=False, **fault)
    assert disk.area == before and not disk.writes and not disk.sd_writes
    return io


def provision(preboot, disk):
    with counters(preboot, disk) as io:
        card_change(*preboot, disk, preboot[0], ready=True)
    assert disk.writes == INITIAL_WRITES and disk.sd_writes
    identity = unpack_from('<I', preboot[0], recovery.START)[0]
    assert unpack_from('<4I', disk.io(wire.START)) == (wire.MAGIC, wire.FAMILY, wire.END, identity)
    return io


def confirm(preboot, disk, app, active):
    with counters(preboot, disk) as install:
        trial = launch(preboot, disk, app, active, app.packet, trial=True)
    assert install['sd_write'] and all(SLOTS[active] <= lba <= SLOTS[active]+wire.SECTORS
                                       or lba == wire.END-2+active for lba in disk.writes)
    with counters(preboot, disk) as restart:
        launch(preboot, disk, app, active)
    assert not disk.writes and not disk.sd_writes
    return dict(good='AB'[active], native_including_good=install, cold=restart), trial


def first(preboot, factory_disk, app, fill=0, *, dirty=False, mixed=False):
    disk = branch(factory_disk)
    if fill:
        disk.area[:] = bytes([fill])*len(disk.area)
    if mixed:
        # A nonuniform erased burst cannot be inferred from its first word.
        # Its last sector must actually change for the new slot to verify.
        assert not any(app.slot[-8196:-4])
        disk.io(wire.B-1, b'\xff'*512)
    if dirty:
        disk.area[RESIDUE] = 0x57
    installer = provision(preboot, disk)
    if dirty:
        assert disk.area[RESIDUE] == 0x57  # provisioning touches only control sectors
    result, trial = confirm(preboot, disk, app, 0)
    return dict(installer=installer, **result), disk, trial


def restore(preboot, disk, stock):
    area = {n: disk.io(n) for n in (wire.START, wire.A, LBA, wire.B, wire.B+1, wire.END-1)}
    area.update({0xcfff: b'q'*512, 0x71000: b'r'*512})
    result = cold(*preboot, stock, 'restore', banks=disk.banks, system=area)
    assert disk.banks == [stock[:-4]]*2 and not any(area[LBA])
    return result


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
    stock = build.load_stock()
    build.validate_image(stock)
    preboot = loader(args.preboot, args.preboot_elf, PREBOOT)
    app = Application(args.application.read_bytes(), args.application_elf)
    assert app.version == TARGET
    other = Application(wire.make(None, app.slot, 0, TARGET % 9999 + 1))
    report = dict(scope='PC ARM replay. Counts in sectors except writes marked as ops. Stock SD at file API. '
                        'Application entry and native_ready callback. TRIM only on explicit Stock recovery.',
                  stock_sha256=sha256(stock).hexdigest(), application=app.info,
                  offset=RESIDUE, lba=LBA, byte=0x57)
    disk, stock_io = factory(stock, preboot)
    rows = report['candidate'] = dict(sha256=sha256(preboot[0]).hexdigest(), stock_installer=stock_io)
    rows['zero'], _, _ = first(preboot, disk, app)
    rows['ff'], _, _ = first(preboot, disk, app, 255)
    rows['residue'], good, trial = first(preboot, disk, app, dirty=True)
    rows['mixed'], _, _ = first(preboot, disk, app, mixed=True)
    for case in ('zero', 'ff', 'residue', 'mixed'):
        assert rows[case]['installer']['ota_read'] == 11
    for root in (bytes(512), bytes(16)+good.io(wire.START)[16:]):
        damaged = branch(good)
        damaged.io(wire.START, root)
        refuse(preboot, damaged, app.packet)
    refuse(preboot, disk, preboot[0], fail_read=wire.B)
    refuse(preboot, trial, app.packet)
    card_change(*preboot, trial, b'x', ready=False, fixture=card_image(b'', 'empty'))
    assert trial.writes == [wire.A] and not trial.sd_writes
    confirm(preboot, trial, app, 0)
    rows['rearmed_A'] = True
    launch(preboot, good, other, 1, other.packet, trial=True)
    launch(preboot, good, other, 1)
    rows['updated_B'] = True
    rows['recovery'] = restore(preboot, good, stock)
    output.parent.mkdir(parents=True, exist_ok=True)
    with output.open('x', encoding='utf8') as stream:
        json.dump(report, stream, indent=2)
        stream.write('\n')
    print('First install, retries, protections and Stock recovery passed.', flush=True)


if __name__ == '__main__':
    main()
