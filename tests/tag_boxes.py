"""Synthetic metadata-only MP4, 3GPP and ASF layouts for the linked parser."""
from struct import pack
from uuid import UUID


def atom(key, data, extended=False):
    key = key.encode('latin1')
    if extended:
        return pack('>I4sQ', 1, key, len(data)+16) + data
    return pack('>I4s', len(data)+8, key) + data


def item(key, value, kind=1):
    if isinstance(value, str):
        value = value.encode('utf-16-be' if kind == 2 else 'utf8')
    return atom(key, atom('data', pack('>II', kind, 0) + value))


def iso(tags, prefix=b'', extended=False):
    # Both MP4 AAC and ALAC carry iTunes text independently of the codec.
    header = atom('ftyp', b'M4A ' + bytes(4) + b'isomM4A ')
    meta = atom('meta', bytes(4) + atom('ilst', tags))
    return header + prefix + atom('moov', atom('udta', meta), extended)


def mobile():
    def text(key, value):
        return atom(key, bytes(4) + b'\x15\xc7' + value.encode('utf8') + b'\0')

    tags = text('titl', 'Morning') + text('perf', 'Певец')
    tags += atom('albm', bytes(4) + b'\x15\xc7Concert\0\x07')
    tags += atom('yrrc', pack('>IH', 0, 2024)) + text('gnre', 'Jazz')
    return atom('ftyp', b'3gp6' + bytes(4) + b'3gp6') + atom('moov', atom('udta', tags))


def obj(guid, data):
    return UUID(guid).bytes_le + pack('<Q', len(data)+24) + data


def wide(value):
    return (value+'\0').encode('utf-16-le')


def records(guid, fields, short=False):
    data = bytearray(pack('<H', len(fields)))
    for key, kind, value in fields:
        name = wide('WM/'+key)
        if not kind:
            value = wide(value)
        if short:
            data += pack('<H', len(name)) + name + pack('<HH', kind, len(value))
        else:
            data += pack('<HHHHI', 0, 0, len(name), kind, len(value)) + name
        data += value
    return obj(guid, bytes(data))


def asf(picture):
    title, author = wide('Ветер 🎵'), wide('Artist')
    content = obj('75B22633-668E-11CF-A6D9-00AA0062CE6C',
                  pack('<HH6x', len(title), len(author)) + title + author)
    extended = records('D2D0A440-E307-11D2-97F0-00A0C95EA850', [
        ('Picture', 1, bytes(picture)), ('AlbumTitle', 0, 'Evening'),
        ('TrackNumber', 3, pack('<I', 5)), ('PartOfSet', 0, '2/4')], True)
    meta = records('C5F8CBEA-5BAF-4877-8467-AA8C44FA4CCA', [
        ('TrackTotal', 5, pack('<H', 15)), ('AlbumArtist', 0, 'Band'),
        ('Year', 4, pack('<Q', 1992))])
    library = records('44231C94-9498-49D1-A141-1D134E457054', [
        ('Genre', 0, 'Art rock'), ('Composer', 0, '山'), ('AlbumTitle', 0, 'Ignored')])
    body = UUID('ABD3D211-A9BA-11CF-8EE6-00C00C205365').bytes_le
    body += pack('<HI', 6, len(meta)+len(library)) + meta + library
    extension = obj('5FBF03B5-A92E-11CF-8EE3-00C00C205365', body)
    return obj('75B22630-668E-11CF-A6D9-00AA0062CE6C',
               pack('<IBB', 3, 1, 2) + content + extended + extension)


def fixtures():
    tags = (item('©nam', 'Мир 🎵') + item('©ART', '弦', 2) + item('©alb', 'Live')
            + item('trkn', pack('>4H', 0, 3, 12, 0), 0) + item('aART', 'The Band')
            + item('disk', pack('>3H', 0, 1, 2), 0) + item('©day', '2005-04')
            + item('©gen', 'Rock') + item('©wrt', 'A & B'))
    all_fields = dict(enumerate(['Мир 🎵', '弦', 'Live', '3', '12', 'The Band', '1', '2',
                                 '2005-04', 'Rock', 'A & B']))
    after = item('covr', bytes(4096), 13) + item('©nam', 'After') + item('gnre', b'\0\x12', 0)
    wm = dict(enumerate(['Ветер 🎵', 'Artist', 'Evening', '5', '15', 'Band', '2', '4',
                         '1992', 'Art rock', '山']))
    return {
        'mp4': (iso(tags), all_fields),
        'mp4_extended': (iso(after, atom('mdat', bytes(4096)), True), {0: 'After', 9: '17'}),
        '3gp': (mobile(), {0: 'Morning', 1: 'Певец', 2: 'Concert', 3: '7', 8: '2024', 9: 'Jazz'}),
        'asf': (asf(0), wm),
        'asf_picture': (asf(4096), wm),
    }
