"""Rebuild Native catalogs from synthetic metadata and read the Player API records."""
from pathlib import Path
from struct import pack, pack_into, unpack_from
import sys

if __name__ == '__main__':
    root = Path(__file__).resolve().parents[1]
    sys.path[:0] = [str(root), str(root/'local')]


from tests import tag_boxes, tag_comments, tag_id3
from tests.fatfs import HEAP, FAT, directory_entry, ex_entry
from tests.player_library import Board, fixture, string


def samples():
    cases = tag_id3.fixtures() | tag_comments.fixtures() | tag_boxes.fixtures()
    flac = tag_comments.flac
    cases['flac_length'] = flac(pack('<I', 0xffffffff)+bytes(4)), {}
    cases['flac_utf8'] = flac(tag_comments.comments([('TITLE', 'X')]))[:-1]+bytes([255]), {}
    fields = [('TITLE', 'X'*252+'🎵'), ('ARTIST', 'Я'*64), ('ALBUM', '山'*42)]
    cases['flac_boundary'] = flac(tag_comments.comments(fields)), {0: 'X'*252, 1: 'Я'*64, 2: '山'*42}
    for kind in (b'Xing', b'Info', b'VBRI', b''):
        prefix = b'\xff\xfb\x90\0'+bytes(32)
        if kind == b'VBRI':
            prefix += kind + pack('>HHHII', 1, 0, 0, 30000, 70)
        elif kind:
            prefix += kind + pack('>III', 3, 70, 30000)
        cases['mp3_rate_'+kind.decode()] = prefix.ljust(32768, b'\0'), {}
    return cases


def catalog(exfat, cases):
    card, _ = fixture(exfat)
    spc = 2048 if exfat else 8
    root = bytearray(card[HEAP][:64] if exfat else b'')
    fat = bytearray(card[FAT])
    first = 40
    for index, (name, (data, _)) in enumerate(cases.items(), 1):
        kind = name.split('_')[0]
        ext = dict(asf='WMA', mp4='M4A', aiff='AIF', flac='FLA').get(kind, kind.upper())
        count = (len(data)+spc*512-1)//(spc*512)
        if exfat:
            root += ex_entry(f'TEST{index:04}.{ext}', first, len(data), True)
        else:
            root += directory_entry(f'TEST{index:04}{ext}'.encode(), first, 32, len(data))
            for cluster in range(first, first+count):
                value = 0x0fffffff if cluster == first+count-1 else cluster+1
                pack_into('<I', fat, cluster*4, value)
        for offset in range(0, len(data), 512):
            card[HEAP+(first-2)*spc+offset//512] = data[offset:offset+512].ljust(512, b'\0')
        first += count
    card[FAT] = bytes(fat)
    for offset in range(0, len(root), 512):
        card[HEAP+offset//512] = bytes(root[offset:offset+512]).ljust(512, b'\0')
    return card


def check(symbols, segment):
    # A bad signature used to scan the entire file with a watchdog kick per
    # byte. Bound SD work, then reopen a real WAV on the same board.
    from tests.native_pcm import wave
    board = Board(symbols, segment)
    probes = {'wav_empty': (b'', 255, 0), 'wav_short': (bytes(512), 255, 1),
              'wav_zero': (bytes(131072), 255, 17), 'wav_noise': (b'\x11'*131072, 255, 8),
              'wav_mixed': (bytes(8192)+b'\x11'*32768, 255, 24),
              'wav_valid': (wave(16, 100)[0], 3, 1)}
    board.insert(catalog(False, {name: (p[0], {}) for name, p in probes.items()}))
    board.call('card_remount')
    commands = {}
    for slot, (name, (_, expected, budget)) in enumerate(probes.items(), 1):
        start = len(board.card.commands)
        assert board.call('native_prepare', 2, slot) == expected, name
        commands[name] = len(board.card.commands) - start
        # FAT32 open adds up to three reads to the probe's sector budget.
        assert commands[name] <= 3 + budget, (name, commands[name])
    board.call('native_close')
    cases = samples()
    for exfat in (False, True):
        board = Board(symbols, segment)
        board.insert(catalog(exfat, cases))
        board.call('card_remount')
        board.command(0x23)
        board.finish()
        assert board.events[-1][0] == 0x8c
        assert unpack_from('<I', board.command(0x21), 4)[0] == len(cases)
        for track, (case, (data, fields)) in enumerate(cases.items(), 1):
            reply = board.data(board.command(3, pack('<II', 1, track)))
            assert unpack_from('<III', reply) == (1, track, 0)
            length = unpack_from('<H', reply, 12)[0]
            text = b''.join(string(fields.get(k, '')) for k in (0, 1, 2, 5, 9))
            numbers = (int(fields.get(k, '0').split('-')[0]) for k in (8, 6, 3))
            expected = pack('<Q', len(data))+text+pack('<HHH', *numbers)
            assert reply[14+length:-16] == expected, (case, exfat, reply, expected)
            if case.startswith('mp3_rate_'):
                ms, bps = ((2048, 128000) if case == 'mp3_rate_' else
                           (70*1152000//44100, 30000*44100//(70*144)))
                assert unpack_from('<IBBIBBI', reply, len(reply)-16) == (ms, 6, 8, 44100, 0, 2, bps)
    return dict(fat32=len(cases), exfat=len(cases), bounded_probe=len(probes), probe_sd_commands=commands)


if __name__ == '__main__':
    import argparse
    from tools.build import compiler

    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('elf', type=Path, help='Native application ELF from the build under test')
    args = parser.parse_args()
    if not __debug__:
        parser.error('Assertions required')
    elf = compiler.read_elf(args.elf.read_bytes())
    image = elf.get_section_by_name('.image')
    symbols = {s.name: s['st_value'] for s in elf.get_section_by_name('.symtab').iter_symbols()}
    base = image['sh_addr']
    print(check(symbols, (base, image.data(), symbols['native_state_end']-base)))
