"""PC-only Native board controls, DMA descriptors and linked decoders. No audio device."""
from struct import pack, unpack_from
from contextlib import contextmanager
from unittest.mock import patch
from tests.catalog_ota import uc
from tests import native_reference as reference

from tests.native_radio import rejected


def reference_words(bits, source):
    # Execute Stock ConvertCapture on arbitrary byte patterns, no DAC.
    from tools.build import build
    from unicorn import arm_const as arm
    ref=uc.Uc(uc.UC_ARCH_ARM,uc.UC_MODE_THUMB|uc.UC_MODE_MCLASS)
    ref.mem_map(0x03000000,0x90000)
    stock=build.load_stock()
    ref.mem_write(0x0307c0da,stock[0x4b892:0x4b90a])
    ref.mem_write(0x03010000,source)
    ref.mem_write(0x03020000,pack('<I',4))
    for reg,value in [(arm.UC_ARM_REG_R0,0x03010000),(arm.UC_ARM_REG_R1,0x03020000),
                      (arm.UC_ARM_REG_R2,bits),(arm.UC_ARM_REG_SP,0x03040000),
                      (arm.UC_ARM_REG_LR,0x03050001)]:
        ref.reg_write(reg,value)
    ref.emu_start(0x0307c0db,0x03050000,count=500)
    assert ref.reg_read(arm.UC_ARM_REG_PC)==0x03050000
    assert ref.mem_read(0x03020000,4)==pack('<I',8)
    return bytes(ref.mem_read(0x03010000,32))


def reference_rate(rate):
    from tools.build import build
    from unicorn import arm_const as arm
    ref=uc.Uc(uc.UC_ARCH_ARM,uc.UC_MODE_THUMB|uc.UC_MODE_MCLASS)
    ref.mem_map(0x03000000,0x90000)
    ref.mem_map(0x40090000,4096)
    stock=build.load_stock()
    ref.mem_write(0x03060000,stock[0x2f7b8:0x58034])
    ref.mem_write(0x40090240,pack('<I',5))
    # Execute the Stock local I2S divider selection. Only bypass gate
    # writes and the analog PLL helper. The local/BT flag remains zero.
    for address in (0x030624c0,0x03077158):
        ref.mem_write(address,bytes.fromhex("7047"))
    ref.reg_write(arm.UC_ARM_REG_SP,0x03050000)
    ref.reg_write(arm.UC_ARM_REG_R1,rate)
    ref.reg_write(arm.UC_ARM_REG_LR,0x03050001)
    ref.emu_start(0x030606ef,0x03050000,count=150)
    assert ref.reg_read(arm.UC_ARM_REG_PC)==0x03050000
    divider=ref.reg_read(arm.UC_ARM_REG_R0)
    ref.reg_write(arm.UC_ARM_REG_R0,rate)
    ref.reg_write(arm.UC_ARM_REG_LR,0x03050001)
    ref.emu_start(0x030771fd,0x03050000,count=150)
    assert ref.reg_read(arm.UC_ARM_REG_PC)==0x03050000
    return [divider]+[unpack_from('<I',ref.mem_read(a,4))[0] for a in (0x40090150,0x400900d0,0x40090240)]


