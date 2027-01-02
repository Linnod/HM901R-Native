"""Run the Native radio and Player API through a finite UART2 FIFO on virtual media."""
from struct import pack, unpack_from
from tools.player import api
from tools.player.client import Client
from tools.player.transport import RX, TX, Faults, Transport
from tests.catalog_ota import uc
from tools import full_ota as wire


def stock_startup(data, direction):
    """Run the two Stock helpers in isolation before Native enables UART2 IRQ."""
    from tools.build import build
    from tests.catalog_ota import arm
    cpu = uc.Uc(uc.UC_ARCH_ARM, uc.UC_MODE_THUMB | uc.UC_MODE_MCLASS)
    cpu.mem_map(0x03000000,0xa0000)
    for addr in (0x400c0000,0x40180000,0x50010000,0x50030000,0xe000e000):
        cpu.mem_map(addr,4096)
    cpu.mem_write(0x03060000,build.load_stock()[0x2f7b8:0x54034])
    cpu.mem_write(0x50030000,pack('<II',data,direction))
    writes = []
    cpu.hook_add(uc.UC_HOOK_MEM_WRITE,lambda u,k,a,n,v,d:writes.append((a,v)),
                 begin=0x40000000,end=0x50030fff)
    base = 0x3030848
    def delay(u,pc,size,ctx):
        writes.append(('delay_us',1000*u.reg_read(arm.UC_ARM_REG_R0)))
        u.reg_write(arm.UC_ARM_REG_PC,u.reg_read(arm.UC_ARM_REG_LR))
    cpu.hook_add(uc.UC_HOOK_CODE,delay,begin=base+0x4b320,end=base+0x4b320)
    # Skip only the Stock diagnostic print in BtModuleReset.
    cpu.hook_add(uc.UC_HOOK_CODE,
                 lambda u,p,n,d:u.reg_write(arm.UC_ARM_REG_PC,u.reg_read(arm.UC_ARM_REG_LR)),
                 begin=base+0x50410,end=base+0x50410)
    for off,args in [(0x37eb8,(6,115200,8,0)),(0x35f72,())]:
        for i,v in enumerate(args):
            cpu.reg_write(arm.UC_ARM_REG_R0+i,v)
        cpu.reg_write(arm.UC_ARM_REG_SP,0x03038000)
        cpu.mem_write(0x03038000,pack('<I',2))
        cpu.reg_write(arm.UC_ARM_REG_LR,0x03050001)
        cpu.emu_start(base+off+1,0x03050000,count=5000)
        assert cpu.reg_read(arm.UC_ARM_REG_PC)==0x03050000
    return writes


def power_fixture(cpu):
    from emulator.boot_board import I2c
    from types import SimpleNamespace
    gauge = I2c(SimpleNamespace(clock=SimpleNamespace(now=0, schedule=lambda t,f:f())))
    gauge.data = {i<<8|0x6c: (0 if i==0x3d else 0x100+i) for i in range(256)}
    cpu.mmio_map(0x40050000,4096,lambda u,o,n,d:gauge.read(0x40050000+o,n),None,
                 lambda u,o,n,v,d:gauge.write(0x40050000+o,v,n),None)
    # Model the bridge ID. Reset register 06 lacks bit 6 here, so these
    # board trials use full priming. native_transition covers fast lock.
    gauge.data[0x9120]=0x10
    gauge.data.update({0x0420:0,0x0520:0,0x0620:0,0x1020:0,0x7020:2})
    writes=[]
    original=gauge.write
    def capture(addr,value,size):
        if addr==0x40050010:
            writes.append(gauge.reg[256]&((1<<(8*value))-1))
        original(addr,value,size)
    gauge.write=capture
    return gauge,writes


def rejected(call, name, *args, status='ERROR'):
    try:
        call(name, *args)
    except api.Rejected as exc:
        assert exc.status==status, (name, exc)
        return exc.data
    raise AssertionError((name, 'unexpected success'))


def check_journal(cpu, symbols, call):
    """Compare every exported event with the RAM ring at snapshot time."""
    from tools.player.scenarios import report
    before=[]
    def freeze(u,addr,size,ctx):
        if not before:
            before.append(bytes(u.mem_read(symbols['current_log'],192*12)))
    entry=symbols['native_live']&~1
    hook=cpu.hook_add(uc.UC_HOOK_CODE,freeze,begin=entry,end=entry)
    try:
        raw=call('GET_DIAGNOSTICS',0)['data']
    finally:
        cpu.hook_del(hook)
    journal=report(0,raw)
    assert journal['end']>192
    start=128+(len(journal['pages'])-8)*512
    for pos in range(start,start+8*512,512):
        head=unpack_from('<I',raw,pos+56)[0]
        for i in range(24):
            seq=head-23+i
            tick,code,detail=unpack_from('<III',before[0],12*((seq-1)%192))
            tag=0xfc
            if code<65536:
                tag,detail=detail,0
                assert tag in (0xfd,0xfe)
            actual=unpack_from('<4I',raw,pos+124+i*16)
            assert actual==(tag<<24 | (seq&0xffffff),tick,code,detail)
    assert any(e['event']=='wheel' for e in journal['keys'])


