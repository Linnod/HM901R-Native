"""Synthetic headers for the Native file type probe."""
from struct import pack


def cases():
    mp4 = bytes(4) + b'ftypstsd' + bytes(12)
    adts = (b'\xff\xf1\x50\x80\x01\x1f\xfc\0') * 4
    flac = b'fLaC\x80\0\0\x22' + pack('>HH6xQ16x', 4096, 4096, (44100 << 44) | (1 << 41) | (15 << 36))
    for ext in ('mp1', 'mp2', 'mp3'):
        yield ext, b'\xff\xfb\0\0\0\0', 0
    yield 'wma', b'\x30\x26\xb2', 1
    yield 'aac', adts, 2
    for ext in ('m4a', 'fk4', '3gp'):
        yield ext, mp4+b'mp4a', 2
        yield ext, mp4+b'alac', 7
    yield 'wav', b'RIFF', 3
    yield 'ogg', b'OggS', 4
    yield 'ape', b'MAC ', 5
    yield 'fla', flac, 6
    yield 'flac', flac, 6
    yield 'dff', b'FRM8'+bytes(56)+pack('>I', 2822400), 8
    yield 'dsf', b'DSD '+bytes(52)+pack('<I', 5644800), 9
    yield 'aif', b'FORM'+bytes(4)+b'AIFF', 10
    yield 'aiff', b'FORM'+bytes(4)+b'AIFF', 10
    yield 'mp3', b'ID3\3\0\0\0\0\0\4xxxxOggS', 4