def stock_radio(stock,code):
    """Run the Stock UART status dispatcher through the I2S boundary."""
    from unicorn import arm_const as arm
    ref=uc.Uc(uc.UC_ARCH_ARM,uc.UC_MODE_THUMB|uc.UC_MODE_MCLASS)
    ref.mem_map(0x03000000,0x90000)
    ref.mem_write(0x03060000,stock[0x2f7b8:0x58034])
    for base in (0x40030000,0x40090000,0x40180000,0x50010000):
        ref.mem_map(base,4096)
    ref.mem_write(0x03006c37,bytes([int(code!=1)]))
    ref.mem_write(0x03006c5c,pack('<I',1000))
    ref.mem_write(0x03007388,bytes([0x8c,1,0xa0,code,0xff]))
    ref.reg_write(arm.UC_ARM_REG_R0,0x03007388)
    ref.reg_write(arm.UC_ARM_REG_SP,0x03050000)
    ref.reg_write(arm.UC_ARM_REG_LR,0x03050001)
    route=[]
    sent=[]
    def external(u,pc,size,site):
        a,b,c=[u.reg_read(arm.UC_ARM_REG_R0+i) for i in range(3)]
        if site==0x47898: route.append(a)
        if site==0x37d6a: sent.append(bytes(u.mem_read(b,c)))
        u.reg_write(arm.UC_ARM_REG_R0,0)
        u.reg_write(arm.UC_ARM_REG_PC,u.reg_read(arm.UC_ARM_REG_LR))
    # Stub logging, delay, frequency/overlay services, messages, the I2C
    # boundary, route selector and UART TX. Only emulate the audio interface.
    for site in (0x50410,0x4b320,0x4d926,0x4e144,0x4da88,0x3244e,0x32496,0x47898,0x37d6a):
        pc=0x03030848+site
        ref.hook_add(uc.UC_HOOK_CODE,external,site,begin=pc,end=pc)
    ref.emu_start(0x030649ab,0x03050000,count=300000)
    assert ref.reg_read(arm.UC_ARM_REG_PC)==0x03050000
    assert sent==[bytes.fromhex('8c 01 51 01 ad 04')] and route==[0 if code==1 else 2]
    addresses=[0x4003001c]
    if code!=1:
        addresses.extend((0x40030000,0x40030004,0x40030008,0x40030010,0x40030014))
        if code not in (2,3,9,10):
            addresses.extend(range(0x40090200,0x40090218,4))
    return {a:unpack_from('<I',ref.mem_read(a,4))[0] for a in addresses}


def check_radio_audio(call,gauge,timer,regs):
    inject=timer.radio_audio
    before=call('GET_STATE')
    assert before['playback']==0
    formats=list(reference.FORMATS)
    for code in formats+[1]:
        inject(code)
        assert gauge.data[0x420]&7==(6 if code==1 else 7)
        for addr,value in reference.vectors()['radio'][str(code)]:
            assert regs[addr]==value,(code,hex(addr),regs[addr],value)
        assert not regs.get(0x600003a0,0)
    timer.radio_formats=formats
    with nack_register(gauge,0x2b20):
        inject(13)
    assert not regs[0x4003001c]
    inject(13)
    writes=gauge.ops['W88']
    inject(13)
    assert gauge.ops['W88']==writes and regs[0x4003001c]==1
    after=call('GET_STATE')
    for key in ('volume','gain','output','playback','track_id'):
        assert after[key]==before[key]
    inject(1)


def check_power(writes):
    # Stock Boot.menu(), initial expander latches zero. The fixture forces
    # status bit 1 and Lite starts at minimum instead of Stock level 15.
    latch=[0x020146,0x060146,0x800142,0x860146,0x900142,0x01014a,
           0x05014a,0x25014a,0x940142,0x870146,0x870146,0xa70146,
           0xe70146,0x25014a,0xb40142,0xbc0142,0x25014a,0xa5014a,
           0xe5014a,0xe5014a,0xf70146,0xe5014a,0xac0142,0xf70146,
           0xae0142,0xaf0142,0xaf0142]
    def ops(seq):
        return [v for word in seq for v in (0x300|(word&255),word)]
    assert writes[18]==0x370420 and writes[30]==0x774d20
    assert writes[31:]==ops(latch[:23])+[0x280920,0x820,0x88,0x970188,0x970288]+ops(latch[23:]), writes[-12:]


