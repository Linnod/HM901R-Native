"""Linked Native foreground and FatFs on a sparse read-only FAT32 card."""
from collections import defaultdict
from struct import pack, pack_into, unpack

from tests.fatfs import FAT, HEAP, directory_entry
from tests.player_controls import Player
from tests.player_library import STACK, fixture, flac, mp4, pll_model
from tools.player import api

# Virtual caller-owned buffers outside the linked program, stacks and log.
TARGET, PREVIEW, OUTPUT, DONE = 0x030a0000, 0x030b0000, 0x030d0000, 0x030e1000
PREFIX, TRAILER, AFTER = 127, 40, 164
CHAINS = {
    1: (37, 39, 38), 2: tuple(range(240, 272)), 3: tuple(range(500, 532)),
    4: (388, 121, 299, 298, 383, 420, 421, 410),
    5: tuple(range(700, 716)), 6: tuple(range(800, 816)),
    7: tuple(range(1200, 1552, 2)), 8: tuple(range(1800, 2154, 2)),
}


def lba(cluster):
    return HEAP+(cluster-2)*8


def media():
    card, _ = fixture(False)
    root = bytearray()
    files = {}
    for tid, chain in CHAINS.items():
        length = {5: PREFIX*512, 6: (PREFIX-1)*512}.get(tid, len(chain)*4096-187)
        # Distinguish each sector and track, including on non-monotone chains.
        data = bytearray().join(pack('<II', tid, i)*64 for i in range(len(chain)*8))
        ext = 'FLA'
        if tid == 2:
            ext = 'M4A'
            meta, pos = mp4(True), AFTER*512+397
            data[:16] = meta[:16]
            data[16:24] = pack('>I4s', pos-16, b'mdat')
            data[pos:pos+len(meta)-16] = meta[16:]
            end = pos+len(meta)-16
            data[end:end+8] = pack('>I4s', length-end, b'free')
        else:
            data[:512] = flac()
        files[tid] = bytes(data[:length])
        root += directory_entry(f'TEST{tid:04}{ext}'.encode(), chain[0], 32, length)
        for i, cluster in enumerate(chain):
            page = FAT+cluster//128
            entries = bytearray(card.get(page, bytes(512)))
            following = chain[i+1] if i+1 < len(chain) else 0x0fffffff
            pack_into('<I', entries, 4*(cluster%128), following)
            card[page] = bytes(entries)
            for j in range(8):
                off = i*4096 + j*512
                card[lba(cluster)+j] = bytes(data[off:off+512])
    card[HEAP] = bytes(root).ljust(512, b'\0')
    return card, files


class Reads(defaultdict):
    """Record both CMD17 and multi-block sector traffic."""
    def __init__(self, card):
        super().__init__(lambda: bytes(512), card)
        self.sectors = []

    def __getitem__(self, sector):
        self.sectors.append(sector)
        return super().__getitem__(sector)

    def get(self, sector, default=None):
        self.sectors.append(sector)
        return super().get(sector, default)


