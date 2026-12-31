"""Run the linked foreground, actual slot images and final loader CRC on ARM."""
from struct import pack, unpack_from
from zlib import crc32

from tests.music_plan import Bench
from tests.player_library import BANK, CATALOG, RETURN, STACK, arm
from tools.player import api


class Playback(Bench):
    def call(self, name, *args):
        if name != 'dual_load':
            return super().call(name, *args)
        # A full WMA destination CRC exceeds the normal 2M instruction cap.
        u = self.cpu
        u.reg_write(arm.UC_ARM_REG_R0, args[0])
        u.reg_write(arm.UC_ARM_REG_SP, STACK)
        u.reg_write(arm.UC_ARM_REG_LR, RETURN+1)
        u.emu_start(self.sym[name], RETURN, count=20000000)
        assert u.reg_read(arm.UC_ARM_REG_PC)==RETURN
        return u.reg_read(arm.UC_ARM_REG_R0)

    def put(self, addr, value):
        self.cpu.mem_write(addr, pack('<I', value))

    def word(self, addr):
        return unpack_from('<I', self.cpu.mem_read(addr, 4))[0]

    def read_image(self, off, dst, n, _):
        self.reads.append((off, dst, n))
        data = self.slot[off:off+n]
        assert len(data)==n
        if dst==self.cache:
            if self.case=='io':
                return 0
            if self.case=='crc':
                data = bytes([data[0]^1])+data[1:]
        self.cpu.mem_write(dst, data)
        return 1

    def stage(self, codec, case):
        u, s = self.cpu, self.sym
        self.case, self.reads = case, []
        self.request('PLAY', [(1, 2)], 0, False, 0)
        self.call('native_close')
        self.prepare(1)
        # Replace only the speculative codec byte in the virtual catalog.
        # The real file opener is exercised separately in music_plan.
        lib = s['library']
        first = CATALOG+BANK*self.word(lib+76)
        entry = self.store[first+self.word(lib+60)]
        pos = unpack_from('<I', entry, 32)[0]+unpack_from('<H', entry, 56)[0]-11
        page = bytearray(self.store[first+pos//512])
        page[pos%512] = codec
        self.store[first+pos//512] = bytes(page)
        self.put(lib+92, 0)
        # Full outgoing ring with an active DMA transfer, no new PCM needed.
        a, q = s['audio'], s['pcm']
        u.mem_write(a, bytes(96))
        u.mem_write(q, bytes(620))
        for at, val in ((a,4),(a+8,5500),(a+16,44100),(a+36,1),(q+428,1024),
                        (q+440,81920),(q+584,self.word(0x400e0008)),(q+616,1)):
            self.put(at,val)
        self.put(0x401800cc,0)
        self.put(s['status']+16,1000)
        self.put(s['software'],3)
        assert self.call('playback_successor')==2
        assert self.call('decoder_step',0)==1 and not self.reads
        if case!='manual':
            self.step_audio()
            assert not self.reads

    def step_audio(self,delta=60):
        before = len(self.reads)
        self.put(self.sym['status']+16,self.word(self.sym['status']+16)+delta)
        assert self.call('decoder_step',1)==1
        assert len(self.reads)-before<=1

    def tags(self, count):
        self.begin_command(api.request('GET_TRACK_INFO',[1]*count))
        return self.response(3,0)

    def high_rate(self, remaining, restart=False):
        # A WAV producer with a full ring. Use the real catalog, file map,
        # ALAC images and preview, including a seek into the final half second.
        self.stage(10,'manual')
        s = self.sym
        self.put(s['audio']+8,remaining)
        self.put(s['audio']+16,192000 if restart else 176400)
        for elapsed in range(0, min(1910,remaining-60), 2):
            self.put(s['pcm']+448,elapsed)
            self.put(s['pcm']+584,self.word(0x400e0008))  # Current transfer.
            self.step_audio(2)
        tid = 1 if restart else 2
        self.call('preload_join',tid)
        self.call('music_file_close',self.file)
        self.prepare(tid)
        from tests.fatfs import FAT, HEAP
        assert not any(FAT<=sector<HEAP for sector in self.sectors), (remaining,tid)
        if not restart:
            self.disk(2,0,127,True)
            self.disk(2,164,40,True)
            self.reads.clear()
            assert self.call('dual_load',0) and not self.reads
        self.verify(tid)
        self.request('STOP')

    def manual(self):
        self.stage(9,'manual')
        s=self.sym
        self.put(s['software'],16)
        self.put(s['audio']+8,60000)
        self.put(s['pcm']+416,32)  # Slot pressure prevents a worker call.
        self.put(s['pcm']+440,49999)
        self.step_audio()
        assert not self.reads
        self.put(s['pcm']+440,81920)
        for _ in range(24):
            self.step_audio()
        bb,host=unpack_from('<I8xI',self.cpu.mem_read(s['images']+24*9+4,16))
        assert sum(r[2] for r in self.reads)==bb+host
        assert all(0<n<=8192-(off&8191) for off,_,n in self.reads)
        self.call('preload_join',1)
        self.call('music_file_close',self.file)
        self.reads.clear()
        assert self.call('dual_load',3) and not self.reads
        self.cpu.mem_write(s['audio'],bytes(96))
        self.cpu.mem_write(s['pcm'],bytes(632))
        self.request('STOP')

    def trial(self, codec, idx, case):
        self.stage(codec,case)
        s, u = self.sym, self.cpu
        queue = bytes(u.mem_read(s['songs'],56))
        self.step_audio()
        record = self.data(self.tags(1))[4:]
        expected = pack('<I',63)+record*63
        assert self.tags(63)==len(expected)
        for _ in range(24):
            self.step_audio()
        if codec==10:
            for _ in range(170):
                self.step_audio(3)
        assert u.mem_read(s['songs'],56)==queue
        assert self.data(len(expected))==expected
        for off in reversed(range(0,len(expected)-54,54)):
            assert self.get(off,54)==expected[off:off+54]
        images = unpack_from('<6I',u.mem_read(s['images']+24*codec,24))
        segments = [(off,dst,n) for (off,n,crc),dst in
                    zip((images[:3],images[3:]),(0x01000000,0x03014000)) if n]
        image = b''.join(self.slot[off:off+n] for off,_,n in segments)
        assert all(crc32(self.slot[o:o+n])==c for o,n,c in (images[:3],images[3:]) if n)
        if case not in ('io','crc'):
            assert u.mem_read(self.cache,len(image))==image
            assert all(0<n<=8192-(off&8191) for off,_,n in self.reads)
            assert sum(n for _,_,n in self.reads)==len(image)
            self.request('GET_DIAGNOSTICS',2)
            assert u.mem_read(self.cache,len(image))==image
        if codec==10:
            # The ALAC preview shares the same cache as its two images.
            start = self.cache+231*512-(127+40)*512
            assert self.cache+len(image)<=start
            assert u.mem_read(start,127*512)==self.files[2][:127*512]
            assert u.mem_read(start+127*512,40*512)==self.files[2][164*512:204*512]
        if case in ('large','spill'):
            count = 64 if case=='large' else 8002
            expected = pack('<I',count)+record*count
            assert self.tags(count)==len(expected)
            before = len(self.reads)
            for _ in range(4):
                self.step_audio()
            assert len(self.reads)==before
            for off in (len(expected)-54,4+63*len(record)-14,0):
                assert self.get(off,54)==expected[off:off+54]
        self.put(s['audio']+28,1)
        assert self.call('decoder_step',0)==1
        assert self.call('decoder_step',1)==3
        self.call('preload_join',1 if case=='changed' else 2)
        self.call('music_file_close',self.file)
        if codec==10:
            self.prepare(2)
            self.disk(2,0,127,True)
            self.call('music_file_close',self.file)
        self.reads.clear()
        if case=='corrupt':
            self.put(self.cache,self.word(self.cache)^1)
        for off,dst,n in segments:
            u.mem_write(dst,bytes(n))
        if idx is not None:
            ok = self.call('dual_load',idx)
            assert ok, (case,ok)
            hit = case=='clean'
            assert self.reads==([] if hit else segments), (case,self.reads)
            if ok:
                for off,dst,n in segments:
                    assert u.mem_read(dst,n)==self.slot[off:off+n]
        u.mem_write(s['audio'],bytes(96))
        u.mem_write(s['pcm'],bytes(620))
        self.request('STOP')


def check(symbols, segment, slot):
    p = Playback(symbols,segment,model_clock=False)
    p.setup()
    p.cache = p.call('preload_buffer')
    assert p.cache==symbols['usb_write_banks']+33*512 and not p.cache%32
    p.slot = slot
    p.bind('native_resource_read',p.read_image)
    for codec,idx in ((1,None),(3,None),(5,None),(8,None),(10,0),(11,2),(9,3),(12,1)):
        p.trial(codec,idx,'clean')
    p.manual()
    p.high_rate(244467)
    p.high_rate(517)
    p.high_rate(244467,restart=True)
    cases = ['io','crc','changed','large','spill','corrupt']
    for case in cases:
        p.trial(12,1,case)
    assert not p.card.writes
    return dict(codecs=8,manual_aac=True, high_rate=['manual','short_tail','restart'],
                faults_and_fallback=cases, tag_counts=[1,63,64,8002])
