"""APE regressions through the linked SYS and BB decoders."""
from pathlib import Path
from struct import pack, unpack


def extra_high():
    """Model the two MAC 3990 NNFilter stages of one channel until frame reset."""
    def stage(order, shift):
        weights = [0] * order
        delay = [0] * order
        delta = [0] * order
        average = 0

        def apply(value):
            nonlocal average
            total = sum(a * b for a, b in zip(weights, delay)) + (1 << (shift - 1))
            result = value + (((total + 2**31) % 2**32 - 2**31) >> shift)
            if value:
                sign = 1 if value < 0 else -1
                weights[:] = [(w + sign * d + 32768) % 65536 - 32768 for w, d in zip(weights, delta)]
            magnitude = abs(result)
            step = 32 if magnitude > 3 * average else 16 if 3 * magnitude > 4 * average else 8
            average += int((magnitude - average) / 16)
            for i in (-1, -2, -8):
                delta[i] >>= 1
            delta.pop(0)
            delta.append(step if result < 0 else -step if result else 0)
            delay.pop(0)
            delay.append(max(-32768, min(32767, result)))
            return result
        return apply

    first, second = stage(32, 10), stage(256, 13)

    def filter_block(data):
        fmt = f'<{len(data) // 4}i'
        return pack(fmt, *(second(first(x)) for x in unpack(fmt, data)))
    return filter_block


def check_ape_regressions(install, invoke, root, transfers, complete, advance, music_blocks):
    fixtures = Path(__file__).with_name('fixtures')

    def decode(data, ms=0):
        install(data, exact=True)
        transfers.clear()
        assert invoke('native_prepare', root, 2) == 5
        assert invoke('decoder_begin', 5, 0)
        if ms:
            assert invoke('decoder_seek', ms, 0)
        for _ in range(120):
            rc = invoke('decoder_step', 0, 0)
            if rc == 3:
                break
            assert rc in (0, 1)
            advance(250000)
            complete()
        assert rc == 3
        pcm = b''.join(music_blocks(transfers))
        invoke('native_close', 0, 0)
        return pcm

    def mono(samples):
        return b''.join(pack('<ii', x << 16, x << 16) for x in samples)

    # MAC 3970 residuals: 250 zeros, then +100, 0, +1, -1, +2, -2.
    # MAC and FFmpeg agree on the six reconstructed samples below.
    rice = (fixtures / 'ape-rice.ape').read_bytes()
    expected = bytes(250 * 8) + mono([100, 162, 159, 147, 141, 130])
    assert decode(rice) == expected

    # In 3970 a stored WAV header precedes the seek table.
    wav = pack('<4sI4s4sIHHIIHH4sI', b'RIFF', 548, b'WAVE', b'fmt ', 16,
               1, 1, 44100, 88200, 2, 16, b'data', 512)
    header = pack('<4s4H5I', b'MAC ', 3970, 1000, 2, 1, 44100, 44, 0, 1, 256)
    assert decode(header + wav + pack('<I', 80) + rice[36:]) == expected

    # 294912 + 128 silent blocks. A seek to 294940 leaves exactly 100.
    assert decode((fixtures / 'ape-length.ape').read_bytes(), 6688) == bytes(100 * 8)

    # MAC 3990 single-block frame occupying 12 bytes, with and without ID3.
    short = (fixtures / 'ape-short.ape').read_bytes()
    tag = b'ID3\x04\x00\x00\x00\x00\x00\rTIT2\x00\x00\x00\x03\x00\x00\x03AB'
    assert decode(short) == pack('<ii', 64 << 16, -64 << 16)
    assert decode(tag + short) == pack('<ii', 64 << 16, -64 << 16)

    # 2800 silent frames of 73728 blocks, then 521 samples outside the cache.
    # The first full millisecond at or beyond this frame skips six samples.
    edge = [32767, -32768, 1, -1, 0, 2, -2]
    assert decode((fixtures / 'ape-long.ape').read_bytes(), 4681143) == mono((edge * 75)[6:521])
