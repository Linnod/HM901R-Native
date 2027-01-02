"""Freestanding Native ABI 2 and its independently linked overlays."""
import math
import os
import subprocess
import tempfile
import struct
from zlib import crc32
from pathlib import Path
from tools.diagnostics import fatfs
from tools.build import build, compiler
from tools import full_ota as wire

RESOURCE_BASE = 0x72000
DECODERS = build.ROOT/'src/decoders'
THUMB = ['cc', '-target', 'thumb-freestanding-eabi', '-mcpu=cortex_m3', '-std=gnu11',
         '-ffreestanding', '-fno-stack-protector', '-fno-builtin',
         '-ffunction-sections', '-fdata-sections']


def worker_bytes(elf, kib):
    section = elf.get_section_by_name('.image')
    assert section['sh_addr'] == 0 and 0 < section.data_size <= kib*1024
    return section.data()


def host_bytes(elf):
    """Check the actual load address, API table and separate NOLOAD work area."""
    code = elf.get_section_by_name('.overlay')
    state = elf.get_section_by_name('.host_state')
    assert code['sh_addr'] == elf.header['e_entry'] == 0x03014000
    assert 0 < code.data_size <= 0x03017000 - code['sh_addr']
    if state is not None and state.data_size:
        assert state['sh_type'] == 'SHT_NOBITS' and state['sh_addr'] == 0x03017000
        assert state['sh_addr'] + state.data_size <= 0x0301bc00
    return code.data()


def compile_usb():
    src = build.ROOT/'src'
    args = ['cc', '-target', 'thumb-freestanding-eabi', '-mcpu=cortex_m3', '-std=gnu11',
            '-O2', '-Werror', '-ffreestanding', '-fno-stack-protector', '-fno-builtin',
            '-nostdlib', '-ffunction-sections', '-fdata-sections', '-Wl,--gc-sections',
            '-Wl,-e,usb_entry', '-Wl,-T,'+str(src/'usb/usb.ld'), src/'usb/usb.c']
    raw = compiler.compile_elf('usb', args, source_root=src/'usb')
    elf = compiler.read_elf(raw)
    assert elf.header['e_entry']==0x03000001
    overlay = elf.get_section_by_name('.overlay')
    assert overlay['sh_addr'] == 0x03000000 and 0 < overlay.data_size <= 65536
    return overlay.data()


def compile_stream_overlay():
    """Compile the shared BB image for MP3 and DSD."""
    mp3 = DECODERS/'mp3'
    lib = mp3/'libmad'
    sources = [
        DECODERS/'bb_stream.c', mp3/'overlay.c',
        lib/'bit.c', lib/'stream.c', lib/'frame.c', lib/'layer3.c',
        lib/'huffman.c', lib/'synth.c',
    ]
    args = [
        *THUMB, '-O2', '-fno-unroll-loops', '-nostdlib',
        '-I', str(lib), '-I', str(mp3/'overlay_inc'),
        '-Wl,--gc-sections', '-Wl,-e,bb_reset', '-Wl,-T,'+str(mp3/'overlay.ld'),
        *[str(s) for s in sources],
    ]
    (build.ROOT/'tmp').mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True, dir=build.ROOT/'tmp') as td:
        work = Path(td)
        (work/'dsd_taps.h').write_text(''.join(
            'static const int16_t taps%d[]={' % r + ','.join(map(str,dsd_taps(r)))+'};\n'
            for r in (32,64)), encoding='ascii')
        raw = compiler.compile_elf('bb_stream', args+['-I', str(work)], source_root=mp3)
    return worker_bytes(compiler.read_elf(raw), 96)


def compile_ape_overlay():
    """Compile the bare-metal Cortex-M3 #1 (BB/CAL) libdemac APE image (<= 64 KiB)."""
    demac = DECODERS/'ape'
    inc = demac/'overlay_inc'
    sources = [
        demac/'bb_ape.c',
        demac/'libdemac/entropy.c',
        demac/'libdemac/predictor.c',
        demac/'libdemac/filter_32_10.c',
        demac/'libdemac/filter_256_13.c',
    ]
    args = [
        *THUMB, '-O2', '-fwrapv', '-nostdlib',
        '-I', str(inc), '-I', str(demac), '-I', str(demac/'libdemac'),
        '-Wl,--gc-sections', '-Wl,-e,bb_reset', '-Wl,-T,'+str(demac/'bb_ape.ld'),
        *[str(s) for s in sources],
    ]
    raw = compiler.compile_elf('bb_ape', args, source_root=demac)
    elf = compiler.read_elf(raw)
    return worker_bytes(elf, 64)