class Bench(Player):
    def setup(self):
        for address in (0x50020000, 0x60000000, 0x40030000, 0x40090000):
            self.cpu.mem_map(address, 4096)
        self.cpu.mem_map(0x01000000, 0x60000)
        card, self.files = media()
        self.start(card)
        with pll_model(self.cpu, 48, 144):
            self.call('playback_clock')
        self.cpu.mem_write(0xe000e010, pack('<III', 7, 143999, 0))
        with pll_model(self.cpu, 200, 144):
            self.request('REBUILD_LIBRARY')
            self.finish()
        assert self.request('GET_LIBRARY_INFO')['track_count'] == len(CHAINS)
        self.card.storage = Reads(card)
        self.sectors = self.card.storage.sectors
        self.file = self.sym['current']

    def target(self, tid):
        assert self.call('library_target', tid, TARGET)
        return unpack('<IH', self.cpu.mem_read(TARGET, 6))

    def prepare(self, tid):
        target = self.target(tid)
        self.sectors.clear()
        assert self.call('native_prepare', *target) == (7 if tid == 2 else 6)

    def verify(self, tid):
        content = self.files[tid]
        for pos in (0, len(content)-531, 4096-11):
            assert self.call('music_file_seek', self.file, pos)
            assert self.call('music_file_read', self.file, OUTPUT, 531, DONE)
            assert self.cpu.mem_read(DONE, 4) == pack('<I', 531)
            assert self.cpu.mem_read(OUTPUT, 531) == content[pos:pos+531]

    def disk(self, tid, at, n, cached, unaligned=0):
        dst = OUTPUT+unaligned
        self.cpu.mem_write(dst-1, b'\xa7'*(n*512+2))
        self.sectors.clear()
        assert self.call('disk_read', 0, dst, lba(CHAINS[tid][0])+at, n) == 0
        data = self.files[tid][at*512:(at+n)*512]
        assert self.cpu.mem_read(dst-1, n*512+2) == b'\xa7'+data+b'\xa7'
        assert bool(self.sectors) != cached, (at, n, self.sectors)

    def trial(self, case, tid, rate=192000):
        self.prepare(1)
        self.verify(1)
        folder, slot = self.target(tid)
        codec = 10 if tid == 2 else 1
        cap = (PREFIX+(TRAILER if codec == 10 else 0))*512
        self.cpu.mem_write(PREVIEW-4, b'\x5a'*(cap+8))
        # The fifth and sixth arguments of music_plan_start use the caller stack.
        self.cpu.mem_write(STACK, pack('<II', codec, rate))
        chain = CHAINS[tid]
        self.call('music_plan_start', folder, slot, chain[0],
                  len(self.files[tid]) + int(case == 'length'))
        self.sectors.clear()
        if case == 'session':
            self.card.mode = 'replaced'
        for _ in range(180):
            before = len(self.sectors)
            self.call('music_plan_poll', PREVIEW)
            fresh = self.sectors[before:]
            assert len([n for n in fresh if n]) <= 4
            if not fresh or (case == 'partial' and len(self.sectors) > 40):
                break
        self.card.mode = 'ok'
        start = lba(chain[0])
        data = [sector for sector in self.sectors if sector >= start]
        full = case in ('alac', 'flac', 'cancel', 'drop', 'large', 'threshold', 'exact', 'length')
        if full:
            assert data == list(range(start, start+PREFIX)) + (
                list(range(start+AFTER, start+AFTER+TRAILER)) if codec == 10 else []), (case, len(data))
            assert self.cpu.mem_read(PREVIEW, PREFIX*512) == self.files[tid][:PREFIX*512]
            if codec == 10:
                assert self.cpu.mem_read(PREVIEW+PREFIX*512, TRAILER*512) == self.files[tid][AFTER*512:(AFTER+TRAILER)*512]
        elif case == 'partial':
            assert 0 < len(data) < PREFIX
        else:
            assert not data, (case, data)
        assert self.cpu.mem_read(PREVIEW-4, 4) == self.cpu.mem_read(PREVIEW+cap, 4) == b'\x5a'*4
        self.verify(1)
        if case == 'cancel':
            self.call('music_plan_cancel')
        if case == 'drop':
            self.call('music_plan_drop')
        ids = [1, tid]*(64 if case == 'large' else 4)
        self.begin_command(api.request('GET_TRACK_INFO', ids))
        response = self.data(self.response(3, 0))
        assert [r['track_id'] for r in api.response('GET_TRACK_INFO', b'\x03\0'+response)['tracks']] == ids
        self.call('music_plan_join')
        self.call('music_file_close', self.file)
        self.prepare(tid)
        # FAT reads during a normal map walk prove fallback. At a hit the
        # open still needs the directory, CMD13 and a fresh boot sector.
        miss = case in ('cancel', 'length', 'session', 'limit')
        fat = [s for s in self.sectors if FAT <= s < HEAP]
        assert bool(fat) == miss, (case, self.sectors[:24])
        cached = case in ('alac', 'flac', 'threshold', 'exact')
        assert (start in self.sectors) != cached, (case, self.sectors[:24])
        assert self.data(len(response)) == response
        if cached:
            self.disk(tid, 0, PREFIX, True)
            self.disk(tid, PREFIX-1, 1, True, 1)
            if tid != 5:
                self.disk(tid, PREFIX-1, 2, False)
            if tid == 2:
                self.disk(tid, AFTER, TRAILER, True)
                self.disk(tid, AFTER-1, 2, False)
                self.disk(tid, AFTER+TRAILER-1, 2, False)
            self.call('music_plan_drop')
            self.disk(tid, 0, 1, False)
        self.cpu.mem_write(PREVIEW, bytes(cap))
        self.verify(tid)
        self.call('music_file_close', self.file)
        self.call('api_cancel')
        assert not self.card.writes


def check(symbols, segment):
    p = Bench(symbols, segment, model_clock=False)
    p.setup()
    cases = [('alac', 2, 44100), ('flac', 3), ('threshold', 3, 176400),
             ('low', 3, 96000), ('exact', 5), ('short', 6), ('partial', 3),
             ('fragmented', 4), ('extents', 7), ('limit', 8), ('length', 3),
             ('session', 3), ('cancel', 3), ('drop', 3), ('large', 3)]
    for args in cases:
        p.trial(*args)
    return [case[0] for case in cases]
