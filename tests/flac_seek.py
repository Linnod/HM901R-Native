"""Native FLAC must seek to stream frames, even when PCM contains other frames."""
from struct import pack, iter_unpack


def _crc(data, width, polynomial):
    value = 0
    for byte in data:
        value ^= byte << (width-8)
        for _ in range(8):
            value = ((value << 1) ^ (polynomial if value >> (width-1) else 0)) % (1 << width)
    return value.to_bytes(width//8, 'big')


def _encoder(block, rate):
    def frame(index, payload):
        code = 5 if rate == 16000 else 9
        header = pack('>HBBBH', 0xfff8, 0x70 | code, 0x18, index, block-1)
        body = header + _crc(header, 8, 7) + payload
        return body + _crc(body, 16, 0x8005)
    return frame


def _file(block, rate, frames, pcm, unknown=False):
    info = (rate << 44) | (1 << 41) | (15 << 36) | (block*len(frames))
    sizes = [len(f) for f in frames]
    header = b'fLaC' + pack('>IHH', 0x80000022, block, block)
    header += min(sizes).to_bytes(3, 'big') + (0 if unknown else max(sizes)).to_bytes(3, 'big')
    return header + pack('>Q', info) + bytes(16) + b''.join(frames), bytes(pcm)


def _stream(block, rate, count, embedded):
    frame = _encoder(block, rate)
    frames = []
    pcm = bytearray()
    for i in range(count):
        if i in embedded:
            offset, indices = embedded[i]
            chain = b''.join(frame(j, pack('>BhBh', 0, 123, 0, -456)) for j in indices)
            left = (bytes(offset) + chain).ljust(block*2, b'\0')
            assert len(left) == block*2
            frames.append(frame(i, b'\x02' + left + bytes(3)))
            for value, in iter_unpack('>h', left):
                pcm.extend(pack('<ii', value << 16, 0))
        else:
            frames.append(frame(i, bytes(6)))
            pcm.extend(bytes(8*block))

    return _file(block, rate, frames, pcm)


def _wide_rice(amplitude, preceding, raw_count, first, unknown=True):
    block = 4410
    frame = _encoder(block, 44100)
    frames = []
    pcm = bytearray()
    for i in range(preceding):
        left, right = 10+i, -20-i
        if i < raw_count:
            payload = b'\x02' + pack('>h', left)*block + b'\x02' + pack('>h', right)*block
        else:
            payload = pack('>BhBh', 0, left, 0, right)
        frames.append(frame(i, payload))
        pcm.extend(pack('<ii', left << 16, right << 16)*block)

    # Fixed order 0, Rice parameter 0. Ten header bits and four extra
    # unary zeros for the first sample align the right channel.
    bits = '0'*14 + ('0'*(2*amplitude) + '1')*block
    left = b'\x10' + int(bits, 2).to_bytes(len(bits)//8, 'big')
    right = bytearray(pack('>h', -1234)*block)
    chain = b''.join(frame(j, pack('>BhBh', 0, 321+j, 0, -654-j)) for j in range(first, first+4))
    right[256:256+len(chain)] = chain
    frames.append(frame(preceding, left + b'\x02' + right))
    for i, (value,) in enumerate(iter_unpack('>h', right)):
        pcm.extend(pack('<ii', (amplitude + 2*(i == 0)) << 16, value << 16))
    return _file(block, 44100, frames, pcm, unknown=unknown)


def check_flac_seek(run):
    data, pcm = _stream(16, 16000, 2, {0: (0, [1])})
    run(6, data, pcm, seek=1, rate=16000, exact=True)
    # The nested frame is later than the target. It must not end the search.
    data, pcm = _stream(16, 16000, 3, {0: (0, [2])})
    run(6, data, pcm, seek=1, rate=16000, exact=True)
    # Two consecutive, CRC-valid frames inside a channel, far from its end.
    # A trailing tag and padding both preclude relying on the file length.
    data, pcm = _stream(14700, 44100, 4, {2: (17000, [2, 3])})
    run(6, data + b'TAG' + bytes(125), pcm, seek=1000, exact=True)
    data, pcm = _stream(1470, 44100, 4, {2: (1100, [2, 3])})
    run(6, data, pcm, seek=100)
    # Rewinding from a false target in frame 9 lands before a dense run
    # of embedded headers in frame 8. Back up past that channel as well.
    payloads = {i: (0, []) for i in range(14)}
    payloads[8] = (200, [0]*12)
    payloads[9] = (100, [10, 11])
    data, pcm = _stream(441, 44100, 14, payloads)
    run(6, data, pcm, seek=105, exact=True)
    # Uneven sizes put the interpolation point inside block 22, long past
    # the real block 15. A probe must not step over 22 to reach a nested 15.
    payloads = {i: (0, []) for i in range(14, 30)}
    payloads[22] = (1500, [15, 16, 17])
    data, pcm = _stream(2205, 44100, 30, payloads)
    run(6, data, pcm, seek=762, exact=True)
    # With no maximum frame size, a valid Rice frame can exceed verbatim
    # size and enclose a CRC-valid chain that includes the apparent target.
    data, pcm = _wide_rice(48, 29, 13, 23)
    run(6, data, pcm, seek=2400, exact=True)
    # The last real frame is larger than the 256 KiB seek scan budget.
    known, pcm = _wide_rice(240, 11, 0, 3, unknown=False)
    run(6, known[:15] + bytes(3) + known[18:], pcm, seek=400, exact=True)
    run(6, known, pcm, seek=400, exact=True)


def check_flac_refill(cpu, run, data, pcm):
    """Check that the 32 KiB ring keeps full reads aligned after a seek."""
    from tests.native_flac import SHARED, uc, word

    # Follow the last BB request. Its initial read cursor identifies the
    # ring offset of the first frame, so wr maps to an absolute file offset.
    ends = []
    origin = 0

    def write(u, kind, address, size, value, ctx):
        nonlocal origin
        if address == SHARED+4 and value:  # request
            origin = word(u, SHARED+68) - word(u, SHARED+24)  # start - rd
            ends.clear()
        elif address == SHARED+20:  # wr
            ends.append(origin+value)

    hook = cpu.hook_add(uc.UC_HOOK_MEM_WRITE, write, begin=SHARED+4, end=SHARED+20)
    try:
        run(6, data, pcm, seek=500, exact=True)
    finally:
        cpu.hook_del(hook)
    # Allow one partial transfer after probing, and a short final transfer.
    assert len(ends) > 8 and ends[-1] == len(data), ends
    assert ends[0] % 8192 == 0, ends
    assert all(b-a == 8192 for a, b in zip(ends, ends[1:-1])), ends
