"""Playlists, settings and restart through the production ARM dispatcher."""
from struct import pack, unpack_from
from zlib import crc32

from tests.player_library import Board, fixture, BUFFER, CATALOG
from tools.player import api


JOURNAL = (7456-16)*2048


class Player(Board):
    def read(self, lba):
        if 0xe7e000 <= lba < 0xe80000:
            return self.store.get(lba,bytes(512))
        if JOURNAL <= lba < JOURNAL+32768:
            return self.store.get(lba,bytes(512))
        if lba >= CATALOG:
            return super().read(lba)
        assert 0x22002 <= lba <= 0x22007 or 0x28030 <= lba < 0x30000, hex(lba)
        return self.store.get(lba,bytes(512))

    def write(self, lba, data):
        if JOURNAL <= lba < JOURNAL+32768:
            assert len(data)==512
            if self.failure!='index' or lba>=JOURNAL+16:
                self.store[lba]=bytes(data)
            return
        if lba >= CATALOG:
            return super().write(lba,data)
        assert 0x22004 <= lba <= 0x22005 or 0x28030 <= lba < 0x30000, hex(lba)
        assert len(data)==512
        if self.failure != 'settings' or lba >= 0x28030:
            self.store[lba]=bytes(data)

    def get(self, offset, n):
        if n>54:
            assert not offset
            return self.data(n)
        return super().get(offset,n)

    def request(self, name, *args, status=0):
        raw=api.request(name,*args)
        self.begin_command(raw)
        if name=='GET_QUEUE' and not self.reply:
            self.finish_queue()
        result=self.response(raw[0],status)
        if not status:
            return api.response(name,raw[:1]+b'\0'+result)

    def finish_queue(self):
        for _ in range(api.QUEUE_LIMIT):
            before=len(self.mmc.commands)
            self.call('queue_step')
            assert self.mmc.commands[before:] in ([],[17])
            if self.reply: return
        raise AssertionError("Queue page did not finish")

    def changed(self):
        return [api.event(e)[1] for e in self.events if e[0]==0x8e]

    def start(self, card):
        self.insert(card)
        self.call('volume_restore')
        self.call('card_remount')
        self.call('restore_media')


def faults(symbols,segment):
    p=Player(symbols,segment)
    retained=0x0301dc00
    p.cpu.mem_write(0x0301de10,pack('<I',77))
    for tick in range(34):
        body=pack('<9I',0x31474c4a,77,0,0,3,5,123,1,tick).ljust(508,b'\0')
        record=body+pack('<I',crc32(body))
        p.cpu.mem_write(retained,record)
        if tick==0:
            p.failure='index'
            p.call('archive_fault')
            assert p.request('GET_DIAGNOSTICS',2)['data']==b''
            assert p.cpu.mem_read(retained,512)==record
            p.failure=None
        p.call('archive_fault')
        assert not any(p.cpu.mem_read(retained,4))
    report=p.request('GET_DIAGNOSTICS',2)['data']
    assert len(report)==32*512
    assert [unpack_from('<I',report,i*512+32)[0] for i in range(32)]==list(range(33,1,-1))
    p.store[JOURNAL+16+33]=bytes(512)
    p.request('GET_DIAGNOSTICS',2,status=3)


def journal_samples(symbols,segment):
    from tools.diagnostics import journal as jdec
    p=Player(symbols,segment)
    p.cpu.mem_write(0x0301de10,pack('<I',77))
    p.cpu.mem_write(symbols['logging'],b'\1')
    p.cpu.mem_write(symbols['current_log']+10924-8,pack('<II',10924,0x35474f4c))
    p.cpu.mem_write(symbols['current_log']+192*12+542*14+512,pack('<8I',0x31474c4a,77,0,0,4,5,123,1))
    # Archive one fault first, then flush 24 logged events with a synced UTC clock.
    body=pack('<9I',0x31474c4a,77,0,0,3,5,123,1,99).ljust(508,b'\0')
    p.cpu.mem_write(0x0301dc00,body+pack('<I',crc32(body)))
    p.call('archive_fault')
    p.request('SET_TIME',1767225600)
    for i in range(24):
        p.call('native_log',1,0,i+1)
    # Seed an old valid journal sector from a previous installation ID at data slot 1.
    old=pack('<9I',0x31474c4a,102827693,1,0,2,1,999,0,1).ljust(508,b'\0')
    p.store[JOURNAL+16+1]=old+pack('<I',crc32(old))
    diag_addr=symbols['usb_services']
    before=bytes(p.cpu.mem_read(diag_addr,1024))
    p.call('journal_poll',1)
    p.call('journal_poll',6000)
    assert bytes(p.cpu.mem_read(diag_addr,1024))==before
    # Read J_SAMPLE pages back over GET_DIAGNOSTICS(3).
    samples=p.request('GET_DIAGNOSTICS',3)['data']
    assert len(samples)==512
    decoded=jdec.decode(samples)
    assert decoded['kind']=='checkpoint'
    assert decoded['sequence']==2
    assert decoded['utc']==1767225606
    assert decoded['ref_ms']==6000
    assert len(decoded['events'])==24
    # Fault chain must remain intact across interleaved J_SAMPLE writes.
    report=p.request('GET_DIAGNOSTICS',2)['data']
    assert len(report)==512
    assert unpack_from('<I',report,32)[0]==99


