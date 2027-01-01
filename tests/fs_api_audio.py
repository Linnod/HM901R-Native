"""PC only. Synthetic header prefixes, not playable tracks or a validation library."""
from collections import Counter
import json
from pathlib import Path
from struct import pack
from tempfile import TemporaryDirectory
from time import perf_counter_ns as tick

N = 32768


def fixtures():
    flac = b'fLaC\x80\0\0\x22' + pack('>HH', 4096, 4096) + bytes(6)
    yield 'flac', flac + pack('>Q', (96000 << 44) | (1 << 41) | (23 << 36) | 96000)
    yield 'dsf', pack('<4sQQQ4sQ6IQII', b'DSD ', 28, 24668, 0, b'fmt ', 52,
                      1, 0, 2, 2, 5644800, 1, 98304, 4096, 0) + pack('<4sQ', b'data', 24588)
    yield 'ape', b'MAC ' + pack('<HHII', 3990, 0, 52, 24) + pack('<III', 4, 0, N-80) + bytes(24) + pack(
        '<HHIIIHHI', 2000, 0, 73728, 44100, 1, 16, 2, 44100) + pack('<I', 80)
    prop = b'SND FS  ' + pack('>QI', 4, 2822400) + b'CHNL' + pack('>QH', 10, 2) + b'SLFTSRGT'
    prop += b'CMPR' + pack('>Q', 6) + b'DSD \0\0'
    yield 'dff', b'FRM8' + pack('>Q', N-12) + b'DSD FVER' + pack('>QI', 4, 0x01050000) + b'PROP' + pack('>Q', len(prop)) + prop + b'DSD ' + pack('>Q', N-56-len(prop))
    for k in (0, 2, 8, 24):
        junk = b'JUNK' + pack('<I', k*1024) + bytes(k*1024) if k else b''
        yield f'wav{k}', b'RIFF' + pack('<I', N-8) + b'WAVE' + junk + pack(
            '<4sIHHIIHH4sI', b'fmt ', 16, 1, 2, 48000, 192000, 4, 16, b'data', N-44-len(junk))
        tag = b'ID3\x04\0\0' + bytes([0, k//16, k%16*8, 0]) + bytes(k*1024) if k else b''
        yield f'mp3{k}', tag + (b'\xff\xfb\x90\x00' + bytes(413))*2
    yield 'invalid', b'ID3\x04\0\0\x7f\x7f\x7f\x7f'


def extra_fixtures():
    """Additional one-sector layouts for Thumb TRACK. Prefix, alias,
    format tuple, duration in ms, average bps and presence mask.
    No packet payloads or decodable streams are required for these checks.
    """
    ogg = b'OggS\0\2' + bytes(20) + b'\1\x1e\1vorbis' + bytes(4)
    ogg += pack('<BIIII', 2, 44100, 0, 0, 0) + b'\xb8\x01'
    aiff = b'FORM' + pack('>I', N-8) + b'AIFFCOMM'
    aiff += pack('>IHIHHQ', 18, 2, 8000, 16, 0x400b, 8000 << 51)
    return {
        'adts': (bytes.fromhex('fff150800d7ffc'), 'AAC', (7, 9, 1, 2, 0, 44100), 0, 0, 7),
        'ogg': (ogg, 'OGG', (9, 11, 1, 2, 0, 44100), 0, 0, 7),
        'aiff': (aiff, 'AIF', (11, 2, 1, 2, 16, 8000), 1000, 256000, 63),
        'iso': (pack('>I', 20) + b'ftypM4A ' + bytes(4) + b'isom', 'M4A',
                (8, 0, 0, 0, 0, 0), 0, 0, 1),
        'asf': (bytes.fromhex('3026b2758e66cf11a6d900aa0062ce6c'), 'WMA',
                (10, 0, 0, 0, 0, 0), 0, 0, 1),
    }


def adaptive_fixtures():
    """32 KiB logical files. Keep data beyond the first sector in the SD model."""
    base = dict(fixtures())
    # End the tag five bytes before a sector boundary. STREAMINFO crosses it.
    skip = 2555 - 10
    tag = b'ID3\4\0\0' + bytes([0, 0, skip >> 7, skip & 127]) + bytes(skip)
    wav = base['wav8']
    after_fmt = wav[:12] + wav[-32:-8] + wav[12:-32] + wav[-8:]
    return {
        'mp3tag': (base['mp38'], 'MP3', (6, 8, 1, 2, 0, 44100), 1535, 128000, 55),
        'flactag': (tag + base['flac'].ljust(42, b'\0'), 'FLA',
                    (1, 1, 1, 2, 24, 96000), 1000, 0, 31),
        'wavjunk': (after_fmt, 'WAV', (2, 2, 1, 2, 16, 48000),
                    (N-len(after_fmt))*1000//192000, 1536000, 63),
        'wavfirst': (base['wav2'], 'WAV', (2, 2, 1, 2, 16, 48000),
                     (N-len(base['wav2']))*1000//192000, 1536000, 63),
    }


def probe(read):
    # Return fixture format, sample rate, channels, precision, samples per channel.
    def u(pos, n=4, order='little'):
        return int.from_bytes(read(pos, n), order)

    key = read(0, 4)
    if key == b'fLaC' and read(4, 4) == b'\x80\0\0\x22':
        x = u(18, 8, 'big')
        return 'flac', x >> 44, 1+(x >> 41 & 7), 1+(x >> 36 & 31), x & (2**36-1)
    if key == b'DSD ' and read(28, 4) == b'fmt ':
        return 'dsf', u(56), u(52), 1, u(64, 8)
    if key == b'MAC ' and u(4, 2) >= 3980:
        p = u(8)
        return 'ape', u(p+20), u(p+18, 2), u(p+16, 2), (u(p+12)-1)*u(p+4)+u(p+8)
    if key == b'FRM8' and read(12, 8) == b'DSD FVER' and read(32, 4) == b'PROP':
        p = 44+u(36, 8, 'big')
        if read(p, 4) == b'DSD ' and read(48, 4) == b'FS  ' and read(64, 4) == b'CHNL':
            ch = u(76, 2, 'big')
            if ch:
                return 'dff', u(60, 4, 'big'), ch, 1, u(p+4, 8, 'big')*8//ch
    if key == b'RIFF' and read(8, 4) == b'WAVE':
        p = 12
        for _ in range(8):
            n = u(p+4)
            if read(p, 4) == b'fmt ' and n == 16 and u(p+8, 2) == 1 and read(p+24, 4) == b'data':
                if u(p+20, 2):
                    return 'wav', u(p+12), u(p+10, 2), u(p+22, 2), u(p+28)//u(p+20, 2)
            p += 8+n+(n & 1)
        return None
    p = 0
    if key[:3] == b'ID3':
        for b in read(6, 4):
            if b >= 128:
                return None
            p = p*128+b
        p += 10
    if read(p, 4) == read(p+417, 4) == b'\xff\xfb\x90\x00':
        return 'mp3', 44100, 2, None, None


def trial(path, limit):
    start = tick()
    file = path.open('rb', buffering=0)
    opened = tick()
    elapsed = sectors = seeks = 0
    cache = {}

    def fetch(at, n):
        nonlocal elapsed, sectors, seeks
        t = tick()
        if file.tell() != at:
            file.seek(at)
            seeks += 1
        data = file.read(n)
        elapsed += tick()-t
        sectors += n//512
        if len(data) != n:
            raise EOFError
        return data

    def read(at, n):
        if at < 0 or at+n > (limit or N):
            raise EOFError
        if limit:
            return prefix[at:at+n]
        page, off = divmod(at, 512)
        if off+n > 512:
            raise EOFError
        if page not in cache:
            if len(cache) == 3:
                raise EOFError
            cache[page] = fetch(page*512, 512)
        return cache[page][off:off+n]

    try:
        if limit:
            prefix = fetch(0, limit)
        result = probe(read)
    except EOFError:
        result = None
    finally:
        parsed = tick()
        file.close()
        end = tick()
    return result, Counter(open_ns=opened-start, read_ns=elapsed, parse_ns=parsed-opened-elapsed,
                           close_ns=end-parsed, sectors=sectors, seeks=seeks)


def main():
    report = {}
    with TemporaryDirectory(dir='tmp') as root:
        paths = []
        for name, head in fixtures():
            path = Path(root) / ('\u97f3\u697d_\u0416_' + name)
            path.write_bytes(head.ljust(24668 if name == 'dsf' else N, b'\0'))
            paths.append(path)
        for limit in (512, 4096, 16384, 0):
            rows = {}
            totals = Counter()
            for path in paths:
                value, cost = trial(path, limit)
                name = path.name.split('_')[-1]
                rows[name] = [value, cost['sectors'], cost['seeks']]
                if value:
                    assert name.startswith(value[0]) and value[2] == 2
                    if name == 'dsf':
                        assert value == ('dsf', 5644800, 2, 1, 98304)
                    if name == 'dff':
                        assert value == ('dff', 2822400, 2, 1, (N-116)*4)
                    if name.startswith('wav'):
                        k = int(name[3:])
                        assert value == ('wav', 48000, 2, 16, (N-44-k*1024-8*bool(k))//4)
                    if name in ('ape', 'flac'):
                        assert value[1] == value[4]
            assert sum(bool(row[0]) for row in rows.values()) == {512:6,4096:8,16384:10,0:12}[limit]
            for count in (10, 100, 500, 1000, 5000):
                costs = Counter()
                for i in range(count):
                    costs.update(trial(paths[i % len(paths)], limit)[1])
                totals[str(count)] = dict(costs)
            report[str(limit or 'adaptive')] = dict(rows=rows, warm=totals)
    output = Path('out/fs_api_audio.json')
    output.parent.mkdir(exist_ok=True)
    output.write_text(json.dumps(report, indent=2))
    for key, record in report.items():
        print(key, record['warm']['5000'])


if __name__ == '__main__':
    Path('tmp').mkdir(exist_ok=True)
    main()
