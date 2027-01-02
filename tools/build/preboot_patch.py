"""Generate and verify a Preboot patch recipe without distributing Stock."""
import argparse
import base64
from hashlib import sha256
import json
from pathlib import Path
import struct
import sys

if __name__ == '__main__':
    sys.path.insert(0, str(Path(__file__).resolve().parents[2]))

from tools import full_ota as wire
from tools.build import build, ota, recovery
from tools.build.versions import PREBOOT, PREBOOT_NAME

FORMAT = 1


def build_recipe(version=PREBOOT, stock_path=None):
    if not 1 <= version <= 9999:
        raise ValueError('Preboot version must be in 1..9999')
    manifest = build.read_toml(build.ROOT/'firmware/manifest.toml')
    stock_entry = manifest['stock']
    crc_params = manifest['crc']
    table = build.crc_table(crc_params)

    elf = recovery.compile_sys()
    sym = {s.name: s['st_value'] for s in elf.get_section_by_name('.symtab').iter_symbols()}
    if sym['identity'] != recovery.RAM or 'load_factory' in sym:
        raise ValueError('Unexpected Preboot ELF symbol layout')

    low = elf.get_section_by_name('.resident').data()
    low_offset = 0x2F7B8 + sym['resident_src'] - 0x03060000
    if not (build.VERSION_OFFSET+15+len(build.VERSION_SUFFIX) <= low_offset and low_offset+len(low) <= recovery.START):
        raise ValueError(f'Resident section out of range: {low_offset:#x}+{len(low):#x}')

    stub = elf.get_section_by_name('.text').data()
    if any(stub[:4]):
        raise ValueError('Expected zeroed identity slot at start of Preboot .text')

    vectors = struct.pack('<57I', 0x03004000, sym['Reset_Handler'], *([sym['early_fault']]*55))
    label = f'HM901R OTA {version:04d}'
    field = build.version_field(label)
    meta = struct.pack('<5I', ota.MAGIC, 0x3242504e, ota.BOARD, wire.FAMILY, wire.END)
    stub_end = struct.pack('<I', 0x2487C + len(stub))

    writes = [
        (0x2F7B8, vectors),
        (0x58034, vectors),
        (low_offset, low),
        (0x210, stub_end),
        (recovery.START, stub),
        (build.VERSION_OFFSET, field),
        (ota.META, meta),
    ]

    recipe = {
        'format': FORMAT,
        'preboot': {
            'name': PREBOOT_NAME,
            'version': version,
            'label': label,
        },
        'stock': {
            'size_bytes': stock_entry['size_bytes'],
            'sha256': stock_entry['sha256'],
        },
        'crc': {
            'offset': crc_params['offset'],
            'polynomial': crc_params['polynomial'],
            'check': crc_params['check'],
            'stock': crc_params['stock'],
        },
        'zero': [[start, end] for start, end in ota.PARTS],
        'writes': [
            {'offset': offset, 'data': base64.b64encode(data).decode('ascii')}
            for offset, data in writes
        ],
        'identity_offset': recovery.START,
    }

    if stock_path is not None:
        stock = Path(stock_path).read_bytes()
        build.verify_image(stock, stock_entry)
        patched = apply_recipe(stock, recipe)
        digest = sha256(patched).hexdigest()
        recipe['output'] = {
            'filename': 'HM901RFW.IMG',
            'size_bytes': len(patched),
            'sha256': digest,
        }
        # Cross-check Rockchip CRC32 and header/label integrity.
        if build.rockchip_crc32(memoryview(patched)[:-4], table) != int.from_bytes(patched[-4:], 'little'):
            raise ValueError('Patched image CRC32 verification failed')
        if patched[build.VERSION_OFFSET:build.VERSION_OFFSET+len(field)] != field:
            raise ValueError('Patched image label mismatch')

    return recipe