def check_restart(symbols,segment,store,card):
    def restart(pages):
        trial=Player(symbols,segment)
        trial.store=pages.copy()
        trial.start(card)
        return trial

    p=restart(store)
    # The previous firmware zeroed the reserved bytes. Its unchanged
    # prefix must still load, including the queue and LED settings.
    initial=p.request('GET_PLAYBACK_SETTINGS')
    assert initial['idle_delay_seconds']==10
    snapshot=p.request('GET_QUEUE',0,64)
    for delay in (0,3600,65535,10):
        opts=dict(initial,idle_delay_seconds=delay)
        assert p.request('SET_PLAYBACK_SETTINGS',opts)==opts
        p=restart(p.store)
        assert p.request('GET_PLAYBACK_SETTINGS')==opts
        assert p.request('GET_QUEUE',0,64)==snapshot
    p.failure='settings'
    raw=api.request('SET_PLAYBACK_SETTINGS',3,10,10,True,0)
    p.begin_command(raw)
    assert p.reply==9 and p.call('api_read',BUFFER,0,9)
    assert bytes(p.cpu.mem_read(BUFFER,9))==raw[:1]+b'\x03'+api.request('SET_PLAYBACK_SETTINGS',initial)[1:]
    assert p.request('GET_PLAYBACK_SETTINGS')==initial
    assert restart(p.store).request('GET_PLAYBACK_SETTINGS')==initial
    p.failure=None
    leds=p.request('SET_LED_SETTINGS',0,2,1,False,True,5)
    assert restart(p.store).request('GET_LED_SETTINGS')==leds
    assert p.request('GET_DAC_MODE')==dict(mode=0)
    for mode in (1,2,0):
        assert p.request('SET_DAC_MODE',mode)==dict(mode=mode)
        reboot=restart(p.store)
        assert reboot.request('GET_DAC_MODE')==dict(mode=mode)
        assert reboot.request('GET_QUEUE',0,64)==snapshot
        assert reboot.request('GET_LED_SETTINGS')==leds
        assert reboot.request('GET_PLAYBACK_SETTINGS')==initial
    p.failure='settings'
    p.begin_command(api.request('SET_DAC_MODE',2))
    assert p.reply==3 and p.call('api_read',BUFFER,0,3)
    assert bytes(p.cpu.mem_read(BUFFER,3))==bytes([0x36,3,0])
    assert p.request('GET_DAC_MODE')==restart(p.store).request('GET_DAC_MODE')==dict(mode=0)
    p.failure='settings'
    raw=api.request('SET_LED_SETTINGS',2,1,1,True,False,3)
    p.begin_command(raw)
    assert p.reply==8 and p.call('api_read',BUFFER,0,8)
    assert bytes(p.cpu.mem_read(BUFFER,8))==raw[:1]+b'\x03'+api.request('SET_LED_SETTINGS',leds)[1:]
    for player in (p,restart(p.store)):
        assert player.request('GET_LED_SETTINGS')==leds

    # A transient verification failure must not make settings appear
    # rejected while a restart would activate them.
    p=restart(store)
    settings=lambda lba,data:lba in (0x22004,0x22005)
    p.request('SET_AUTO_POWER_OFF',20)
    with p.fail_reads(settings):
        assert p.request('SET_AUTO_POWER_OFF',37)=={'minutes':37}
    for player in (p,restart(p.store)):
        assert player.request('GET_AUTO_POWER_OFF')=={'minutes':37}
    p.request('SET_STARTUP_SETTINGS',0,8,15,0,1,2,True)
    assert p.call('session_save')
    with p.fail_reads(settings):
        p.request('PLAY',[(7,8)],0,False,0)
    assert p.call('session_save')
    for player in (p,restart(p.store)):
        assert player.request('GET_QUEUE',0,2)==dict(total=2,cursor=0,tracks=[7,8])
        assert player.request('GET_STATE')['playback']==2  # no music DMA yet
    # Neither read can confirm the write. A subsequent save of the
    # unchanged session must still supersede the rejected PLAY on disk.
    with p.fail_reads(settings,2):
        p.request('PLAY',[(11,12)],0,False,0,status=3)
    assert p.call('session_save')
    assert restart(p.store).request('GET_QUEUE',0,2)==dict(total=2,cursor=0,tracks=[7,8])
    # If verification really differs, a reread must not turn it into OK.
    p.failure='settings'
    with p.fail_reads(settings):
        p.request('PLAY',[(9,12)],0,False,0,status=3)
    p.failure=None
    assert p.call('session_save')
    assert restart(p.store).request('GET_QUEUE',0,64)==p.request('GET_QUEUE',0,64)

    p=restart(store)
    call=p.request
    # Only one position has a different ID. It lives on the second
    # range page, as does the selected first entry.
    ranges=[(1,1)]*63+[(2,2),(1,1)]
    call('PLAY',ranges,64,True,2)
    call('PAUSE')
    order=call('GET_QUEUE',0,64)['tracks']+call('GET_QUEUE',64,64)['tracks']
    assert order==[1,2]+[1]*63
    midpoint=len(ranges)//2
    for pos in range(len(ranges)):
        current=call('GET_QUEUE',pos,1)
        assert current==dict(total=65,cursor=pos,tracks=[order[pos]])
        assert call('GET_STATE')['track_id']==order[pos]
        if pos==midpoint:
            assert p.call('session_save')
            restored=restart(p.store)
            assert restored.changed()==[dict(total=65,cursor=pos)]
            assert restored.request('GET_STATE')['playback']==2
        if pos>=midpoint:
            assert restored.request('GET_QUEUE',pos,1)==current
            restored.request('NEXT')
        call('NEXT')
    assert call('GET_QUEUE',0,0)['cursor']==0
    call('SET_SHUFFLE',False)
    assert call('GET_QUEUE',0,0)['cursor']==64
    call('NEXT')
    assert call('GET_QUEUE',0,0)['cursor']==0

    for mode in (0,1,2):
        for auto in (False,True):
            call('SET_STARTUP_SETTINGS',0,8,15,0,1,mode,auto)
            for playback in (0,1,2):
                call('PLAY',[(11,5),(21,26)],3,False,0)
                if playback==0: call('STOP')
                if playback==2: call('PAUSE')
                assert p.call('session_save')
                boot=restart(p.store)
                state=boot.request('GET_STATE')
                queue=boot.request('GET_QUEUE',0,64)
                if not mode:
                    assert not queue['total'] and not state['playback'] and not state['track_id']
                else:
                    assert queue==call('GET_QUEUE',0,64) and state['track_id']==8
                    assert state['playback']==(2 if playback else 0)


