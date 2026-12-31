"""Exercise a linked Cortex-M3 FatFs library against sparse, read-only media."""
from struct import pack, pack_into, unpack_from

import unicorn as uc
from unicorn import arm_const as arm
from unicorn.arm_const import (UC_ARM_REG_R0 as R0, UC_ARM_REG_R1 as R1, UC_ARM_REG_R2 as R2,
                               UC_ARM_REG_R3 as R3, UC_ARM_REG_SP as SP, UC_ARM_REG_PC as PC,
                               UC_ARM_REG_LR as LR)

from emulator.mmc import directory_entry, long_name


NAME, SHORT, LARGE = 'Трек.flac', 'TRACK.MP3', 'LARGE.FLAC'
SECTOR, FAT, HEAP = 512, 32, 8224
TRACK = b''.join(bytes([n]) * SECTOR for n in range(24))
ABOVE_4G = 1 << 32
TAIL = b'large-file probe' * 16


def checksum(data, bits=16):
    """exFAT rotate-right checksums for names, directory sets and boot regions."""
    value = 0
    for b in data:
        value = ((value >> 1) + ((value & 1) << (bits - 1)) + b) & ((1 << bits) - 1)
    return value


def ex_entry(name, start, size, contiguous=False, attributes=0x20):
    raw = name.encode('utf-16le')
    names = (len(raw) + 29) // 30
    entry = bytearray(32 * (2 + names))
    pack_into('<BB2xH', entry, 0, 0x85, 1 + names, attributes)
    pack_into('<BBxBH2xQ4xIQ', entry, 32, 0xC0, 3 if contiguous else 1, len(raw)//2,
              checksum(name.upper().encode('utf-16le')), size, start, size)
    for i in range(names):
        pack_into('<Bx30s', entry, 64 + 32*i, 0xC1, raw[30*i:30*i+30])
    pack_into('<H', entry, 2, checksum(entry[:2] + entry[4:]))
    return entry