def player_ota(slot, mmc, disk, client, version, crc, installation):
    """Boot the actual bytes accepted by OTA_DATA in the next trial."""
    from random import Random
    from zlib import crc32
    call=client.call
    state=call('GET_OTA_STATUS')
    assert (state['firmware_version'],state['firmware_crc'],state['installation_id'])==(version,crc,installation)
    assert (state['slot'],state['state'])==(slot,api.GOOD)
    target_version=version%9999+1
    pos=((wire.A,wire.B)[slot]+1-wire.START)*512
    installed=bytes(disk.area[pos:pos+wire.SIZE])+pack('<I',state['firmware_crc'])
    if slot:
        # Change only unused alignment padding for a multi-sector delta.
        target=bytearray(installed)
        assert not any(target[0x70000:0x72000])
        target[0x70000:0x72000]=Random(2026).randbytes(8192)
        target[-4:]=pack('<I',wire.rock(target[:-4]))
        packet=wire.make(installed,bytes(target),version,target_version)
    else:
        packet=wire.make(None,installed,0,target_version)
    size=len(packet)
    checksum=crc32(packet)
    empty={'offset':0,'crc':0}
    assert call('OTA_BEGIN',size,checksum)==empty
    rejected(call,'REBOOT')
    rejected(call,'POWER_OFF')
    rejected(call,'OTA_BEGIN',size,checksum^1)
    for offset,data in ((1,b'x'),(0,b'')):
        rejected(call,'OTA_DATA',offset,data,status='INVALID_ARGUMENT')
    assert call('OTA_CANCEL')=={}
    assert call('GET_OTA_STATUS')['upload_state']==0
    # Deliberately lose a command fragment, then corrupt a write on sector 7.
    assert call('OTA_BEGIN',size,checksum)==empty
    client.transport.fault=Faults(drop=['tx5'])
    prior=call('OTA_DATA',0,packet[:3072])
    client.transport.fault=None
    assert prior=={'offset':3072,'crc':crc32(packet[:3072])}
    disk.fail=wire.STAGE+7
    try:
        rejected(call,'OTA_DATA',3072,packet[3072:4608])
    finally:
        disk.fail=None
    assert not any(disk.io(wire.STAGE))
    client.open()
    assert call('OTA_BEGIN',size,checksum)==prior
    assert client.ota(packet,chunk=8192)['staged']
    pos=(wire.STAGE-wire.START)*512
    assert disk.area[pos:pos+size]==packet
    before=len(disk.writes)
    client.open()
    assert call('OTA_BEGIN',size,checksum)=={'offset':size,'crc':checksum}
    assert len(disk.writes)==before
    mmc.staged=packet
    mmc.ota_size=size


