"""Build the Native-only preboot in the verified Stock envelope."""
import struct

from tools.build import build, recovery

MAGIC, BOARD = 0x3141544F, 0x52313948
GOOD, TRIAL = 0x474F4F44, 0x54524941
META = 0x17FE00
PARTS = ((0x2F7B8, 0x54034), (0x58034, 0x59818), (0x59834, 0x5A8BC))
TABLE = build.crc_table(build.read_toml(build.ROOT/'firmware/manifest.toml')['crc'])


def native_bootstrap(stock, version, elf):
    """Verified Stock envelope with a standalone Native resident."""
    from tools import full_ota as wire
    if not 1 <= version <= 9999 or stock != build.load_stock():
        raise ValueError('Expected verified Stock and a Preboot number in 1..9999')
    assert int.from_bytes(stock[-4:], 'little') == 0xceacf972
    sym = {s.name: s['st_value'] for s in elf.get_section_by_name('.symtab').iter_symbols()}
    assert sym['identity'] == recovery.RAM and 'load_factory' not in sym
    image = bytearray(stock)
    for start, end in PARTS:
        image[start:end] = bytes(end-start)
    for start in (0x2F7B8, 0x58034):
        struct.pack_into('<57I', image, start, 0x03004000, sym['Reset_Handler'],
                         *([sym['early_fault']]*55))
    low = elf.get_section_by_name('.resident').data()
    offset = 0x2F7B8 + sym['resident_src'] - 0x03060000
    assert build.VERSION_OFFSET+15+len(build.VERSION_SUFFIX) <= offset and offset+len(low) <= recovery.START
    image[offset:offset+len(low)] = low
    stub = elf.get_section_by_name('.text').data()
    struct.pack_into('<I', image, 0x210, 0x2487C+len(stub))
    image[recovery.START:recovery.START+len(stub)] = stub
    # Fixed 15-byte Stock version field. The machine label reserves four ASCII digits.
    label = f'HM901R OTA {version:04d}'
    field = build.version_field(label)
    image[build.VERSION_OFFSET:build.VERSION_OFFSET+len(field)] = field
    struct.pack_into('<5I', image, META, MAGIC, 0x3242504e, BOARD, wire.FAMILY, wire.END)
    identity = build.rockchip_crc32(memoryview(image)[:-4], TABLE)
    assert identity and not any(image[recovery.START:recovery.START+4])
    struct.pack_into('<I', image, recovery.START, identity)
    build.update_crc(image, TABLE)
    assert build.validate_image(image) == label
    return bytes(image), sym