def check_cycles(p):
    call=p.request
    natural,broken=2,3
    call('PLAY',[(1,71)],54,True,2)
    page=call('GET_QUEUE',0,64)
    assert page['tracks'][0]==55 and page['cursor']==0
    call('PREV')
    p.events.clear()
    call('SET_REPEAT',1)
    assert p.call('advance',natural)
    assert call('GET_QUEUE',0,0)['cursor']==70
    call('SET_REPEAT',2)
    assert p.call('advance',broken)
    assert call('GET_QUEUE',0,64)==page
    call('SET_PLAYBACK_SETTINGS',0,5,10,False,10)
    call('PREV')
    assert p.call('advance',natural)
    assert call('GET_QUEUE',0,64)==page and not p.changed()

    # A cycle change restarts a partial page. Once published, a repair
    # must return exactly the same bytes even if the order changes again.
    call('PREV')
    call('SET_PLAYBACK_SETTINGS',0,5,10,True,10)
    p.begin_command(api.request('GET_QUEUE',0,64))
    for _ in range(10): p.call('queue_step')
    assert not p.reply and p.call('advance',natural)
    assert p.changed()==[dict(total=71,cursor=0)]
    p.finish_queue()
    raw=p.response(6,0)
    current=api.response('GET_QUEUE',b'\x06\0'+raw)
    assert current['cursor']==0 and current['tracks'][0]==call('GET_STATE')['track_id']
    assert call('GET_QUEUE',0,64)==current
    p.call('button',7)  # Physical TOGGLE_SHUFFLE action.
    assert api.event(p.events[-1])==('SHUFFLE_CHANGED',dict(enabled=False))
    assert p.changed()[-1]==dict(total=71,cursor=current['tracks'][0]-1)
    assert p.get(0,len(raw))==raw
    assert call('GET_QUEUE',0,64)['tracks']==list(range(1,65))

    # Even a new cycle selecting the same occurrence invalidates the order.
    call('PLAY',[(7,7)],0,True,2)
    p.events.clear()
    assert p.call('advance',natural)
    assert p.changed()==[dict(total=1,cursor=0)]
    assert [e[0] for e in p.events]==[0x8e,0x81]

    p.begin_command(api.request('GET_QUEUE',0,1))
    p.call('api_cancel')
    p.call('queue_step')
    assert not p.reply


