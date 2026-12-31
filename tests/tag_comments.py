"""Synthetic metadata-only prefixes for the linked parser tests, without audio frames."""
from struct import pack, pack_into
from tests.fs_api_audio import fixtures as headers, extra_fixtures


def comments(items, vendor=b'HM901R'):
    pairs = [k.encode('ascii') + b'=' + v.encode() for k, v in items]
    return (pack('<I', len(vendor)) + vendor + pack('<I', len(items)) +
            b''.join(pack('<I', len(pair)) + pair for pair in pairs))


def flac(body, picture=0):
    stream = bytearray(dict(headers())['flac'].ljust(42, b'\0'))
    stream[4] = 0
    if picture:
        stream += pack('>I', (6 << 24) | picture) + bytes(picture)
    return bytes(stream) + pack('>I', (132 << 24) | len(body)) + body


def page(n, flags, lacing, data, serial=42):
    assert sum(lacing) == len(data)
    p = bytearray(pack('<4sBBQIIIB', b'OggS', 0, flags, 0, serial, n, 0, len(lacing)))
    p.extend(lacing)
    p.extend(data)
    crc = 0
    for b in p:
        crc ^= b << 24
        for _ in range(8):
            crc = ((crc << 1) ^ (0x04c11db7 if crc >> 31 else 0)) & 0xffffffff
    pack_into('<I', p, 22, crc)
    return bytes(p)


def ogg(body, split=False, serial=42, flags=1, seq=2, framing=1):
    ident = extra_fixtures()['ogg'][0][-30:]
    result = page(0, 2, [30], ident)
    packet = b'\3vorbis' + body + bytes([framing])
    if split:
        result += page(1, 0, [255], packet[:255])
        packet = packet[255:]
    count, remainder = divmod(len(packet), 255)
    # The setup packet starts on the last comment page.
    return result + page(seq if split else 1, flags if split else 0,
                         [255]*count + [remainder, 7], packet+b'\5vorbis', serial)


def ape(items, cover=0, legacy=False):
    body = bytearray()
    for key, text in items:
        value = text.encode()
        body.extend(pack('<II', len(value), 0) + key.encode() + b'\0' + value)
    if cover:
        body[:0] = pack('<II', cover, 2) + b'Cover Art (Front)\0' + bytes(cover)
    desc = b'APETAGEX' + pack('<III', 2000, len(body)+32, len(items)+bool(cover))
    head = desc + pack('<I8x', 0xa0000000)
    tail = desc + pack('<I8x', 0x80000000)
    return (dict(headers())['ape'] + head + bytes(body) + tail +
            (b'TAG'+bytes(125) if legacy else b''))


def fixtures():
    values = [('Title', 'Мир 🎵'), ('ARTIST', '弦'), ('album', 'Live'), ('TRACKNUMBER', '3/12'),
              ('Album Artist', 'The Band'), ('DiscNumber', '1/2'), ('DATE', '2005-04'),
              ('genre', 'Rock'), ('COMPOSER', 'A & B'), ('TITLE', 'Ignored')]
    all_fields = dict(enumerate(['Мир 🎵', '弦', 'Live', '3', '12', 'The Band', '1', '2',
                                 '2005-04', 'Rock', 'A & B']))
    aliases = [('TITLE', ''), ('TITLE', '🎵'), ('TOTALTRACKS', '11'), ('TRACKNUMBER', '2/7'),
               ('ALBUMARTIST', 'Orchestra'), ('TOTALDISCS', '5'), ('YEAR', '1999')]
    expected = {0: '🎵', 3: '2', 4: '11', 5: 'Orchestra', 7: '5', 8: '1999'}
    return {
        'flac': (flac(comments(values)), all_fields),
        'flac_picture': (flac(comments(aliases), 4096), expected),
        'flac_split': (flac(comments([('TITLE', '🎵')], b'v'*447)), {0: '🎵'}),
        'flac_cover': (flac(comments([('METADATA_BLOCK_PICTURE', 'A'*4096),
                                       ('TITLE', 'After')])), {0: 'After'}),
        'ogg': (ogg(comments(values)), all_fields),
        # Split in the first title value, its key and the item length respectively.
        'ogg_scalar': (ogg(comments(values, b'v'*229), True), all_fields),
        'ogg_key': (ogg(comments(values, b'v'*233), True), all_fields),
        'ogg_size': (ogg(comments(values, b'v'*238), True), all_fields),
        # The framing bit is the final byte of a 255-byte segment.
        'ogg_zero_lace': (ogg(comments([('TITLE', 'X')], b'v'*228), True), {0: 'X'}),
        'ogg_cover': (ogg(comments([('METADATA_BLOCK_PICTURE', 'A'*4096),
                                    ('TITLE', 'After')]), True), {0: 'After'}),
        'ape': (ape(values), all_fields),
        'ape_pairs': (ape([('Track', '7/9'), ('Disc', '2/4')]), {3: '7', 4: '9', 6: '2', 7: '4'}),
        'ape_cover': (ape(aliases, 4096, True), expected),
    }