def compile_alac_overlay():
    """Compile the bare-metal Cortex-M3 #1 (BB/CAL) libalac ALAC image (<= 64 KiB)."""
    alac = DECODERS/'alac'
    inc = DECODERS/'ape'/'overlay_inc'
    sources = [
        alac/'bb_alac.c',
        alac/'libalac/alac.c',
    ]
    args = [
        *THUMB, '-O2', '-nostdlib', '-DALAC_BB_TARGET',
        '-I', str(inc), '-I', str(alac), '-I', str(alac/'libalac'),
        '-Wl,--gc-sections', '-Wl,-e,bb_reset', '-Wl,-T,'+str(alac/'bb_alac.ld'),
        *[str(s) for s in sources],
    ]
    raw = compiler.compile_elf('bb_alac', args, source_root=alac)
    elf = compiler.read_elf(raw)
    return worker_bytes(elf, 64)


def compile_wma_overlay():
    """Compile the bare-metal Cortex-M3 #1 (BB/CAL) libwma WMAv1/v2 image (<= 128 KiB)."""
    wma = DECODERS/'wma'
    shim = wma/'shim'
    sources = [
        wma/'bb_wma.c',
        wma/'libwma'/'wmadeci.c',
        wma/'libwma'/'wmafixed.c',
        wma/'lib'/'mdct.c',
        wma/'lib'/'mdct_lookup.c',
        wma/'lib'/'fft-ffmpeg.c',
        wma/'lib'/'ffmpeg_bitstream.c',
    ]
    args = [
        *THUMB, '-O2', '-nostdlib',
        '-include', str(shim/'codecs.h'),
        '-I', str(shim), '-I', str(wma), '-I', str(wma/'lib'),
        '-I', str(wma/'libwma'),
        '-Wl,--gc-sections', '-Wl,-e,bb_reset', '-Wl,-T,'+str(wma/'bb_wma.ld'),
        *[str(s) for s in sources],
    ]
    raw = compiler.compile_elf('bb_wma', args, source_root=wma)
    elf = compiler.read_elf(raw)
    return worker_bytes(elf, 128)


def compile_ogg_overlay():
    """Compile the bare-metal Cortex-M3 #1 (BB/CAL) Xiph Tremor lowmem Ogg Vorbis image (<= 128 KiB)."""
    ogg = DECODERS/'ogg'
    tr = ogg/'tremor'
    shim = ogg/'shim'
    wma_shim = DECODERS/'wma'/'shim'
    # Hot DSP loops compiled at -O2 for 144 MHz headroom; cold files at -Oz to fit 128 KiB.
    specs = [
        (ogg/'bb_ogg.c', '-Oz'),
        (shim/'ogg_arena.c', '-Oz'),
        (tr/'bitwise.c', '-O2'),
        (tr/'codebook.c', '-O2'),
        (tr/'dsp.c', '-O2'),
        (tr/'floor0.c', '-Oz'),
        (tr/'floor1.c', '-O2'),
        (tr/'floor_lookup.c', '-Oz'),
        (tr/'framing.c', '-Oz'),
        (tr/'info.c', '-Oz'),
        (tr/'mapping0.c', '-O2'),
        (tr/'mdct.c', '-O2'),
        (tr/'misc.c', '-Oz'),
        (tr/'res012.c', '-O2'),
        (tr/'vorbisfile.c', '-Oz'),
    ]
    env = dict(os.environ, ZIG_GLOBAL_CACHE_DIR=str(build.ROOT/'tmp'/'zig-global'),
               ZIG_LOCAL_CACHE_DIR=str(build.ROOT/'tmp'/'zig-cache'))
    zig = compiler.zig_binary(env)
    with tempfile.TemporaryDirectory(dir=build.ROOT/'tmp', ignore_cleanup_errors=True) as temp:
        return link_ogg(Path(temp), specs, zig, env, ogg, tr, shim, wma_shim)


