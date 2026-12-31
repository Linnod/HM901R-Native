"""Linked ARM standby transitions with real foreground, clock, GPIO and I2C code."""
from struct import pack, unpack_from
from unittest.mock import patch
import unicorn as uc
from unicorn import arm_const as arm

from tests.native_radio import power_fixture
from tests.native_usb import Controller
from tests.player_controls import Player
from tests.player_library import BUFFER, Port, SD, MMC

CRU, PMU, GRF = 0x40180000, 0x50020000, 0x50010000
G0, G2, NVIC = 0x40160000, 0x50030000, 0xe000e000
TICK, LOAD, VAL = NVIC+16, NVIC+20, NVIC+24
SEL, APLL, MODE = CRU+20, CRU+4, CRU+16
RAILS = {0x146:0xf7, 0x346:0, 0x142:0xaf, 0x342:0, 0x14a:0xf7, 0x34a:0}


class StandbyPort(Port):
    """The host automatically drives the card clock for a real command."""
    reject_update=False

    def write(self,cpu,off,size,value,ctx):
        if off==44 and value==0x80202000 and self.reject_update:
            self.reg[17]|=4096
            self.reject_update=False
            return
        if off!=44 or value&(1<<21) or self.reg[4]!=65537:
            return super().write(cpu,off,size,value,ctx)
        self.reg[4]=1
        try:
            return super().write(cpu,off,size,value,ctx)
        finally:
            self.reg[4]=65537


