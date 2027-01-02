"""Stock module descriptors and preload layout checks."""
from dataclasses import dataclass
from enum import IntEnum
import struct

BASE_ADDR = 0x03060000
MOD_COUNT = 99
MOD_TABLE_OFFSET = 0x208


class Module(IntEnum):
    SYS = 0
    STORAGE_INIT = 1
    # All section lengths are zero in these two descriptors.
    EMPTY_2 = 2
    EMPTY_4 = 4
    FAT_SCAN = 7
    USB_DIALOG = 17
    MAIN_MENU = 26
    MUSIC_WIN = 32
    SYSTEM_SETTINGS = 38
    MUSIC = 39  # AudioControl

    @property
    def code_section(self):
        return f'{self:d}A'

    @property
    def data_section(self):
        return f'{self:d}B'

    @property
    def zero_section(self):
        return f'{self:d}C'


@dataclass(frozen=True)
class ModuleDesc:
    """Descriptor for one of the 99 modules in the table at offset 0x208."""

    mod_id: int
    a_src: int
    a_dst: int
    a_len: int
    b_src: int
    b_dst: int
    b_len: int
    c_dst: int
    c_len: int

    @property
    def a_img(self) -> int:
        return self.a_src - BASE_ADDR + 0x200

    @property
    def b_img(self) -> int:
        return self.b_src - BASE_ADDR + 0x200

    @property
    def is_empty(self) -> bool:
        return self.a_len == 0 and self.b_len == 0 and self.c_len == 0

    def a_ram_to_img(self, ram: int) -> int | None:
        if self.a_len and self.a_dst <= ram < self.a_dst + self.a_len:
            return self.a_img + (ram - self.a_dst)
        return None


def parse_modules(data: bytes) -> list[ModuleDesc]:
    """Read the table of 99 module descriptors (IMG 0x200..0xE68)."""
    base, count = struct.unpack_from("<2I", data, 0x200)
    if base != BASE_ADDR or count != MOD_COUNT:
        raise RuntimeError(f"Unexpected module header: base=0x{base:X}, count={count}")
    modules: list[ModuleDesc] = []
    for mod_id in range(count):
        vals = struct.unpack_from("<8I", data, MOD_TABLE_OFFSET + mod_id * 32)
        modules.append(ModuleDesc(mod_id, *vals))
    return modules


def preload_layout(data, *, compact=False):
    """Check the known HM901R layout under the AP30 three-descriptor hypothesis."""
    header = data[:512]
    duplicate = struct.unpack_from('<I', header, 0x1F4)[0]
    assert header[0x1F8:] == b'_HIFIMAN' and duplicate % 512 == 0
    assert data[duplicate:duplicate+512] == header
    # Stock 1A IMG 05A4BE and 8A IMG 07559A calculate the card file size.
    if compact:
        assert len(data) == 0x6004 and duplicate == 0x5E00
    else:
        assert len(data) == ((duplicate + 0x103FFF) & ~0xFFFFF) + 4
    assert len(data) - 4 <= 0x5800 * 512
    table, length = struct.unpack_from('<II', header, 0x6C)
    base, count = struct.unpack_from('<II', data, table)
    assert table == 0x200 and table + length <= duplicate
    assert base == BASE_ADDR and count == MOD_COUNT
    assert 8 + count * 32 <= length
    spans = {}
    for index in range(3):
        fields = struct.unpack_from('<8I', data, table + 8 + index * 32)
        for part, (src, dst, size) in zip('ABC', (fields[:3], fields[3:6], (None, *fields[6:]))):
            if not size:
                continue
            end = dst + size
            assert 0x03000000 <= dst < end <= 0x030A0000
            assert all(end <= r['ram'] or dst >= r['end'] for r in spans.values())
            # Inferred AP30 workspace only. This is not a measured HM901R reservation.
            for lo, hi in ((0x0304A000, 0x03050000), (0x03088000, 0x03090000)):
                assert end <= lo or dst >= hi
            offset = None if src is None else table + src - base
            if offset is not None:
                assert table + 8 + count * 32 <= offset <= table + length - size
            spans[f'{index}{part}'] = dict(img=offset, ram=dst, end=end)
    assert set(spans) == {'0A', '0B', '0C', '1A'}
    vectors = {}
    for name in ('0A', '0B'):
        sp, pc = struct.unpack_from('<II', data, spans[name]['img'])
        assert sp == spans['0B']['ram'] and pc & 1
        assert spans['0A']['ram'] <= (pc & ~1) < spans['0A']['end']
        vectors[name] = dict(sp=sp, pc=pc)
    return dict(duplicate=duplicate, table=table, length=length, base=base, count=count,
                spans=spans, vectors=vectors)
