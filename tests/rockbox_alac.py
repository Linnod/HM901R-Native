"""ALAC packet, predictor and stereo regressions through both linked ARM images."""
from struct import pack


def m4a(packets, frames, channels=2, bits=16, rate=44100, limit=14):
    """One chunk, explicit sample sizes and a time-to-sample run per packet."""
    def words(*values):
        return pack('>'+len(values)*'I', *values)

    def box(tag, body):
        return words(8+len(body))+tag+body

    cookie = pack('>IBBBBBBHIII', 4096, 0, bits, 40, 10, limit, channels, 255,
                  max(map(len, packets)), 0, rate)
    sample = pack('>6xH8xHH4xI', 1, channels, bits, (rate & 65535) << 16)
    entry = box(b'alac', sample+box(b'alac', words(0)+cookie))
    ftyp = box(b'ftyp', b'M4A '+words(0)+b'isom')
    n = len(packets)
    tables = (box(b'stsd', words(0, 1)+entry) +
              box(b'stsz', words(0, 0, n, *map(len, packets))) +
              box(b'stco', words(0, 1, len(ftyp)+8)) +
              box(b'stsc', words(0, 1, 1, n, 1)) +
              box(b'stts', words(0, n)+b''.join(words(1, count) for count in frames)))
    mdia = box(b'mdhd', words(0, 0, 0, rate, sum(frames), 0))+box(b'minf', box(b'stbl', tables))
    return ftyp+box(b'mdat', b''.join(packets))+box(b'moov', box(b'trak', box(b'mdia', mdia)))


def packet(elements):
    bits = elements+'111'  # ID_END and byte padding
    bits += '0'*(-len(bits) % 8)
    return int(bits, 2).to_bytes(len(bits)//8, 'big')


def element(*channels, mode=0, tag=0, weight=0):
    """Three samples per channel. Escape every residual to avoid Rice adaptation."""
    pair = len(channels)-1
    header = f'{pair:03b}{tag:04b}'+12*'0'+'1000'+f'{3:032b}'
    matrix = f'{2 if weight else 0:08b}{weight & 255:08b}'
    # Type 15 uses order 1, Q7 coefficient 64 after the integrating pass.
    predictor = f'{mode:04b}0111100'+('00001'+f'{64:016b}' if mode else '00000')
    codes = ''.join('1'*9+format(2*abs(v)-(v < 0), f'0{16+pair}b')
                    for channel in channels for v in channel)
    return header+matrix+predictor*len(channels)+codes


def check_alac(decode):
    # Apple ALACEncoder c38887c5, normal stereo mode. After 64 silent frames
    # the coded integer 65535 carries a +1 zero-run bias. The next k is 12.
    rice = (bytes.fromhex('200000040413080981f8c1ff800000131009b5f8f5ffe4001a0022002a003400'
                          '46ff87ffbc9ff7ffff5a27fe0b11ffd50a7fc1e72721fd90a1ff8314ffe2c5') +
            bytes(60)+bytes.fromhex('01ff0f49e0'))

    def pcm(*frames):
        return b''.join(pack('<ii', l << 16, r << 16) for l, r in frames)

    expected = bytes(64*8)+pcm((16384, -16384), (-22000, 22000))+bytes((4096-66)*8)
    for limit in (14, 16):  # cached and generic Rice paths
        assert decode(m4a([rice], [4096], limit=limit)) == expected

    left, right = (20, -18, 4), (-16, 9, 1)
    stereo = [packet(element(left, right, mode=15)),
              packet(element(left)+element(right, tag=1)),
              packet(element(left, right, weight=-1))]
    assert decode(m4a(stereo, [3, 3, 3])) == (
        pcm((20, -16), (22, -23), (27, -25)) +
        pcm(*zip(left, right)) + pcm((0, 16), (-6, -15), (6, 5)))
    mono = packet(element(left, mode=15))
    assert decode(m4a([mono], [3], channels=1)) == pcm((20, 20), (22, 22), (27, 27))

    # A full raw packet with explicit sample count occupies 24584 bytes.
    # A preceding short packet forces seek to use stts and an intra-packet skip.
    def raw(n):
        return packet('001'+16*'0'+'1001'+f'{n:032b}'+
                      ''.join(f'{i:024b}{0xffffff-i:024b}' for i in range(n)))

    sizes = [3, 4096]
    track = m4a([raw(n) for n in sizes], sizes, bits=24, rate=96000)
    expected = b''.join(pack('<ii', i << 8, (-1-i) << 8) for n in sizes for i in range(n))
    assert decode(track, rate=96000) == expected
    assert decode(track, seek=1, rate=96000) == expected[96*8:]

    # Two explicitly sized raw SCE headers and ID_END take 15 extra bytes.
    def single(tag):
        return ('000'+f'{tag:04b}'+12*'0'+'1001'+f'{4096:032b}'+
                ''.join(f'{0xffffff-i if tag else i:024b}' for i in range(4096)))

    pair = packet(single(0)+single(1))
    assert decode(m4a([pair], [4096], bits=24)) == expected[3*8:]