class Standby:
    def __init__(self, symbols, segment):
        with patch('tests.player_library.Port',StandbyPort):
            self.p=p=Player(symbols,segment,model_clock=False)
        self.names=symbols
        self.cpu=u=p.cpu
        self.ms=178500  # TIMER0 wraps during descent
        p.mmc.ticks=self.ms
        self.change=0
        self.starts=[]
        self.edges=[]
        self.nack=0
        self.reject=None
        self.no_lock=False
        self.power_stuck=False
        self.power=0
        self.sources=[]
        self.first=True
        for address in (PMU,G2,0x400c0000):
            u.mem_map(address,4096)
        u.mem_map(0x01000000,0x80000)
        self.r={SEL:0x1001, MODE:1, APLL:0x9486, CRU+0xcc:4, CRU+0x80:0x100,
                GRF+0x98:4, CRU+0xc0:0, CRU+0xc4:0, CRU+0xc8:0, CRU+0x90:0,
                CRU+0x8c:0, CRU+0xa4:0x20, CRU+0x98:0, GRF+0xb4:0, GRF+0xb8:0}
        for address in self.r:
            u.hook_add(uc.UC_HOOK_MEM_READ|uc.UC_HOOK_MEM_WRITE,self.cru,begin=address,end=address)
        u.hook_add(uc.UC_HOOK_MEM_READ,self.cycles,begin=VAL,end=VAL)
        u.hook_add(uc.UC_HOOK_MEM_WRITE,self.domain,begin=PMU+12,end=PMU+12)
        u.hook_add(uc.UC_HOOK_MEM_READ|uc.UC_HOOK_MEM_WRITE,self.bus,begin=0x01000000,end=0x0107ffff)
        self.port=Controller(u)
        self.port.reg[0x804]=0
        self.g,self.writes=power_fixture(u)
        self.expected=RAILS.copy()
        self.g.data.update(RAILS)
        write=self.g.write
        def observe(addr,value,size):
            if addr==0x40050010:
                self.fast()
                word=self.g.reg[256]
                if word==self.nack:
                    self.g.reg[28]=0x40
                    return
                if word&65535 in (0x146,0x142):
                    self.edges.append((self.ms,word))
                    if word&65535==0x146 and word>>16&6!=6:
                        assert self.g.data[0x142]&0x90==0x10
                    if word&65535==0x142 and word>>16&128:
                        assert self.g.data[0x146]&6==6
            write(addr,value,size)
        self.g.write=observe
        for k,v in [('mode',2),('volume_level',47),
                    ('battery',93),
                    ('powered',1),('running_mhz',144),
                    ('active_pll',288),('pll_result',6)]:
            self.put(symbols[k],v)
        u.mem_write(symbols['media_ready'],b'\1')
        self.stream(paused=1)
        u.mem_write(symbols['songs'],pack('<14I',0,1,2,13,0,0,0,4210,0,0,4210,2,0,0))
        for a,v in [(CRU,0x1090),(CRU+0x30,0x8080),(CRU+0x3c,0x80),(TICK,7),(LOAD,143999)]:
            self.put(a,v)
        for h in (p.card,p.mmc):
            h.reg[1]=h.reg[4]=1
            h.reg[18]=4
            h.selected=True
        for k in ('keys_poll','low_battery','charge_poll','gauge_poll','library_poll',
                  'queue_step','bluetooth_stop','native_log',
                  'native_failure','delay_us','decoder_step','stop_output'):
            p.bind(k,lambda *_:0)
        p.bind('transport_poll',lambda *_:self.change)
        p.bind('library_target',lambda *_:1)
        p.bind('native_prepare',self.open)
        p.bind('decoder_begin',self.start)
        p.bind('bluetooth_start',self.start)
        p.bind('decoder_seek',lambda ms,*_:int(ms==3041))

    def stream(self,paused):
        # Seed the decoder at a paused PCM boundary. The linked ARM code
        # handles warm resume and pause, including any inlined calls.
        self.cpu.mem_write(self.names['audio'],pack('<7I',4,0,120000,3041,44100,16,paused))
        self.put(self.names['pcm']+112*4,3041)  # pcm.playing

    def put(self,a,v):
        self.cpu.mem_write(a,pack('<I',v))

    def read(self,a):
        return unpack_from('<I',self.cpu.mem_read(a,4))[0]

    def cru(self,u,kind,a,size,v,ctx):
        if kind==uc.UC_MEM_READ:
            if a==APLL and not self.no_lock and not self.r[a]&0x4000:
                self.r[a]|=1024
            self.put(a,self.r[a])
            return
        mask=v>>16
        if self.reject==(a,v): return
        self.r[a]=(self.r[a]&~mask)|(v&mask)
        if a==SEL:
            assert self.read(TICK)==0 and self.r[MODE]==1 and self.r[APLL]==0x9486
            assert self.r[a] in (0x1001,0x1009,0x100b)
            self.sources.append(self.r[a])
        if a in (MODE,APLL):
            assert self.power==2 and self.r[SEL]==0x100b
            if a==APLL:
                assert not self.r[MODE]
                self.r[a]&=~1024
        if a==CRU+0xcc:
            assert self.r[a]&4

    def cycles(self,u,kind,a,size,v,ctx):
        mhz={0x1001:144,0x1009:12,0x100b:6}[self.r[SEL]]
        self.put(a,0xffffff if self.first else 0xffffff-mhz*2000)
        self.first=not self.first

    def domain(self,u,kind,a,size,v,ctx):
        assert v in (0,2) and self.r[MODE]==1 and self.r[APLL]==0x9486
        if v:
            for offset,mask in ((0x80,4),(0x8c,1023),(0x90,0x1f0f),(0xa4,4),
                                (0xc4,0x4000),(0xc8,15),(0xcc,0xc4)):
                assert self.r[CRU+offset]&mask==mask
        if not self.power_stuck:
            self.power=v
            self.put(PMU+16,v)

    def bus(self,*args):
        assert not self.power and not self.r[CRU+0x80]&4

    def fast(self):
        assert self.r[SEL]==0x1001 and not self.power and self.r[APLL]==0x9486
        assert self.read(LOAD)==143999 and self.r[CRU+0xcc]==4
        assert not self.r[CRU+0x80]&4 and not self.r[CRU+0x90]&0x1f0f
        assert self.p.mmc.reg[4]==self.p.card.reg[4]==1

    def open(self,*_):
        self.fast()
        assert all(self.g.data[k]==v for k,v in self.expected.items())
        return 1

    def start(self,code,*_):
        self.open()
        self.starts.append(code)
        if code==1: self.stream(paused=0)
        return 1

    def poll(self,ms=0,change=0):
        self.ms=(self.ms+ms)&0xffffffff
        self.p.mmc.ticks+=ms
        self.change=change
        self.put(self.names['status']+16,self.ms)
        self.p.call('app_poll')

    def down(self,position=3041):
        for ms in (0,1000,1000,1000):
            self.poll(ms)
        assert self.g.data[0x146]==self.expected[0x146]&0x79
        assert self.g.data[0x142]==(self.expected[0x142]|16)&127
        assert self.g.data[0x188]==self.g.data[0x288]==151
        assert self.r[SEL]==0x100b and self.power==2 and self.r[APLL]==0xd086
        assert self.read(LOAD)==5999 and self.read(self.names['running_mhz'])==6
        assert self.p.card.reg[4]==self.p.mmc.reg[4]==65537
        assert self.p.request('GET_STATE')['position_ms']==position

    def up(self):
        for ms in (1000,200,200,700):
            self.poll(ms)
        self.open()