def link_ogg(work, specs, zig, env, ogg, tr, shim, wma_shim):
    objs = []
    for src, opt in specs:
        obj = work/(src.stem + '.o')
        args = [
            str(zig), 'cc', '-c', '-target', 'thumb-freestanding-eabi', '-mcpu=cortex_m3', '-std=gnu11',
            opt, '-ffreestanding', '-fno-stack-protector', '-fno-builtin',
            '-ffunction-sections', '-fdata-sections', '-Wno-everything',
            '-D_ogg_malloc=lm_malloc', '-D_ogg_calloc=lm_calloc',
            '-D_ogg_realloc=lm_realloc', '-D_ogg_free=lm_free',
            '-Dalloca=__builtin_alloca',
            '-DLITTLE_ENDIAN=1234', '-DBIG_ENDIAN=4321', '-DBYTE_ORDER=1234',
            '-I', str(shim), '-I', str(wma_shim), '-I', str(tr),
            str(src), '-o', str(obj),
        ]
        subprocess.run(args, cwd=ogg, env=env, check=True)
        objs.append(str(obj))
    out_elf = work/'bb_ogg.elf'
    subprocess.run([str(zig), 'ld.lld', '--gc-sections', '-e', 'bb_reset',
                    '-T', str(ogg/'bb_ogg.ld'), *objs, '-o', str(out_elf)],
                   cwd=ogg, env=env, check=True)
    elf = compiler.read_elf(out_elf.read_bytes())
    return worker_bytes(elf, 128)


def aac_iq_table():
    """Pack q^(4/3) as a 5-bit exponent and 27-bit unsigned significand."""
    yield 0
    for q in range(1, 8192):
        power = q**4
        exponent = (power.bit_length()-1)//3
        cube = power << (3*(26-exponent))
        mantissa = round(cube**(1/3))
        # Verify rounding with exact integers regardless of host libm.
        assert (2*mantissa-1)**3 < 8*cube < (2*mantissa+1)**3
        assert 1<<26 <= mantissa < 1<<27
        yield exponent<<27 | mantissa


def compile_aac_overlay():
    """Link the fixed-point Rockbox FAAD2 worker with the shared MDCT and FFT."""
    aac = DECODERS/'aac'
    lib = aac/'libfaad'
    wma = DECODERS/'wma'
    includes = [aac/'shim', lib, aac, wma/'shim', wma, wma/'lib', wma/'libwma']
    units = 'bits common decoder drc error filtbank huffman is mp4 ms pns pulse specrec syntax tns'
    sources = [aac/'bb_aac.c', *(lib/(name+'.c') for name in units.split()),
               *(wma/'lib'/name for name in ('mdct.c', 'mdct_lookup.c', 'fft-ffmpeg.c'))]
    args = [
        *THUMB, '-O2', '-fno-unroll-loops', '-Werror', '-nostdlib',
        '-include', str(aac/'shim/port.h'),
        *(arg for path in includes for arg in ('-I', path)),
        '-Wl,--gc-sections', '-Wl,-e,bb_reset', '-Wl,-T,'+str(aac/'bb_aac.ld'),
        *[str(s) for s in sources],
    ]
    (build.ROOT/'tmp').mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True, dir=build.ROOT/'tmp') as td:
        work = Path(td)
        (work/'iq_table.h').write_text(
            'static const uint32_t iq_table[] = {' + ','.join(map(str, aac_iq_table())) + '};\n',
            encoding='ascii')
        raw = compiler.compile_elf('bb_aac', args+['-I', str(work)], source_root=aac)
    return worker_bytes(compiler.read_elf(raw), 128)


