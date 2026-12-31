"""Exercise production clock selection, worker boundaries and recovery on ARM."""
from struct import pack, pack_into, unpack_from

from tests.player_library import Board, BUFFER, fixture, pll_model, arm, uc
from tests.native_flac import BB_LOAD

SEL, RESET, SYSTICK = 0x40180014, 0x401800cc, 0xe000e010
STREAM_BOX = 0x01018000
BOX, OGG_BOX, FLAC_BOX = 0x01010000, 0x01020000, 0x01004000
MP3, WMA, AAC, WAV, OGG, APE, FLAC, ALAC, DFF, DSF, AIFF = range(11)
FORMATS = [(6,8),(10,12),(7,9),(2,2),(9,11),(5,5),(1,1),(8,10),(4,3),(3,3),(11,2)]


class Clocks(Board):
    def __init__(self, symbols, segment):
        super().__init__(symbols, segment, model_clock=False)
        self.pcm, self.audio = symbols['pcm'], symbols['audio']
        cpu = self.cpu
        cpu.mem_map(0x50020000,4096)
        cpu.mem_map(0x01000000,0x60000)
        cpu.mem_map(0x60000000,4096)
        self.insert(fixture(False)[0])
        self.call('card_remount')
        with pll_model(cpu,48,144):
            self.call('playback_clock')
        self.put(SYSTICK,7,143999,0)
        with pll_model(cpu,200,144):
            self.command(0x23)
            self.finish()
        self.sel, self.reject, self.writes = 0x1001, False, []
        cpu.hook_add(uc.UC_HOOK_MEM_READ|uc.UC_HOOK_MEM_WRITE,self.cru,begin=SEL,end=SEL)
        # No card or BB overlay. Stop after the actual open has armed BB
        # accounting. Supply the published queue and worker flags below.
        self.bind('native_resource_read',lambda *_:0)
        self.put(0x0301400c,0x030b0001)
        cpu.mem_write(0x030b0000,b'\x01\x20\x70\x47')  # Successful FLAC pump.

    def put(self, address, *values):
        self.cpu.mem_write(address,pack('<%dI'%len(values),*values))

    def word(self, address):
        return unpack_from('<I',self.cpu.mem_read(address,4))[0]

    def cru(self, cpu, kind, address, size, value, ctx):
        if kind==uc.UC_MEM_READ:
            self.put(SEL,self.sel)
            return
        assert cpu.reg_read(arm.UC_ARM_REG_PRIMASK)==1 and self.word(SYSTICK)==0
        mask=value>>16
        assert mask in (7,0x7007) and not (value&65535&~mask)
        self.writes.append((mask,value&mask,self.word(RESET)&4))
        if not self.reject:
            self.sel=(self.sel&~mask)|(value&mask)

    def verify(self, sys, bb=None):
        bb=bb or sys
        assert self.sel==((288//bb-1)<<12)|(288//sys-1), (hex(self.sel),sys,bb,self.writes)
        assert self.call('clock_mhz')==sys and self.call('clock_bb_mhz')==bb
        stats=self.command(0x26)
        assert unpack_from('<HH',stats,5)==(sys,288)
        assert stats[9:15]==bytes([0,288//bb,1,1,1,0 if sys==bb==144 else 254])
        assert unpack_from('<III',self.cpu.mem_read(SYSTICK,12))==(7,sys*1000-1,0)
        assert not self.cpu.reg_read(arm.UC_ARM_REG_PRIMASK)

    def open(self, codec, rate=44100, bits=16, bps=128000, hint=0, mismatch=False, channels=2, container=None):
        fmt, code=FORMATS[codec]
        tail=pack('<IBBIBBI',60000,container or fmt,code,rate,bits,channels,bps)
        self.cpu.mem_write(BUFFER,tail)
        self.call('decoder_clock_track',BUFFER,1024)
        block=bytearray(512)
        if codec==APE:
            pack_into('<4sHHII',block,0,b'MAC ',3990,0,52,24)
            pack_into('<H',block,52,hint)
            pack_into('<HHI',block,68,bits,2,rate)
        if codec==OGG:
            block[:6]=b'OggS\x00\x02'
            block[26:28]=bytes([1,30])
            pack_into('<7sIBI4xI',block,28,b'\x01vorbis',0,2,rate,hint)
            block[57]=1
        self.cpu.mem_write(BUFFER,bytes(block))
        self.call('decoder_clock_probe',BUFFER,len(block),1024+int(mismatch))
        self.put(self.sym['current'],1024,0,1)
        self.put(self.sym['software'],codec or 16)
        assert not self.call('decoder_begin',codec)  # Deliberately missing file/overlay.
        self.put(RESET,4 if codec in (WAV,AIFF) else 0)
        self.put(self.audio,4,0,60000,0,rate,bits,0,0,codec,1)
        self.put(self.sym['sw']+4,rate*60)
        self.put(self.sym['sw']+24,0)
        self.cpu.mem_write(self.pcm,bytes(620))

    def close(self, join=False):
        # The fixture has no active DAC. Retire only file/worker ownership.
        self.put(self.audio+16,0)
        self.put(self.audio+36,0)
        if join: self.call('native_continue',0)
        else: self.call('native_close')

    def time(self, ms):
        self.put(self.sym['status']+16,ms)

    def play(self, used=65536, position=500, paused=False):
        # A full descriptor queue keeps the foreground at its DMA boundary.
        # The TIMER0 model advances by 1 ms per read.
        self.put(self.pcm+416,32,0,0,1024)
        self.put(self.pcm+440,used,0,position)
        self.put(self.pcm+584,~(self.mmc.ticks*24000)&0xffffffff)
        self.put(self.pcm+616,1)
        self.put(0x600003a0,32)
        assert self.call('decoder_step',0)==(2 if paused else 1)


def live(p):
    p.open(WAV)
    p.close(join=True)
    p.open(OGG,hint=192000)
    p.verify(144)
    p.put(OGG_BOX,0x3147474f,2,5,5,1,0,9,8)
    p.play()
    p.play()
    p.verify(144)  # Pending file I/O.
    p.put(OGG_BOX+28,9)
    p.play(position=119)
    p.play(45055)
    p.play()
    p.put(BB_LOAD,14400000)
    p.play()
    p.verify(144)  # A new worker publication restarts the quiet window.
    p.play()
    p.verify(72)
    p.put(BB_LOAD,21600000)
    p.time(1000)
    p.play(8193)
    p.verify(72)
    p.play(8192)
    p.verify(144)
    assert p.word(BB_LOAD)==21600000 and p.call('bb_load_percent',1000)==20
    p.time(1799)
    p.play()
    p.verify(144)
    p.time(1800)
    p.play()
    p.verify(144)
    p.play()
    p.verify(72)
    # A busy worker permits SYS only. Paused and invalid seeks never boost.
    p.put(OGG_BOX+8,6)
    assert not p.call('decoder_seek',60000)
    assert p.call('decoder_pause',1)
    p.play(4096,paused=True)
    p.verify(72)
    assert p.call('decoder_pause',0)
    assert p.call('decoder_seek',2000)
    p.verify(144,72)
    assert p.writes[-1]==(7,1,0)
    p.put(p.sym['sw']+24,0)
    p.time(2600)
    p.play()
    p.verify(72)
    assert p.writes[-1]==(7,3,0)
    p.close()
    p.verify(144)

    p.open(APE,hint=4000)
    assert p.call('decoder_seek',5000)
    p.verify(96)
    # STOP acknowledges the newly posted sequence. Until then BB may
    # still be decoding. Returning from RUN requires all 16 output slots.
    p.put(BOX,0x31455041,2,5,6,1,0)
    assert p.call('ape_bb_send',3)
    p.verify(144)
    p.put(p.sym['sw']+24,0)
    p.put(BOX,0x31455041,2,7,7,2,0,0,0,0,15,0)
    p.time(3400)
    p.play()
    p.play()
    p.verify(144)
    p.put(BOX+36,16)
    p.play()
    p.play()
    p.verify(96)
    # A running APE worker with one free slot can still write. Raise SYS
    # only. A pause must neither change BB nor restart the 800 ms hold.
    p.put(BOX+36,15)
    p.play(8192)
    p.verify(144,96)
    assert p.writes[-1]==(7,1,0)
    assert p.call('decoder_pause',1)
    p.time(4200)
    p.play(paused=True)
    p.verify(144,96)
    assert p.call('decoder_pause',0)
    p.play(45055)
    p.verify(144,96)
    p.play(45056)
    p.verify(96)
    assert p.writes[-1]==(7,2,0)
    p.play(8192)
    p.verify(144,96)
    p.close()
    p.verify(144)

    # libmad and FAAD2 keep the BB divisor independent from SYS.
    p.open(WAV)
    p.close(join=True)
    p.open(MP3)
    p.verify(36,96)
    p.play(45056)
    p.verify(36,96)
    p.close(join=True)
    p.open(AAC,container=8)
    p.verify(144,57)
    p.put(OGG_BOX,0x31434141,2,3,3,1,0)
    # A host PCM callback standing in for a ready AAC output span.
    # Publish through software_step while DMA still owns the older file.
    p.put(p.sym['sw']+16,9*512,0,0)
    p.put(p.audio+36,0)
    p.put(p.audio+4,4200)
    p.put(p.audio+88,1,1)
    p.put(p.pcm+12,44100,1)
    p.put(p.pcm+428,1024)
    p.put(p.pcm+584,~(p.mmc.ticks*24000)&0xffffffff)
    p.put(0x600003a0,32)
    for i in range(9):
        assert p.call('decoder_step',0)==0
        assert p.word(p.audio+56)==i+1
        p.verify(144 if i<8 else 36,57)
    p.put(p.pcm+12,0)
    p.put(p.audio+36,1)
    p.verify(36,57)
    p.call('bb_load_percent',1000)
    p.put(BB_LOAD,28800000)
    assert p.call('bb_load_percent',1000)==50
    p.play(8192)
    p.verify(144)
    p.time(6000)
    p.play()
    p.play()
    p.verify(36,57)
    p.close()
    p.open(AAC,channels=1)
    p.verify(36)
    p.close()
    p.open(AAC,container=6)
    p.verify(144)
    p.close()

    # Split opening applies to WMA. A high-rate FLAC join keeps both
    # clocks high until 40 ms of PCM and a full BB ring are available.
    p.open(WAV)
    p.close(join=True)
    p.open(WMA)
    p.verify(144,48)
    p.play(45055)
    p.verify(144,48)
    p.play(45056)
    p.verify(48)
    p.close()
    p.open(WAV,192000,24)
    p.close(join=True)
    p.open(FLAC,192000,24)
    p.verify(144)
    p.put(FLAC_BOX,0x31434c46)
    p.put(FLAC_BOX+64,4096)
    p.put(FLAC_BOX+32,1)
    p.play()
    p.play()
    p.verify(144)
    p.put(FLAC_BOX+32,2)
    p.play(61439)
    p.play(61440)
    p.verify(144)
    p.play(61440)
    p.verify(48)
    p.close()
    p.verify(144)


def mailboxes(p):
    for codec,magic in ((MP3,0x31525453),(DSF,0x31525453),(DFF,0x31525453),
                        (AAC,0x31434141),(WMA,0x31414d57),(ALAC,0x31434c41),
                        (OGG,0x3147474f)):
        stream=codec in (MP3,DSF,DFF)
        addr=STREAM_BOX if stream else (BOX if codec==ALAC else OGG_BOX)
        p.put(p.audio+32,codec)
        values=[magic,2,3,3,1,codec if stream else 0,7,7]
        p.put(RESET,0)
        p.put(addr,*values)
        assert p.call('decoder_clock_idle')
        for field in [0,2,4,5]+([6] if stream or codec==OGG else []):
            p.put(addr+4*field,values[field]^1)
            assert not p.call('decoder_clock_idle')
            p.put(addr+4*field,values[field])
        p.put(RESET,4)
        assert not p.call('decoder_clock_idle')
    p.put(p.audio+32,FLAC)
    p.put(RESET,0)
    p.put(FLAC_BOX,0x31434c46)
    p.put(FLAC_BOX+32,2,0)
    p.put(FLAC_BOX+64,4096)
    assert p.call('decoder_clock_idle')
    for offset in (12,16,44):
        p.put(FLAC_BOX+offset,1)
        assert not p.call('decoder_clock_idle')
        p.put(FLAC_BOX+offset,0)


def faults(p):
    before=len(p.writes)
    p.reject=True
    p.open(FLAC)
    p.verify(144)
    p.close()
    assert not p.call('clock_fault') and len(p.writes)==before+2
    p.reject=False
    p.open(WAV)
    p.verify(48)
    p.call('clock_retry')
    p.verify(48)  # Never take ownership from an active worker.
    before=len(p.writes)
    p.reject=True
    p.close()
    assert p.call('clock_fault') and len(p.writes)==before+3
    p.verify(48)
    p.reject=False
    p.put(RESET,0)
    p.call('clock_retry')
    assert p.call('clock_fault') and len(p.writes)==before+3
    p.put(RESET,4)
    p.call('clock_retry')
    assert not p.call('clock_fault')
    p.verify(144)


def check(symbols,segment):
    p=Clocks(symbols,segment)
    # First exercise the real catalog and stream probe on a virtual FAT card.
    assert p.call('library_target',2,BUFFER)
    folder,slot=unpack_from('<IH',p.cpu.mem_read(BUFFER,6))
    assert p.call('native_prepare',folder,slot)==FLAC
    assert not p.call('decoder_begin',FLAC)
    p.verify(48)
    p.close()
    p.verify(144)
    p.bind('music_file_read',lambda *_:0)
    profiles=[
        ((36,96),MP3),(144,MP3,48000,16,320000),(48,WMA),((36,57),AAC),(48,WAV),(48,OGG,44100,16,0,144000),
        (48,APE,44100,16,0,1000),(48,FLAC),(48,ALAC),(48,DFF,2822400,1),
        (48,DSF,5644800,1),(48,AIFF),(72,WAV,192000,24),(96,ALAC,192000,24),
        ((48,96),AAC,96000),(96,OGG,96000,16,0,0),(72,OGG,44100,16,0,144001),
        (96,OGG,44100,16,0,256001),(72,APE,44100,16,0,3000),
        (96,APE,48000,24,0,4000),(144,APE,96000,24,0,3000),(144,OGG),
        ((36,57),AAC,48000,16,257001),(144,MP3,44100,16,0,0,True),(144,AAC,88200),
        (144,FLAC,32000),(144,FLAC,44100,16,0,0,True)]
    for mhz,*args in profiles:
        before=len(p.writes)
        p.open(*args)
        p.verify(*(mhz if isinstance(mhz,tuple) else (mhz,)))
        p.close()
        p.verify(144)
        assert len(p.writes)-before==(0 if mhz==144 else 2)
    assert all(mask==0x7007 and held for mask,_,held in p.writes)
    live(p)
    mailboxes(p)
    faults(p)
    return dict(profiles=len(profiles),catalog=True,live_changes=sum(not held for _,_,held in p.writes),
                seek=True,low_water=True,restore=True,ape_busy_pause=True)
