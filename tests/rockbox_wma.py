"""Synthetic WMA streams for the production SYS and BB overlays."""
from hashlib import sha256
from pathlib import Path
from struct import iter_unpack, pack, pack_into, unpack_from


FIXTURES = Path(__file__).parent/'fixtures'
B = 2048


def asf(pulse, frames, kbps=128, split=False):
    """Wrap WMAv2 media objects in single-payload or explicit-length split packets."""
    width = {32: 185, 48: 278, 128: 743}[kbps]
    size = 600 if split else width+37
    head = bytearray(pulse[:444])
    packets = []
    for i, body in enumerate(frames):
        assert len(body) <= width
        body = body.ljust(width, b'\0')
        time = i*B*1000//44100
        for start, end in ([(0, 370), (370, width)] if split else [(0, width)]):
            part = body[start:end]
            # One payload has no length field. Split packets use the
            # multiple-payload flag and one explicit 16-bit length each.
            pad = size-len(part)-(30 if split else 27)
            hdr = b'\x82\0\0'+pack('<BBBIH', 9 if split else 8, 0x5d, pad, time, 0)
            if split:
                hdr += b'\x81'
            hdr += pack('<BBIBII', 1, i+1, start, 8, width, time+3100)
            if split:
                hdr += pack('<H', len(part))
            packets.append(hdr+part+bytes(pad))

    # File properties, WAVEFORMATEX, interleave descriptor and Data Object.
    n = len(packets)
    ms = len(frames)*B*1000//44100
    pack_into('<Q', head, 70, len(head)+size*n)
    pack_into('<QQQ', head, 86, n, (ms+3100)*10000, ms*10000)
    pack_into('<III', head, 122, size, size, kbps*1000)
    pack_into('<IH', head, 266, kbps*125, width)
    pack_into('<HH', head, 287, width, width)
    pack_into('<Q', head, 410, 50+size*n)
    pack_into('<Q', head, 434, n)
    return bytes(head)+b''.join(packets)


def prefixes(*parts):
    return [bytes.fromhex(s) for s in parts]


def check_wma(decode):
    # FFmpeg 9.1, -flags2 +skip_manual, stereo f32le. Preserve the two
    # delay blocks and drain the final overlap once. Compare at the exact
    # sample index with two s16 steps for fixed-point and rounding error.
    # Also lock every stereo Q31 sample to the corrected ARM decoder,
    # including low bits below the independent s16 tolerance.
    def check(pcm, frames, digest, *points):
        assert len(pcm) == frames*8, (len(pcm), frames)
        actual = sha256(pcm).hexdigest()
        assert actual == digest, (actual, digest)
        for i, left, right in points:
            got = tuple(round(v/65536) for v in unpack_from('<ii', pcm, 8*i))
            assert abs(got[0]-left) <= 2 and abs(got[1]-right) <= 2, (i, got, left, right)

    # Three frames of synthetic stereo chirps encoded with FFmpeg wmav1,
    # +bitexact. B=1024 needs fractional normalization. B=2048 at 48 kHz
    # uses a high-band boundary of 1536 despite the Q16 doubling limit.
    a = decode((FIXTURES/'wma-v1-32000.wma').read_bytes(), rate=32000)
    check(a, 4096, '5378d5b653c308a8a5be1b14e242e5c45f3fc4cef9d221a374316eea96953fce',
          (1275, -17362, 9670), (2048, -14010, -13806), (3087, -5427, -3748))
    a = decode((FIXTURES/'wma-v1-48000.wma').read_bytes(), rate=48000)
    check(a, 8192, '2983ddc211d4c3b39392f2432ad0519c2723d292abafc2f29eef1e8f6508193d',
          (2299, -13067, 9646), (4231, -21414, 12639), (6159, 5351, 4313))

    # The existing 128 kb/s fixture holds four 743-byte objects. Rewrap
    # without changing one audio byte. Sample 8328 belongs to the EOF tail.
    pulse = (FIXTURES/'pulse.wma').read_bytes()
    objects = [pulse[474+i*760:474+i*760+743] for i in range(4)]
    assert objects[0][0] == 0xf4
    a = decode(pulse)
    check(a, 5*B, '44b8c2f37e4e1435fa5f95ce3ceb31956125772f3b49839548315dbc38778633',
          (2048, 8305, -5640), (8328, 10784, -6326))
    assert decode(asf(pulse, objects)) == a
    assert decode(asf(pulse, objects, split=True)) == a
    # Seek within a multi-object packet and across fragmented objects.
    # Compare against a linear decode, including overlap and the EOF tail.
    for ms in (1, 100):
        assert decode(pulse, seek=ms) == a[8*(ms*44100//1000):]
    split = asf(pulse, objects*4, split=True)
    linear = decode(split)
    for ms in (250, 450, 733):
        assert decode(split, seek=ms) == linear[8*(ms*44100//1000):]

    # Each synthetic prefix is an independent WMAv2 frame through EOB.
    # Table 2 entries 668 and 789 need four lookups. Each must give exactly
    # the same PCM as its explicit escape (+8 at bin 51, +11 at bin 37).
    vlc = prefixes('548000000e765f5ec0', '548000000e765fdec0')
    esc = prefixes('548000000f98100cef60', '548000000f9816096f60')
    a = decode(asf(pulse, vlc, 48))
    check(a, 3*B, 'acb055a957d1c664f07fa6c683b564441dbd788af837c523cfbcca238659762e',
          (1907, -69, 0), (3759, -158, 0), (4453, 117, 0))
    assert a == decode(asf(pulse, esc, 48))

    # The last high band is noise-coded. Its equal-power ratio is exactly
    # one even at exponent 67. Check the deterministic noise sequence.
    a = decode(asf(pulse, prefixes('514797ffd90000004b001001f4')*3, 32))
    check(a, 4*B, 'e789e29928589730ce451ad3c451ca7d438017969e941f088dc3d6833c4f11db',
          (1907, 1551, 0), (4096, 1243, 0), (5119, 545, 0))

    # One coefficient at bin 0, repeated twice so each odd output block
    # has constant level. Exercise left-only, right-only and empty blocks,
    # then drive the Q29-to-Q31 converter into both clipping limits.
    frames = prefixes('5b7ff7000000f010a000bc',      # exponent 10, gain 110
                      '4bbffec800000780fd0005e0',    # exponent 67, gain 47
                      '4dbff8000000f0164000bc',      # exponent 60, gain 55
                      '55bffed7fa000000f0164000bc',  # exponents 68/52, gain 87
                      '358000001e02c8001780', '00',  # right only, then neither
                      '5b4000001e02c8001780', '5b4000001e02c8000780')
    a = decode(asf(pulse, [frame for frame in frames for _ in range(2)]))
    check(a, 17*B, '4ec4cc7ae0efe7d4bf4ca6d8c451e69bccbd14ad7a3e38e41cecefdbdf4104c6',
          (10*B, 0, 3093))
    for i, target in enumerate(((4367, 0), (77, 0), (78, 0), (3092, 0), (0, 3092))):
        start = (2*i+1)*B*8
        for pair in iter_unpack('<ii', a[start:start+B*8]):
            assert all(abs(round(x/65536)-y) <= 2 for x, y in zip(pair, target)), (i, pair)
    assert a[11*B*8:12*B*8] == bytes(B*8)
    assert a[13*B*8:14*B*8] == pack('<ii', 0x7ffffffc, 0)*B
    assert a[15*B*8:16*B*8] == pack('<ii', -0x80000000, 0)*B
