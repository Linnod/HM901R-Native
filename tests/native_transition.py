"""Linked local WAV producer and IRQ6, with a scripted I2C1 bridge."""
from itertools import permutations
from struct import pack, unpack_from

from tests.player_controls import Player
from tests.player_library import RETURN, STACK, arm, uc
from tests.native_pcm import wave, preroll_frames

DMA, I2S = 0x60000000, 0x40030000
BASE = {4:0x36, 5:12, 6:0x48, 9:0x28, 0x49:0x28, 0x4a:0x41,
        0x4b:0xb0, 0x4e:0x72, 0x91:16}
CODES = {44100:2, 48000:3, 96000:6, 176400:8, 192000:9}


def faded(data,rate,ms=4,front=False):
    n=(rate*ms+999)//1000
    buf=bytearray(data)
    for i in range(n):
        pos=8*i if front else len(buf)-8*(i+1)
        g=(i<<15)//(n-1)
        gain=((g*g>>15)*(98304-2*g))>>15
        buf[pos:pos+8]=pack('<ii',*(v*gain>>15 for v in unpack_from('<ii',data,pos)))
    return bytes(buf)


class Audio(Player):
    def __init__(self, symbols, segment, mode):
        super().__init__(symbols, segment, model_clock=False)
        self.reg, self.writes, self.fail = BASE.copy(), [], None
        for address in (0x50020000, DMA, I2S, 0x40090000):
            self.cpu.mem_map(address,4096)
        self.cpu.mem_map(0x01000000,0x60000)
        self.cpu.hook_add(uc.UC_HOOK_MEM_READ,lambda *a:self.put(I2S+32,0),
                          begin=I2S+32,end=I2S+32)
        self.bind('music_file_read',self.read_file)
        self.bind('music_file_seek',self.seek_file)
        self.bind('i2c1_transfer',self.transfer)
        assert self.request('SET_DAC_MODE',mode)==dict(mode=mode)

    def put(self, at, *values):
        self.cpu.mem_write(at,pack('<%dI'%len(values),*values))

    def word(self, at):
        return unpack_from('<I',self.cpu.mem_read(at,4))[0]

    def read_file(self, file, dst, size, done):
        pos=self.word(file+4)
        buf=self.data_file[pos:pos+size]
        self.cpu.mem_write(dst,buf)
        self.put(file+4,pos+len(buf))
        self.put(done,len(buf))
        return 1

    def seek_file(self, file, pos, *_):
        self.put(file+4,pos)
        return 1

    def transfer(self, address, reg, value, dst):
        assert address==0x20 and not self.cpu.reg_read(arm.UC_ARM_REG_PRIMASK)
        if self.fail==(reg,None if dst else value):
            return 64
        if dst:
            self.put(dst,self.reg[reg])
        else:
            assert reg in (4,5,0x49,0x4e)
            self.writes.append((reg,value))
            self.reg[reg]=value
        return 0

    def begin(self, rate, bits=24):
        # Unique frame numbers catch missing or repeated whole descriptors.
        stride=bits//4
        data,_=wave(bits,16387)
        self.source=b''.join(pack('<ii',i<<15,-(i<<15)) for i in range(1,16388))
        raw=self.source if bits==32 else b''.join(self.source[i+1:i+4] for i in range(0,len(self.source),4))
        data=data[:-len(raw)]+raw
        self.data_file=data.replace(pack('<II',44100,44100*stride),pack('<II',rate,rate*stride),1)
        self.put(self.sym['current'],len(data),0,1)
        self.put(self.sym['software'],3)
        return self.call('decoder_begin',3)

    def complete(self):
        assert self.word(DMA+0x3a0)&32
        block=bytes(self.cpu.mem_read(self.word(DMA+0x1b8),4*self.word(DMA+0x1d4)))
        self.put(DMA+0x3a0,0)
        self.put(DMA+0x2e8,32)
        self.call('dma_irq')
        self.put(DMA+0x2e8,0)
        return block

    def step(self, count=1):
        for _ in range(count):
            assert self.call('decoder_step',0) in (0,1)

    def start(self, rate):
        assert self.begin(rate)
        self.step(16)
        n=preroll_frames(rate)
        assert b''.join(self.complete() for _ in range((n+511)//512))==bytes(n*8)
        assert self.started()
        assert self.complete()==self.source[:4096]
        self.step(4)

    def started(self):
        return self.word(self.sym['pcm']+616)

    def queue(self):
        self.put(self.sym['library']+4,1,3)  # Live version and track count.
        self.store[0x28030]=pack('<4I',0x31474e52,0,1,2).ljust(512,b'\0')
        self.put(self.sym['songs'],0,1,2,1,0,0,0,1)
        self.put(self.sym['mode'],1)

    def issue(self, op, *args):
        # The generic Board request buffer overlaps the live PCM ring.
        from tools.player import api
        raw=api.request(op,*args)
        buf=0x030a0000
        self.cpu.mem_write(buf,raw)
        self.call('api_command',buf,len(raw),0,len(raw))
        return buf,raw

    def send(self, op, *args, status=0):
        buf,raw=self.issue(op,*args)
        assert self.call('api_read',buf,0,2)
        assert self.cpu.mem_read(buf,2)==raw[:1]+bytes([status])

    def manual(self, op):
        self.queue()
        if op=='PLAY':
            self.send(op,[(3,1)],0,False,0)
            assert self.word(self.sym['songs'])==1 and self.word(self.sym['songs']+28)==3
        else:
            self.send(op,*([1] if op=='PLAY_INDEX' else []))
        assert self.word(self.sym['pcm']+12)

    def change(self, rate, op='PLAY_INDEX'):
        self.manual(op)
        assert self.begin(rate)
        for _ in range(32):
            if self.word(self.sym['pcm']+24): break
            self.complete()
        assert self.word(self.sym['pcm']+24)
        self.step()
        assert self.complete()==bytes(256*8)
        self.step()

    def close(self):
        self.call('native_close')
        assert all(self.reg[k]==v for k,v in BASE.items())


def check_edges(symbols,segment,rate):
    p=Audio(symbols,segment,0)
    p.start(rate)
    p.queue()
    p.send('PAUSE')
    assert p.complete()==p.source[4096:8192]
    split=8192+8*((rate+999)//1000)
    assert p.complete()==faded(p.source[8192:split],rate,1)
    assert not p.word(DMA+0x3a0)&32
    p.send('RESUME')
    p.step()
    assert p.complete()==faded(p.source[split:12288],rate,1,True)
    p.issue('SEEK',1,21)
    assert p.complete()==p.source[12288:16384]
    p.step()
    assert p.complete()==faded(p.source[16384:split+8192],rate,1)
    p.step(16)
    assert p.complete()==bytes(64*8)
    pos=8*(rate*21//1000)
    assert p.complete()==faded(p.source[pos:pos+4096],rate,1,True)
    assert p.complete()==p.source[pos+4096:pos+8192]
    p.close()


class InterruptAudio(Audio):
    """Retire one transfer while navigation inspects the published suffix."""
    def call(self,name,*args):
        if name!='api_command' or not getattr(self,'interrupt',False):
            return super().call(name,*args)
        cpu=self.cpu
        pcm=self.sym['pcm']
        def stop(*_):
            assert not cpu.reg_read(arm.UC_ARM_REG_PRIMASK)
            cpu.emu_stop()
        hook=cpu.hook_add(uc.UC_HOOK_MEM_READ,stop,begin=pcm+32,end=pcm+159)
        for i,value in enumerate(args):
            cpu.reg_write(arm.UC_ARM_REG_R0+i,value)
        cpu.reg_write(arm.UC_ARM_REG_SP,STACK)
        cpu.reg_write(arm.UC_ARM_REG_LR,RETURN+1)
        cpu.emu_start(self.sym[name],RETURN,count=2000000)
        cpu.hook_del(hook)
        pc=cpu.reg_read(arm.UC_ARM_REG_PC)
        assert pc!=RETURN
        saved=cpu.context_save()
        self.retired=bytes(cpu.mem_read(self.word(DMA+0x1b8),4*self.word(DMA+0x1d4)))
        self.put(DMA+0x3a0,0)
        self.put(DMA+0x2e8,32)
        cpu.reg_write(arm.UC_ARM_REG_SP,(cpu.reg_read(arm.UC_ARM_REG_SP)-32)&~7)
        cpu.reg_write(arm.UC_ARM_REG_LR,RETURN+1)
        cpu.emu_start(self.sym['dma_irq'],RETURN,count=200000)
        assert cpu.reg_read(arm.UC_ARM_REG_PC)==RETURN
        self.put(DMA+0x2e8,0)
        cpu.context_restore(saved)
        cpu.emu_start(pc|1,RETURN,count=2000000)
        assert cpu.reg_read(arm.UC_ARM_REG_PC)==RETURN
        return cpu.reg_read(arm.UC_ARM_REG_R0)


def check_join(symbols,segment,rate,manual):
    p=InterruptAudio(symbols,segment,0)
    p.start(rate)
    old=p.source
    output=bytearray(old[:4096])
    if manual:
        p.interrupt=True
        p.manual(manual)
        output+=p.retired
    else:
        for _ in range(40):
            if p.call('decoder_step',1)==3: break
            output+=p.complete()
        else: raise AssertionError('No automatic boundary')
        p.call('native_continue',0)
    assert p.begin(rate,32)
    # Service a running DMA while the producer fills the remaining slots.
    for _ in range(90):
        if not p.word(DMA+0x3a0)&32: break
        p.step(2)
        output+=p.complete()
    else: raise AssertionError('DMA did not drain')
    prefix=len(output)-len(p.source)
    assert 0<prefix<=len(old)
    expected=faded(old[:prefix],rate) if manual else old
    assert output==expected+p.source, (rate,manual,len(output))
    assert p.word(symbols['pcm']+28)==0
    assert p.call('decoder_step',0)==3
    p.close()


def check(symbols,segment):
    for rate in CODES:
        check_edges(symbols,segment,rate)
        check_join(symbols,segment,rate,None)
    for rate in (176400,192000):
        for op in ('PLAY','PLAY_INDEX','NEXT'):
            check_join(symbols,segment,rate,op)
    for rate in (32000,44100,48000,88200,96000,176400,192000):
        p=Audio(symbols,segment,1)
        p.start(rate)
        code=CODES.get(rate,12)
        assert (p.reg[4],p.reg[5])==(0x46 if code in (6,8,9) else 0x36,code)
        assert not p.writes if code==12 else p.reg[0x49]==32
        p.close()
    for mode,rate,op in ([(2,r,'NEXT') for r in (44100,48000,96000,192000)]+
                         [(m,r,'PLAY') for m in (0,1,2) for r in CODES]):
        p=Audio(symbols,segment,mode)
        p.start(rate)
        old=p.source
        p.manual(op)
        assert p.begin(rate)
        p.step(18)
        blocks=[old[:4096]]
        for _ in range(32):
            if p.started(): break
            blocks.append(p.complete())
        assert p.started()
        tail=b''.join(blocks)
        assert tail==faded(old[:len(tail)],rate)
        assert p.complete()==p.source[:4096]
        assert p.word(symbols['pcm']+28)==0
        p.close()
    for paused in (False,True):
        p=Audio(symbols,segment,2)
        p.start(44100)
        if paused: assert p.call('decoder_pause',1)
        p.put(symbols['mode'],2 if paused else 1)
        assert p.request('SET_DAC_MODE',1)==dict(mode=1)
        assert p.word(symbols['parked'])==paused
        assert p.word(symbols['open_pending'])==int(not paused)
        assert p.reg==BASE and not p.word(I2S+0x1c)
        assert p.request('GET_DAC_MODE')==dict(mode=1)
        p.start(96000)
        assert (p.reg[4],p.reg[5])==(0x46,6)
        p.close()
    for mode in (0,2):
        for previous,rate in permutations((44100,48000,96000),2):
            p=Audio(symbols,segment,mode)
            p.start(previous)
            assert p.reg[4]==(0x66 if mode else 0x36)
            assert (0x4e,0x40) not in p.writes
            p.reg.update({0x8e:0xf0,0x8c:8,0x89:128+CODES[rate],
                          0x8a:0x92 if mode and rate==44100 else 0xa3,0x8b:0 if mode else 0x9c})
            p.change(rate,'PLAY' if previous==44100 else 'PLAY_INDEX')
            assert p.reg[0x4e]==0x40 and p.reg[0x49]==32
            p.step(10)
            p.reg[0x8e]=0x96
            p.step()
            assert p.reg[0x4e]==0x40
            p.reg[0x8c]=0
            p.step(2)
            assert p.reg[0x4e]==0x72
            silent=0
            while not p.started():
                block=p.complete()
                assert not any(block)
                silent+=len(block)//8
                assert silent<preroll_frames(rate)
            assert silent>=rate*(9 if not mode else {44100:81,48000:74,96000:38}[rate])//1000
            assert p.complete()==p.source[:4096]
            p.close()
    p=Audio(symbols,segment,2)
    p.start(44100)
    p.reg.update({0x8e:0xf0,0x8c:8})
    p.change(48000)
    assert p.call('decoder_pause',1) and p.reg[0x4e]==0x72
    p.close()
    for fault in ('timeout','read','restore','stuck','stop'):
        p=Audio(symbols,segment,0)
        p.start(44100)
        p.reg.update({0x8e:0x96,0x8c:0,0x89:0xa3,0x8a:0xa3,0x8b:0x9c})
        p.change(48000)
        assert p.reg[0x4e]==0x40
        if fault=='read':
            p.fail=(0x8c,None)
            p.step(2)
            p.fail=None
        if fault=='stuck':
            p.reg[0x8c]=8
            p.mmc.ticks+=601
        if fault=='restore': p.fail=(0x4e,0x72)
        if fault in ('timeout','restore'): p.mmc.ticks+=310
        if fault in ('restore','stuck'):
            assert p.call('decoder_step',0)==0xffffffff
            assert not p.started()
            p.fail=None
        elif fault!='stop':
            p.step(12)
            assert p.reg[0x4e]==0x72
            assert b''.join(p.complete() for _ in range(57))==bytes(28800*8)
            assert p.complete()==p.source[:4096]
        p.close()
    p=Audio(symbols,segment,2)
    p.fail=(4,0x66)
    assert not p.begin(44100)
    p.close()
    for reg in (4,5):
        p=Audio(symbols,segment,1)
        p.start(44100)
        p.manual('PLAY')
        assert p.begin(48000)
        while not p.word(symbols['pcm']+24): p.complete()
        p.step()
        assert p.complete()==bytes(256*8)
        p.fail=(reg,None)
        assert p.call('decoder_step',0)==0xffffffff and not p.started()
        p.fail=None
        p.close()
    check_priming(symbols,segment)
    check_commands(symbols,segment)
    check_fallback(symbols,segment)
    return dict(equal_rate_src=5,os_fallback=2,same_rate=19,fast_pairs=12,mode_changes=2,
                src_changes=22,cold_acquisitions=15,early_dma=True,queue_replacement=True,guard_interruptions=True,
                manual_cuts=5,exact_gapless=5,high_rate_navigation=6)


def full_prime(p,rate,offset=0):
    n=preroll_frames(rate)
    assert b''.join(p.complete() for _ in range((n+511)//512))==bytes(n*8)
    assert p.started() and p.complete()==p.source[offset:offset+4096]


def check_priming(symbols,segment):
    # With one source block, IRQ6 can already supply silence. Even a
    # foreground stall longer than the entire prime cannot release audio.
    p=Audio(symbols,segment,0)
    assert p.begin(48000)
    p.step(2)
    for _ in range(60):
        assert not any(p.complete()) and not p.started()
    assert p.word(symbols['pcm']+448)==0  # playing
    p.step(7)
    assert not any(p.complete()) and not p.started()
    p.step()
    assert not any(p.complete()) and p.started()
    assert p.complete()==p.source[:4096]
    p.close()

    for previous,rate in ((44100,88200),(88200,96000)):
        p=Audio(symbols,segment,1)
        p.start(previous)
        p.change(rate,'PLAY')
        code=CODES.get(rate,12)
        assert (p.reg[4],p.reg[5])==(0x46 if code in (6,8,9) else 0x36,code)
        assert (0x4e,0x40) not in p.writes and p.reg[9]==0x28
        assert not p.word(DMA+0x3a0)&32
        assert p.call('decoder_step',0)==0 and p.word(DMA+0x3a0)&32
        p.step(12)
        full_prime(p,rate)
        p.close()

    for mode in range(3):
        for rate in CODES:
            qualified_start(symbols,segment,mode,0,rate)
    for previous,rate in permutations(CODES,2):
        qualified_start(symbols,segment,1,previous,rate)
    for fault in ('missed','wrong_src','wrong_pll','pause','seek','read','restore','rapid','parked'):
        qualified_start(symbols,segment,1,0,48000,fault)


def qualified_start(symbols,segment,mode,previous,rate,fault=None):
    p=Audio(symbols,segment,mode)
    code=CODES[rate]
    src={44100:0xcc,48000:0xcc,96000:0xbc,176400:0xac,192000:0xac}[rate]
    p.reg.update({0x8e:0xf0,0x8c:0 if fault=='missed' else 8,0x89:128+code,
                  0x8a:0x92 if mode and rate in (44100,176400) else 0xa3,
                  0x8b:(0x9c,src,0)[mode]})
    if previous:
        p.start(previous)
        p.change(rate,'PLAY')
    else:
        p.put(symbols['library']+4,1,3)
        if fault=='parked':
            # Release LTO splits the leading ParkPhase field from the struct.
            phase=symbols['pause_power' if 'pause_power' in symbols else 'pause_power.0']
            p.put(phase,4)
        p.send('PLAY',[(1,3)],0,False,0)
        if fault in ('rapid','parked'):
            if fault=='rapid': p.send('NEXT')
            else: p.put(phase,0)
            p.start(rate)
            p.close()
            return
        assert p.begin(rate)
        p.put(symbols['open_pending'],0)
    assert p.reg[0x4e]==64 and p.reg[0x49]==32 and p.reg[9]==40
    if fault=='pause':
        assert p.call('decoder_pause',1) and p.reg[0x4e]==114
        assert p.call('decoder_step',0)==2 and not p.word(DMA+0x3a0)&32
        assert p.call('decoder_pause',0)
    p.step(12)
    if fault in ('pause','seek'):
        if fault=='seek':
            assert p.call('decoder_seek',10) and p.reg[0x4e]==114
            p.step(14)
        full_prime(p,rate,480*8 if fault=='seek' else 0)
    else:
        assert p.reg[0x4e]==64
        p.reg.update({0x8e:0x96,0x8c:0})
        if fault=='restore': p.fail=(0x4e,114)
        if fault=='read': p.fail=(0x8a,None)
        if fault=='wrong_src': p.reg[0x8b]=0x9c
        if fault=='wrong_pll': p.reg[0x8a]=0x92
        if fault in ('restore','wrong_src','wrong_pll'):
            p.mmc.ticks+=601
            assert p.call('decoder_step',0)==0xffffffff and not p.started()
            p.fail=None
        elif fault:
            p.step(3)
            p.fail=None
            p.mmc.ticks+=310
            p.step(3)
            full_prime(p,rate)
        else:
            p.step(3)
            assert p.reg[0x4e]==114
            n=0
            while not p.started():
                block=p.complete()
                assert not any(block)
                n+=len(block)//8
                assert n<preroll_frames(rate)
            assert n>=(rate*(115 if mode else 40)+999)//1000
            assert p.complete()==p.source[:4096]
    p.close()


def check_commands(symbols,segment):
    p=Audio(symbols,segment,1)
    p.start(48000)
    p.queue()
    p.send('PLAY',[(3,3)],1,False,0,status=2)
    p.failure='settings'
    p.send('PLAY',[(3,3)],0,False,0,status=3)
    p.failure=None
    assert p.word(symbols['songs'])==0 and p.word(symbols['songs']+28)==1
    assert p.complete()==p.source[4096:8192] and p.started()
    p.send('PLAY',[(3,1)],0,False,0)
    assert p.word(symbols['pcm']+12)==48000
    # Another navigation before the replacement opens must retire the
    # retained tail and select from the newly committed queue.
    p.send('NEXT')
    assert p.word(symbols['songs']+28)==2 and not p.word(I2S+0x1c)
    assert not p.word(symbols['pcm']+12) and p.reg==BASE
    p.start(44100)
    p.close()

    p=Audio(symbols,segment,0)
    p.start(48000)
    p.queue()
    p.send('PAUSE')
    p.send('PLAY',[(3,1)],0,False,0)
    assert not p.word(I2S+0x1c) and not p.word(symbols['pcm']+12)
    p.start(48000)
    p.close()


def check_fallback(symbols,segment):
    for fault in (0x89,0x8a,0x8b,'pause','seek','relock'):
        p=Audio(symbols,segment,0)
        p.start(44100)
        p.reg.update({0x8e:0x96,0x8c:8,0x89:0xa3,0x8a:0xa3,0x8b:0x9c})
        p.change(48000,'PLAY')
        p.step(2 if fault=='relock' else 10)
        p.reg[0x8c]=0
        if isinstance(fault,int): p.fail=(fault,None)
        p.step(2)
        assert p.reg[0x4e]==0x72
        p.fail=None
        if fault=='relock':
            p.reg[0x8e]=0xf0
            p.step(8)
            p.reg[0x8e]=0x96
        if fault=='pause':
            assert p.call('decoder_pause',1)
            assert not any(p.complete()) and not p.word(DMA+0x3a0)&32
            assert p.call('decoder_pause',0)
            p.step(4)
            assert b''.join(p.complete() for _ in range(56))==bytes((28800-512)*8)
            assert p.complete()==p.source[:4096]
        else:
            if fault=='seek':
                # Interrupt the very last shortened descriptor.
                while p.word(symbols['pcm']+8): assert not any(p.complete())
                assert not p.started() and p.call('decoder_seek',10)
            p.step(12)
            full_prime(p,48000,480*8 if fault=='seek' else 0)
        p.close()
