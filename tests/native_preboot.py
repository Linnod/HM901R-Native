"""Emulate the Native-only preboot. All installer bytes stay on the PC."""
from hashlib import sha256
import json
from struct import pack_into, unpack_from

from tests.groups import Timings, check_seek, select
from tests.card_recovery import installer_faults, replay
from tests.catalog_ota import BOOT, Disk, GREEN, RED, arm, boot, uc
from tests.native_ota import CODE, TEXT
from tests.recovery_image import InstalledPreboot, card_image, cold, SECTORS
from tests import native_reference as reference
from tools import full_ota as wire
from tools.build import build, native_core, ota, recovery
from tools.build.versions import PREBOOT, PREBOOT_NAME, TARGET, NATIVE_NAME

LOW, HIGH = 0x03020000, 0x03090000
HANDOFF = BOOT


def card_change(image, sym, disk, card, *, ready, **options):
    """Keep the CPU supplied after POWERHOLD drops. Only a fresh press may reboot."""
    def inspect(cpu, timer):
        assert cpu.reg_read(arm.UC_ARM_REG_R0) == (7 if ready else 6)
        writes = len(disk.writes)
        power, reset = 0x50030000, 0xe000ed0c
        sequence = []
        samples = []

        def button(u, access, addr, size, value, ctx):
            pressed = len(samples) < 3 or len(samples) >= 5
            samples.append(pressed)
            u.mem_write(addr, (32 if pressed else 0).to_bytes(4, 'little'))

        def output(u, access, addr, size, value, ctx):
            if not sequence:
                assert disk.lights[-1] == 0
                if ready:
                    assert disk.lights[-3:] == [0, GREEN, 0]
                    assert 2000 <= timer.ticks - disk.led_trace[-2][0] <= 2001
                else:
                    assert disk.lights[-7:-1] == [RED, 0] * 3
            sequence.append((addr, value))
            if addr == reset:
                u.emu_stop()

        cpu.hook_add(uc.UC_HOOK_MEM_READ, button, begin=power+80, end=power+80)
        for addr in (power, reset):
            cpu.hook_add(uc.UC_HOOK_MEM_WRITE, output, begin=addr, end=addr)
        cpu.emu_start(sym['stop'] | 1, 0, count=1000000)
        assert sequence == [(power, 0), (power, 64), (reset, 0x05fa0004)], sequence
        assert len(samples) == 15 and len(disk.writes) == writes

    boot(image, sym, disk, card, native_stop=sym['stop'] & ~1, handoff=inspect, **options)


INITIAL_WRITES = [wire.A, wire.B, wire.STAGE, wire.END-2, wire.END-1, wire.START]


def provisioning_checks(image, sym, full):
    disk = Disk(image)
    good = bytearray(full[:512])
    pack_into('<I', good, 16, ota.GOOD)
    pack_into('<II', good, 52, 1, 1)
    for slot in (wire.A, wire.B):
        disk.io(slot, good)
        disk.writes.clear()
        card_change(image, sym, disk, full, ready=False)
        assert not disk.writes and not disk.sd_writes and disk.io(slot) == good
        disk.io(slot, bytes(512))

    disk.area[:] = b'\xff'*len(disk.area)
    disk.writes.clear()
    card_change(image, sym, disk, b'', ready=False, fail_read=wire.B)
    assert not disk.writes and not disk.sd_writes
    card_change(image, sym, disk, b'', ready=True)
    assert disk.writes == INITIAL_WRITES
    root = disk.io(wire.START)
    disk.io(wire.START, root[:16]+bytes(496))
    disk.writes.clear()
    card_change(image, sym, disk, b'', ready=True)
    assert disk.writes == INITIAL_WRITES and disk.io(wire.START) == root
    return dict(protected_good=True, erased_ff_retry=True, torn_root_retried=True)