def check_gain(cpu, gauge, timer, poll, key_log, call, changed):
    from tools.diagnostics.journal import native_event
    gpio=0x50030050
    saved=bytes(cpu.mem_read(gpio,4))
    def sample(pressed,ms):
        cpu.mem_write(gpio,pack('<I',0 if pressed else 1<<14))
        timer.ticks+=ms
        poll()
    def press(duration):
        sample(True,1)
        sample(True,30)
        sample(False,duration)
        sample(False,30)
        sample(False,1)  # gain_step runs before the key action
        for ms in (20,10)*3: sample(False,ms)
    sample(False,1)
    sample(False,30)
    writes=[]
    original=gauge.write
    reject=False
    def record(addr,value,size):
        if addr==0x40050010 and gauge.reg[256]&65535==0x142:
            writes.append(gauge.reg[256]>>16)
            if reject:
                gauge.reg[256]=0xae0142
        original(addr,value,size)
    def event(i):
        tag,tick,code,detail=unpack_from('<IIHI',cpu.mem_read(key_log+14*(209+i),14))
        return native_event(tag,tick,code|65536,detail)
    gauge.write=record
    try:
        assert gauge.data[0x142]==0xae
        assert call('GET_STATE')['gain']==0
        press(720)
        assert not writes
        # Stock SYS IMG 4C2CC and 4C2F4, starting with the boot latch.
        press(80)
        assert writes==[0xee,0xec,0xed], writes
        assert changed('GAIN_CHANGED')['gain']==call('GET_STATE')['gain']==1
        assert event(0)['target']=='high' and event(0)['verified']
        press(80)
        assert writes[3:]==[0xef,0xee,0xae]
        assert changed('GAIN_CHANGED')['gain']==call('GET_STATE')['gain']==0
        assert event(1)['target']=='low' and event(1)['verified']
        reject=True
        press(80)
        assert writes[6:]==[0xee] and event(2)['failed_step']==2
        reject=False
        press(80)
        assert writes[7:]==[0xae]*3 and event(3)['verified']
        assert changed('GAIN_CHANGED')['gain']==0
        rejected(call,'SET_GAIN',2,status='INVALID_ARGUMENT')
        for _ in range(3):
            assert call('SET_GAIN',1)['gain']==1
        assert call('GET_STATE')['gain']==1
        assert writes[10:]==[0xee,0xec,0xed]
        assert call('SET_GAIN',0)['gain']==0
        assert call('GET_STATE')['gain']==0
        assert writes[13:]==[0xef,0xee,0xae]
    finally:
        gauge.write=original
        cpu.mem_write(gpio,saved)


def check_charge(cpu, gauge, timer, poll, call, invoke, event, complete, ms_addr):
    # Local WAV playback, DMA active. Model gauge readings independently
    # of GPIO so no electrical conclusion follows from this test.
    gpio, keys, vbus = 0x50030000, 0x40160050, 0x500100e8
    pins=unpack_from('<I',cpu.mem_read(gpio,4))[0]
    green=1<<25
    initial,ddr=unpack_from('<II',cpu.mem_read(0x40160000,8))
    def light(on):
        latch,direction=unpack_from('<II',cpu.mem_read(0x40160000,8))
        assert latch==(initial & ~green if on else initial | green), (i,on,hex(initial),hex(latch))
        # During the initial dark interval the loader's off state is
        # sufficient. Both pins must be outputs by the first lit edge.
        if on:
            assert direction==ddr|green|(1<<23)
            assert cpu.mem_read(0x50010008,4)==pack('<I',0xc0000000)
            assert cpu.mem_read(0x5001000c,4)==pack('<I',0x000c0000)
    original=bytes(cpu.mem_read(keys,4))
    data=gauge.data.copy()
    def check(high):
        assert unpack_from('<I',cpu.mem_read(gpio,4))[0]==pins | (4 if high else 0)
    def step(ms):
        timer.ticks+=ms
        poll()
    def charge():
        for mask,ms in [(1<<24,1),(1<<24,30),(0,40),(0,30)]:
            cpu.mem_write(keys,pack('<I',0x1600000^mask))
            step(ms)
    assert pins&6==2
    gauge.data.update({0x3d6c:0,0x0a6c:2560,0x4d6c:100})
    cpu.mem_write(vbus,pack('<I',2))
    # Use the actual debouncer, playback state, radio and pause path.
    cpu.mem_write(keys,pack('<I',0x1600000))
    step(1)
    step(30)
    for enabled in (False,True,False):
        charge()
        assert event('CHARGING_ENABLED_CHANGED')['enabled']==enabled
        check(not enabled)
        state=call('GET_STATE')
        assert state['playback']==1 and state['charging_enabled']==enabled
        # TIMER0 advances on every modeled register read. Retire a block
        # midway through the key presses so no transfer spans all three.
        if enabled: complete()
    def pause():
        call('PAUSE')
        complete()
        # Retire the separate 1 ms cut before advancing the charging clock.
        assert unpack_from('<I',cpu.mem_read(0x600001d4,4))[0]==90
        complete()
        assert not unpack_from('<I',cpu.mem_read(0x600003a0,4))[0]
    pause()
    assert call('GET_STATE')['playback']==2
    check(True)
    # Exercise the periodic journal entry without advancing the DMA clock.
    gauge.data.update({0x0a6c:0xfb00,0x4d6c:99})
    now=unpack_from('<I',cpu.mem_read(ms_addr,4))[0]
    invoke('charge_poll',(now+10000)&0xffffffff,1)
    check(True)
    gauge.data.update({0x0a6c:2560,0x4d6c:100})
    charge()
    check(False)
    # Anchor the test at key release. Listening for the event pumps
    # the scheduler and can already advance the LED past its first edge.
    now=unpack_from('<I',cpu.mem_read(ms_addr,4))[0]
    for i,on in enumerate((False,True,False,True,False)):
        if i:
            invoke('charge_poll',(now+150*i)&0xffffffff,1)
        light(on)
    assert event('CHARGING_ENABLED_CHANGED')['enabled']
    cpu.mem_write(vbus,bytes(4))
    step(1)
    assert call('GET_STATE')['charging_enabled']
    call('RESUME')
    assert call('SET_OUTPUT',2)['output']==2
    assert call('GET_STATE')['playback']==1
    pause()
    assert call('SET_OUTPUT',1)['output']==1
    assert call('GET_STATE')['playback']==2
    cpu.mem_write(keys,original)
    gauge.data.update(data)