def waits(f,elf):
    # Inject a pending source at the priming or sleeping WFE. Unicorn has
    # no external event latch. Keep all GPIO setup and cleanup on ARM.
    u=f.cpu
    sym=elf.get_section_by_name('.symtab').get_symbol_by_name('idle')[0]
    start=sym['st_value']&~1
    code=u.mem_read(start,sym['st_size'])
    sites=[start+i for i in range(0,len(code),2) if code[i:i+2]==b'\x20\xbf']
    assert len(sites)==2
    for a,v in [(G0+4,0),(G2+4,0xcde),(G0+0x30,1<<18),(G0+0x34,8),
                (G0+0x38,1<<18),(G2+0x34,0x8030),(G2+0x3c,0x8040),
                (NVIC+0x100,1<<24),(NVIC+0x104,64),(0x400c0004,1)]:
        f.put(a,v)
    u.mem_write(f.names['active'],b'\1')
    def pins():
        return [f.read(b+i) for b in (G0,G2) for i in (4,0x30,0x34,0x38,0x3c)]
    saved=pins()
    def inject(cpu,pc,size,ctx):
        assert cpu.reg_read(arm.UC_ARM_REG_PRIMASK)==1
        assert f.read(LOAD)==6000*ms-1 and f.read(NVIC+0xd10)==16
        assert f.read(G0+0x30)==0x1640000 and f.read(G2+0x30)==0x4020
        assert f.read(NVIC+0x104)==64
        seen.append(pc)
        if pc==sites[edge]:
            f.put(a,v)
        cpu.reg_write(arm.UC_ARM_REG_PC,(pc+2)|1)
    for pc in sites:
        u.hook_add(uc.UC_HOOK_CODE,inject,begin=pc,end=pc)
    for a,v in [(NVIC+0x200,1<<24),(NVIC+0x204,64),(NVIC+0x204,16),
                (G2+0x50,0x4020),(G2+0x50,0),(G0+0x50,0x1400000)]:
        for edge in (0,1):
            seen=[]
            for b in (NVIC+0x200,NVIC+0x204,NVIC+0xd04): f.put(b,0)
            f.put(G0+0x50,0x1600000)
            f.put(G2+0x50,0x4000)
            f.put(0x40120000,edge)
            f.put(0x40120008,700000)
            ms=12 if edge else 50
            u.reg_write(arm.UC_ARM_REG_PRIMASK,1)
            f.p.call('idle')
            assert seen==sites[:edge+1] and pins()==saved
            assert f.read(LOAD)==5999 and f.read(TICK)==7 and f.read(NVIC+0xd10)==0
            assert f.read(f.names['pending'])&1
            u.reg_write(arm.UC_ARM_REG_PRIMASK,0)


