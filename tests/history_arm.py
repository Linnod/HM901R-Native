"""Exercise the linked Native battery journal on sparse eMMC."""
from struct import pack, pack_into, unpack, unpack_from
from zlib import crc32
from tools.player import history
from tests.native_core import BOOT
from tests.native_radio import power_fixture
from tests.player_controls import Player
from tests.player_library import BUFFER

CLOCK=0x22006
START=0xe80000
HEALTH=START+24576
END=0xe88000
class Board(Player):
    def read(self,lba):
        assert (CLOCK<=lba<CLOCK+2 or START<=lba<END),hex(lba)
        return self.store.get(lba,bytes(512))
    def write(self,lba,data):
        assert (CLOCK<=lba<CLOCK+2 or START<=lba<END) and len(data)==512
        if self.failure==lba:
            data=data[:96]+bytes(416)
        self.store[lba]=bytes(data)
    def tick(self,n=1,step=5,close=False):
        for i in range(n):
            self.now+=step
            self.cpu.mem_write(self.sym['status']+16,pack('<I',self.now))
            self.regs_hw.update({reg<<8|0x6c:value for reg,value in self.regs.items()})
            self.call('history_poll',self.now,int(close))
    def info(self):
        return unpack('<4I2Q3I',self.command(0x37))
    def page(self,ring,pos):
        data=self.request('GET_BATTERY_HISTORY',ring,pos)['data']
        assert crc32(data[:508])==unpack_from('<I',data,508)[0]
        return data