@contextmanager
def nack_register(gauge,register):
    # Refuse the selected I2C transfer without changing that register.
    original=gauge.write
    attempts=[]
    def write(addr,value,size):
        if addr==0x40050010 and gauge.reg[256]&65535==register:
            attempts.append(gauge.reg[256])
            gauge.reg[28]=64
            return
        original(addr,value,size)
    with patch.object(gauge,'write',write):
        yield attempts
    assert attempts,hex(register)


def partial_volume(call,gauge,levels):
    assert call('SET_VOLUME',12)['volume']==12
    with nack_register(gauge,0x0288):
        assert not rejected(call,'SET_VOLUME',50)
    assert gauge.data[0x0188]==levels[25] and gauge.data[0x0288]==levels[6]
    writes=gauge.ops['W88']
    assert call('SET_VOLUME',12)['volume']==12
    assert gauge.ops['W88']==writes+3
    assert gauge.data[0x0188]==gauge.data[0x0288]==levels[6]


def playback_faults(cpu,call,gauge,timer,poll):
    queue=[(1,1)]*4
    # A shared output failure is independent of the selected file. A
    # second attempt would visit a different index of this same track.
    for register in (0x0188,0x2b20):
        timer.take_events()
        with nack_register(gauge,register) as attempts:
            call('PLAY',queue,1,False,2)
            pending=timer.take_events()
        assert len(attempts)==1,(hex(register),attempts,pending)
        assert not any(name=='PLAYBACK_ERROR' for name,_ in pending),pending
        assert call('GET_STATE')['playback']==0
        assert call('GET_QUEUE',0,64)==dict(total=len(queue),cursor=1,tracks=[1]*len(queue))

    # Start with DMA busy, then drop VCell after the reboot ACK.
    voltage=gauge.data[0x096c]
    try:
        gauge.data[0x096c]=50300
        call('PLAY',queue,1,False,0)
        assert call('GET_STATE')['playback']==2  # frozen startup silence
        timer.take_events()
        assert call('REBOOT')=={}
        gauge.data[0x096c]=43520
        timer.ticks+=500
        poll()
        assert call('GET_STATE')['playback']==0
        pending=timer.take_events()
        assert [data for name,data in pending if name=='PLAYBACK_CHANGED']==[
            dict(playback=0,position_ms=0)],pending
    finally:
        gauge.data[0x096c]=voltage