def media(exfat, lfn):
    """Chain 37 -> 39 -> 38 catches linear reads. Populate only the tested sectors."""
    sectors = {}
    # FatFs follows even a NoFatChain extent one cluster at a time in f_lseek.
    # Large exFAT clusters keep the >4 GiB probe affordable under emulation.
    spc = 2048 if exfat else 8
    clusters = 4352 if exfat else 1 << 19
    total = HEAP + clusters*spc
    size = 3*spc*SECTOR

    def put(lba, data):
        for i in range(0, len(data), SECTOR):
            sectors[lba + i//SECTOR] = bytes(data[i:i+SECTOR]).ljust(SECTOR, b'\0')

    def cluster(n):
        return HEAP + (n-2) * spc

    boot = bytearray(SECTOR)
    boot[510:] = b'\x55\xaa'
    if exfat:
        boot[:11] = b'\xeb\x76\x90EXFAT   '
        pack_into('<QQ6IHH5B', boot, 64, 0, total, FAT, HEAP-FAT, HEAP, clusters,
                  2, 42, 0x100, 0, 9, 11, 1, 0x80, 0xFF)
        region = boot + (bytes(510) + b'\x55\xaa') * 8 + bytes(1024)
        crc = checksum(region[:106] + region[108:112] + region[113:], 32)
        region += pack('<I', crc) * 128
        put(0, region * 2)

        # Cluster 3 holds the bitmap, 36 the compressed up-case table.
        # The second file is a contiguous NoFatChain extent from cluster 40.
        bitmap = bytearray(clusters // 8)
        for n in (2, 3, *range(36, 41 + ABOVE_4G // (spc*SECTOR))):
            bitmap[(n-2)//8] |= 1 << ((n-2) % 8)
        put(cluster(3), bitmap)
        upper = b''.join(pack('<H', ord(chr(i).upper())) for i in range(128))
        upper += pack('<HH', 0xFFFF, 0x430-128)
        upper += b''.join(pack('<H', i) for i in range(0x410, 0x430))
        upper += pack('<HH', 0xFFFF, 0x10000-0x450)
        put(cluster(36), upper)
        root = pack('<B19xIQ', 0x81, 3, len(bitmap))
        root += pack('<B3xI12xIQ', 0x82, checksum(upper, 32), 36, len(upper))
        root += ex_entry(NAME, 37, size)
        root += ex_entry(LARGE, 40, ABOVE_4G + len(TAIL), True)
        put(cluster(40) + ABOVE_4G//SECTOR, TAIL)
        fat = [0xFFFFFFF8, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF] + [0]*32 + [0xFFFFFFFF]
    else:
        boot[:11] = b'\xeb\x58\x90MSDOS5.0'
        pack_into('<HBHBHHBHHHIIIHHIHH', boot, 11, SECTOR, spc, FAT, 1, 0, 0, 248, 0,
                  63, 255, 0, total, HEAP-FAT, 0, 0, 2, 0xFFFF, 6)
        pack_into('<BBBI11s8s', boot, 64, 128, 0, 41, 42, b'NO NAME    ', b'FAT32   ')
        put(0, boot)
        put(6, boot)
        alias = b'TRACK~1 FLA' if lfn else b'TRACK   MP3'
        root = (long_name(NAME, alias) if lfn else b'') + directory_entry(alias, 37, 32, size)
        fat = [0x0FFFFFF8, 0x0FFFFFFF, 0x0FFFFFFF] + [0] * 34
    fat.extend((39, fat[2], 38))
    put(FAT, pack('<40I', *fat))
    put(cluster(2), root)
    put(cluster(37), TRACK[:1024])
    put(cluster(37)+spc-1, TRACK[3584:4096])
    put(cluster(39), TRACK[4096:8192])
    put(cluster(38), TRACK[8192:9216])
    put(cluster(38)+spc-1, TRACK[-512:])
    return sectors, total, size


def check_exfat_folders(info, sectors, spc, call, read, buf, cursor):
    """Fill all 512 S0 handles and reopen a child whose parent needs ten bits."""
    root = info['virtual_root']
    largest = 0x10000000  # FatFs MAX_DIR_EX, exactly 2**19 sectors.
    # Fresh S0 residency on each trial discards cached directory sectors and handles.
    for invalid in (0, SECTOR+1, largest+SECTOR):
        entry = ex_entry('Invalid', 40, invalid, True, 0x10)
        sectors[HEAP] = (sectors[HEAP][:64]+entry).ljust(SECTOR, b'\0')
        assert call(info['fat_page'], root, 0x20001, buf, 0) == 6  # MEDIA_ENTRY + 1
    top = sectors[HEAP][:64] + b''.join(
        ex_entry(str(i), 40+i, SECTOR, bool(i & 1), 0x10) for i in range(511))
    for offset in range(0, len(top), SECTOR):
        sectors[HEAP+offset//SECTOR] = top[offset:offset+SECTOR].ljust(SECTOR, b'\0')
    # Handle 513 owns child 514. A further child must not evict either one.
    children = ex_entry('Last', 600, largest, True, 0x10)
    children += ex_entry('Overflow', 900, SECTOR, False, 0x10)
    sectors[HEAP+(550-2)*spc] = bytes(children).ljust(SECTOR, b'\0')

    def row(folder, slot, handle=None):
        assert call(info['music_row'], folder, slot, buf) == 10  # MUSIC_SKIP_ENTRY
        entry = read(buf, 32)
        if handle is None:
            assert entry[11] == 0x0F
        else:
            assert entry[11] == 0x10
            assert entry[20:22] == pack('<H', handle >> 16)
            assert entry[26:28] == pack('<H', handle & 0xFFFF)

    def reopen(handle, parent, cluster, size, contiguous):
        row(handle, 1, handle)
        row(handle, 2, parent)
        # Inspect the restored FatFs R0.16 FFOBJID, independently of S0 packing.
        assert unpack_from('<7xBI4xQ', read(cursor, 24)) == (2 if contiguous else 0, cluster, size)

    assert call(info['fat_page'], root, 0x20001, buf, 0) == 10
    for i in range(511):
        if i:
            row(root, 2*i+1)
        row(root, 2*i+2, i+3)
    reopen(3, root, 40, SECTOR, False)
    reopen(258, root, 295, SECTOR, True)
    reopen(513, root, 550, SECTOR, False)
    row(513, 3)
    row(513, 4, 514)
    assert call(info['music_row'], 513, 5, buf) == 6  # MEDIA_BAD_STATE at capacity
    assert call(info['music_row'], 515, 1, buf) == 6
    reopen(514, 513, 600, largest, True)
    row(513, 4, 514)
    row(root, 2, 3)


def check_volume(elf, exfat, lfn, wide=False):
    """Run the FatFs ABI on M3. Only disk_read is intercepted by the host."""
    assert not exfat or lfn
    wide = wide or exfat
    sectors, total, length = media(exfat, lfn)
    symbols = {s.name: s for s in elf.get_section_by_name('.symtab').iter_symbols()}
    addresses = {k: v['st_value'] for k, v in symbols.items()}
    cpu = uc.Uc(uc.UC_ARCH_ARM, uc.UC_MODE_THUMB | uc.UC_MODE_MCLASS)
    cpu.ctl_set_cpu_model(arm.UC_CPU_ARM_CORTEX_M3)
    path, got, buf, stack, stop = 0x20010000, 0x20010100, 0x20010200, 0x2001FFF0, 0x08100000
    cpu.mem_map(0x08000000, 0x101000, uc.UC_PROT_READ | uc.UC_PROT_EXEC)
    cpu.mem_map(0x20000000, 0x20000, uc.UC_PROT_READ | uc.UC_PROT_WRITE)
    for section in elf.iter_sections():
        if section['sh_flags'] & 2 and section.data_size and section['sh_type'] != 'SHT_NOBITS':
            cpu.mem_write(section['sh_addr'], section.data())
    cpu.reg_write(SP, stack)
    reads = peak = 0
    disk = addresses['disk_read'] & ~1

    def observe(cpu, pc, size, data):
        nonlocal reads, peak
        peak = max(peak, stack - cpu.reg_read(SP))
        if pc == disk:
            drive, dst, lba, count = (cpu.reg_read(reg) for reg in (R0, R1, R2, R3))
            assert drive == 0 and 0 < count <= 32 and lba + count <= total
            expected = b''.join(sectors.get(i, bytes(SECTOR)) for i in range(lba, lba+count))
            cpu.mem_write(dst, expected)
            reads += count
            cpu.reg_write(R0, 0)
            cpu.reg_write(PC, cpu.reg_read(LR))

    cpu.hook_add(uc.UC_HOOK_CODE, observe)

    def call(function, *args):
        for reg, value in zip((R0, R1, R2, R3), args):
            cpu.reg_write(reg, value)
        cpu.reg_write(LR, stop | 1)
        cpu.emu_start(addresses[function] | 1, stop, count=2_000_000)
        assert cpu.reg_read(PC) == stop and cpu.reg_read(SP) == stack, function
        assert cpu.reg_read(R0) == 0, (function, cpu.reg_read(R0))

    def seek(file, offset):
        # AAPCS aligns a 64-bit FSIZE_t argument to r2:r3.
        if wide:
            call('f_lseek', file, 0, offset & 0xFFFFFFFF, offset >> 32)
        else:
            call('f_lseek', file, offset)

    def read(file, count, expected):
        cpu.mem_write(buf, b'\xDD'*count)
        call('f_read', file, buf, count, got)
        assert cpu.mem_read(got, 4) == pack('<I', len(expected))
        assert cpu.mem_read(buf, count) == expected.ljust(count, b'\xDD')

    directory, info = addresses['directory'], addresses['info']
    name = NAME if lfn else SHORT
    cpu.mem_write(path, b'\0')
    call('f_mount', addresses['volume'], path, 1)
    cpu.mem_write(path, b'/\0')
    call('f_opendir', directory, path)
    entries = [(name, length)]
    if exfat:
        entries.append((LARGE, ABOVE_4G + len(TAIL)))
    # FILINFO in this probe has no creation time and a 12-byte SFN limit.
    width = 8 if wide else 4
    fname = info + width + 5 + (13 if lfn else 0)
    for expected, size in entries:
        call('f_readdir', directory, info)
        assert int.from_bytes(cpu.mem_read(info, width), 'little') == size
        raw = expected.encode('utf8') + b'\0'
        assert cpu.mem_read(fname, len(raw)) == raw
    call('f_readdir', directory, info)
    assert cpu.mem_read(fname, 1) == b'\0'
    call('f_closedir', directory)

    stride = symbols['files']['st_size'] // 3
    a, b, c = (addresses['files'] + i*stride for i in range(3))
    cpu.mem_write(path, b'/' + name.encode('utf8') + b'\0')
    for file in (a, b, c):
        call('f_open', file, path, 1)
    read(a, 37, TRACK[:37])
    seek(b, length//3 - 85)
    read(b, 4000, TRACK[4011:8011])
    seek(c, length-7)
    read(c, 512, TRACK[-7:])
    read(a, 53, TRACK[37:90])
    seek(b, 1)
    read(b, 700, TRACK[1:701])
    for file in (a, b, c):
        call('f_close', file)
    if exfat:
        cpu.mem_write(path, b'/' + LARGE.encode() + b'\0')
        call('f_open', a, path, 1)
        seek(a, ABOVE_4G+19)
        read(a, 512, TAIL[19:])
        call('f_close', a)
    return dict(stack_bytes=peak, sectors_read=reads, handles=3, unicode=lfn, seek_above_4g=exfat)
