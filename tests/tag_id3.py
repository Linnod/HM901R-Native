"""Synthetic ID3 and IFF fixtures. No audio decoder is required."""
from struct import pack


def synchsafe(size):
    assert 0 <= size < (1 << 28)
    return bytes((size >> shift) & 127 for shift in (21, 14, 7, 0))


def frame(name, value, version=4, encoding=3, flags=0):
    if isinstance(value, str):
        codec = ('latin1', 'utf-16-le', 'utf-16-be', 'utf-8')[encoding]
        value = bytes([encoding]) + (b'\xff\xfe' if encoding == 1 else b'') + value.encode(codec)
    if version == 2:
        assert len(name) == 3
        return name.encode() + len(value).to_bytes(3, 'big') + value
    assert len(name) == 4
    size = synchsafe(len(value)) if version == 4 else pack('>I', len(value))
    return name.encode() + size + pack('>H', flags) + value


def tag(frames, version=4, extended=False, footer=False):
    if extended:
        frames = (b'\0\0\0\6\1\0' if version == 4 else pack('>IHI', 6, 0, 0)) + frames
    flags = (64 if extended else 0) | (16 if footer else 0)
    header = bytes([version, 0, flags]) + synchsafe(len(frames))
    return b'ID3' + header + frames + (b'3DI' + header if footer else b'')


def chunk(name, data, order='<I'):
    return name.encode() + pack(order, len(data)) + data + bytes(len(data) & 1)


def id3v1():
    return pack('>3s30s30s30s4s28sBBB', b'TAG', b'Old song', b'Artist', b'Album',
                b'1994', b'', 0, 7, 17)


def fixtures():
    from tests.fs_api_audio import extra_fixtures, fixtures as headers
    base = dict(headers())
    audio = base['mp30']
    adts = extra_fixtures()['adts'][0].ljust(107, b'\0')
    all_fields = dict(enumerate(['Мир 🎵', '弦', 'Live', '3', '12', 'The Band',
                                 '1', '2', '2005-04', 'Rock', 'A & B']))
    frames = b''.join(frame(k, v) for k, v in zip(
        ('TIT2', 'TPE1', 'TALB', 'TRCK', 'TPE2', 'TPOS', 'TDRC', 'TCON', 'TCOM'),
        ('Мир 🎵', '弦', 'Live', '3/12', 'The Band', '1/2', '2005-04', 'Rock', 'A & B')))
    v22 = frame('TT2', 'Title', 2, 0) + frame('TRK', '9/21', 2, 0)
    v23 = frame('TIT2', 'Café', 3, 0) + frame('TPE1', 'Мир 🎵', 3, 1)
    # The next frame header crosses a sector boundary. No picture body is needed.
    cover = frame('APIC', b'\0image/jpeg\0\3\0'.ljust(4585, b'\0'))
    v24 = cover + frame('TIT2', '弦', 4, 2) + frame('TIT2', 'Ignored')
    # v2.4 frame-level unsynchronization inserts 00 after FF before E1.
    unsync = frame('TIT2', b'\0A\xff\0\xe1', flags=2)
    embedded = tag(frame('TALB', 'Album') + frame('TPOS', '1/2'))
    common = {2: 'Album', 6: '1', 7: '2'}
    dsf = bytearray(base['dsf'].ljust(24668, b'\0'))
    dsf[12:28] = pack('<QQ', len(dsf)+len(embedded), len(dsf))
    info = b'INFO'+b''.join(chunk(k, v.encode()+b'\0') for k, v in (
        ('INAM', 'Song'), ('IART', 'Artist'), ('ITRK', '5/11'),
        ('ICRD', '1999'), ('IGNR', 'Jazz'), ('ICMP', 'Composer')))
    wave = chunk('RIFF', base['wav0'][8:36] + chunk('data', bytes(4096))
                 + chunk('LIST', info) + chunk('id3 ', embedded))
    aiff = chunk('FORM', extra_fixtures()['aiff'][0][8:] + chunk('NAME', b'Odd', '>I')
                 + chunk('AUTH', b'Artist', '>I') + chunk('ID3 ', embedded, '>I')
                 + chunk('SSND', bytes(24), '>I'), '>I')
    diin = chunk('DITI', pack('>I', 4)+b'Song', '>Q') + chunk('DIAR', pack('>I', 3)+b'Art', '>Q')
    dff = chunk('FRM8', base['dff'][12:-12] + chunk('DSD ', bytes(4096), '>Q')
                + chunk('DIIN', diin, '>Q') + chunk('ID3 ', embedded, '>Q'), '>Q')
    return {
        'mp3': (tag(frames, extended=True, footer=True)+audio, all_fields),
        'mp3_v22': (tag(v22, 2)+audio, {0: 'Title', 3: '9', 4: '21'}),
        'mp3_v23': (tag(v23, 3, extended=True)+audio, {0: 'Café', 1: 'Мир 🎵'}),
        'mp3_cover': (tag(v24)+audio, {0: '弦'}),
        'mp3_unsync': (tag(unsync)+audio, {0: 'Aÿá'}),
        'mp3_v1': (audio+id3v1(), {0: 'Old song', 1: 'Artist', 2: 'Album',
                                 3: '7', 8: '1994', 9: '17'}),
        'aac': (tag(frame('TIT2', 'ADTS'))+adts*2, {0: 'ADTS'}),
        'dsf': (bytes(dsf)+embedded, common),
        'wav': (wave, {**common, 0: 'Song', 1: 'Artist', 3: '5', 4: '11',
                       8: '1999', 9: 'Jazz', 10: 'Composer'}),
        'aiff': (aiff, {**common, 0: 'Odd', 1: 'Artist'}),
        'dff': (dff, {**common, 0: 'Song', 1: 'Art'}),
    }