def stock_pcm(timer,root,invoke,regs,transfers,complete):
    from tests.fatfs import HEAP
    from tests.native_pcm import music_blocks, preroll_blocks, wave
    # Four stereo samples fit entirely in the first FAT32 file sector.
    # Decode a real RIFF header and compare the emitted DMA words and
    # clock selection against the measured Stock responses.
    vectors=reference.vectors()
    first=HEAP+35*8
    for i,rate in enumerate(reference.RATES):
        bits=(16,24,32)[i%3]
        data,_=wave(bits,4)
        at=data.index(b'fmt ')+12
        data=data[:at]+pack('<II',rate,rate*(bits//4))+data[at+8:]
        timer.audio_sd.storage[first]=data.ljust(512,b'\0')
        transfers.clear()
        assert invoke('native_prepare',root,2)==3
        assert invoke('decoder_begin',3,0)
        for _ in range(10+preroll_blocks(rate)):
            rc=invoke('decoder_step',0,0)
            if rc==3: break
            assert rc in (0,1)
            complete()
        assert rc==3
        source=data[data.index(b'data')+8:]
        pattern,words=vectors['words'][str(bits)]
        assert source.hex()==pattern
        assert music_blocks(transfers,rate)==[bytes.fromhex(words)],(bits,rate)
        assert [regs[a] for a in (0x40030008,0x40090150,0x400900d0,0x40090240)]==vectors['rates'][str(rate)],rate
        invoke('native_close',0,0)
    transfers.clear()


def audio_trial(cpu, call, gauge, root, timer, poll, pumps, interrupt, invoke, event, slot, ms_addr, key_log):
    for base,size in [(0x01000000,0x60000),(0x50020000,4096)]:
        if not any(a<=base<=b for a,b,_ in cpu.mem_regions()):
            cpu.mem_map(base,size,uc.UC_PROT_READ|uc.UC_PROT_WRITE)
    regs={}
    transfers=[]
    box=0x40110000
    dma=0x60000000
    def finish_dma():
        assert regs[dma+0x310]==0x2020
        regs[dma+0x3a0]=0
        regs[dma+0x2e8]=32
    def complete():
        if not regs.get(dma+0x3a0,0): return
        finish_dma()
        interrupt(1,22)
        assert not regs[dma+0x2e8]
    def switch_playing(route):
        # Complete the in-flight descriptor during the first expander write.
        # Leave completion pending for decoder_step after the blocking switch.
        original=gauge.write
        before=len(transfers)
        def latch(addr,value,size):
            if addr==0x40050010 and (gauge.reg[256]&65535) in (0x142,0x146,0x14a):
                if regs.get(dma+0x3a0,0): finish_dma()
            original(addr,value,size)
        with patch.object(gauge,'write',latch):
            assert call('SET_OUTPUT',route)['output']==route
        assert len(transfers)>before and regs[dma+0x3a0] and not regs[dma+0x2e8]
    pumps.append(complete)
    from tests.native_flac import FlacBB
    flac_bb=FlacBB(cpu)

    def start(u,kind,address,size,v,ctx):
        if v==0x40004:
            flac_bb.bb=None
        if v==0x40000:
            flac_bb.start()

    cpu.hook_add(uc.UC_HOOK_MEM_WRITE,start,begin=0x401800cc,end=0x401800cc)

    def write(u,off,n,v,base):
        addr=base+off
        assert n==4
        if addr==box+44:
            regs[addr]=regs.get(addr,0)&~v
            return
        if addr==dma+0x338:
            regs[dma+0x2e8]=regs.get(dma+0x2e8,0)&~v
            return
        regs[addr]=v
        if addr==0x40030020:
            regs[addr]=0
        if addr==dma+0x3a0:
            regs[addr]=0
            if v==0x2020:
                regs[addr]=32
                assert regs[dma+0x1c0]==0x40030024 and regs[dma+0x1d0]==0x909125
                count=regs[dma+0x1d4]
                assert 0<count<=1024 and not count%2
                transfers.append(bytes(cpu.mem_read(regs[dma+0x1b8],count*4)))

    for base in (box,dma,0x40030000,0x40090000):
        cpu.mmio_map(base,4096,lambda u,o,n,b:regs.get(b+o,0),base,write,base)
    # Keep the route actually selected by board_start on this boot.
    assert gauge.data[0x420]&7==7
    # Stock 49062..490E2 is the 33-entry MOVS/B table. Lite interpolates odd steps.
    levels=reference.vectors()['volume']
    assert len(levels)==33 and levels[0]==151 and levels[-1]==247
    partial_volume(call,gauge,levels)
    for level in range(65):
        code=(levels[level//2]+levels[(level+1)//2])//2
        assert call('SET_VOLUME',level)['volume']==level
        assert gauge.data[0x0188]==gauge.data[0x0288]==code
    assert call('SET_VOLUME',15)['volume']==15
    assert gauge.data[0x0188]==gauge.data[0x0288]==173
    rejected(call,'SET_VOLUME',65,status='INVALID_ARGUMENT')
    assert gauge.data[0x0188]==173
    call('SET_LED_SETTINGS',2,2,2,True,True,2)
    if slot:
        assert call('SET_GAIN',0)['gain']==0
    # Slot B logged the restored High and the subsequent Low.
    check_gain(cpu,gauge,timer,poll,key_log+28*slot,call,event)
    call('SET_LED_SETTINGS',1,1,1,True,True,2)
    original=unpack_from('<I',cpu.mem_read(0x40160050,4))[0]
    def wheel(bits,defer=False):
        old=unpack_from('<I',cpu.mem_read(0x40160050,4))[0]
        cpu.mem_write(0x40160050,pack('<I',(original & ~0x141000)|bits))
        timer.ticks+=6
        if bits&0x40000 and not old&0x40000:
            cpu.mem_write(0x40160040,pack('<I',0x40000))
            interrupt(1,54)
            assert unpack_from('<I',cpu.mem_read(0x4016004c,4))[0]==0x40000
            cpu.mem_write(0x40160040,bytes(4))
            cpu.mem_write(0x40160050,pack('<I',(original & ~0x141000)|(bits&4096)))
        if not defer: poll()
    wheel(0)
    wheel(0x40000)
    def volume(level):
        assert event('VOLUME_CHANGED')['volume']==level
        assert call('GET_STATE')['volume']==level
    volume(16)
    wheel(0)
    wheel(0x41000)
    assert event('HOLD_CHANGED')['enabled']
    assert call('GET_STATE')['volume']==16
    wheel(0)
    assert not event('HOLD_CHANGED')['enabled']
    wheel(0x140000)
    volume(15)
    for bits in [0x40000]*3+[0x140000]*3:
        wheel(bits,True)
    for _ in range(6): poll()
    volume(15)
    for _ in range(4): wheel(0x40000,True)
    for _ in range(4): poll()
    volume(19)
    for _ in range(4): wheel(0x140000,True)
    for _ in range(4): poll()
    volume(15)
    call('SET_HOLD_SETTINGS',True,True,True,True,True,False)
    wheel(0x41000)
    volume(16)
    wheel(0x141000)
    volume(15)
    wheel(0)
    assert not event('HOLD_CHANGED')['enabled']
    call('SET_HOLD_SETTINGS',*[True]*6)
    cpu.mem_write(0x40160050,pack('<I',original))
    from tests.native_pcm import check_pcm
    # The host overlay shares the upper PCM arena. Leave all other data NX.
    cpu.mem_protect(0x03014000,0x9000,uc.UC_PROT_ALL)
    def power():
        for mask,ms in [(0,1),(0,30),(32,1),(32,30),(0,70),(0,30)]:
            cpu.mem_write(0x50030050,pack('<I',0x4000|mask))
            timer.ticks+=ms
            poll()
    def power_action(expected=None):
        power()
        if expected is not None:
            actual=event('PLAYBACK_CHANGED')
            assert actual['playback']==expected,(expected,actual,call('GET_STATE'))
    def locked_power():
        cpu.mem_write(0x40160050,pack('<I',original|4096))
        assert event('HOLD_CHANGED')['enabled']
        power()
        assert call('GET_STATE')['playback']==1
        call('SET_HOLD_SETTINGS',True,True,True,True,False,True)
        power_action(2)
        # Retire the in-flight block and the 45-frame manual cut.
        complete()
        assert regs[dma+0x1d4]==90 and regs[dma+0x3a0]
        complete()
        assert not regs[dma+0x3a0]
        cpu.mem_write(0x40160050,pack('<I',original))
        assert not event('HOLD_CHANGED')['enabled']
        call('SET_HOLD_SETTINGS',*[True]*6)
        power_action(1)

    if not slot:
        from tests.fatfs import HEAP
        first=HEAP+35*8
        initial=timer.audio_sd.storage[first]
        pumps.clear()
        try:
            stock_pcm(timer,root,invoke,regs,transfers,complete)
            playback_faults(cpu,call,gauge,timer,poll)
        finally:
            timer.audio_sd.storage[first]=initial
            transfers.clear()
            pumps.append(complete)
    check_radio_audio(call,gauge,timer,regs)
    check_pcm(call,root,timer.audio_sd,slot,invoke,transfers,complete,pumps,flac_bb,timer,ms_addr,key_log,
              lambda: check_charge(cpu,gauge,timer,poll,call,invoke,event,complete,ms_addr),
              power_action,locked_power,poll,event,switch_playing)
    cpu.mem_protect(0x03014000,0x9000,uc.UC_PROT_READ|uc.UC_PROT_WRITE)
