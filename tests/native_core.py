"""Exercise the linked Native segment on a virtual board, including rollback."""
from struct import pack, unpack, unpack_from
from zlib import crc32
from tests.catalog_ota import arm, boot, Disk, uc
from tests import native_reference as reference
from tools import full_ota as wire
from tools.build import ota


BOOT = 0x0301de00


def stock_clock(mhz, bb_mhz=48, *, timing=False):
    """Run Stock clock planning and CRU writes for the requested CPU and BB rates."""
    from tools.build import build
    ref=uc.Uc(uc.UC_ARCH_ARM,uc.UC_MODE_THUMB|uc.UC_MODE_MCLASS)
    ref.mem_map(0x03000000,0x90000)
    ref.mem_write(0x03060000,build.load_stock()[0x2f7b8:0x58034])
    ref.mem_map(0x40180000,4096)
    ref.mem_write(0x40180010,pack('<I',1))
    # Keep the Stock GRF helper live. Stub voltage and delay calls and supply lock.
    ref.mem_map(0x50010000,4096)
    for pc in (0x3065bd8,0x3065584,0x3068ecc,0x3068f18):
        ref.mem_write(pc,bytes.fromhex('7047'))
    def lock(u,k,a,n,v,d):
        u.mem_write(a,pack('<I',1024))
    ref.hook_add(uc.UC_HOOK_MEM_READ,lock,begin=0x40180004,end=0x40180004)
    writes=[]
    if timing:
        ref.hook_add(uc.UC_HOOK_MEM_WRITE,lambda u,k,a,n,v,d:writes.append((a,v)),
                     begin=0x500100c4,end=0x500100c4)
    ref.hook_add(uc.UC_HOOK_MEM_WRITE,lambda u,k,a,n,v,d:writes.append((a,v)),
                 begin=0x40180000,end=0x40180018)
    hz=mhz*1000000
    bb=bb_mhz*1000000
    ref.mem_write(0x3030000,pack('<7I',0,2*hz,hz,hz,hz,bb,bb))
    ref.reg_write(arm.UC_ARM_REG_R0,0x3030000)
    ref.reg_write(arm.UC_ARM_REG_R1,0x3005cc4)
    ref.reg_write(arm.UC_ARM_REG_SP,0x3050000)
    ref.emu_start(0x307dc9f,0x307defa,count=5000)
    assert ref.reg_read(arm.UC_ARM_REG_PC)==0x307defa
    return writes