def check(symbols,segment):
    def boot(store,installation=4567):
        p=Board(symbols,segment)
        p.store=store
        p.cpu.mem_write(BOOT+8,pack('<III',2,0xaabbccdd,installation))
        p.cpu.mem_map(0x50020000,4096)
        p.regs={6:18000,0xff:17000,9:52600,10:65536-900,11:65536-800,5:2400,0x4d:65510,
                0x3d:0,0:0,0x10:3500,0x23:3410,0x21:0x4039,0x17:1250}
        p.regs_hw=power_fixture(p.cpu)[0].data
        return p
    # High-word carry during power-off. UTC seconds beyond signed time_t.
    def clock_boot(store,ticks,status=0,dnr=0):
        b=boot(store)
        b.regs.update({0xbe:ticks>>16,0x3e:ticks&65535,0:status,0x3d:dnr})
        b.tick(85)
        return b
    ticks=0x9affff
    utc=2200000000
    anchors={}
    b=clock_boot(anchors,ticks)
    unknown=dict(utc=0,boot_utc=0,source=0)
    assert b.request('GET_TIME')==unknown
    assert b.call('native_clock_write',2,BUFFER)==0xffffffff
    b.request('SET_TIME',1577836799,status=2)
    b.request('SET_TIME',4102444800,status=2)
    b.cpu.mem_write(symbols['usb_input'],bytes([1]))
    assert b.request('SET_TIME',utc)==dict(utc=utc)
    b.tick()
    assert CLOCK not in anchors
    b.cpu.mem_write(symbols['usb_input'],bytes(1))
    b.tick()
    first=anchors[CLOCK]
    b.request('SET_TIME',utc+1)
    b.tick()
    assert CLOCK+1 not in anchors and anchors[CLOCK]==first
    b.tick(step=3000,close=True)
    assert b.request('GET_TIME')==dict(utc=utc+4,boot_utc=utc+1,source=2)
    assert b.info()[4]==2
    closing=b.page(0,2)
    curve=b.page(0,1)
    assert curve[28]==closing[28]==1
    assert unpack_from('<II',curve,32)==(0,ticks)
    assert unpack_from('<H',curve,54)[0]&0x4000
    assert unpack_from('<II',closing,32)==(utc+4,ticks)
    assert unpack_from('<H',closing,54)[0]&0x5000==0x1000
    assert unpack_from('<II',b.page(1,1),32)==(0,ticks)
    b=clock_boot(anchors.copy(),ticks+5537)
    assert b.request('GET_TIME')==dict(utc=utc+973,boot_utc=utc+973,source=1)
    assert b.info()[5]==2
    assert unpack_from('<II',b.page(1,2),32)==(utc+973,ticks+5537)
    b.request('SET_TIME',utc+1200)
    b.tick()
    assert b.store[CLOCK]==first
    assert clock_boot(b.store.copy(),ticks+5537).request('GET_TIME')['utc']==utc+1200
    for args in [(ticks-1,), (ticks+1,2), (ticks+1,0,1)]:
        assert clock_boot(anchors.copy(),*args).request('GET_TIME')==unknown
    damaged=b.store.copy()
    damaged[CLOCK+1]=damaged[CLOCK+1][:96]+bytes(416)
    b=clock_boot(damaged,ticks)
    assert b.request('GET_TIME')['utc']==utc
    for slot in (first[:4]+pack('<I',111)+first[8:508],b'?'*508):
        foreign=slot+pack('<I',crc32(slot))
        b=clock_boot({CLOCK:foreign},ticks)
        assert b.request('GET_TIME')==unknown
        b.request('SET_TIME',utc)
        b.tick()
        assert b.store[CLOCK]==foreign
    b=clock_boot(anchors.copy(),ticks)
    b.failure=CLOCK+1
    b.request('SET_TIME',utc+500)
    b.tick()
    assert clock_boot(b.store.copy(),ticks).request('GET_TIME')['utc']==utc
    p=boot({START+32:b'?'*512})
    assert p.call('native_battery_write',32768,BUFFER)==0xffffffff
    assert len(p.store)==1
    store={}
    p=boot(store)
    p.tick(85)
    assert p.info()[4:6]==(1,1)
    assert set(store)=={START,START+32,HEALTH,HEALTH+32}
    h=p.page(1,1)
    assert h[:4]==b'BHT1' and unpack_from('<H',h,44+2*9)[0]==3410
    p.command(0x38,b'',2)
    page=p.page(0,1)
    assert page[:4]==b'BCT1' and page[28]==1 and unpack_from('<h',page,46)[0]==-900
    p.command(0x38,pack('<BQ',0,1),3)
    # First minute, no batching delay. Overwrite scratch between data and index.
    p.tick(step=60000)
    p.tick(2)
    assert p.info()[4]==1 and START+33 in store
    assert p.page(1,1)==h
    p.tick()
    assert p.info()[4]==2 and p.page(0,2)[28]==1
    p.tick(close=True)
    assert p.info()[4]==3
    p.request('GET_BATTERY_HISTORY',2,1,status=2)
    p.request('GET_BATTERY_HISTORY',0,0,status=2)
    p.request('GET_BATTERY_HISTORY',0,1,status=3)
    class Client:
        call=p.request
    export=history.read(Client(),4567,3)
    assert export['curve'][1]['records'][0]['ma']==-140.625
    assert export['health'][0]['records'][0]['reason']==1
    assert export['health'][0]['records'][0]['first']
    assert export['curve'][2]['records'][0]['first']
    assert not export['curve'][0]['records'][0]['first']
    assert 'session' not in export['info']
    assert export['curve'][0]['records'][0]['utc'] is None
    # Stock recovery leaves the battery region intact across Native installs.
    retained=store.copy()
    for n,installation in enumerate((7890,9876,4567),1):
        a=boot(retained,installation)
        a.tick(90)
        assert a.info()[:3]==(4,0,installation),a.info()
        assert a.info()[4:6]==(3+n,1+n)
        class Reinstalled:
            call=a.request
        data=history.read(Reinstalled(),installation,10)
        for key,count in [('curve',3+n),('health',1+n)]:
            assert [x['position'] for x in data[key]]==list(range(count,0,-1))
        assert all(retained[k]==v for k,v in store.items())
    # A conflicting, CRC-valid index or a mismatched data owner must not
    # authorize writing, even when the data CRC in the index matches.
    for mixed in (True,False):
        disk=store.copy()
        index=bytearray(disk[START+2])
        if mixed:
            pack_into('<I',index,4,7890)
        else:
            body=bytearray(disk[START+34])
            pack_into('<I',body,4,7890)
            body[508:]=index[16:20]=pack('<I',crc32(body[:508]))
            disk[START+34]=bytes(body)
        index[508:]=pack('<I',crc32(index[:508]))
        disk[START+2]=bytes(index)
        a=boot(disk.copy(),7890)
        a.tick(90)
        assert a.info()[:2]==(5,3 if mixed else 4) and a.store==disk
    q=boot(store)
    q.tick(90)
    assert q.info()[4:6]==(4,2),q.info()
    assert unpack_from('<H',q.page(0,4),54)[0]&0x4000
    assert q.page(0,3)[28]==q.page(0,2)[28]==1 and q.page(0,1)==page
    q.regs[6]=2000
    for pos,step in ((5,60000),(6,10000)):
        q.tick(step=step)
        q.tick(3)
        assert q.info()[4]==pos and q.page(0,pos)[28]==1
    q.regs[0x3d]=1
    q.tick(step=60001)
    assert q.info()[3]
    q.regs[0x3d]=0
    q.regs[0]=2
    q.tick(10,1100)
    assert q.info()[5]==3
    assert unpack_from('<I',q.page(1,3),36)[0]==0xffffffff
    q.info()
    assert unpack_from('<H',q.page(1,3),42)[0]&8
    # A busy page must remain readable at the same position without another INFO.
    a=boot(store.copy())
    a.tick(85)
    pos,health_head=a.info()[4:6]
    a.cpu.mem_write(symbols['mode'],pack('<I',1))
    a.cpu.mem_write(symbols['pcm']+616,pack('<I',1))  # started, empty queue
    before=len(a.mmc.commands)
    a.request('GET_BATTERY_HISTORY',0,pos,status=3)
    assert len(a.mmc.commands)==before
    class Playing:
        state={'playback':1}
        calls=0
        def call(self,name,*args):
            assert name=='GET_BATTERY_HISTORY' and args==(0,pos)
            self.calls+=1
            if self.calls==1:
                raise history.api.Rejected(name,'ERROR',{})
            return a.request(name,*args)
    a.cpu.mem_write(symbols['pcm']+416,pack('<I',32))  # put - take == SLOTS
    client=Playing()
    assert history.page(client,4567,0,pos)['position']==pos and client.calls==2
    a.request('GET_BATTERY_HISTORY',0,pos,status=3)
    assert a.page(1,health_head)[:4]==b'BHT1'
    # Inject a torn data or index write, reboot and skip the damaged pair.
    for failed in [HEALTH+32+3,HEALTH+3]:
        partial=dict(store)
        a=boot(partial)
        a.failure=failed
        a.tick(85)
        assert a.info()[:2]==(5,7) and a.info()[5]==3
        damaged=partial[failed]
        a=boot(partial)
        a.tick(85)
        assert a.info()[5]==5 and partial[failed]==damaged
        assert unpack_from('<Q',a.page(1,5),16)[0]==3
        assert a.page(1,3)==store[HEALTH+34]
    # Exercise physical wrap and a 64-bit position with the linked Thumb code.
    for pos in (8160,2**32+45):
        body=bytearray(h)
        pack_into('<QQ',body,8,pos,pos-1)
        pack_into('<I',body,508,crc32(body[:508]))
        index=bytearray(512)
        pack_into('<4sIQI',index,0,b'BHI1',4567,pos,crc32(body[:508]))
        pack_into('<I',index,508,crc32(index[:508]))
        wrapped={HEALTH+(pos-1)%32:bytes(index),HEALTH+32+(pos-1)%8160:bytes(body)}
        a=boot(wrapped,7890)
        a.tick(85)
        assert a.info()[5]==pos+1
        for at in (pos+1,pos):
            wire=a.page(1,at)
            raw=wrapped[HEALTH+32+(at-1)%8160]
            assert unpack_from('<I',raw,4)[0]==4567 and unpack_from('<I',wire,4)[0]==7890
            assert wire[:4]==raw[:4] and wire[8:508]==raw[8:508]
    # A busy USB input cannot own the writer. Report the first lost record
    # after bounded buffers fill, then resume at the next safe opportunity.
    a=boot({})
    a.tick(85)
    a.cpu.mem_write(symbols['usb_input'],bytes([1]))
    a.tick(40,60000)
    assert set(a.store)=={START,START+32,HEALTH,HEALTH+32}
    a.cpu.mem_write(symbols['usb_input'],bytes(1))
    a.tick(20)
    assert a.info()[4]==2,a.info()
    later=a.page(0,2)
    assert later[28]==19 and later[29]==1 and unpack_from('<H',later,30)[0]>0
    assert a.page(0,1)[28]==1
    # Coalesce simultaneous boot and full indication. No duplicate until unplug.
    a=boot({})
    a.cpu.mem_write(0x500100e8,pack('<I',2))
    a.regs.update({9:53000,10:0})
    a.tick()
    for i in range(1,11):
        assert not a.call('low_battery',i*1000)
    a.tick(85)
    assert a.info()[5]==1 and unpack_from('<H',a.page(1,1),42)[0]==3
    a.tick(8,1100)
    assert a.info()[5]==1
    a.cpu.mem_write(0x500100e8,bytes(4))
    a.tick(5,1100)
    a.cpu.mem_write(0x500100e8,pack('<I',2))
    a.tick(12,1100)
    assert a.info()[5]==2 and unpack_from('<H',a.page(1,2),42)[0]==2
    a.tick(step=86400000)
    a.tick(10)
    assert a.info()[5]==3 and unpack_from('<H',a.page(1,3),42)[0]==4
    # A page with an unrecognized layout must never be treated as writable.
    wrong=bytearray(h)
    pack_into('<II',wrong,24,7,0)
    pack_into('<I',wrong,508,crc32(wrong[:508]))
    foreign={HEALTH+32:bytes(wrong)}
    a=boot(foreign)
    a.tick(90)
    assert a.info()[5]==2 and foreign[HEALTH+32]==bytes(wrong)
    other=b'X'*512
    a=boot({HEALTH+32:other})
    a.tick(90)
    assert a.info()[5]==2 and a.store[HEALTH+32]==other
    torn=dict(store)
    torn[HEALTH+32+2]=other
    a=boot(torn)
    a.tick(80)
    assert a.info()[:2]==(5,4)
    # Clear a blocked recorder. A reset during the sweep must leave a durable
    # marker, never expose a partial chain or touch either clock anchor.
    torn[END-1]=other
    torn[CLOCK]=first
    before=torn.copy()
    a.request('CLEAR_BATTERY_HISTORY',0,status=2)
    a.request('CLEAR_BATTERY_HISTORY',4568,status=2)
    a.cpu.mem_write(symbols['usb_input'],bytes([1]))
    a.request('CLEAR_BATTERY_HISTORY',4567,status=3)
    assert torn==before
    a.cpu.mem_write(symbols['usb_input'],bytes(1))
    assert a.request('CLEAR_BATTERY_HISTORY',4567)=={}
    assert a.info()[:2]==(6,0) and torn[START][:4]==b'BCR1'
    a.request('CLEAR_BATTERY_HISTORY',4567,status=3)
    a.request('GET_BATTERY_HISTORY',1,3,status=3)
    a.tick(50)
    assert a.info()[6]>0
    a=boot(torn)
    a.tick(5)
    assert a.info()[0]==6
    a.cpu.mem_write(symbols['usb_input'],bytes([1]))
    progress=a.info()[6]
    a.tick(5)
    assert a.info()[6]==progress
    a.cpu.mem_write(symbols['usb_input'],bytes(1))
    a.tick(END-START+50)
    assert a.info()[:2]==(4,0) and a.info()[4:6]==(1,1)
    assert torn[CLOCK]==first and torn[END-1]==bytes(512)
    assert all(not any(raw) for lba,raw in torn.items()
               if lba not in (CLOCK,START,START+32,HEALTH,HEALTH+32))
    for ring in range(2):
        assert unpack_from('<Q',a.page(ring,1),16)[0]==0
    torn={HEALTH:store[HEALTH][:100]+bytes(412),HEALTH+32:store[HEALTH+32]}
    a=boot(torn)
    a.tick(80)
    assert a.info()[0]==3
    a.tick(8175)
    assert a.info()[5]==2,a.info()
    return dict(clock=True,curve=True,health=True,export=True,clear_after_fault=True,clear_restart=True,reinstalls=3,interrupted_writes=2,wrap=True,immediate_writes=True,deferred_writes=True,playback_retry=True)