def check(symbols,segment):
    from tests import native_i2c
    i2c = native_i2c.check(lambda: Player(symbols, segment))
    faults(symbols,segment)
    journal_samples(symbols,segment)
    p=Player(symbols,segment)
    card,_=fixture(False)
    p.start(card)
    call=p.request
    state=lambda: call('GET_STATE')
    queue=lambda offset=0,limit=64: call('GET_QUEUE',offset,limit)
    assert state()['volume']==0 and state()['card']==1
    assert tuple(call('GET_BUTTONS').values())==(4,11,3,12,9,0,10,0,1)
    assert tuple(call('GET_HOLD_SETTINGS').values())==(True,)*6
    assert tuple(call('GET_PLAYBACK_SETTINGS').values())==(3,10,10,True,10)
    assert tuple(call('GET_STARTUP_SETTINGS').values())==(0,15,15,255,1,2,False)
    assert call('GET_AUTO_POWER_OFF')=={'minutes':15}
    call('REBUILD_LIBRARY')
    call('RESUME',status=3)
    call('PLAY_INDEX',0,status=3)
    call('PLAY',[(1,1)],0,False,0,status=3)
    p.finish()
    version=state()['library_version']
    empty=dict(total=0,cursor=0,tracks=[])
    assert version and queue()==empty
    ranges=[(5,2),(4,4),(1,3)]
    ids=[5,4,3,2,4,1,2,3]
    p.events.clear()
    call('PLAY',ranges,1,False,0)
    assert p.changed()==[dict(total=8,cursor=1)]
    assert queue()==dict(total=8,cursor=1,tracks=ids)
    assert queue(3,3)==dict(total=8,cursor=1,tracks=[2,4,1])
    assert queue(7)==dict(total=8,cursor=1,tracks=[3])
    for args in ((0,0),(8,1),(0xffffffff,64)):
        assert queue(*args)==dict(total=8,cursor=1,tracks=[])
    call('GET_QUEUE',0,65,status=2)
    p.events.clear()
    assert state()['track_id']==4 and state()['playback']==2
    call('PAUSE')
    # The fixture has FLAC tags only. Successful and interrupted seeks
    # run against a real WAV in native_pcm, through the UART scheduler.
    assert state()['playback']==2
    call('SEEK',3,9999)
    call('SEEK',4,2001,status=2)
    assert state()['position_ms']==0
    call('SET_PLAYBACK_SETTINGS',1,5,10,True,10)
    call('PREV')
    assert queue()['cursor']==0 and state()['playback']==2
    call('STOP')
    call('NEXT')
    assert state()['track_id']==4 and not state()['playback']
    for args in (([],0,False,0), ([(0,1)],0,False,0), ([(72,1)],0,False,0),
                 (ranges,8,False,0), (ranges,1,False,3)):
        call('PLAY',*args,status=2)
        assert queue()==dict(total=8,cursor=1,tracks=ids)
    call('SET_REPEAT',2)
    call('PLAY_INDEX',7)
    call('NEXT')
    assert state()['track_id']==5 and queue()['cursor']==0
    call('PREV')
    assert queue()['cursor']==7 and not p.changed()
    call('SET_SHUFFLE',True)
    assert p.changed()==[dict(total=8,cursor=0)]
    p.events.clear()
    shuffled=queue()['tracks']
    assert shuffled[0]==3 and shuffled[1]!=3 and sorted(shuffled)==sorted(ids)
    for i,track in enumerate(shuffled):
        assert queue()==dict(total=8,cursor=i,tracks=shuffled)
        assert state()['track_id']==track
        call('SET_SHUFFLE',True)
        call('NEXT')
        assert api.event(p.events[-1])==('TRACK_CHANGED', dict(track_id=shuffled[(i+1)%8],queue_index=(i+1)%8))
    for i in (4,4,3,0):
        call('PLAY_INDEX',i)
        assert queue()==dict(total=8,cursor=i,tracks=shuffled)
        assert state()['track_id']==shuffled[i]
    call('PLAY_INDEX',8,status=2)
    assert queue()['cursor']==0 and not p.changed()
    call('SET_SHUFFLE',False)
    assert p.changed()==[dict(total=8,cursor=7)]
    assert queue()['tracks']==ids
    call('NEXT')
    assert queue()['cursor']==0
    call('STOP')
    check_cycles(p)
    # Variable-length spans, several eMMC pages and a cursor beyond 16 bits.
    many=[(71,1),(2,2)]*1018+[(5,7)]
    ids=(list(range(71,0,-1))+[2])*1018+[5,6,7]
    call('PLAY',many,65536,False,1)
    expected=dict(total=len(ids),cursor=65536,tracks=ids[65536:65600])
    assert queue(65536)==expected
    assert queue(len(ids)-5)['tracks']==ids[-5:]
    with p.fail_reads(lambda lba,data:0x28030<=lba<0x30000):
        call('GET_QUEUE',65536,64,status=3)
    assert queue(65536)==expected
    call('SET_SHUFFLE',True)
    reads=len(p.mmc.commands)
    chosen=queue(65536)
    reads=len(p.mmc.commands)-reads
    assert 0<reads<=64 and len(chosen['tracks'])==64
    call('PLAY_INDEX',65536)
    assert state()['track_id']==chosen['tracks'][0] and queue(65536)['cursor']==65536
    call('PLAY_INDEX',0)
    call('SET_SHUFFLE',False)
    assert queue(65536)==expected
    call('PAUSE')
    call('SET_AUTO_POWER_OFF',37)
    call('SET_HOLD_SETTINGS',True,False,True,False,True,False)
    assert p.call('session_save')
    # A broken replacement must not affect the selected queue or session.
    p.events.clear()
    call('PLAY',[(7,7)]*len(many)+[(73,1)],5,False,2,status=2)
    assert queue(65536)==expected and not p.changed()
    p.failure='settings'
    call('PLAY',ranges,0,False,0,status=3)
    assert queue(65536)==expected and not p.changed()
    p.failure=None
    restored=Player(symbols,segment)
    restored.store=p.store
    restored.start(card)
    assert restored.request('GET_QUEUE',65536,64)==expected
    old=restored.request('GET_STATE')
    assert old['playback']==2 and old['position_ms']==0 and old['library_version']==version
    assert restored.request('GET_AUTO_POWER_OFF')=={'minutes':37}
    assert restored.request('GET_HOLD_SETTINGS')==call('GET_HOLD_SETTINGS')
    call('REBUILD_LIBRARY')
    call('CANCEL_LIBRARY_REBUILD')
    assert state()['playback']==0 and queue(65536)==expected and not p.changed()
    call('REBUILD_LIBRARY')
    p.finish()
    assert state()['library_version']!=version and queue()==empty
    assert p.changed()==[dict(total=0,cursor=0)]
    check_restart(symbols,segment,p.store,card)
    call('PLAY',ranges,4,True,2)
    p.insert(None)
    p.step()
    assert not state()['playback'] and not state()['track_id'] and queue()==empty
    assert p.changed()[-1]==dict(total=0,cursor=0)
    assert p.events[-1]==b'\x8a'+bytes(6)
    return dict(ranges=len(many), shuffle_order=shuffled, restored_ms=old['position_ms'], card_removed=True,
                shuffled_page_reads=reads,i2c=i2c)