def compile_host(codec):
    directory = DECODERS/codec
    includes = {
        'alac': [DECODERS/'ape/overlay_inc', directory/'libalac'],
        'wma': [directory/'shim'],
        'aac': [directory/'shim'],
    }.get(codec, [])
    args = [
        *THUMB, '-Oz', '-Werror', '-nostdlib',
        *(arg for path in [*includes, directory] for arg in ('-I', path)),
        '-Wl,--gc-sections', f'-Wl,-e,{codec}_host_api',
        '-Wl,-T,'+str(DECODERS/'host_overlay.ld'), directory/'host_overlay.c',
    ]
    raw = compiler.compile_elf(codec+'_host_overlay', args, source_root=directory)
    return host_bytes(compiler.read_elf(raw))


def compile_flac_overlay():
    directory = DECODERS/'flac'
    args = [
        *THUMB, '-Os', '-Werror', '-nostdlib',
        '-Wl,--gc-sections', '-Wl,-e,bb_reset', '-Wl,-T,'+str(directory/'bb_flac.ld'),
        directory/'bb_flac.c',
    ]
    raw = compiler.compile_elf('bb_flac', args, source_root=directory)
    return worker_bytes(compiler.read_elf(raw), 16)


def resources():
    """Pack in eMMC read order, with offsets measured from the start of the slot."""
    blob = bytearray()
    header = []

    def add(name, data):
        offset = RESOURCE_BASE + len(blob)
        assert data and offset % 4 == 0 and offset + len(data) <= wire.SIZE
        header.append(f'enum {{ {name}_OFFSET={offset:#x}, {name}_BYTES={len(data)}, '
                      f'{name}_CRC={crc32(data):#x} }};\n')
        blob.extend(data)

    add('STREAM_OV', compile_stream_overlay())
    add('APE_OV', compile_ape_overlay())
    for codec, compile_bb in (('alac', compile_alac_overlay), ('wma', compile_wma_overlay),
                              ('ogg', compile_ogg_overlay), ('aac', compile_aac_overlay),
                              ('flac', compile_flac_overlay)):
        # CMD18 reads aligned 16-sector bursts. Preserve the existing FLAC tail.
        if codec != 'flac':
            blob.extend(bytes(-(RESOURCE_BASE+len(blob)) % 8192))
        add(codec.upper()+'_OV', compile_bb())
        add(codec.upper()+'_HOST', compile_host(codec))
    usb = compile_usb()
    add('USB', usb)
    return ''.join(header), bytes(blob), len(usb)


def application(segment, entry, blob):
    slot = bytearray(wire.native_image([segment], entry, abi=2))
    assert 512+len(segment[1]) <= RESOURCE_BASE and RESOURCE_BASE+len(blob) <= wire.SIZE
    slot[RESOURCE_BASE:RESOURCE_BASE+len(blob)] = blob
    struct.pack_into('<I', slot, wire.SIZE, wire.rock(slot[:-4]))
    assert wire.image_format(slot) == wire.NATIVE
    return bytes(slot)


def dsd_taps(ratio):
    """Six output periods of a symmetric Blackman-windowed 38 kHz low pass."""
    taps = []
    for i in range(6*ratio):
        x = i-(6*ratio-1)/2
        w = 2*math.pi*i/(6*ratio-1)
        taps.append(math.sin(2*math.pi*38000*x/(88200*ratio))/x *
                    (0.42-0.5*math.cos(w)+0.08*math.cos(2*w)))
    scale = 26624/sum(taps)
    taps = [round(x*scale) for x in taps]
    assert taps == taps[::-1] and sum(map(abs,taps)) < 32768
    assert all(sum(map(abs,taps[i:i+8])) < 32768 for i in range(0,len(taps),8))
    return taps