def application_checks(image, sym, disk):
    def wait(card=b'', **options):
        card_change(image, sym, disk, card, ready=False, **options)

    def launch(slot, card=b'', *, wide=False, confirm=True, **options):
        addr = LOW if wide else TEXT
        def inspect(cpu, timer):
            h = unpack_from('<11I', cpu.mem_read(HANDOFF, 44))
            assert h[:2] == (wire.MAGIC, slot) and h[8] == sym['native_ready']
            if wide:
                assert bytes(cpu.mem_read(LOW, HIGH-LOW)) == CODE + bytes(HIGH-LOW-20) + b'END!'
            if confirm:
                assert h[10] == 90
                assert unpack_from('<I', disk.io((wire.A,wire.B)[slot]), 16)[0] == ota.GOOD
            else:
                assert h[6] == ota.TRIAL
        boot(image, sym, disk, card, native_stop=addr+(12 if confirm else 0),
             handoff=inspect, **options)

    first = wire.native_image([(TEXT, CODE, len(CODE))], TEXT+1)
    wide = wire.native_image([(LOW, CODE, HIGH-LOW-4), (HIGH-4, b'END!', 4)], LOW+1)
    full = wire.make(None, first, 0, 1)
    for fault in ('bad_length', 'bad_csd'):
        rejected = Disk(image)
        card_change(image, sym, rejected, full, ready=False, sdsc=fault)
        assert not rejected.writes and not rejected.sd_writes
    delta = wire.make(first, wide, 1, 2)
    # Stock may already have removed the installer from this FAT32 card.
    card_change(image, sym, disk, full, ready=True, fixture=card_image(full, 'empty'))
    assert not disk.sd_writes
    assert disk.writes == INITIAL_WRITES
    disk.writes.clear()
    wait(delta)
    unknown = bytearray(full)
    pack_into('<I', unknown, 44, 1)  # retired application type
    pack_into('<I', unknown, 48, wire.rock(unknown[:48]))
    wait(bytes(unknown))
    assert not disk.writes
    protected = provisioning_checks(image, sym, full)
    launch(0, full, fifo=True, confirm=False)
    wait(full)
    assert not disk.sd_writes
    assert not disk.metrics['writes']
    wait()
    assert disk.io(wire.A)[60] == 1
    wait(full, fixture=card_image(full, 'empty'))
    assert disk.io(wire.A)[60] == 0
    # Fragmented FAT32 with two mirrors, hints, a directory with the
    # same alias and a neighboring unrelated file. Only the IMG is freed.
    fat,root=2080,2048+32+2*1024+7*8
    card=card_image(full,'ok',copies=2)
    card[root][64:75]=b'MUSIC   FLA'
    pack_into('<HI',card[root],90,10,512)
    pack_into('<I',card[fat],40,0x0fffffff)
    card[fat+1024]=card[fat].copy()
    pack_into('<HH',card[2048],48,1,6)
    for sector in (2049,2055):
        info=card[sector]=bytearray(512)
        pack_into('<I',info,0,0x41615252)
        pack_into('<III',info,484,0x61417272,100,30)
        pack_into('<I',info,508,0xaa550000)
    expected={k:bytearray(v) for k,v in card.items()}
    for sector in (2049,2055): expected[sector][488:496]=bytes([255])*8
    expected[root][32]=0xe5
    for sector in (fat,fat+1024):
        for cluster in (12,15): pack_into('<I',expected[sector],cluster*4,0)
    # A failed directory write must not free a live chain or undo GOOD.
    # On SDSC, reuse the selected card, but reselect if its RCA stops answering.
    for kind, starts in (('legacy', 1), ('lost_session', 2)):
        retry = Disk(image)
        media = {k:bytearray(v) for k,v in card.items()}
        for fail in (root, None):
            boot(image, sym, retry, full, fixture=media, fail_sd_write=fail, sdsc=kind,
                 native_stop=TEXT+12, handoff=lambda cpu,timer: None)
            assert retry.sd_commands[13] == 1 + retry.sd_commands[24] and retry.sd_commands[0] == starts
            assert unpack_from('<I', retry.io(wire.A), 16)[0] == ota.GOOD
            assert bool(retry.io(wire.A)[60]) == bool(fail)
            if fail:
                assert media[root] == card[root] and media[fat] == card[fat]
        assert media == expected
    # SDSC can still be programming after DTO. Fail the first readback
    # and the first mirror write, then require a complete unlink in one boot.
    retry = Disk(image)
    media = {k:bytearray(v) for k,v in card.items()}
    boot(image, sym, retry, full, fixture=media, fail_sd_write=fat+1024, sdsc='slow_cleanup',
         native_stop=TEXT+12, handoff=lambda cpu,timer: None)
    assert retry.sd_commands[24] == 6 and retry.sd_commands[13] == 19
    assert media == expected and not retry.io(wire.A)[60]
    # Start with a dirty FIFO, then reject CMD24 with its prefix still
    # queued. The retry must verify the old sector and write it only once.
    retry = Disk(image)
    media = {k:bytearray(v) for k,v in card.items()}
    boot(image, sym, retry, full, fixture=media, sdsc='reject_prefill',
         native_stop=TEXT+12, handoff=lambda cpu,timer: None)
    assert retry.sd_commands[24] == 6 and retry.sd_writes == [2049,2055,root,fat+1024,fat]
    assert media == expected and not retry.io(wire.A)[60]
    # A missing status after FSInfo or the directory write must not
    # strand the file or its allocation. Leave invalidated hints alone.
    for kind in ('delayed_status', 'stuck_program', 'protected'):
        retry = Disk(image)
        media = {k:bytearray(v) for k,v in card.items()}
        media[2055][:] = expected[2055]
        boot(image, sym, retry, full, fixture=media, sdsc=kind,
             native_stop=TEXT+12, handoff=lambda cpu,timer: None)
        assert unpack_from('<I', retry.io(wire.A), 16)[0] == ota.GOOD
        if kind == 'delayed_status':
            assert retry.sd_writes == [2049, root, fat+1024, fat]
            assert media == expected and not retry.io(wire.A)[60]
        else:
            assert retry.sd_writes == [2049] and retry.io(wire.A)[60]
            assert media[root] == card[root] and media[fat] == card[fat] and media[fat+1024] == card[fat+1024]
            if kind == 'protected':
                assert retry.sd_commands[13] == 2
    # Hold DAT0 after the first FAT mirror DTO. TIMER0 samples advance
    # by 1 ms, so sample 10000 is 9999 ms after the initial timestamp.
    for kind in ('late_dat0', 'stuck_dat0'):
        retry = Disk(image)
        media = {k:bytearray(v) for k,v in card.items()}
        media[2055][:] = expected[2055]
        timer = boot(image, sym, retry, full, fixture=media, sdsc=kind,
                     native_stop=TEXT+12, handoff=lambda cpu,timer: timer)
        assert unpack_from('<I', retry.io(wire.A), 16)[0] == ota.GOOD
        assert timer.ticks - timer.busy_start >= 10000
        if kind == 'late_dat0':
            assert retry.sd_writes == [2049, root, fat+1024, fat]
            assert media == expected and not retry.io(wire.A)[60]
        else:
            from tools.diagnostics.boot_log import decode
            events = [e for lba,data in retry.boot_log.items() if lba>=0xe7e010
                      for e in decode(data)['pages'][0]['events']]
            assert any(e.get('busy_ms')==10000 and e['lba']==fat+1024 for e in events)
            assert retry.sd_writes == [2049, root, fat+1024] and retry.io(wire.A)[60]
            assert retry.sd_commands[13] == 3 and media[fat] == card[fat]
    launch(0,full,fixture=card,fail_sd_write=root)
    assert disk.io(wire.A)[60] and card[root][32]!=0xe5
    assert unpack_from('<I',card[fat],48)[0]==15
    # A replacement with a copied header and damaged body is not ours.
    bad=bytearray(full)
    bad[-1]^=1
    launch(0,bytes(bad))
    assert not disk.sd_writes and disk.io(wire.A)[60]
    # Remove the matching staged copy too, without touching its successor.
    pos=(wire.STAGE-wire.START)*512
    disk.area[pos:pos+len(full)]=full
    disk.area[pos+len(full)]=0x57
    launch(0,full,fixture=card)
    assert card==expected and not disk.io(wire.A)[60]
    assert not any(disk.area[pos:pos+len(full)]) and disk.area[pos+len(full)]==0x57
    assert disk.sd_writes==[2049,2055,root,fat+1024,fat]
    # Keep TEXT within both historical address ranges and force a cache hit.
    # The unsupported ABI alone must reject this otherwise valid application.
    offset = (wire.A+1-wire.START)*512
    cache = (wire.END-2-wire.START)*512
    original = disk.area[cache:cache+512]
    pack_into('<I', disk.area, offset+4, 1)
    pack_into('<I', disk.area, cache+16, wire.rock(disk.area[offset:offset+512]))
    pack_into('<I', disk.area, cache+20, wire.rock(disk.area[cache:cache+20]))
    wait()
    assert not disk.metrics['writes']
    disk.area[offset:offset+512] = first[:512]
    disk.area[cache:cache+512] = original
    # A retired receipt must allow returning to exactly the prior full IMG.
    launch(1, wire.make(None, wide, 0, 2), wide=True)
    launch(0, full)
    assert disk.sd_writes and disk.io(wire.A)[:16] == full[:16]
    launch(1, delta, wide=True, confirm=False)
    launch(0, delta)
    assert not disk.metrics['writes']
    # Failed card TRIAL cannot suppress an independent staged delivery.
    pos = (wire.STAGE-wire.START)*512
    disk.area[pos:pos+len(delta)] = delta
    disk.fail=wire.STAGE+2
    launch(1, wide=True)
    assert disk.io(wire.B)[60] and disk.io(wire.STAGE)==delta[:512]
    disk.fail=None
    launch(1, wide=True)
    assert not disk.io(wire.B)[60] and not any(disk.area[pos:pos+len(delta)])
    launch(1, wide=True)
    assert not disk.metrics['writes']
    # Force cache hits so that descriptor rejection precedes handoff.
    off = (wire.B+1-wire.START)*512
    cache = (wire.END-1-wire.START)*512
    malformed = (
        (0, 0), (1, 1), (1, 3), (2, 513), (2, 0xffffffff), (3, 0), (3, 9),
        (4, LOW), (4, HIGH-7), (5, 0), (6, LOW-4), (6, 0xfffffffc),
        (7, 0xfffffffc), (8, 0xffffffff), (8, 12), (8, HIGH-LOW),
        (9, HIGH), (9, LOW+4), (9, HIGH-3), (11, 8), (12, 1),
    )
    for index, value in malformed:
        disk.area[off:off+512] = wide[:512]
        pack_into('<I', disk.area, off+index*4, value)
        pack_into('<I', disk.area, cache+16, wire.rock(disk.area[off:off+512]))
        pack_into('<I', disk.area, cache+20, wire.rock(disk.area[cache:cache+20]))
        launch(0)
        assert not disk.metrics['writes']
    # Damage both applications, retain the root, recover from a full card.
    disk.area[(wire.A+1-wire.START)*512] ^= 1
    wait()
    # A different valid staging package must survive a card installation.
    disk.area[pos:pos+len(delta)]=delta
    rescue_version = 3
    launch(0, wire.make(None, first, 0, rescue_version))
    assert disk.area[pos:pos+len(delta)]==delta and disk.sd_writes
    disk.area[pos:pos+len(delta)]=bytes(len(delta))
    return dict(boundary_bytes=HIGH-LOW, provisioning=protected, rescue_version=rescue_version,
                protected_good=True, full_return=True,
                invalid_descriptors=len(malformed), failed_trial='rolled back',
                interrupted_first_install='rearmed on empty FAT32 root',
                retired_card='two FATs and FSInfo', staged_delta='confirmed and erased after retry', both_invalid='recovered from card')