def check_radio(cpu, mmc, interrupt, resume, slot, disk, symbols, gauge, usb_bytes):
    from tests.native_core import BOOT, arm
    from zlib import crc32
    from tools.diagnostics.journal import decode
    retained = lambda: bytes(cpu.mem_read(0x0301dc00,512))
    magic,bank,version,crc,installation=unpack_from('<5I',cpu.mem_read(BOOT,20))
    assert (magic,bank)==(wire.MAGIC,slot) and 1<=version<=9999 and installation
    before = retained()
    def stages(page):
        return [e['stage'] for e in decode(page)['events'] if e['event']=='native_stage']
    startup = 'uart_begin uart_configured radio_a4_low radio_a4_high main_loop first_poll'.split()
    startup+=['sd_begin','mount_begin','mounted']
    assert any(e['event']=='audio_power' and e['arg']==29 for e in decode(before)['events'])
    assert stages(before)==startup, (stages(before),decode(before)['events'][-6:],mmc.card.commands[-15:])
    page = decode(before)
    assert (page['release'],page['crc'],page['installation_id'])==(str(version),f'{crc:08X}',installation)
    quiet = page['uart2']
    assert 1000<=quiet['a4_reset_ms']<=1003
    assert quiet['divisor']==13 and quiet['rx_bytes']==0
    assert list(quiet['samples'])==['startup','running']
    assert quiet['samples']['running']['ms']==1000
    assert all(s['a4_output']==s['a4_latch']==1 and s['lcr']==3 and s['ier']==0
               for s in quiet['samples'].values())
    uart = 0x400c0000
    rx, tx = bytearray(), bytearray()
    room = 0
    busy=False
    configuring=False

    def fifo(cpu, kind, addr, size, value, ctx):
        nonlocal room
        assert size == 4
        if kind == uc.UC_MEM_WRITE:
            if configuring:
                return
            if addr == uart+4:
                assert value in (0,1,2,3)
                return
            assert addr == uart and room
            tx.append(value)
            room -= 1
        else:
            if addr in (uart+4,uart+12,uart+0x14) or (configuring and addr==uart):
                return
            assert addr in (uart, uart+0x7c)
            val = rx.pop(0) if addr == uart else (8 if rx else 0) | (2 if room else 0)
            if busy and addr==uart+0x7c: val=7
            if addr==uart+0x7c and not cpu.mem_read(uart+12,1)[0]: val=6
            cpu.mem_write(addr, pack('<I', val))

    cpu.hook_add(uc.UC_HOOK_MEM_READ | uc.UC_HOOK_MEM_WRITE, fifo, begin=uart, end=uart+0x7c)
    assert unpack_from('<I', cpu.mem_read(uart,4))[0] == 13
    store = mmc.settings.copy()
    store.update(disk.boot_log)
    mmc.scan_read = lambda addr: disk.io(addr) if wire.START <= addr < wire.END else store.get(addr, bytes(512))
    mmc.single_write = True

    def write(addr, data):
        if wire.STAGE<=addr<wire.END:
            assert len(data)==512
            disk.io(addr,data)
            return
        if 0xe80000<=addr<0xe88000:
            from zlib import crc32
            ring,offset=divmod(addr-0xe80000,24576)
            assert len(data)==512 and data[:4]==(b'BH' if ring else b'BC')+(b'I1' if offset<32 else b'T1')
            assert crc32(data[:508])==unpack_from('<I',data,508)[0]
            store[addr]=bytes(data)
            return
        if 0xe88000<=addr<0xe90000:
            from zlib import crc32
            kind=unpack_from('<I',data,16)[0]
            assert len(data)==512 and data[:4]==b'JLG1' and kind in (2,5)
            assert crc32(data[:508])==unpack_from('<I',data,508)[0]
            store[addr]=bytes(data)
            return
        allowed=0x28030<=addr<0x30000 or addr in (0x22004,0x22005,0x22006,0x22007)
        assert len(data)==512 and (0x60000<=addr<0x160000 or allowed), hex(addr)
        store[addr] = bytes(data)

    mmc.put_blocks = write

    audio_pump=[]
    mmc.tx_space=13
    def poll():
        nonlocal room
        if audio_pump: audio_pump[0]()
        room = mmc.tx_space
        if rx and cpu.mem_read(uart+4,1)[0]&1:
            interrupt(1,40)
        if cpu.mem_read(uart+4,1)[0]&2:
            interrupt(1,40)
        interrupt(1)
        resume()

    def power_reset(held=False):
        # Even a fully locked panel must still shut down with POWER held.
        cpu.mem_write(0x40160050,pack('<I',0x1600000 | (4096 if held else 0)))
        def key(pressed, elapsed):
            cpu.mem_write(0x50030050,pack('<I',(1<<14)|(32 if pressed else 0)))
            mmc.ticks+=elapsed
            poll()
        key(False,1)
        key(False,30)
        key(True,1)
        key(True,30)
        if held:
            key(True,1800)
            expect_off(250)  # POWER is still down
        else:
            key(False,2100)  # no poll between threshold and release
            expect_off(30)

    def expect_off(elapsed):
        ctx=cpu.context_save()
        resets=[]
        def on_reset(u,kind,addr,size,value,data):
            if not (value&64):
                resets.append(value)
                u.emu_stop()
        hook=cpu.hook_add(uc.UC_HOOK_MEM_WRITE,on_reset,begin=0x50030000,end=0x50030000)
        mmc.ticks+=elapsed
        interrupt(1)
        cpu.emu_start(cpu.reg_read(arm.UC_ARM_REG_LR),symbols['idle'] & ~1,count=5000000)
        assert len(resets)==1, resets
        cpu.hook_del(hook)
        cpu.context_restore(ctx)

    # Reproduce the player observation with no incoming UART bytes.
    # Fork the virtual board at idle, then restore it for the radio test.
    state = cpu.context_save()
    ticks = mmc.ticks
    saved = [(a,bytes(cpu.mem_read(a,n))) for a,n in
             ((0x3000000,0x90000),(0x03092000,0xd000),(0x40160050,4),(0x50030050,4),(0x50030000,4))]
    latches=gauge.data.copy()
    previous_store=store.copy()
    power_reset(held=True)
    store.clear()
    store.update(previous_store)
    gauge.data.update(latches)
    silent = retained()
    report = decode(silent)
    assert stages(silent)==startup+['power_release','reset_request']
    init=next(e for e in report['events'] if e['event']=='uart_init')
    assert init['configured'] and init['running_cpu_mhz']==(144 if slot else 72)
    assert report['uart2']['rx_bytes']==0
    assert report['uart2']['samples']['power']['polled_usr_or']=='02'
    assert not tx
    for a,data in saved:
        cpu.mem_write(a,data)
    mmc.ticks=ticks
    cpu.context_restore(state)

    # Lost LCR with idle USR=06, or sustained USR=07. Verify the normal
    # handshake still succeeds after releasing A4.
    if not slot:
        cpu.mem_write(uart+12,bytes(4))
        poll()
        mmc.ticks+=3100
        poll()
        assert not cpu.mem_read(0x50030000,1)[0]&16
        mmc.ticks+=1010
        configuring=True
        poll()
        configuring=False
        assert cpu.mem_read(0x50030000,1)[0]&16
        assert cpu.mem_read(uart+12,4)==pack('<I',3)
    if slot:
        busy=True
        cpu.mem_write(uart+0x14,pack('<I',10))
        poll()
        cpu.mem_write(uart+0x14,bytes(4))
        mmc.ticks+=3100
        poll()
        assert not cpu.mem_read(0x50030000,1)[0]&16
        mmc.ticks+=500
        poll()
        assert not cpu.mem_read(0x50030000,1)[0]&16
        mmc.ticks+=510
        configuring=True
        poll()
        configuring=False
        assert cpu.mem_read(0x50030000,1)[0]&16
        poll()
        mmc.ticks+=3100
        poll()
        assert cpu.mem_read(0x50030000,1)[0]&16
        busy=False

    # Booted Native, before SYNC. Use the actual gauge poll, including a
    # change across a radio boundary that leaves GET_STATE rounded to 70.
    initial_soc=gauge.data[0x066c]
    for flags,soc,level in ((0,0x4600,6),(0,0x4656,7),(1,0x4656,None),(0,initial_soc,0)):
        gauge.data.update({0x3d6c:flags,0x066c:soc})
        mmc.ticks+=1010
        rx.extend(bytes.fromhex('8c 01 55 01 ff'))
        poll()
        expected=b'' if level is None else bytes([0x8c,1,0x90,0x55,level,0xff,4])
        assert not rx and tx==expected,(flags,soc,tx)
        tx.clear()

    from tests import catalog_ota, player_api
    from tests.native_usb import reconnect
    from tests.native_audio import audio_trial
    from unittest.mock import patch

    class Bridge:
        # Keep the fake host timer independent of the instrumented TIMER0,
        # which advances on every register read during disk operations.
        turns=0
        def sendall(self, packet):
            assert packet.startswith(TX) and len(packet)==34 and not rx
            rx.extend(b'\x9c\0\x30'+packet[10:]+b'\xff\x04')
            poll()
            self.turns+=1
            assert not rx
        def recv(self, timeout):
            for _ in range(max(1,round(timeout*1000))):
                if len(tx)>=64:
                    p=bytes(tx[:64])
                    del tx[:64]
                    assert p[:4]==b'\x8c\x3b\x80\x5a' and p[62:]==b'\xff\x04',p
                    return RX+p[4:62]
                poll()
                self.turns+=1
            raise TimeoutError

    events=[]
    link=Bridge()
    t=Transport(link,clock=lambda:link.turns/1000)
    client=Client(t,event=lambda name,data:events.append((name,data)))
    call=client.call
    client.open()
    assert client.device['api_version']==1 and client.device['firmware_version']==version
    assert client.device['firmware_crc']==crc
    assert client.state['volume']==(12 if slot else 0)
    assert client.state['gain']==slot
    if slot:
        ev=decode(retained())['events']
        assert [e['action'] for e in ev if e['event']=='uart_recovery']==['reset_low','restart_high']
        assert any(e.get('errors')==['overrun','framing'] for e in ev)
    assert client.state['card']==1,client.state

    def take_events():
        t.listen(.03)
        batch=events.copy()
        events.clear()
        return batch
    mmc.take_events=take_events

    def radio_audio(code):
        take_events()
        assert not tx and not rx
        rx.extend(bytes([0x8c,1,0xa0,code,0xff]))
        poll()
        assert not rx and tx==bytes.fromhex('8c 01 51 01 ad 04'),(code,tx)
        tx.clear()
    mmc.radio_audio=radio_audio
    mmc.audio_source=lambda: gauge.data[0x420]&7

    def event(name):
        pending=take_events()
        batch=[data for kind,data in pending if kind==name]
        assert batch,(name,pending[-6:])
        return batch[-1]

    def invoke(name, a, b, c=0):
        ctx = cpu.context_save()
        cpu.reg_write(arm.UC_ARM_REG_R0,a)
        cpu.reg_write(arm.UC_ARM_REG_R1,b)
        cpu.reg_write(arm.UC_ARM_REG_R2,c)
        cpu.reg_write(arm.UC_ARM_REG_LR,symbols['idle'])
        cpu.emu_start(symbols[name], symbols['idle'] & ~1, count=12000000)
        assert cpu.reg_read(arm.UC_ARM_REG_PC)==symbols['idle'] & ~1, name
        value=cpu.reg_read(arm.UC_ARM_REG_R0)
        cpu.context_restore(ctx)
        return value

    def power_scenarios():
        ctx=cpu.context_save()
        baseline=mmc.ticks
        ram=[(a,bytes(cpu.mem_read(a,n))) for a,n in
             ((0x3000000,0x90000),(0x03092000,0xd000),(0x40160000,100),(0x50030000,100),(0x500100e8,4))]
        original=gauge.data.copy()
        pages=store.copy()
        def restore():
            for a,data in ram: cpu.mem_write(a,data)
            mmc.ticks=baseline
            gauge.data.clear()
            gauge.data.update(original)
            store.clear()
            store.update(pages)
            cpu.context_restore(ctx)
            cpu.mem_write(uart+4,pack('<I',1))
            tx.clear()
            rx.clear()
            events.clear()
            client.open()
        def check_save():
            assert any(store.get(a)!=pages.get(a) for a in (0x22004,0x22005))
            latest=max((store.get(a,bytes(512)) for a in (0x22004,0x22005)),key=lambda p:unpack_from('<I',p,4)[0])
            assert latest[:4]==b'HAP1' and crc32(latest[:508])==unpack_from('<I',latest,508)[0]
            restore()
        def step(ms):
            mmc.ticks+=ms
            poll()
        # No foreground work for a whole RX ring. Make overflow visible
        # separately from hardware LSR faults, then resume a valid session.
        rx.extend(bytes(1056))
        for _ in range(33): interrupt(1,40)
        assert not rx
        for _ in range(16): poll()
        from tools.diagnostics.journal import native_event
        raw=cpu.mem_read(symbols['current_log'],192*12)
        assert any(native_event(i,*unpack_from('<III',raw,i*12)).get('rx_ring_dropped_bytes')==32
                   for i in range(192))
        assert call('GET_DEVICE_INFO')==client.device
        from tools.player.scenarios import report
        stats=report(0,call('GET_DIAGNOSTICS',0)['data'])['transport']
        assert stats['dropped']==32 and stats['uart_errors']==slot,stats
        previous=report(1,call('GET_DIAGNOSTICS',1)['data'])
        if slot: assert previous and previous['pages'][-1]['slot']==0
        restore()
        def vbus(on): cpu.mem_write(0x500100e8,pack('<I',2*on))
        def reboot_trace():
            events=[]
            def trace(u,kind,addr,size,value,data):
                if addr==0xe000ed0c:
                    assert value==0x05fa0004
                    events.append('reset')
                    u.emu_stop()
                else:
                    assert value&64
            step(150)
            assert cpu.mem_read(0x50030000,1)[0]&64
            hooks=[cpu.hook_add(uc.UC_HOOK_MEM_WRITE,trace,begin=a,end=a)
                   for a in (0x50030000,0xe000ed0c)]
            mmc.ticks+=220
            interrupt(1)
            cpu.emu_start(cpu.reg_read(arm.UC_ARM_REG_LR),symbols['idle'] & ~1,count=5000000)
            for h in hooks: cpu.hook_del(h)
            assert events==['reset']
            assert stages(retained())[-2:]==['power_release','reset_request']

        mmc.api=player_api.check(client,events,slot)
        restore()
        assert tuple(call('GET_LED_SETTINGS').values())==(1,1,1,True,True,2)
        assert gauge.data[0x142]&7==7 and gauge.data[0x14a]&0x25==0x25
        gain=1-call('GET_STATE')['gain']
        call('SET_GAIN',gain)
        step(800)
        assert gauge.data[0x142]&3==3^(1<<gain)
        call('SET_OUTPUT',2)
        step(1250)
        assert gauge.data[0x142]&3==3 and not gauge.data[0x14a]&32
        step(900)
        assert gauge.data[0x14a]&32
        call('SET_OUTPUT',2)
        assert gauge.data[0x14a]&32  # A repeated selection is not a change.
        for seconds in (1,3,5,10):
            call('SET_LED_SETTINGS',0,1,0,False,False,seconds)
            call('SET_OUTPUT',3)
            step(1000*seconds-200)
            assert not gauge.data[0x142]&4, (seconds,gauge.data[0x142],mmc.ticks)
            call('SET_OUTPUT',2)
            step(300)
            assert gauge.data[0x142]&4 and not gauge.data[0x14a]&32
            step(1000*seconds)
            assert gauge.data[0x14a]&32
        call('SET_LED_SETTINGS',0,0,0,False,False,2)
        for route in (0,1,2,3):
            assert call('SET_OUTPUT',route)['output']==route
            assert gauge.data[0x142]&7==7 and gauge.data[0x14a]&0x25==0x25
        assert call('SET_GAIN',1-gain)['gain']==1-gain
        assert gauge.data[0x142]&7==7 and gauge.data[0x142]>>6&1==1-gain
        restore()
        mmc.api['led_settings']=['independent timers','all durations','dark switching','charge','USB DAC','TF']
        # Check both edges of (3.4 V, 4.4 V] at single-count resolution.
        # Removing USB after the ACK must still reach SYSRESETREQ.
        for cable, voltage in ((0,43521),(1,56320)):
            vbus(cable)
            for invalid in (43520,56321):
                gauge.data[0x096c]=invalid
                rejected(call,'REBOOT')
            gauge.data[0x096c]=voltage
            gauge.data[0x3d6c]=1
            rejected(call,'REBOOT')
            gauge.data[0x3d6c]=0
            assert call('REBOOT')=={}
            vbus(0)
            reboot_trace()
            restore()
        # A bad voltage or an unavailable gauge after the ACK cancels reset.
        for voltage, flags in ((43520,0),(56321,0),(50300,1)):
            vbus(0)
            gauge.data[0x096c]=50300
            assert call('REBOOT')=={}
            gauge.data.update({0x096c:voltage,0x3d6c:flags})
            step(500)
            assert call('GET_DEVICE_INFO')==client.device
            restore()
        # STOP with NACK releases the bus. A missing STOP blocks all
        # later gauge reads. Neither error may report a confirmed level.
        original_write=gauge.write
        for status in (96,64):
            def fail_stop(addr,value,size):
                original_write(addr,value,size)
                if addr==0x40050000 and value==0x11:
                    gauge.reg[28]=status
            with patch.object(gauge,'write',fail_stop):
                assert not rejected(call,'SET_VOLUME',11)
            if status==96: assert call('GET_BATTERY')['fstat']==0
            else:
                for _ in range(4): rejected(call,'GET_BATTERY')
            restore()
        if not slot:
            # Only shutdown saves the live level. Alternating settings
            # pages must tolerate a torn CRC and protect foreign sectors.
            def restored_volume():
                invoke('volume_restore',0,0)
                return call('GET_STATE')['volume']
            call('SET_VOLUME',31)
            assert invoke('session_save',0,0)
            assert restored_volume()==15
            fixed=(1,8,20,0,1,2,False)
            call('SET_STARTUP_SETTINGS',*fixed)
            assert call('GET_STATE')['volume']==15
            assert restored_volume()==8
            both=store.copy()
            call('SET_STARTUP_SETTINGS',*fixed)
            # The foreground recorder may commit a verified page during the call.
            assert all(store.get(k)==both.get(k) for k in store.keys()|both.keys()
                       if not 0xe80000<=k<0xe88000)
            newest=max((0x22004,0x22005),key=lambda lba:unpack_from('<I',store[lba],4)[0])
            store[newest]=store[newest][:508]+bytes(4)
            assert restored_volume()==15
            store[newest]=b'foreign!'+bytes(504)
            assert restored_volume()==15
            rejected(call,'SET_STARTUP_SETTINGS',*fixed)
            rejected(call,'SET_CHARGING',False)
            rejected(call,'POWER_OFF')
            def turn_under_hold():
                # Release HOLD before foreground polling. Only the IRQ's
                # snapshot can suppress this edge.
                pins=unpack_from('<I',cpu.mem_read(0x40160050,4))[0]&~0x141000
                cpu.mem_write(0x40160050,pack('<I',pins|0x41000))
                cpu.mem_write(0x40160040,pack('<I',0x40000))
                mmc.ticks+=6
                interrupt(1,54)
                cpu.mem_write(0x40160040,bytes(4))
                cpu.mem_write(0x40160050,pack('<I',pins))
                poll()
                return call('GET_STATE')['volume']
            unlocked=(True,True,True,True,True,False)
            rejected(call,'SET_HOLD_SETTINGS',*unlocked)
            assert turn_under_hold()==15
            assert store[newest].startswith(b'foreign!')
            store[newest]=both[newest]
            assert restored_volume()==8
            call('SET_STARTUP_SETTINGS',0,8,40,0,1,2,False)
            assert restored_volume()==31
            call('SET_HOLD_SETTINGS',*unlocked)
            assert restored_volume()==31 and turn_under_hold()==32
            call('SET_HOLD_SETTINGS',*[True]*6)
            assert turn_under_hold()==32
            restore()
        # A debounced INPUT press just before the inactivity deadline
        # counts as activity even though its action fires only on release.
        for held in (False,True):
            vbus(0)
            # Arm the key with a stable release after startup.
            cpu.mem_write(0x40160050,pack('<I',0x1600000))
            step(1)
            gauge.data.update({0x096c:50300,0x0a6c:0xfb00,0x0b6c:0xfb00,0x3d6c:0})
            step(1200)
            assert call('SET_AUTO_POWER_OFF',1)=={'minutes':1}
            if held:
                def word(addr):
                    return unpack_from('<I',cpu.mem_read(addr,4))[0]
                start=word(symbols['idle_since'])
                def at(elapsed):
                    target=start+elapsed
                    now=word(symbols['status']+16)
                    sampled=(~word(symbols['sample'])&0xffffffff)//24000
                    # The idle return and the scheduler each read TIMER0.
                    mmc.ticks=sampled+target-now-2
                    poll()
                    assert word(symbols['status']+16)==target
                cpu.mem_write(0x40160050,pack('<I',0x1600000^(1<<21)))
                at(59920)
                assert word(symbols['idle_since'])==start
                at(59950)
                assert word(symbols['idle_since'])==start+59950
                at(60000)
                assert call('GET_AUTO_POWER_OFF')=={'minutes':1}
            else:
                expect_off(60000)
            restore()
        original_disk=bytes(disk.area)
        before=len(disk.writes)
        player_ota(slot,mmc,disk,client,version,crc,installation)
        assert all(wire.STAGE<=x<wire.END for x in disk.writes[before:])
        gauge.data[0x096c]=50300
        vbus(0)
        assert call('REBOOT')=={}
        reboot_trace()
        pos=(wire.STAGE-wire.START)*512
        assert disk.area[pos:pos+len(mmc.staged)]==mmc.staged
        disk.area[:]=original_disk
        del disk.writes[before:]
        restore()
        assert call('GET_SLEEP')['seconds']==0
        rejected(call,'SET_SLEEP',86401,status='INVALID_ARGUMENT')
        assert call('SET_SLEEP',86400)['seconds']==86400
        assert call('SET_SLEEP',0)['seconds']==0
        step(1200)
        assert call('GET_SLEEP')['seconds']==0
        assert call('SET_SLEEP',5)['seconds']==5
        step(1100)
        assert call('GET_SLEEP')['seconds']==4
        assert call('SET_VOLUME',9)['volume']==9
        expect_off(4000)
        check_save()
        call('SET_VOLUME',9)
        assert call('POWER_OFF')=={}
        expect_off(500)
        check_save()
        call('SET_VOLUME',9)
        gauge.data[0x096c]=50300
        vbus(1)
        assert call('REBOOT')=={}
        reboot_trace()
        check_save()
        # Permit execution only on pages occupied by the linked USB module.
        base=symbols['decoder_base']
        assert 0<usb_bytes<=0x03010000-base
        first=base&~4095
        span=((base+usb_bytes+4095)&~4095)-first
        cpu.mem_protect(first,span,uc.UC_PROT_ALL)
        mmc.usb_cycles=reconnect(cpu,mmc,vbus,step)

        client.open()
        assert call('GET_STATE')['card']==1
        assert call('GET_DIAGNOSTICS',0)['data']
        cpu.mem_protect(first,span,uc.UC_PROT_READ|uc.UC_PROT_WRITE)
        restore()
        assert call('SET_VOLUME',9)['volume']==9
        vbus(1)
        gauge.data[0x096c]=43520
        gauge.data[0x0a6c]=100
        for _ in range(22): step(1000)
        vbus(0)
        for _ in range(20): step(1000)
        gauge.data[0x096c]=43521
        step(1000)
        gauge.data[0x096c]=43520
        for _ in range(20): step(1000)
        gauge.data[0x3d6c]=1
        step(1000)
        gauge.data[0x3d6c]=0
        for _ in range(20): step(1000)
        expect_off(1000)
        check_save()
        def press(bit,duration):
            for mask,ms in [(0,1),(0,30),(bit,1),(bit,30),(0,duration),(0,30)]:
                cpu.mem_write(0x40160050,pack('<I',0x1600000^mask))
                step(ms)
        red,green=1<<23,1<<25
        def led():
            return ~unpack_from('<I',cpu.mem_read(0x40160000,4))[0]&(red|green)
        def inhibited():
            return bool(cpu.mem_read(0x50030000,1)[0]&4)

        assert all(call('GET_HOLD_SETTINGS').values())
        def panel(bits,locked=True):
            cpu.mem_write(0x40160050,pack('<I',0x1600000^bits^(4096 if locked else 0)))
            step(1)
            step(30)
        panel(0)
        assert event('HOLD_CHANGED')['enabled']
        for bit in (1<<21,1<<22,1<<24):
            panel(bit)
            step(800)
            panel(0)
            panel(bit)
            panel(0)
        state=call('GET_STATE')
        assert state['hold'] and state['charging_enabled'] and state['output']==1
        call('SET_HOLD_SETTINGS',True,True,True,False,True,True)
        panel(1<<24)
        panel(0)
        assert not event('CHARGING_ENABLED_CHANGED')['enabled']
        call('SET_HOLD_SETTINGS',*[True]*6)
        # Releasing HOLD before the blocked key must not toggle charging.
        panel(1<<24)
        panel(1<<24,False)
        panel(0,False)
        assert not event('HOLD_CHANGED')['enabled']
        assert not call('GET_STATE')['charging_enabled']
        restore()

        assert not call('SET_CHARGING',False)['enabled']
        assert not inhibited() and not call('GET_STATE')['charging_enabled']
        press(1<<24,80)
        assert event('CHARGING_ENABLED_CHANGED')['enabled']
        press(1<<24,80)
        assert not event('CHARGING_ENABLED_CHANGED')['enabled']
        vbus(1)
        step(10)
        assert inhibited()
        step(65000)
        assert inhibited()
        vbus(0)
        step(10)
        assert not inhibited()
        vbus(1)
        step(10)
        assert inhibited()
        assert call('SET_CHARGING',True)['enabled'] and not inhibited()
        restore()
        # Idle, including taper above the old Stock voltage threshold.
        vbus(1)
        gauge.data.update({0x096c:53632,0x0a6c:864})
        step(1000)
        assert led()==red
        call('SET_LED_SETTINGS',0,0,0,False,False,2)
        step(100)
        assert not led() and not inhibited() and call('GET_STATE')['charging_enabled']
        press(1<<21,710)
        assert gauge.data[0x420]&7==5 and cpu.mem_read(0x50030000,1)[0]&0x98==0x88
        press(1<<21,710)
        client.open()
        call('SET_LED_SETTINGS',1,1,1,True,True,2)
        step(100)
        assert led()==red and not inhibited()
        gauge.data[0x0a6c]=0
        gauge.data[0x096c]=53312
        for _ in range(9):
            step(1000)
            assert not led()
        gauge.data[0x3d6c]=1
        step(1000)
        gauge.data[0x3d6c]=0
        gauge.data[0x0a6c]=0xffe8
        for _ in range(9):
            step(1000)
            assert not led()
        step(1000)
        assert led()==green
        gauge.data[0x096c]=51000
        step(1000)
        assert not led()
        gauge.data[0x0a6c]=2560
        step(1000)
        assert led()==red
        press(1<<24,80)
        assert inhibited() and not led()
        step(150)
        assert led()==green
        step(150)
        assert not led()
        press(1<<22,710)
        assert inhibited()
        press(1<<21,710)
        assert inhibited() and gauge.data[0x420]&7==5
        assert cpu.mem_read(0x50030000,1)[0]&0x98==0x80
        step(2100)
        assert gauge.data[0x420]&7==5 and cpu.mem_read(0x50030000,1)[0]&0x98==0x88
        press(1<<21,710)
        assert inhibited() and gauge.data[0x420]&7==7
        press(1<<24,80)
        assert not inhibited()
        for _ in range(4): step(150)
        step(1000)
        assert led()==red
        vbus(0)
        step(1)
        assert not led()
        restore()
        vbus(0)
        press(1<<21,710)
        assert cpu.mem_read(0x50030000,1)[0]&16
        call('SET_LED_SETTINGS',2,2,2,True,True,2)
        press(1<<22,80)
        assert not gauge.data[0x14a]&1
        def latches():
            return tuple(gauge.data[r] for r in (0x146,0x14a,0x142))
        outputs={}
        for route,bit in zip((2,3,0,1),(32,0,4,1)):
            press(1<<22,710)
            assert gauge.data[0x14a]&0x25==0x25^bit, (bit,gauge.data)
            assert bool(gauge.data[0x142]&4)==bool(bit)
            assert event('OUTPUT_CHANGED')['output']==route
            outputs[route]=latches()
        rejected(call,'SET_OUTPUT',4,status='INVALID_ARGUMENT')
        # Cover each directed pair once. Only the last write may select
        # the new output, and all three latches must match the button path.
        original_write=gauge.write
        trace=[]
        def capture(addr,value,size):
            original_write(addr,value,size)
            if addr==0x40050010 and gauge.reg[256]&65535 in (0x146,0x14a,0x142):
                trace.append(latches())
        with patch.object(gauge,'write',capture):
            for route in (2,3,0,1,3,2,0,3,1,0,2,1):
                before=latches()
                trace.clear()
                assert call('SET_OUTPUT',route)['output']==route
                assert trace[-1]==outputs[route]==latches(),(route,trace)
                for state in trace[:-1]:
                    _,b,c=state
                    assert state==before or (b&0x25==0x25 and c&4), (route,trace)
                trace.clear()
                assert call('SET_OUTPUT',route)['output']==route and not trace
        assert call('GET_STATE')['output']==1
        # A bad expander readback leaves the output muted. The previous
        # route number is still the last completed one, not a new success.
        def wrong_latch(addr,value,size):
            if addr==0x40050010 and gauge.reg[256]&65535==0x14a:
                gauge.reg[256]^=1<<16
            original_write(addr,value,size)
        with patch.object(gauge,'write',wrong_latch):
            rejected(call,'SET_OUTPUT',2)
        assert call('GET_STATE')['output']==1
        rejected(call,'SET_VOLUME',11)
        writes=gauge.ops['W4A']
        assert call('SET_OUTPUT',1)['output']==1
        assert gauge.ops['W4A']>writes and latches()==outputs[1]
        assert call('SET_OUTPUT',2)['output']==2
        assert call('SET_OUTPUT',1)['output']==1
        vbus(1)
        gauge.data.update({0x0a6c:2560,0x4d6c:0xfffe})
        press(1<<21,710)
        assert gauge.data[0x420]&7==5 and cpu.mem_read(0x50030000,1)[0]&0x98==0x80
        pins=cpu.mem_read(0x50030000,8)
        step(10000)
        for _ in range(125): step(80)
        gauge.data.update({0x0a6c:0xfb00,0x4d6c:1})
        press(1<<24,80)
        assert inhibited() and gauge.data[0x420]&7==5
        for color in (green,0):
            step(150)
            assert led()==color
        step(10000)
        assert inhibited() and not led()
        press(1<<24,80)
        assert not inhibited()
        for color in (green,0,green,0):
            step(150)
            assert led()==color
        press(1<<24,80)
        assert inhibited()
        gauge.data[0x3d6c]=1
        step(10000)
        assert inhibited()
        gauge.data[0x3d6c]=0
        press(1<<24,80)
        assert not inhibited()
        press(1<<24,710)
        assert cpu.mem_read(0x50030000,8)==pins and gauge.data[0x420]&7==5
        press(1<<21,710)
        assert gauge.data[0x420]&7==7 and cpu.mem_read(0x50030000,1)[0]&0x98==0x18

        client.open()
        assert call('GET_STATE')['charging_enabled']
        restore()

    # GPIO0 B7/C3 are source pins, not part of the preboot LED invariant.
    with patch.object(catalog_ota,'LEDS',catalog_ota.LEDS|0x88000):
        power_scenarios()

    from tests.player_library import scan_pll
    scan_pll(cpu)
    call('SET_LED_SETTINGS',1,1,1,True,False,2)
    assert call('REBUILD_LIBRARY')=={}
    assert gauge.data[0x146]&1
    assert call('CANCEL_LIBRARY_REBUILD')=={}
    call('SET_LED_SETTINGS',1,1,1,True,True,2)
    assert call('REBUILD_LIBRARY')=={}
    assert not gauge.data[0x146]&1
    for _ in range(120):
        status=call('GET_STATE')
        if status['library_stage'] in (0,6):
            break
    assert status['library_stage']==0 and status['library_version'],status
    assert gauge.data[0x146]&1
    assert call('GET_LIBRARY_INFO')['track_count']>=1
    assert call('GET_TRACK_INFO',[1])['tracks'][0]['track_id']==1

    # Execute both decoder cores and drive the same player through UART2.
    root=0x0fffffef if slot else 2
    assert invoke('native_prepare',root,2)==6
    # A mismatched codec must not start a worker or consume the open file.
    assert invoke('decoder_begin',0,0)==0
    assert invoke('decoder_begin',255,0)==0
    invoke('native_close',0,0)

    def remount_session():
        invoke('volume_restore',0,0)
        invoke('card_remount',0,0)
        invoke('restore_media',0,0)
    mmc.remount_session=remount_session
    mmc.file_seek=symbols['music_file_seek'] & ~1
    with patch.object(catalog_ota,'LEDS',catalog_ota.LEDS|0x88000):
        audio_trial(cpu,call,gauge,root,mmc,poll,audio_pump,interrupt,invoke,event,
                    slot,symbols['status']+16,symbols['current_log']+192*12)

    # The next boot reads both alternating pages. Preserve the predecessor's
    # sectors and verify the checksum of each newly written settings page.
    assert call('SET_VOLUME',12)['volume']==12
    if not slot:
        assert call('SET_GAIN',1)['gain']==1
    assert call('GET_BATTERY')['fstat']==0
    check_journal(cpu,symbols,call)
    cpu.mem_write(0x40160050,pack('<I',0x800))
    mmc.ticks+=1000
    poll()
    assert call('GET_STATE')['card']==0
    power_reset()
    mmc.settings={k:store[k] for k in (0x22004,0x22005)}
    for page in mmc.settings.values():
        assert page[:4]==b'HAP1' and crc32(page[:508])==unpack_from('<I',page,508)[0]
    latest=max(mmc.settings.values(),key=lambda p:unpack_from('<I',p,4)[0])
    assert latest[8+31]==12
    assert stages(retained())[-2:]==['power_release','reset_request']
    power=decode(retained())
    assert power['kind']=='retained checkpoint'
    final=power['uart2']['samples']['power']
    assert int(final['polled_usr_or'],16)&8 and final['tx_bytes_mod65536']>0
    assert power['uart2']['rx_bytes']>29
    return dict(firmware_version=version,firmware_crc=crc,installation_id=installation,
                ota_bytes=mmc.ota_size, ota='delta' if slot else 'full',
                power_down=['POWER','POWER_OFF','sleep','low VCell'],
                reboot=['battery','USB','USB removed after ACK','staged on battery','gauge recheck'],
                output_cycle=[2,3,0,1],usb_return=True,usb_cycles=mmc.usb_cycles,
                busy_recovery=bool(slot),radio_battery=True,radio_audio=mmc.radio_formats,
                api_version=1,api=mmc.api,frames=dict(t.stats),
                wheel_steps=[1,-1],hold_mask=True,power_play_pause=True,
                cpu_mhz=144 if slot else 72,sd_cmd18=mmc.audio_sd.commands.count(18))