def check(symbols,segment,elf):
    def board():
        return Standby(symbols,segment)

    # Full ten-second grace period, independent of status requests.
    # Start near the 32-bit uptime wrap and cover STOP without a file.
    def delay(f,seconds):
        f.p.request('SET_PLAYBACK_SETTINGS',3,10,10,True,seconds)
    f=board()
    f.p.call('playback_clear')
    f.p.call('volume_restore')
    assert f.p.request('GET_PLAYBACK_SETTINGS')['idle_delay_seconds']==10
    assert f.p.request('GET_STATE')['track_id']==0
    f.poll()
    f.poll(9999)
    assert not f.edges
    f.poll(1)
    f.down(0)
    f.p.request('RESUME')
    f.poll()
    assert not f.starts
    waits(f,elf)
    for stopped in (False,True):
        f=board()
        f.ms=0xfffff000
        if stopped: f.p.request('STOP')
        delay(f,10)
        f.poll()
        f.poll(9999)
        assert f.p.request('GET_STATE')['playback']==(0 if stopped else 2)
        assert not f.edges
        f.poll(1)
        assert f.edges
        f.down(0 if stopped else 3041)
        assert f.power==2
        f.p.request('RESUME')
        assert f.p.request('GET_STATE')['playback']==2
        f.up()
        assert f.starts==[1]
    f=board()
    delay(f,10)
    f.poll()
    f.poll(9000)
    f.p.request('RESUME')
    f.poll(1001)
    assert not f.edges and not f.starts  # immediate resume without file reopen
    f.p.request('PAUSE')
    delay(f,65535)
    f.poll()
    f.poll(3600001)
    assert not f.edges
    f.p.request('STOP')
    f.poll()
    f.poll(3600001)
    assert not f.edges
    delay(f,0)
    f.down(0)
    delay(f,65535)
    f.up()
    assert not f.starts and f.p.request('GET_STATE')['playback']==0

    f=board()
    f.down()
    assert f.r[CRU+0xc0]&7==7 and f.r[GRF+0xb4]==5
    f.p.insert({3:b'x'*512})
    f.p.store[0x60000]=b'y'*512
    for port,lba,value in [(SD,3,b'x'),(MMC,0x60000,b'y')]:
        assert f.p.call('transfer',port,17,lba,BUFFER)
        assert bytes(f.cpu.mem_read(BUFFER,512))==value*512
    assert f.p.card.reg[4]==f.p.mmc.reg[4]==65537
    for _ in range(2):
        f.put(GRF+0xe8,2)
        f.poll(50)
        assert not f.r[CRU+0xc0]&7 and f.r[GRF+0xb4]==2
        f.put(GRF+0xe8,0)
        f.poll(50)
        assert f.r[CRU+0xc0]&7==7 and f.r[GRF+0xb4]==5
    assert not f.starts and f.read(PMU+16)&2
    f.p.request('SET_VOLUME',31)
    assert f.g.data[0x188]==f.g.data[0x288]==151
    f.p.request('RESUME')
    f.up()
    assert f.g.data[0x188]==f.g.data[0x288]==196
    assert f.starts==[1] and f.sources==[0x1009,0x100b,0x1009,0x1001]
    assert [v for ms,v in f.edges]==[0x770146,0xbf0142,0x3f0142,0x730146,0x710146,
                                     0x730146,0x770146,0xbf0142,0xf70146,0xaf0142]
    f.p.request('PAUSE')
    f.down()
    f.poll(0,13)
    f.up()
    assert f.starts==[1,13]
    f.poll(0,1)
    f.down()
    waits(f,elf)
    for i in range(1,4):
        f=board()
        for n in range(i): f.poll(1000)
        f.p.request('RESUME')
        f.poll(999)
        assert not f.starts
        f.up()
        assert f.starts==[1]
    for failure in ('pll','expander'):
        f=board()
        f.down()
        f.no_lock=failure=='pll'
        if failure=='expander': f.nack=0x730146
        f.p.request('RESUME')
        f.poll()
        assert not f.starts and f.p.request('GET_STATE')['playback']==2
        f.no_lock=False
        f.nack=0
        f.p.request('RESUME')
        f.up()
        assert f.starts==[1]
    for route in range(4):
        for gain in range(2):
            for stopped in (False,True):
                f=board()
                if stopped: f.p.request('STOP')
                delay(f,65535)
                lamps=2 if stopped else 0
                f.p.request('SET_LED_SETTINGS',lamps,lamps,0,False,False,2)
                assert f.p.request('SET_OUTPUT',route)['output']==route
                f.put(symbols['gain'],gain)
                f.g.data[0x142]|=gain<<6
                f.poll()
                f.expected={k:f.g.data[k] for k in RAILS}
                delay(f,0)
                f.edges.clear()
                f.down(0 if stopped else 3041)
                delay(f,65535)
                f.poll()
                f.poll(200)
                # Emulate both expanders resetting when the rails return.
                for addr in (0x42,0x4a):
                    f.g.data[0x300+addr]=255
                    f.g.data[0x100+addr]=255
                f.poll(200)
                f.poll(700)
                f.open()
                if route==3:
                    assert all(not (v>>16&128) for _,v in f.edges if v&65535==0x142)
                assert f.p.request('GET_STATE')['playback']==(0 if stopped else 2)

    # A transient selector NACK at the final wake step, without PLAY.
    f=board()
    f.p.request('STOP')
    f.down(0)
    delay(f,65535)
    for ms in (0,200,200): f.poll(ms)
    f.nack=0x88
    f.poll(700)
    assert f.g.data[0x142]==0xbf
    f.nack=0
    delay(f,0)
    f.poll(4999)
    assert f.g.data[0x142]==0xbf
    f.poll(1)
    f.up()
    f.down(0)
    assert not f.starts
    for field in ('gain','jack','phase'):
        f=board()
        f.put(symbols[field],2 if field=='jack' else 1)
        f.poll()
        assert not f.edges
    f=board()
    f.nack=0x730146
    f.poll()
    f.poll(1000)
    f.nack=0
    f.up()
    assert not f.starts and f.p.request('GET_STATE')['playback']==2
    f=board()
    f.down()
    f.nack=0x730146
    f.poll(0,13)
    f.poll()
    f.nack=0
    f.poll(1000)
    assert not f.starts and f.g.data[0x146]==0x71
    f.poll(0,13)
    f.up()
    assert f.starts==[13]
    f=board()
    f.p.mmc.reject_update=True
    for n in range(4): f.poll(1000)
    assert f.power and f.p.card.reg[4]==f.p.mmc.reg[4]==1
    f.p.request('RESUME')
    f.up()
    f=board()
    f.reject=(CRU+0x98,0x4000400)
    f.poll()
    assert f.r[CRU+0xc0]==f.r[GRF+0xb4]==0 and f.r[GRF+0x98]==4
    assert not f.r[CRU+0x80]&128 and f.port.reg[0x804]==0
    f=board()
    f.power_stuck=True
    for n in range(4): f.poll(1000)
    f.fast()
    f.p.request('RESUME')
    f.up()
    f=board()
    f.down()
    assert f.p.call('set_gain',1)==2
    f.open()
    f=board()
    f.down()
    f.put(GRF+0xe8,2)
    f.poll(50)
    events=[]
    def share(op,*_):
        f.fast()
        assert f.port.reg[0x804]==2
        events.append(op)
        return 1
    for k in ('session_save','transport_disconnect','sd_start'):
        f.p.bind(k,lambda *_:1)
    f.p.bind('msc_run',share)
    f.p.bind('staging',share)  # Inlined MSC_POLL calls the overlay directly.
    f.port.reg[0x14]=4096
    f.poll(50)
    assert events==[0,1] and f.read(symbols['usb'])==3
    assert f.g.data[0x146]==0x71
    return dict(sys_mhz=[144,6,144],idle_seconds=[0,10,65535],stopped_idle=True,
                warm_resume=True,high_power_cycle=True,apll_lock_retry=True,
                both_storage_clocks=True,card_reads=True,card_reject=True,
                usb_cycles=2,phy_reject=True,msc_wake=True,radio_resume=True,early_resume=3,
                route_gain_cases=16,automatic_nack_recovery=True,failed_descent=True,failed_wake_retry=True,wait_ms=[50,12])
