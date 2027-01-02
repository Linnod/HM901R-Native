"""Build the experimental compact loader without changing the Stock build."""
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile

from tools.build import build, ota, recovery
from tools.build.stock_modules import preload_layout
from tools.build.versions import PREBOOT, TARGET
from tools import full_ota as wire


def compile_loader():
    root = build.ROOT
    with tempfile.TemporaryDirectory(dir=root/'tmp') as tmp:
        work = Path(tmp)
        shutil.copytree(root/'src', work/'src')
        # Match both Git exports and Windows checkouts with autocrlf.
        patch = Path(__file__).with_suffix('.patch').read_text()
        for line in patch.splitlines():
            if line.startswith('--- a/'):
                path = work/line[6:]
                path.write_bytes(path.read_bytes().replace(b'\r\n', b'\n'))
        subprocess.run(['git', 'apply', '--no-index', '--directory='+work.relative_to(root).as_posix(), '-'],
                       cwd=root, input=patch.encode(), check=True)
        return recovery.compile_sys(work)


def image(elf, packet=b'', version=PREBOOT):
    if packet:
        previous, target, _ = wire.validate(packet)
        if previous or target != TARGET or wire.image_format(wire.reconstruct(None, packet)) != wire.NATIVE:
            raise ValueError('Expected independent Native')
        if len(packet) > 0x100000 - 0x6000:
            raise ValueError('Native exceeds the Stock envelope')
    sym = {s.name: s['st_value'] for s in elf.get_section_by_name('.symtab').iter_symbols()}
    stub = elf.get_section_by_name('.text').data()
    low = elf.get_section_by_name('.resident').data()
    assert len(low) <= 0x4700 and len(stub) <= 512 and stub[:8] == bytes(8)
    assert sym['identity'] == 0x03064800 and sym['embedded_size'] == 0x03064804
    body = 0x100000 if packet else 0x6000
    data = bytearray(body + 4)

    def put(offset, *words):
        struct.pack_into(f'<{len(words)}I', data, offset, *words)

    # Construct only descriptors and the two reset vectors. No Stock modules.
    put(0, 0x08182021, 0x00140001, 0, 0x76543210)
    data[16:24] = b'HIFIMAN '
    data[48:60] = b'SUPER MINI  '
    put(0x50, 4, 512, 0, 512, 0, 512, 0)
    put(0x6C, 512, 0x5C00)
    put(0x1F4, 0x5E00)
    data[0x1F8:0x200] = b'_HIFIMAN'
    data[0x5E00:0x6000] = data[:512]
    put(0x200, 0x3060000, 99)
    put(0x208, 0x3060E00, 0x3060000, 0x4800+len(stub), 0x3065800, 0x3004000, 256, 0x3005800, 0x2000)
    put(0x228, 0x3065A00, 0x3086D3C, 256)
    for offset in (0x1000, 0x5A00):
        put(offset, 0x03004000, sym['Reset_Handler'], *([sym['early_fault']]*55))
    put(0xE80, ota.MAGIC, 0x3242504E, ota.BOARD, wire.FAMILY, wire.END)
    label = build.version_field(f'HM901R OTA {version:04d}')
    data[0xEA0:0xEA0+len(label)] = label
    data[0x1100:0x1100+len(low)] = low
    data[0x5800:0x5800+len(stub)] = stub
    put(0x5804, len(packet))
    data[0x6000:0x6000+len(packet)] = packet
    identity = build.rockchip_crc32(memoryview(data)[:-4], ota.TABLE)
    assert identity
    put(0x5800, identity)
    build.update_crc(data, ota.TABLE)
    assert len(data) == body + 4
    if packet:
        preload_layout(data)
    return bytes(data)