def replacement_checks(image, sym, update, stock, disk, *, deferred_cleanup=False, card_after=None):
    # Every access outside the mirrors is checked by cold(), including
    # preservation of the live root, application selectors and stage.
    system = {k:disk.io(k) for k in (wire.START, wire.A, wire.B, wire.STAGE, wire.END-1)}
    system.update({k:b'!'*512 for k in (0xcfff,0xd000,0x20000,0x70fff,0x71000)})
    results = {}

    def case(name, card, mode, **kwargs):
        print('Preboot:', name)
        layout = system.copy()
        if mode == 'reject':
            # With no app a rejection must go to the card rescue state.
            layout[wire.A] = layout[wire.B] = bytes(512)
        results[name] = cold(image, sym, card, mode, system=layout,
                             self_update=True, deferred_cleanup=deferred_cleanup, **kwargs)

    snapshots = {}
    case('replace', update, 'restore', snapshots=snapshots, banks=disk.banks, card_after=card_after)
    if not deferred_cleanup:
        case('installer_cleanup_error', update, 'cleanup_error')
    assert results['replace']['writes'] == 2*results['replace']['first_commit']
    assert len(snapshots) == 5
    for number in (17, results['replace']['first_commit']):
        banks, saved = snapshots[number]
        assert saved == system and banks[0] == image[:-4]
        case('retry_'+str(number), update, 'retry', banks=banks)
    case('readback_error', update, 'descriptor_error')
    case('copy_error', update, 'copy_error')
    case('damaged', update[:-4]+bytes(4), 'reject')
    foreign = bytearray(update)
    foreign[ota.META+4] ^= 1
    build.update_crc(foreign, ota.TABLE)
    case('other_family', bytes(foreign), 'reject')
    case('no_complete_source', update, 'reject', banks=[bytearray(len(image)-4) for _ in range(2)])
    print('Preboot: Stock recovery')
    def recover_stock(*args, **kwargs):
        return cold(image, sym, stock, *args, legacy_led=deferred_cleanup, **kwargs)
    cuts = {}
    results['stock'] = recover_stock('restore', system=system.copy(), snapshots=cuts)
    for position in (17, results['stock']['first_commit']):
        banks, saved = cuts[position]
        results[f'stock_retry_{position}'] = recover_stock('retry',banks=banks,system=saved)
    results['cleanup_error'] = recover_stock('cleanup_error', system=system.copy())
    for profile in ('standard', 'no_lock', 'bad_hs', 'four', 'narrow'):
        print('Preboot: Stock fallback', profile)
        results[profile] = recover_stock('restore', system=system.copy(), profile=profile)
    for interruption in ('before', 'during', 'after', 'write_error', 'descriptor_error'):
        results['stock_'+interruption] = recover_stock(interruption, system=system.copy())
    for mode in ('replace', 'stock'):
        # Two short probes and at most one complete survivor read.
        assert results[mode]['before_first_write'][0] <= SECTORS+64
        assert results[mode]['mirror_blocks'][1] < 64
        assert results[mode]['transfer_bytes'] < 30*1024*1024
    return results


