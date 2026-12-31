"""Regression cases for the linked Xiph Tremor lowmem decoder."""
from pathlib import Path
from struct import iter_unpack, pack_into


def long_block(data):
    """Reuse the two audio packets with 8192-point blocks at 96 kHz."""
    ogg = bytearray(data)
    # Identification header on the first page, EOS on the only audio page.
    end = ogg.rindex(b'OggS')
    assert ogg[end+5] & 4 and ogg[end+26] == 2
    pack_into('<I', ogg, 40, 96000)
    ogg[56] = 0xdd
    pack_into('<Q', ogg, end+6, 4096)
    for start, stop in ((0, ogg.index(b'OggS', 4)), (end, len(ogg))):
        pack_into('<I', ogg, start+22, 0)
        crc = 0
        for byte in ogg[start:stop]:
            crc ^= byte << 24
            for _ in range(8):
                crc = ((crc << 1) ^ (0x04c11db7 if crc >> 31 else 0)) & 0xffffffff
        pack_into('<I', ogg, start+22, crc)
    return bytes(ogg)


def check_vorbis(decode):
    # FFmpeg libvorbis q4, 46 mono samples at 44100 Hz. Python Random(44)
    # draws s16 noise in [-12000,12000] outside frames 23..34 (silence).
    # Replace the first and last samples with +30000 and -30000.
    data = (Path(__file__).parent/'fixtures'/'vorbis-short.ogg').read_bytes()
    pcm = decode(data)
    assert len(pcm) == 46*8, len(pcm)
    # At 1 ms, packet numbering after the seek must preserve the EOS trim.
    tail = decode(data, seek=1)
    assert tail == pcm[44*8:], (len(tail), tail[:16], pcm[44*8:])

    pcm = decode(long_block(data), rate=96000)
    assert len(pcm) == 4096*8, len(pcm)
    mono = []
    for left, right in iter_unpack('<ii', pcm):
        assert left == right and not (left & 0xffff)
        mono.append(left >> 16)
    # Independent libvorbis s16 output, including both ends and DMA boundaries.
    indices = [*range(8), 511, 512, 1023, 1024, 2047, 2048, 3071, 3072, *range(4088, 4096)]
    reference = [19558, 20313, 21044, 21750, 22425, 23066, 23671, 24236,
                 -3011, -2590, 49, -42, -2556, -2849, -1886, -1853,
                 1078, 1083, 1087, 1088, 1088, 1086, 1081, 1075]
    for i, expected in zip(indices, reference, strict=True):
        assert abs(mono[i]-expected) <= 2, (i, mono[i], expected)
