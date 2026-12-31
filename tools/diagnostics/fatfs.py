"""Build and measure read-only FatFs for Cortex-M3. PC only, no firmware inputs."""
from hashlib import sha256
import json
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import urllib.request
from zipfile import ZipFile

ROOT = Path(__file__).resolve().parents[2]
if __name__ == '__main__':
    sys.path[:0] = [str(ROOT), str(ROOT / 'local')]

from tools.build import build, compiler

PORT = Path(__file__).resolve().with_suffix('')
OUT = ROOT / 'out/fatfs'
BASE = 'https://elm-chan.org/fsw/ff/'
INPUTS = {
    'arc/ff16.zip': '99f7dc1f7e095356e4a9e3dbe29959090d8b948afe2bbc5441e52fdf4b85449e',
    'patch/ff16p1.diff': '7996ddc3135f3d534a8153f7d75d587030e5c8551b003c3b7ee823ffb7fc64bf',
    'patch/ff16p2.diff': '5cd39f1fc299f0f1dec9fa1ce544dc0bc048b2f6eb3b8161476ed20f9cf1e290',
}
PATCHED = '2d6b991a6d2103b7a4f57ba4f6da350ef33c6ab9e4139e3026ec488fb5c16ff2'
# Long names, exFAT, shared sector window.
PROFILES = {'sfn': (0, 0, 1), 'fat32': (1, 0, 1), 'exfat': (1, 1, 1), 'private': (1, 1, 0)}


def fetch(relative):
    path = ROOT / 'tmp' / Path(relative).name
    if path.is_file():
        data = path.read_bytes()
    else:
        with urllib.request.urlopen(BASE + relative, timeout=90) as response:
            data = response.read()
    if sha256(data).hexdigest() != INPUTS[relative]:
        raise ValueError(f'SHA-256 mismatch for {path.name}')
    if not path.is_file():
        build.save_image(path, data)
    return path


def sources(work):
    archive, *patches = map(fetch, INPUTS)
    with ZipFile(archive) as z:
        for name in ('ff.c', 'ff.h', 'diskio.h', 'ffunicode.c'):
            (work / name).write_bytes(z.read('source/' + name).replace(b'\r\n', b'\n'))
        config = z.read('source/ffconf.h').decode('ascii')
    for diff in patches:
        # Keep the canonical filename despite the two upstream renames.
        hunks = diff.read_bytes().split(b'\n', 2)[2]
        subprocess.run(['git', 'apply', '--no-index', '-p0', '-'], cwd=work,
                       input=b'--- ff.c\n+++ ff.c\n' + hunks, check=True)
    if sha256((work / 'ff.c').read_bytes()).hexdigest() != PATCHED:
        raise ValueError('Unexpected FatFs source after both patches')
    return config


def configure(work, config, lfn, exfat, tiny, *, unicode=2, fastseek=False):
    options = dict(FF_FS_READONLY=1, FF_FS_MINIMIZE=1, FF_CODE_PAGE=437,
                   FF_USE_LFN=lfn, FF_LFN_UNICODE=unicode if lfn else 0,
                   FF_LFN_BUF=255 if unicode == 1 else 765,
                   FF_FS_EXFAT=exfat, FF_FS_TINY=tiny, FF_FS_NORTC=1)
    if fastseek:
        options['FF_USE_FASTSEEK'] = 1
    for key, value in options.items():
        config, count = re.subn(rf'(?m)^#define {key}\s+\d+', f'#define {key} {value}', config)
        assert count == 1, key
    (work / 'ffconf.h').write_bytes(config.encode('ascii'))
    return options


def link(work, config, lfn, exfat, tiny):
    options = configure(work, config, lfn, exfat, tiny)
    args = ['cc', '-target', 'thumb-freestanding-eabi', '-mcpu=cortex_m3', '-std=c11',
            '-Oz', '-g', '-fno-lto', '-ffreestanding', '-fno-stack-protector', '-fno-builtin',
            '-nostdlib', '-ffunction-sections', '-fdata-sections', '-I', work, '-I', PORT,
            '-Wl,--gc-sections', '-Wl,-e,f_mount', '-Wl,-z,max-page-size=4096',
            '-Wl,-T,' + str(PORT/'layout.ld'),
            PORT/'port.c', 'ff.c']
    if lfn:
        args.append('ffunicode.c')
    return compiler.compile_elf('fatfs', args, source_root=work), options


def measure(raw):
    elf = compiler.read_elf(raw)
    sections = {s.name: s for s in elf.iter_sections() if s['sh_flags'] & 2 and s.data_size}
    assert set(sections) == {'.text', '.rodata', '.bss'}
    text, const, bss = (sections[n] for n in ('.text', '.rodata', '.bss'))
    assert const['sh_addr'] == text['sh_addr'] + text.data_size
    assert bss['sh_type'] == 'SHT_NOBITS' and bss['sh_addr'] == 0x20000000
    symbols = {s.name: s for s in elf.get_section_by_name('.symtab').iter_symbols() if s.name}
    assert not any(s['st_shndx'] == 'SHN_UNDEF' for s in symbols.values())
    assert not {'f_write', 'disk_write', 'f_unlink', 'f_mkfs', 'malloc'} & symbols.keys()
    obj = {name: s['st_size'] for name, s in symbols.items()
           if s['st_info']['type'] == 'STT_OBJECT' and s['st_value'] >= bss['sh_addr']}
    assert obj['files'] % 3 == 0
    handle = obj['files'] // 3
    linked = text.data() + const.data()
    return dict(text=text.data_size, rodata=const.data_size, image_bytes=len(linked),
                image_sha256=sha256(linked).hexdigest(), static_bytes=bss.data_size,
                ram_objects=obj, file_bytes=handle, one_file_estimate=bss.data_size - 2*handle)


def main():
    import argparse
    parser = argparse.ArgumentParser(description=__doc__)
    parser.parse_args()
    if not __debug__:
        raise ValueError('Run without -O')
    build.emulator_deps()
    from tests.fatfs import check_volume

    (ROOT / 'tmp').mkdir(exist_ok=True)
    OUT.mkdir(exist_ok=True, parents=True)
    results = {}
    report = dict(source=BASE, sha256=INPUTS, ff_c_sha256=PATCHED, profiles=results)
    binaries = {}
    with tempfile.TemporaryDirectory(dir=ROOT/'tmp') as td:
        work = Path(td)
        config = sources(work)
        for name, (lfn, exfat, tiny) in PROFILES.items():
            raw, options = link(work, config, lfn, exfat, tiny)
            binaries[name] = raw
            result = results[name] = measure(raw)
            result['options'] = options
            elf = compiler.read_elf(raw)
            trials = result['trials'] = {'fat32': check_volume(elf, False, bool(lfn), bool(exfat))}
            if exfat:
                trials['exfat'] = check_volume(elf, True, True)
            stack = max(t['stack_bytes'] for t in trials.values())
            result['observed_stack_bytes'] = stack
            result['resident_estimate'] = result['image_bytes'] + result['static_bytes'] + stack
            print(name, 'image', result['image_bytes'], 'static', result['static_bytes'],
                  'FIL', result['file_bytes'], 'observed stack', stack, flush=True)

    for name, raw in binaries.items():
        build.save_image(OUT/(name+'.elf'), raw)
    build.save_image(OUT/'report.json', (json.dumps(report, indent=2)+'\n').encode())
    print(OUT/'report.json')


if __name__ == '__main__':
    main()