def compile_core(header):
    src = build.ROOT/'src'
    (build.ROOT/'tmp').mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True, dir=build.ROOT/'tmp') as td:
        work = Path(td)
        (work/'resources.h').write_text(header, encoding='ascii')
        config = fatfs.sources(work)
        fatfs.configure(work, config, *fatfs.PROFILES['private'], unicode=1, fastseek=True)
        args = ['cc', '-target', 'thumb-freestanding-eabi', '-mcpu=cortex_m3', '-std=gnu11',
                '-Oz', '-g', '-Werror', '-ffreestanding', '-fno-stack-protector', '-fno-builtin', '-nostdlib',
                '-ffunction-sections', '-fdata-sections', '-DMEDIA_FATFS',
                '-I', work, '-I', fatfs.PORT,
                '-Wl,--gc-sections', '-Wl,-e,native_entry', '-Wl,-T,'+str(src/'core/core.ld'),
                # Keep the actual foreground entry points callable in the linked ARM suite.
                # All are live. Without exports Zig may inline or specialize their ABI.
                '-Wl,-u,native_prepare,-u,native_close,-u,decoder_begin,-u,decoder_step,-u,decoder_seek,-u,decoder_live_seek,-u,decoder_pause',
                '-Wl,-u,api_command,-u,api_read,-u,api_cancel,-u,library_poll,-u,library_target,-u,transport_reply',
                '-Wl,-u,history_poll,-u,native_clock_write,-u,native_battery_write,-u,low_battery',
                '-Wl,-u,music_plan_start,-u,music_plan_poll,-u,music_plan_join,-u,music_plan_cancel,-u,music_plan_drop,-u,disk_read,-u,music_file_close',
                '-Wl,-u,decoder_clock_track,-u,decoder_clock_probe,-u,clock_retry,-u,clock_fault,-u,native_continue,-u,decoder_clock_idle,-u,clock_mhz,-u,clock_bb_mhz',
                '-Wl,-u,preload_join,-u,preload_release,-u,playback_successor,-u,library_preview,-u,preload_buffer',
                '-Wl,-u,bb_load_start,-u,bb_load_stop,-u,bb_load_percent',
                src/'core/core.c', src/'core/bb_load.c', src/'player/application.c', src/'storage/storage.c',
                src/'bluetooth/radio.c', src/'audio/player.c', src/'hardware/power.c',
                src/'hardware/i2c.c', src/'hardware/input.c', src/'bluetooth/transport.c',
                src/'core/journal.c', src/'usb/usb_phy.c', src/'player/player_ota.c',
                src/'player/reports.c', src/'player/history.c', src/'library/library.c', src/'audio/probe.c',
                fatfs.PORT/'port.c', 'ffunicode.c']
        raw = compiler.compile_elf('core', args, source_root=work)
    elf = compiler.read_elf(raw)
    image, state = [elf.get_section_by_name(k) for k in ('.image', '.state')]
    assert image.name == '.image' and state.name == '.state' and state['sh_type'] == 'SHT_NOBITS'
    symbols = {}
    for symbol in elf.get_section_by_name('.symtab').iter_symbols():
        # Local names can recur without LTO. The scheduler (core.c) owns
        # the first idle symbol.
        symbols.setdefault(symbol.name, symbol['st_value'])
    base = image['sh_addr']
    assert symbols['native_state_end'] == state['sh_addr'] + state.data_size
    assert 0x03020000 == base < base + image.data_size <= state['sh_addr']
    assert state['sh_addr'] % 32 == 0 and symbols['native_state_end'] <= 0x03090000
    slot = elf.get_section_by_name('.symtab').get_symbol_by_name('test_slot')
    assert not slot and not any(k.startswith(('hotpatch_', 'module_state', 'module_load', 'module_dispatch')) for k in symbols)
    assert symbols['fault_top'] - symbols['fault_stack'] == 1024
    assert symbols['stack_top'] - symbols['stack_bottom'] == 6400
    assert symbols['stack_bottom'] == symbols['guard'] + 8
    for name, start, end in (('.decoder', 0x03000000, 0x0301dc00),
                             ('.stacks', 0x0301e000, base), ('.pmu', 0x03092000, 0x0309ee00)):
        section = elf.get_section_by_name(name)
        assert section['sh_type'] == 'SHT_NOBITS' and section['sh_addr'] == start
        assert 0 < section.data_size <= end - start
    banks = elf.get_section_by_name('.symtab').get_symbol_by_name('usb_write_banks')[0]
    assert banks['st_size'] == 2*128*512+4096 and banks['st_value'] % 32 == 0
    assert state['sh_addr'] <= banks['st_value'] <= symbols['native_state_end'] - banks['st_size']
    assert elf.header['e_entry'] == symbols['native_entry']
    segment = (base, image.data(), symbols['native_state_end']-base)
    return raw, symbols, segment