def check_application(folder, image, sym, disk, base_packet, groups, timings):
    from tests.native_core import acceptance
    print(f'Preboot {PREBOOT_NAME}, Native {NATIVE_NAME}')
    with timings.measure('basic'):
        header, blob, usb_bytes = native_core.resources()
        raw, symbols, segment = native_core.compile_core(header)
        from tools.diagnostics.journal import line_at
        elf = native_core.compiler.read_elf(raw)
        assert str(build.ROOT).encode() not in raw and build.ROOT.as_posix().encode() not in raw
        assert line_at(elf, symbols['native_entry'] & ~1), 'Missing Native source locations'
        slot = native_core.application(segment, symbols['native_entry'], blob)
        packet = wire.make(None, slot, 0, TARGET)
        assert wire.reconstruct(None,packet)==slot
    from tests import history_arm, native_usb, music_plan, native_clock, native_transition, preload
    from tests import fs_api_tags, native_idle, player_client, player_controls, player_library
    from tests import player_ota, player_transport, publication
    import unittest

    def unit(module):
        suite = unittest.defaultTestLoader.loadTestsFromModule(module)
        result = unittest.TextTestRunner().run(suite)
        assert result.testsRun and result.wasSuccessful()
        return result.testsRun

    tasks = {
        'usb': lambda: native_usb.check(symbols, segment, slot),
        'client': lambda: unit(player_client),
        'publication': lambda: unit(publication),
        'history': lambda: history_arm.check(symbols, segment),
        'transport': player_transport.run,
        'library': lambda: player_library.check(symbols, segment),
        'music_plan': lambda: music_plan.check(symbols, segment),
        'preload': lambda: preload.check(symbols, segment, slot),
        'playback_clock': lambda: native_clock.check(symbols, segment),
        'transitions': lambda: native_transition.check(symbols, segment),
        'scan_clock': lambda: player_library.clock_trials(symbols, segment),
        'metadata': lambda: fs_api_tags.check(symbols, segment),
        'controls': lambda: player_controls.check(symbols, segment),
        'standby': lambda: native_idle.check(symbols, segment, elf),
        'ota': lambda: player_ota.check(symbols, segment),
    }
    player = {}
    native = {}
    keys = dict(history='battery_history', client='client_tests', publication='publication_tests')
    for name, run in tasks.items():
        if name in groups:
            with timings.measure(name):
                if name == 'usb':
                    native['usb_msc'] = run()
                else:
                    player[keys.get(name, name)] = run()
    if player:
        native['player_api'] = player
    if 'seek' in groups:
        with timings.measure('seek'):
            timings.seek_seconds = check_seek()
    for name in ('boot', 'integration'):
        if name in groups:
            with timings.measure(name):
                native.update(acceptance(image, sym, packet, symbols, segment, usb_bytes, disk,
                                         boot_only=name == 'boot'))
                if not isinstance(image, InstalledPreboot):
                    from tests import boot_journal
                    native['boot_log'] = boot_journal.check(image, sym, symbols, segment)
                    native['sdsc'] = {}
                    for kind in ('legacy', 'v2'):
                        print('Preboot: 1 GiB SDSC', kind)
                        fresh = Disk(image)
                        card_change(image, sym, fresh, image, ready=True, sdsc=kind)
                        assert fresh.sd_writes
                        native['sdsc'][kind] = acceptance(image, sym, packet, symbols, segment,
                                                         usb_bytes, fresh, boot_only=True, sdsc=kind)
    assert groups == timings.seconds.keys() - {'installation'}
    if base_packet is not None:
        with timings.measure('exact_delta'):
            previous, version, base_crc = wire.validate(base_packet)
            if previous:
                raise ValueError('Expected an independent full Native base')
            print(f'Preboot: exact update from version {version} CRC {base_crc:08X} to {TARGET}')
            base = wire.reconstruct(None, base_packet)
            delta = wire.exact_delta(base_packet, packet)
            assert wire.reconstruct(base, delta, base_version=version) == slot
            staged=Disk(image)
            if not isinstance(image, InstalledPreboot):
                card_change(image,sym,staged,image,ready=True)
            installed_root = staged.io(wire.START)
            seed=wire.make(None,wire.native_image([(TEXT,CODE,len(CODE))],TEXT+1),0,version % 9999 + 1)
            boot(image,sym,staged,seed,native_stop=TEXT+12,handoff=lambda cpu,timer: None)
            entry=unpack_from('<I',base,16)[0]
            def confirm(cpu,timer):
                h=unpack_from('<10I',cpu.mem_read(HANDOFF,40))
                assert h[:4]==(wire.MAGIC,1,version,base_crc) and h[6]==ota.TRIAL
                cpu.reg_write(arm.UC_ARM_REG_R0,0)
                cpu.reg_write(arm.UC_ARM_REG_LR,entry|1)
                cpu.emu_start(h[8]|1,entry&~1,count=30000000)
                assert cpu.reg_read(arm.UC_ARM_REG_R0)==1 and unpack_from('<I',staged.io(wire.B),16)[0]==ota.GOOD
            pos=(wire.STAGE-wire.START)*512
            boot(image,sym,staged,base_packet,native_stop=entry&~1,handoff=confirm)
            staged.area[pos:pos+len(delta)]=delta
            checked = acceptance(image, sym, packet, symbols, segment, usb_bytes, staged, staged=delta)
            assert staged.io(wire.START) == installed_root
            native['exact_delta'] = dict(checked, source_version=version, source_crc=base_crc,
                                         source_sha256=sha256(base_packet).hexdigest(),
                                         target_version=TARGET, target_crc=wire.validate(packet)[2],
                                         bytes=len(delta), sha256=sha256(delta).hexdigest(),
                                         prefer_full=len(delta)>=len(packet), identical=base_packet==packet,
                                         metadata_only=base==slot and version!=TARGET)
            (folder/'delta.bin').write_bytes(delta)
    if 'integration' in groups:
        from tests.native_errors import DEADLINES
        native['silent_worker'] = {str(k): list(v) for k, v in DEADLINES.items()}
        native['resource_errors'] = ['AAC', 'OGG']
        native['worker_recovery'] = 'WAV PCM after each failure, automatic queue advance on FLAC startup timeout'
    native.update(code_bytes=len(segment[1]), free_bytes=HIGH-segment[0]-segment[2],
                  state_bytes=segment[2]-len(segment[1]), pmu_bytes=symbols['pmu_end']-0x03092000,
                  pcm_formats='MP3 WMA AAC WAV OGG APE FLAC ALAC DFF DSF AIFF'.split(),
                  resources_bytes=len(blob), packet_bytes=len(packet), sha256=sha256(packet).hexdigest(),
                  version=TARGET, name=NATIVE_NAME, crc=wire.validate(packet)[2],
                  img=f'native-{NATIVE_NAME}.bin', elf=f'native-{NATIVE_NAME}.elf',
                  elf_sha256=sha256(raw).hexdigest())
    return native, packet, raw