def acceptance(factory, loader, packet, sym, segment, usb_bytes, disk, *, staged=None, boot_only=False, sdsc=None, delivery=None):
    base, data, size = segment
    from tests import catalog_ota
    from tests.fatfs import media
    from unittest.mock import patch
    model = catalog_ota.machine_model
    rebooting = False
    interrupted = Disk(factory)
    pmu = bytearray(0xd000)
    received = []
    def trial(card=packet, restart=False):
        nonlocal rebooting
        rebooting = restart
        def board(*a, **kw):
            cpu, sd, mmc, sp, pc = model(*a, **kw)
            cpu.mem_write(0x03092000,bytes(pmu))
            if sdsc:
                # Keep the actual installer volume through Native's FatFs mount.
                sd.storage[2048][82:90] = b'FAT32   '
                sd.img_entry = next((sector, i) for sector, block in sd.storage.items()
                                    for i in range(0, 512, 32)
                                    if block[i:i+12] == b'HM901RFWIMG ')
            def switch(u, *unused):
                if sdsc:
                    return
                from tests.music_files import cases
                from tests.fatfs import HEAP, TRACK
                sd.mode='ok'
                from collections import defaultdict
                sd.storage = defaultdict(lambda: bytes(512), media(bool(slot), True)[0])
                first = HEAP+35*(2048 if slot else 8)
                sample = next(data for ext,data,_ in cases() if ext=='flac')
                sd.storage[first] = sample.ljust(512,b'\0')
                for i in range(1,8):
                    sd.storage[first+i]=TRACK[512*i:512*i+512]
                sd.sd_capacity = 0x2000000
                sd.native_sd=True
                sd.reject_burst=False
                # CRU writes use the high half as a mask. I2S must not
                # deselect APLL, nor may eMMC writes clear the SD source.
                clocks={a:unpack('<I',u.mem_read(a,4))[0]&65535 for a in (0x40180010,0x40180030)}
                def clock_io(cpu,access,addr,size,value,ctx):
                    if access==uc.UC_MEM_READ:
                        cpu.mem_write(addr,pack('<I',clocks[addr]))
                        return
                    mask=value>>16
                    clocks[addr]=(clocks[addr]&~mask)|(value&mask)
                    if addr==0x40180030 and mask&0x9f:
                        sd.source=clocks[addr]&0x9f
                        if sd.source!=128:
                            assert sd.width==1 and sd.high and not sd.reg[4]
                            assert sd.source==(5 if slot else 2)
                for addr in clocks:
                    u.hook_add(uc.UC_HOOK_MEM_WRITE|uc.UC_HOOK_MEM_READ,clock_io,begin=addr,end=addr)
                mmc.audio_sd=sd
            mmc.insert_music = switch
            mmc.card = sd
            return cpu, sd, mmc, sp, pc
        with patch.object(catalog_ota, 'machine_model', board):
            return boot(factory, loader, disk, card, native_stop=entry & ~1, handoff=inspect, sdsc=sdsc)
    assert "resident_start" in loader
    entry = sym['native_entry']
    idle = sym['idle'] & ~1
    retained = 0x0301dc00
    result = {}
    slot = 0
    volume_pages={}

    def inspect(cpu, timer):
        def read(address, n=1):
            return unpack(f'<{n}I', cpu.mem_read(address, 4*n))

        def store(address, value):
            cpu.mem_write(address, pack('<I', value))

        def execute(start, end):
            cpu.emu_start(start | 1, end, count=50000000)
            pc = cpu.reg_read(arm.UC_ARM_REG_PC)
            assert pc == end, (hex(pc), hex(end))

        assert cpu.reg_read(arm.UC_ARM_REG_R0) == BOOT
        assert cpu.reg_read(arm.UC_ARM_REG_PRIMASK) == 1
        handoff = read(BOOT, 10)
        if not received and not rebooting:
            assert handoff[2:4] == wire.validate(packet)[1:]
        assert handoff[0:2] == (wire.MAGIC, slot) and handoff[6] == (0 if rebooting else ota.TRIAL)
        assert handoff[4] == unpack_from('<I', disk.io(wire.START), 12)[0] != 0
        assert cpu.mem_read(base, size) == data + bytes(size-len(data))
        assert base==0x03020000 and base+len(data)<=sym['native_state_end']==base+size
        assert sym['decoder_base']==0x03000000 and base+size<=0x03090000
        assert BOOT+512==sym['fault_stack']<sym['stack_bottom']<sym['stack_top']<=base
        # The decoder arena remains preboot-owned until ready() returns.
        cpu.mem_protect(0x03000000, 0x1d000, uc.UC_PROT_NONE)
        # Protect constants through the partial page preceding writable data.
        readonly = sym['native_readonly_end']-base
        cpu.mem_protect(base, readonly&~4095, uc.UC_PROT_READ|uc.UC_PROT_EXEC)
        if readonly&4095:
            def reject_write(cpu,access,address,width,value,context):
                raise AssertionError(f'Write to Native code or constants at {address:#x}')
            cpu.hook_add(uc.UC_HOOK_MEM_WRITE,reject_write,
                         begin=base+(readonly&~4095),end=base+readonly-1)
        end=(base+size+4095)&~4095
        if end<0x03090000: cpu.mem_protect(end,0x03090000-end,uc.UC_PROT_NONE)
        cpu.mem_protect(0x03090000,0x2000,uc.UC_PROT_NONE)
        cpu.mem_protect(0x0309f000,0x1000,uc.UC_PROT_NONE)
        assert cpu.mem_read(0x03092000,len(pmu)-512)==pmu[:-512]
        for reg,value in [(0x40180080,0x8000),(0x40180094,0x606),
                          (0x401800a0,0x20),(0x500100c4,1)]:
            store(reg,value)
        kicks = []
        cpu.hook_add(uc.UC_HOOK_MEM_WRITE, lambda u,a,p,n,v,d: kicks.append(v),
                     begin=0x4012000c, end=0x4012000c)
        cpu.mem_map(0x400c0000,4096)
        from tests.native_usb import Controller
        timer.usb=Controller(cpu)
        # Cover both cold-low and already asserted A4 on a warm handoff.
        store(0x50030000,(read(0x50030000)[0]&~16)|(slot<<4))
        if not slot and not rebooting and not received:
            # Even the entry checkpoint must stay out of a powered-down bank.
            ctx=cpu.context_save()
            saved=[(a,bytes(cpu.mem_read(a,n))) for a,n in
                   ((retained,0x2400),(base,size),(0xe000e000,4096))]
            store(0x50020080,5)
            cpu.mem_protect(0x03092000,len(pmu),uc.UC_PROT_NONE)
            execute(entry,sym['playback_clock'] & ~1)
            assert read(sym['logging'])==(0,)
            cpu.mem_protect(0x03092000,len(pmu),uc.UC_PROT_READ|uc.UC_PROT_WRITE)
            for a,b in saved: cpu.mem_write(a,b)
            cpu.context_restore(ctx)
            store(0x50020080,0)
        execute(entry,sym['playback_clock'] & ~1)
        assert read(sym['logging'])==(1,)
        def mhz(*values):
            return iter(x for value in values for x in (0xffffff,0xffffff-value*2000))
        locked=True
        def clock(cpu,access,a,n,v,d):
            if a==0xe000e018:
                store(a,next(samples))
            elif locked or (retry and read(0x40180000)[0]==0xffff106c):
                store(a,read(a)[0]|0x400)
        hooks=[cpu.hook_add(uc.UC_HOOK_MEM_READ,clock,begin=a,end=a) for a in (0x40180004,0xe000e018)]
        # Branch from the real pre-scheduler state, then restore it before
        # the full trials. TIMER0 remains independent of the PLL model.
        saved_clock=cpu.context_save()
        saved_cru=bytes(cpu.mem_read(0x40180000,32))
        saved_ticks=timer.ticks
        retry=False
        for rates,expected in [((24,144),6),((48,130,120),5),((48,130,110,96),4),
                               ((48,130,110,84,72),2),((48,130,110,84,88,24),3),((72,),0),((48,24),1)]:
            locked=expected!=1
            samples=mhz(*rates)
            cpu.reg_write(arm.UC_ARM_REG_LR,idle|1)
            execute(sym['playback_clock'],idle)
            assert read(sym['running_mhz'])[0]==rates[-1]
            assert read(sym['pll_result'])[0]==expected and next(samples,None) is None
            if expected==3:
                assert read(0x40180010,2)==(0x10000,0xffff0000)
            cpu.context_restore(saved_clock)
            cpu.mem_write(0x40180000,saved_cru)
            timer.ticks=saved_ticks
        result['clock_guard']=['24_to_144','retry_120','retry_96','retry_72','reject_all','72_unchanged','quad_timeout']
        locked=bool(slot)
        retry=True
        samples=mhz(48,144 if slot else 72)
        writes=[]
        trace_hook=cpu.hook_add(uc.UC_HOOK_MEM_WRITE,lambda u,k,a,n,v,d:writes.append((a,v)),
                                begin=0x40180000,end=0x40180018)
        execute(sym['playback_clock'], sym['audio_power_start'] & ~1)
        assert read(sym['initial_mhz'])==(48,) and next(samples,None) is None
        cpu.hook_del(trace_hook)
        expected=reference.clock(144, 144)
        if not slot:
            expected=expected[:-3]+reference.clock(120)[:-3]+reference.clock(96)[:-3]+reference.clock(72)
        assert writes==expected,(writes,expected)
        for hook in hooks: cpu.hook_del(hook)
        from tools.diagnostics.journal import decode as read_page
        assert [e['stage'] for e in read_page(bytes(cpu.mem_read(retained,512)))['events']
                if e['event']=='native_stage']=='entry timer_started keys_ready'.split()
        from tests.native_radio import power_fixture
        gauge,writes=power_fixture(cpu)
        timer.scan_read=lambda addr: disk.io(addr) if wire.START<=addr<wire.END else bytes(512)
        with patch.object(catalog_ota,'LEDS',catalog_ota.LEDS|0x88000):
            # Fork at the board entry. Simulate an output latch which ignores
            # the first bit set. No volume write or later power steps may run.
            state=cpu.context_save()
            saved=[(a,bytes(cpu.mem_read(a,n))) for a,n in
                   ((retained,0x2400),(0x03092000,0xd000),(base,size),(0x50030000,8),(0x40160000,8),
                    (0x50010000,256),(0x40180000,256))]
            previous_ticks=timer.ticks
            previous_kicks=len(kicks)
            original=gauge.write
            def stuck(addr,value,width):
                original(addr,value,width)
                if addr==0x40050010 and 0x0146 in gauge.data:
                    gauge.data[0x0146]=0
            initial_data=gauge.data.copy()
            with patch.object(gauge,'write',stuck):
                execute(sym['audio_power_start'],sym['radio_start'] & ~1)
            failure=read_page(bytes(cpu.mem_read(retained,512)))['events']
            assert any(e.get('failed_step')==1 for e in failure)
            assert any(e.get('requested')==2 and e.get('actual')==0 for e in failure)
            assert writes[-1]==0x020146 and not gauge.ops['W88']
            assert not cpu.mem_read(sym['powered'],1)[0]
            result['stuck_latch_rejected']=True
            def restore():
                for addr,data0 in saved:
                    cpu.mem_write(addr,data0)
                cpu.context_restore(state)
                timer.ticks=previous_ticks
                del kicks[previous_kicks:]
                gauge.data=initial_data.copy()
                gauge.ops.clear()
                writes.clear()
            restore()
            # Simulate the captured NACK followed by late STOP. Check both
            # persistent rejection and a device ready on the second attempt.
            read_bus=gauge.read
            pending=0
            def reject_selector(addr,value,width):
                nonlocal pending
                original(addr,value,width)
                if writes and writes[-1]==0x88 and gauge.ops['W88']<=rejects:
                    if addr==0x40050010:
                        gauge.reg[28]=64
                    elif addr==0x40050000 and value==0x11:
                        gauge.reg[28]=64
                        pending=3
            def delayed(addr,width):
                nonlocal pending
                if addr==0x4005001c and pending:
                    pending-=1
                    if not pending: gauge.reg[28]|=32
                return read_bus(addr,width)
            for rejects in (4,1):
                with patch.object(gauge,'write',reject_selector), patch.object(gauge,'read',delayed):
                    execute(sym['audio_power_start'],sym['radio_start'] & ~1)
                events=read_page(bytes(cpu.mem_read(retained,512)))['events']
                if rejects==4:
                    assert gauge.ops['W88']==4 and writes[-4:]==[0x88]*4
                    assert any(e.get('failed_step')==28 and not e['bus_blocked'] for e in events)
                    assert any(e.get('stop_seen') and e['nack'] for e in events)
                    assert any(e.get('first_stop_ipd')=='0x40' for e in events)
                else:
                    assert gauge.ops['W88']==4 and writes[-12:-8]==[0x88,0x88,0x970188,0x970288]
                    assert any(e.get('step')=='ready' for e in events)
                restore()
            result['late_stop_after_nack']=True
            # Reproduce IPD=45 at 88 only, then inject it at a normal I2C
            # device. The latter must still fail before the volume selector.
            def high_ninth(addr,value,width):
                original(addr,value,width)
                if addr==0x40050010 and writes[-1]&255==target:
                    gauge.reg[28]=0x45
            for target in (0x88,0x20):
                with patch.object(gauge,'write',high_ninth):
                    execute(sym['audio_power_start'],sym['radio_start'] & ~1)
                events=read_page(bytes(cpu.mem_read(retained,512)))['events']
                if target==0x88:
                    assert gauge.ops['W88']==3
                    assert any(e.get('step')=='ready' for e in events)
                    assert any(e.get('accepted') and e['nack'] for e in events)
                else:
                    assert not gauge.ops['W88'] and any(e['event']=='power_error' for e in events)
                restore()
            result['volume_high_ninth_bit']=True
            # Boot B with the settings actually saved during trial A.
            timer.settings=volume_pages.copy()
            timer.scan_read=lambda addr: disk.io(addr) if wire.START<=addr<wire.END else timer.settings.get(addr,bytes(512))
            execute(sym['audio_power_start'],sym['radio_start'] & ~1)
            if slot:
                assert writes[-3:]==[0x88,0xa90188,0xa90288], writes[-3:]
                assert writes[-9:-3]==[0x342,0xef0142]*3
                assert gauge.data[0x142]==0xef
                result['cold_gain_restore']='high'
                result['cold_volume_restore']=12
        if slot:
            # Inject lost LCR writes and corrupt DLL reads before SysTick.
            uart=0x400c0000
            ctx=cpu.context_save()
            saved=[(a,bytes(cpu.mem_read(a,n))) for a,n in
                   ((retained,0x2400),(0x03092000,0xd000),(base,size),(0x50030000,8),(uart,256),
                    (0x50010000,256),(0x40180000,256),(0xe000e010,12))]
            ticks,nk=timer.ticks,len(kicks)
            def inject(u,k,a,n,v,d):
                if k==uc.UC_MEM_WRITE:
                    if a==uart+0x88 and v==7: resets.append(v)
                    if a==uart: assert read(uart+12)==(0x83,)
                elif len(resets)<=failures and a==uart+offset:
                    store(a,0)
            hooks=[cpu.hook_add(uc.UC_HOOK_MEM_READ,clock,begin=a,end=a)
                   for a in (0x40180004,0xe000e018)]
            hooks.append(cpu.hook_add(uc.UC_HOOK_MEM_READ|uc.UC_HOOK_MEM_WRITE,
                                      inject,begin=uart,end=uart+0x88))
            for offset,failures in ((12,1),(0,1),(12,3),(12,5),(12,7),(12,9)):
                resets=[]
                steps=min(3,failures//2)
                rates=(144,120,96,72)
                rate=rates[steps]
                samples=mhz(*rates[1:steps+1])
                store(uart+0x7c,6)
                # Run UART fault forks as restarts with a cleared receipt.
                # Exercise the actual SysTick setup without publishing a slot.
                store(BOOT+24,0)
                with patch.object(catalog_ota,'LEDS',catalog_ota.LEDS|0x88000):
                    execute(sym['radio_start'],idle)
                store(BOOT+24,handoff[6])
                assert len(resets)==min(failures+1,9)
                assert read(0xe000e014)==(rate*1000-1,) and next(samples,None) is None
                events=read_page(bytes(cpu.mem_read(retained,512)))['events']
                init=next(e for e in events if e['event']=='uart_init')
                assert init['running_cpu_mhz']==rate and init['attempts']==len(resets)
                assert init['configured']==(failures<9) and init['fallback_requested']==(rate!=144)
                assert init['dlab_error']==(offset==12) and init['divisor_error']==(offset==0)
                assert read(0x50030000)[0]&16
                for a,b in saved: cpu.mem_write(a,b)
                cpu.context_restore(ctx)
                timer.ticks=ticks
                del kicks[nk:]
            for hook in hooks: cpu.hook_del(hook)
            result['uart_guard']=['lcr_retry','dll_retry','fallback_96','fallback_72','bounded_failure']
        trace = []
        initial = []
        edges = []
        def watch(u,k,a,n,v,d):
            if a==0x500100bc and not initial:
                initial.extend(read(0x50030000,2))
            if initial and a!=0x4012000c:
                trace.append((a,v))
                if a==0x50030000:
                    edges.append((timer.ticks,v,len(kicks)))
        hook = cpu.hook_add(uc.UC_HOOK_MEM_WRITE,watch,begin=0x40000000,end=0x50030fff)
        def delay(u,pc,size,ctx):
            trace.append(('delay_us',u.reg_read(arm.UC_ARM_REG_R0)))
        delay_pc = sym['delay_us'] & ~1
        wait_hook = cpu.hook_add(uc.UC_HOOK_CODE,delay,begin=delay_pc,end=delay_pc)
        # UART forks ran past the next stop address. Discard translated
        # blocks before moving the Unicorn exit from idle to confirm_startup.
        cpu.ctl_flush_tb()
        execute(sym['radio_start'],sym['confirm_startup'] & ~1)
        cpu.hook_del(hook)
        cpu.hook_del(wait_hook)
        lba = (wire.A,wire.B)[slot]
        if not rebooting:
            assert unpack_from('<I',disk.io(lba),16)[0]==ota.TRIAL
            interrupted.area[:]=disk.area
            interrupted.writes.clear()
        before=len(disk.writes)
        stage=disk.io(wire.STAGE)
        regions=[(0x03009000,0x7000,uc.UC_PROT_READ|uc.UC_PROT_EXEC),
                 (0x03005000,0x3000,uc.UC_PROT_READ|uc.UC_PROT_WRITE),
                 (0x03010000,0x4000,uc.UC_PROT_READ|uc.UC_PROT_WRITE)]
        for addr,n,mode in regions: cpu.mem_protect(addr,n,mode)
        # Replace the installation fixture only after the loader retires
        # its card file. Native mounts the card on its first scheduler turn.
        def insert(u, pc, width, context):
            # Reproduce the green latch inherited from a warm Preboot reset.
            store(0x40160000,(read(0x40160000)[0]|catalog_ota.RED)&~catalog_ota.GREEN)
            timer.insert_music(u)
        pc=sym['app_poll'] & ~1
        card_hook=cpu.hook_add(uc.UC_HOOK_CODE,insert,begin=pc,end=pc)
        with patch.object(catalog_ota,'LEDS',catalog_ota.LEDS|0x88000):
            execute(sym['confirm_startup'],idle)
        cpu.hook_del(card_hook)
        assert read(0x40160000)[0] & catalog_ota.LEDS == catalog_ota.LEDS
        assert read(0x40160004)[0] & catalog_ota.LEDS == catalog_ota.LEDS
        cpu.mem_protect(0x03000000,0x1e000,uc.UC_PROT_READ|uc.UC_PROT_WRITE)
        assert read(0x400e0010)==(1,)
        assert unpack_from('<I',disk.io(lba),16)[0]==ota.GOOD
        if (staged or received) and not rebooting:
            update=staged or received[-1]
            assert stage==update[:512] and handoff[2:4]==wire.validate(update)[1:]
            assert disk.writes[before:]==[lba,*range(wire.STAGE+1,wire.STAGE+len(update)//512),wire.STAGE,lba]
            pos=(wire.STAGE-wire.START)*512
            assert not any(disk.area[pos:pos+len(update)]) and not timer.card.writes
        else:
            assert disk.writes[before:]==([] if rebooting else [lba,lba])
            assert disk.io(wire.STAGE)==stage and bool(timer.card.writes) == (not rebooting and delivery != b'')
        assert not disk.io(lba)[60]
        handoff=handoff[:6]+(0,)+handoff[7:]
        assert read(BOOT,10)==handoff
        if sdsc:
            # Run the same periodic presence check that detects card changes.
            def invoke(name, arg=0):
                cpu.reg_write(arm.UC_ARM_REG_LR, idle | 1)
                cpu.reg_write(arm.UC_ARM_REG_R0, arg)
                execute(sym[name], idle)
            invoke('card_remount')
            commands = timer.card.commands
            start = len(commands)
            assert cpu.mem_read(sym['card_error'], 1) == b'\0'
            now = read(sym['status']+16)[0]
            for delay in (1000, 2000, 3000):
                invoke('library_poll', now + delay)
            assert commands[start:] == [13, 13, 13], commands[start:]
            sector, index = timer.card.img_entry
            assert timer.card.storage[sector][index] == 0xe5
        if boot_only:
            return
        expected = reference.startup(reference.vectors()['startup'], *initial)
        # Compare the Stock delay request to elapsed timer ticks between
        # actual GPIO writes. Virtual TIMER0 advances 1 ms per read.
        delay_tag, delay_us = expected.pop(-4)
        assert delay_tag=='delay_us' and delay_us==1000000
        for step in ((0x4018003c,0x003f0000),(0x400c0088,7)):
            expected.insert(expected.index(step)+1,('delay_us',1000))
        assert trace==expected,(trace,expected)
        low, high = edges
        assert low[1]==initial[0]&~16 and high[1]==initial[0]|16
        assert delay_us//1000<=high[0]-low[0]<=delay_us//1000+3 and high[2]-low[2]==200
        result['radio_reset_ms']=delay_us//1000
        assert read(0x50030000,2)==tuple(v|16 for v in initial)
        result['stock_radio_trace']=len(trace)
        from tests.native_audio import check_power
        check_power(writes[:-9] if slot else writes)
        assert read(0x50030000)[0]&0xcde==0xc5a
        assert read(0x40160000)[0]&0x88000==0x88000
        assert read(0xe000ed08) == (base,)
        vectors = read(base, 64)
        assert vectors[:2] == (sym['stack_top'], entry)
        assert vectors[15] == sym['wake'] and vectors[22]==sym['dma_irq']
        assert vectors[54]==sym['wheel_irq']
        assert vectors[42:44]==(sym['trap'],)*2
        assert vectors[40]==sym['radio_irq']
        assert set(vectors[2:15]+vectors[16:22]+vectors[23:40]+vectors[41:42]+vectors[44:54]+vectors[55:]) == {sym['trap']}
        assert read(0xe000e010, 3) == (7, 143999 if slot else 71999, 0)
        assert read(0x50030000)[0] & read(0x50030004)[0] & 64
        assert sym['stack_bottom'] <= cpu.reg_read(arm.UC_ARM_REG_SP) <= sym['stack_top']
        assert read(sym['status'], 8) == (0x31434e4c, handoff[2], handoff[3], slot, 1, 0, 2, 0)
        initial_kicks=len(kicks)
        assert initial_kicks>=202+480 and kicks==[0x76]*initial_kicks
        if rebooting or staged or len(received)==2: return

        # Unicorn has no automatic SysTick on this board. Execute the actual
        # vector between idle turns and preserve the interrupted registers.
        def interrupt(count, vector=15):
            ctx = cpu.context_save()
            cpu.reg_write(arm.UC_ARM_REG_PRIMASK, 0)
            for _ in range(count):
                cpu.reg_write(arm.UC_ARM_REG_LR, idle | 1)
                execute(vectors[vector], idle)
            cpu.context_restore(ctx)

        def resume():
            assert cpu.reg_read(arm.UC_ARM_REG_PRIMASK) == 1
            execute(cpu.reg_read(arm.UC_ARM_REG_LR), idle)

        # TIMER0 advances one millisecond per MMIO read, including the
        # idle accounting sample before WFI and the one on return.
        # Discovery reads one clock or curve sector per turn. Both native_read and
        # CMD17 service the watchdog in addition to the scheduler's kick.
        index_reads=[]
        scan_read=timer.scan_read
        def discovery_read(lba):
            if lba in (0x22006,0x22007) or 0xe80000<=lba<0xe88000:
                index_reads.append(lba)
            return scan_read(lba)
        timer.scan_read=discovery_read
        sample_ticks=(~read(sym['sample'])[0] & 0xffffffff)//24000
        timer.ticks = sample_ticks+999-2
        interrupt(3)
        resume()
        assert read(sym['status']+16, 4) == (1000, 3, 4, 1), read(sym['status']+16,4)
        assert index_reads==[0x22007],index_reads
        assert kicks == [0x76]*(initial_kicks+3),len(kicks)-initial_kicks
        # Cross both the 32-bit down-counter and the millisecond deadline.
        store(sym['status']+16, 0xfffffffe)
        store(sym['deadline'], 0xffffffff)
        store(sym['deadline']+4, 1)
        store(sym['deadline']+8, 0xffffffff)
        store(sym['sample'], 0xffffffff)
        timer.ticks = 1
        interrupt(1)
        resume()
        assert read(sym['status']+16, 4) == (1, 4, 6, 2), read(sym['status']+16,4)
        assert read(sym['deadline'], 2) == (2, 1001)
        assert index_reads==[0x22007,0xe80000],index_reads
        assert read(BOOT,9)==handoff[:9] and kicks == [0x76]*(initial_kicks+6)
        timer.scan_read=scan_read

        from tests.native_radio import check_radio
        result['exfat' if slot else 'fat32']=check_radio(cpu, timer, interrupt, resume, slot, disk, sym, gauge, usb_bytes)
        volume_pages.update(timer.settings)
        pmu[:]=cpu.mem_read(0x03092000,len(pmu))
        received.append(timer.staged)
        warm = bytes(cpu.mem_read(retained,512))
        assert unpack_from('<4I',warm,16)==(4,handoff[2],handoff[3],slot)
        # Inject a Cortex-M basic stack frame. Stop at the reset request.
        sp = sym['stack_top']-32
        frame = (1, 2, 3, 4, 12, entry, idle, 0x01000000)
        resets = []

        def reset(u, access, addr, width, value, ctx):
            resets.append(value)
            u.emu_stop()

        cpu.hook_add(uc.UC_HOOK_MEM_WRITE, reset, begin=0xe000ed0c, end=0xe000ed0c)
        if slot == 0:
            cpu.mem_write(sp, pack('<8I', *frame))
            cpu.reg_write(arm.UC_ARM_REG_SP, sp)
            cpu.reg_write(arm.UC_ARM_REG_LR, 0xfffffff9)
            cpu.reg_write(arm.UC_ARM_REG_IPSR, 3)
            cpu.emu_start(vectors[3], 0, count=100000)
        else:
            store(sym['guard'], 0)
            cpu.emu_start(cpu.reg_read(arm.UC_ARM_REG_LR), 0, count=100000)
        assert resets == [0x05fa0004]
        page = bytes(cpu.mem_read(retained, 512))
        fields = unpack('<128I', page)
        assert fields[:2] == (0x31474c4a, handoff[4])
        assert fields[4:8] == (3, handoff[2], handoff[3], slot)
        if slot == 0:
            assert fields[16:19] == (3, sp, 0xfffffff9) and fields[23:31] == frame
        else:
            assert fields[16] == 0 and not any(fields[23:31])
        # Verify retained event positions through the last committed sample.
        assert fields[14]>=24 and fields[15]==fields[14]-24
        assert [fields[i]&0xffffff for i in range(31,124,4)] == [
            j&0xffffff for j in range(fields[15]+1,fields[14]+1)]
        assert all(fields[i]>>24 in (0xfc,0xfd,0xfe) for i in range(31,124,4))
        assert any(fields[i]>>24==0xfc for i in range(31,124,4))
        assert crc32(page[:-4]) == fields[-1]
        result.update(sys_executable=False, systick_calls=4, watchdog_kicks_before_radio=edges[-1][2], startup_kicks=initial_kicks,
                      timer_wrap=True, fault='HardFault')
        result['diagnostic_stages']=18
        return warm if slot else page

    if staged:
        # A real update from the exact previous B application.
        original=bytes(disk.io(wire.B))
        trial(b'')
        assert disk.io(wire.B)==original
        pos=(wire.A+1-wire.START)*512
        assert disk.area[pos:pos+wire.SIZE]==wire.reconstruct(None,packet)[:-4]
        disk.writes.clear()
        trial(b'',True)
        assert not disk.writes
        def rollback(cpu,timer):
            assert unpack('<4I',cpu.mem_read(BOOT,16))==(wire.MAGIC,1,*unpack_from('<2I',original,8))
        old_entry=unpack_from('<I',disk.io(wire.B+1),16)[0]
        boot(factory,loader,interrupted,native_stop=old_entry & ~1,handoff=rollback)
        return dict(confirmed=True,slot='A',cold_restart=True,rollback='B')
    page = trial(packet if delivery is None else delivery)
    if boot_only:
        return dict(confirmed=True, slot='A')
    disk.writes.clear()
    saved_pages=volume_pages.copy()
    volume_pages.clear()
    trial(b'',True)
    volume_pages.update(saved_pages)
    assert not disk.writes
    # Failed first installation cannot boot an unconfirmed application.
    def rescue(cpu, timer):
        assert cpu.reg_read(arm.UC_ARM_REG_R0) == 6
    boot(factory, loader, interrupted, packet, retained=page, retained_addr=retained,
         native_stop=loader['stop'] & ~1, handoff=rescue)
    assert not interrupted.writes
    slot = 1
    # Reboot the exact full delivery sent from A, then the delta sent
    # from B. Each must reach the scheduler and clean its own stage.
    pos=(wire.STAGE-wire.START)*512
    disk.area[pos:pos+len(received[0])]=received[0]
    trial(b'')
    assert not any(wire.A <= lba < wire.B for lba in disk.writes)
    assert unpack_from('<I',interrupted.io(wire.B),16)[0]==ota.TRIAL
    def fallback(cpu,timer):
        assert unpack('<4I',cpu.mem_read(BOOT,16))==(wire.MAGIC,0,*wire.validate(packet)[1:])
    boot(factory,loader,interrupted,native_stop=entry & ~1,handoff=fallback)
    assert not interrupted.writes
    slot=0
    volume_pages.clear()
    disk.writes.clear()
    disk.area[pos:pos+len(received[1])]=received[1]
    trial(b'')
    assert not any(wire.B <= lba < wire.STAGE for lba in disk.writes)
    result.update(confirmed=True, cold_restart='no card', rollback=['card recovery','Native A'],
                  retained=True, stack_guard=True)
    return result