def apply_recipe(stock, recipe):
    """Apply a Preboot patch recipe to verified Stock bytes."""
    if recipe.get('format') != FORMAT:
        raise ValueError(f"Unsupported recipe format: {recipe.get('format')!r}")
    s = recipe['stock']
    if len(stock) != s['size_bytes']:
        raise ValueError(f"Expected {s['size_bytes']} bytes, got {len(stock)}")
    actual_sha = sha256(stock).hexdigest()
    if actual_sha != s['sha256']:
        raise ValueError(f"Stock SHA-256 mismatch: {actual_sha}")

    crc_cfg = recipe['crc']
    table = build.crc_table({
        'polynomial': crc_cfg['polynomial'],
        'init': 0,
        'refin': False,
        'refout': False,
        'xorout': 0,
        'byteorder': 'little',
        'check': crc_cfg['check'],
    })
    if build.rockchip_crc32(memoryview(stock)[:-4], table) != crc_cfg['stock']:
        raise ValueError('Stock Rockchip CRC32 mismatch')
    if int.from_bytes(stock[crc_cfg['offset']:crc_cfg['offset']+4], 'little') != crc_cfg['stock']:
        raise ValueError('Stock trailing CRC32 mismatch')

    image = bytearray(stock)
    for start, end in recipe['zero']:
        image[start:end] = bytes(end - start)
    for entry in recipe['writes']:
        data = base64.b64decode(entry['data'])
        offset = entry['offset']
        image[offset:offset+len(data)] = data

    id_off = recipe['identity_offset']
    identity = build.rockchip_crc32(memoryview(image)[:-4], table)
    if not identity or any(image[id_off:id_off+4]):
        raise ValueError('Invalid Preboot identity slot')
    struct.pack_into('<I', image, id_off, identity)

    final_crc = build.rockchip_crc32(memoryview(image)[:-4], table)
    image[crc_cfg['offset']:crc_cfg['offset']+4] = final_crc.to_bytes(4, 'little')

    expected = recipe.get('output')
    if expected:
        if len(image) != expected['size_bytes']:
            raise ValueError('Output size mismatch')
        actual_out = sha256(image).hexdigest()
        if actual_out != expected['sha256']:
            raise ValueError(f'Output SHA-256 mismatch: {actual_out}')
    return bytes(image)


def check_recipe(path, version=PREBOOT):
    """Compare a committed recipe against the current sources without requiring Stock."""
    committed = json.loads(Path(path).read_text(encoding='utf-8'))
    expected = build_recipe(version=version)
    actual = {k: v for k, v in committed.items() if k != 'output'}
    if actual != expected:
        raise ValueError(
            f'{path} is out of date; regenerate it with '
            'tools/build/preboot_patch.py --stock <stock.img>'
        )


def main():
    parser = argparse.ArgumentParser(description='Generate or verify a HM901R Preboot patch recipe.')
    parser.add_argument('-o', '--output', type=Path, default=build.ROOT/'docs/preboot-patch.json',
                        help='Output JSON recipe path (default: docs/preboot-patch.json)')
    parser.add_argument('--version', type=int, default=PREBOOT,
                        help=f'Preboot number in 1..9999 (default: {PREBOOT})')
    parser.add_argument('--stock', type=Path, default=None,
                        help='Optional local verified Stock image to record output SHA-256')
    parser.add_argument('--check', action='store_true',
                        help='Verify the output JSON matches current sources (ignores output hash)')
    args = parser.parse_args()

    if args.check:
        check_recipe(args.output, version=args.version)
        print(f'Verified {args.output} matches current Preboot sources')
        return

    recipe = build_recipe(version=args.version, stock_path=args.stock)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(recipe, indent=2) + '\n', encoding='utf-8')
    print(f'Wrote {args.output} ({args.output.stat().st_size} bytes)')
    if 'output' in recipe:
        print(f"Expected output SHA-256: {recipe['output']['sha256']}")


if __name__ == '__main__':
    main()