def save_result(folder, result, files):
    report = folder/'checks.json'
    for name, data in files:
        path = folder/name
        path.write_bytes(data)
        assert path.read_bytes() == data
    report.write_text(json.dumps(result, indent=2)+'\n', encoding='utf8')
    print('Passed:', report)


def check_player(folder, *, groups, base_packet=None):
    if not __debug__:
        raise ValueError('Native acceptance requires assertions')
    folder.mkdir(parents=True, exist_ok=True)
    (folder/'checks.json').unlink(missing_ok=True)
    loader_raw = reference.ELF.read_bytes()
    image = InstalledPreboot(loader_raw)
    print('Native: installed Preboot, pinned board responses')
    disk = Disk(image)
    root = disk.io(wire.START)
    timings = Timings()
    native, packet, raw = check_application(folder, image, image.sym, disk, base_packet, groups, timings)
    assert disk.io(wire.START) == root
    result = dict(scope='PC emulation only', mode='installed', preboot=reference.LOADER,
                  reference_sha256=reference.DIGEST, application=native)
    result.update(timings.report())
    save_result(folder, result, [(reference.ELF.name, loader_raw),
                                 (native['img'], packet), (native['elf'], raw)])
    return packet


def check(folder=None, *, base_packet=None):
    if not __debug__:
        raise ValueError('Preboot acceptance requires assertions')
    if folder is None:
        folder = build.ROOT/'out/native-preboot'
    folder.mkdir(parents=True, exist_ok=True)
    report = folder/'checks.json'
    report.unlink(missing_ok=True)
    timings = Timings()
    with timings.measure('installation'):
        print('Preboot: checking reference measurements against Stock')
        if json.loads(reference.encoded()) != reference.vectors():
            raise ValueError('Stock responses differ from the Native fixture')
        stock = build.load_stock()
        build.validate_image(stock)
        elf = recovery.compile_sys()
        image, sym = ota.native_bootstrap(stock, PREBOOT, elf)
        loader_raw = elf.stream.getvalue()
        identity = unpack_from('<I', image, recovery.START)[0]
        normalized = bytearray(image[:-4])
        pack_into('<I', normalized, recovery.START, 0)
        assert identity and build.rockchip_crc32(normalized, ota.TABLE) == identity
        assert build.validate_image(image) == f'HM901R OTA {PREBOOT:04d}'
        update, newer = ota.native_bootstrap(stock, PREBOOT % 9999 + 1, elf)
        print('Preboot: Stock installer on virtual eMMC')
        banks = [bytearray(stock[:-4]) for _ in range(2)]
        init, writes = replay(stock, image, flash=banks)
        assert init['status'] == 0 and len(writes) == 2306 and banks == [image[:-4]]*2
        failures = installer_faults(stock, image)
        disk = Disk(image)
        disk.banks = banks
        print('Preboot: Native ABI 2, card, staging, rollback and recovery')
        card_change(image, sym, disk, image, ready=True)
        assert disk.sd_writes and disk.sd_writes[0] == 2048+32+1024+7*8
        assert disk.writes[-1] == wire.START
        scenarios = Disk(image)
        app = application_checks(image, sym, scenarios)
    native, packet, raw = check_application(folder, image, sym, disk, base_packet, select(['full']), timings)
    native['first_install'] = 'Stock, preboot, IMG retired, green 2 s, power off, fresh POWER, full Native'
    with timings.measure('recovery'):
        disk = scenarios
        media = {}
        replaced = replacement_checks(image, sym, update, stock, disk, card_after=media)
        replaced['stock_sdsc'] = cold(image, sym, stock, 'restore', sdsc='legacy')
        # On a fresh installation both complete mirrors must verify before
        # the selectors are cleared, even when the initial probes match.
        for index in (0, 1):
            damaged = Disk(image)
            damaged.banks[index][0x2F8C0] ^= 1
            card_change(image, sym, damaged, image, ready=False)
            assert not damaged.writes and not damaged.sd_writes
            replaced[f'invalid_mirror_{index}'] = 'provisioning blocked'
        # Boot the actual updated pair, keeping the installed slot and its original installation ID.
        before = bytes(disk.area)
        def inspect(cpu, timer):
            assert unpack_from('<3I',cpu.mem_read(BOOT,12)) == (wire.MAGIC,0,app['rescue_version'])
        boot(update, newer, disk, update, fixture=media, native_stop=TEXT+12, handoff=inspect, sdsc='legacy')
        assert not disk.sd_writes and not disk.sd_commands[18] and disk.sd_commands[17] < 64
        # A reset before the first directory write leaves the same IMG on the card.
        boot(update, newer, disk, update, native_stop=TEXT+12, handoff=inspect)
        assert bytes(disk.area) == before and not disk.metrics['writes']
        assert disk.sd_writes and disk.sd_writes[0]==2048+32+1024+7*8
    preboot = dict(version=PREBOOT, name=PREBOOT_NAME, identity=identity, bytes=len(image),
                   checksum=unpack_from('<I', image, len(image)-4)[0],
                   img=f'preboot-{PREBOOT_NAME}.bin', elf=f'preboot-{PREBOOT_NAME}.elf',
                   sha256=sha256(image).hexdigest(), elf_sha256=sha256(loader_raw).hexdigest(),
                   sections={section.name: section.data_size for section in elf.iter_sections()
                             if section['sh_flags'] & 2})
    result = dict(scope='PC emulation only', mode='installation', stock_sha256=sha256(stock).hexdigest(),
                  reference_sha256=reference.DIGEST,
                  preboot=preboot, stock_install_writes=len(writes), stock_install_faults=failures,
                  applications=app, application=native, recovery=replaced,
                  reboot_with_same_installer='removed before reset, leftover cleanup also verified')
    result.update(timings.report())
    save_result(folder, result, [(preboot['img'], image), (preboot['elf'], loader_raw),
                                 (native['img'], packet), (native['elf'], raw)])
    return stock, image, packet
