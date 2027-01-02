"""Exercise the actual ARM overlay, FIFO engine and sector boundary on virtual media."""
from struct import pack, unpack, unpack_from
from tests.catalog_ota import arm, uc

BASE = 0x60080000
FIRST = 0x560000
COUNT = 0x800000
GAP = 0x64000
SD = 0x2000000


class Controller:
    def __init__(self, cpu):
        self.reg = {0x10: 1<<31, 0x2c: 0x80080, 0x938: 128, 0x48: 1<<19, 0x4c: (512<<16)|0x68}
        self.rx = []
        self.tx = []
        self.packet = bytearray()
        self.hold_in = False
        self.out_sizes = []
        self.in_sizes = []
        self.feed = []
        self.overlap = 0
        self.reset_after = None
        self.out_mask=0x1fffffff
        self.nak_pending=False
        self.stops=0
        self.transferring = lambda: False
        self.end_status = self.drop_xfrc = self.early_xfrc = False
        cpu.mmio_map(BASE, 0x3000, self.read, None, self.write, None)

    def read(self, cpu, off, size, ctx):
        assert size == 4
        if off==0x938 and self.hold_in and self.tx: return 0
        if off == 0x1000:
            return self.rx.pop(0)
        if off==0x14 and self.reset_after==self.overlap:
            self.reg[0x14]|=4096
            self.reset_after=None
        if off==0x14 and self.feed and not self.reg[0x14]&(4096|16) and self.reg[0xb20]>>31 and not self.reg[0xb20]&(1<<21) and not self.rx:
            self.send(1,self.feed.pop(0))
        if off==0x1c:
            # Frame and reserved bits are not an identity for queued packets.
            return self.reg[0x20] ^ (1<<21)
        if off == 0x20:
            if self.transferring(): self.overlap+=1
            self.reg[0x14] &= ~16
            if self.nak_pending and self.reg[0x20]==1<<17:
                self.reg[0x14]|=128
                self.nak_pending=False
            if self.end_status:
                self.end_status=False
                self.reg[0x14]|=16
                old=self.reg[0x20]
                self.reg[0x20]=(3<<17)|1
                return old
        return self.reg.get(off, 0)

    def write(self, cpu, off, size, v, ctx):
        assert size == 4
        if off in (4, 0x14, 0x908, 0xb08, 0x928, 0xb28):
            self.reg[off] = self.reg.get(off, 0) & ~v
        elif off==0x804 and v&0x600:
            if v&512:
                assert not self.rx
                self.nak_pending=True
                self.reg[0x14]|=16
                self.reg[0x20]=1<<17
            if v&1024: self.reg[0x14]&=~128
            self.reg[off]=v&~0x600
        elif off==0xb20 and v&(1<<30):
            assert self.reg[0x14]&128 and v&(1<<27)
            self.reg[0xb28]|=2
            self.reg[off]=v&0x3fffffff
            self.stops+=1
        elif off==0x930:
            cfg=self.reg[0x4c]
            assert v&0x7ffff < 1<<(11+(cfg&15))
            assert v>>19 < 1<<(4+((cfg>>4)&7))
            self.reg[off]=v
        elif off==0xb30:
            # The hardware implements only the advertised counter bits.
            cfg=self.reg[0x4c]
            limit=(1<<(11+(cfg&15)))-1
            count=(1<<(4+((cfg>>4)&7)))-1
            self.reg[off]=v&(limit|(count<<19))&self.out_mask
        elif off == 0x10:
            self.reg[off] = 1<<31
        elif off in (0x1000, 0x2000):
            self.packet.extend(pack('<I', v))
            if len(self.packet) >= self.length:
                self.done(off//4096-1)
        else:
            self.reg[off] = v
            if off==0xb20 and v>>31 and not v&(1<<21):
                size=self.reg[0xb30]
                self.out_packets=size>>19
                assert self.out_packets and (size&0x7ffff)==self.out_packets*(v&2047)
                self.out_sizes.append(size&0x7ffff)
            if off in (0x900, 0x920) and v>>31:
                self.length = self.reg[off+16] & 0x7ffff
                if off==0x920:
                    self.in_sizes.append(self.length)
                    self.in_left=(self.reg[off+16]>>19)&1023
                    if self.in_left>1:
                        assert self.length==512*self.in_left and self.reg[0x50]>>25
                        self.length=512
                assert not self.packet
                if not self.length:
                    self.done((off-0x900)//32)

    def done(self, ep):
        self.tx.append((ep, bytes(self.packet[:self.length])))
        self.packet.clear()
        if ep:
            self.in_left-=1
            if self.in_left: return
        reg = 0x900+32*ep
        self.reg[reg] &= 0x7fffffff
        self.reg[reg+8] = 0 if self.hold_in and ep else 1

    def send(self, ep, data, setup=False):
        reg = 0xb00+32*ep
        assert self.reg[reg]>>31 and not self.rx, (ep, data[:16], self.reg)
        if ep:
            self.out_packets-=1
            self.reg[reg+16]-=(1<<19)+len(data)
            if self.early_xfrc and self.out_packets==1:
                self.reg[reg+8]=1
        if not ep or not self.out_packets or len(data)<(self.reg[reg]&2047):
            self.reg[reg] &= 0x7fffffff
            if ep and self.drop_xfrc and len(data)==512:
                self.end_status=True
            else:
                self.reg[reg+8] = 8 if setup else 1
        self.reg[0x14] |= 16
        self.reg[0x20] = ((6 if setup else 2)<<17) | (len(data)<<4) | ep
        self.rx = list(unpack('<%dI'%((len(data)+3)//4), data+bytes(-len(data)%4)))


class Dma:
    """One polled DW channel with independent card and DMA completion."""
    def __init__(self,cpu,sd,mmc):
        self.reg={0x3a0:0,0x2e0:0,0x2c0:0,0x310:0,0x330:0}
        self.cards={0x60020200:sd,0x60030200:mmc}
        self.moves=[]
        self.occupied=False
        self.out_left=None
        cpu.mmio_map(0x60000000,4096,self.read,None,self.write,None)

    def write(self,cpu,off,size,v,ctx):
        r=self.reg
        assert size==4 and (off<=0x44 or off in (0x310,0x330,0x338,0x358,0x398,0x3a0))
        if off in (0x338,0x358):
            assert v==1
            r[off-0x78]=0
        elif off in (0x310,0x330):
            if v&256: r[off]=v&1
        elif off==0x3a0:
            assert v in (0x100,0x101)
            if v&1:
                assert not r[off] and r[0x398]==1
                if self.out_left and r[8]==0x60020200:
                    end=r[0]-self.write_base+4*r[0x1c]
                    assert 0<end<=(128-self.out_left())*512,(end,self.out_left())
                self.delay=8
            r[off]=v&1
        else:
            r[off]=v

    def read(self,cpu,off,size,ctx):
        r=self.reg
        if off in (0x2e8,0x308):
            return r[off-0x28] & r[off+0x28]
        if self.occupied and off==0x3a0: return 1
        if off!=0x3a0 or r[off]!=1: return r[off]
        if self.delay:
            self.delay-=1
            return 1
        write=r[8] in self.cards
        card=self.cards[r[8] if write else r[0]]
        addr=r[0] if write else r[8]
        words=r[0x1c]
        assert card.reg[0]&32 and card.reg[76]==0x300f0010
        assert card.writing==write and 0<words<=0xff8 and words<=card.remaining
        assert r[0x18]==(0x210d925 if write else 0xa0dc25)
        assert r[0x40]==(0x800 if write else 0x400)
        assert r[0x44]==(0x6007 if write else 0x607)+(0x800 if write else 0x80)*bool(card.origin)
        assert not addr%4
        if write and not card.origin:
            offset=addr-self.write_base
            assert 0<=offset<131072 and (offset%65536)+words*4<=65536
        else:
            assert 0x03010000<=addr<addr+4*words<=0x0301b000
        if (card.fault=='dma_probe' or (write and card.fault=='dma_write') or
                (write and card.fault=='dma_middle' and card.remaining==(16 if card.origin else 96)*128) or
                (write and card.fault=='dma_tail' and card.remaining==512)):
            r[0x2e0]=1
            return 1
        self.moves.append((bool(card.origin),write,words,addr))
        if write:
            for v in unpack('<%dI'%words,cpu.mem_read(addr,4*words)):
                card.write(cpu,512,4,v,None)
        else:
            data=[card.read(cpu,512,4,None) for _ in range(words)]
            if card.fault=='dma_corrupt': data[0]^=1
            cpu.mem_write(addr,pack('<%dI'%words,*data))
        r[0x2c0]=1
        assert not self.read(cpu,0x2e8,4,None)
        r[off]=0
        return 0


class Card:
    def __init__(self, cpu, base, origin, count):
        self.reg = {8:2,24:0}
        self.origin, self.count = origin, count
        self.pages = {}
        self.sdsc = False
        self.writes = []
        self.groups = []
        self.ops = []
        self.wide = self.app = False
        self.fault = None
        self.switches = []
        self.hs = False
        self.clock=128
        self.fast_writes=0
        self.fast_reads = 0
        self.mid_fault = False
        self.fail = False
        self.remaining = self.blocks = self.busy = 0
        self.writing = False
        cpu.mmio_map(base, 4096, self.read, None, self.write, None)

    def read(self, cpu, off, size, ctx):
        if off == 512:
            assert self.remaining and not self.writing
            v=self.data[-self.remaining]
            self.remaining-=1
            if not self.remaining: self.reg[68]|=8|self.auto_stop
            return v
        if off==68 and self.mid_fault and self.remaining==128*32-16*35:
            self.mid_fault=False
            self.reg[68]=0x80
            return 0x80
        if off==68 and self.remaining>=16:
            return self.reg[68] | (16 if self.writing else 32)
        if off==72 and self.busy:
            self.busy-=1
            return 512
        return self.reg.get(off, 0)

    def write(self, cpu, off, size, v, ctx):
        if off == 512:
            assert self.writing and self.remaining
            self.remaining-=1
            self.data.append(v)
            if len(self.data)==128:
                self.pages[self.lba] = pack('<128I', *self.data)
                self.writes.append(self.lba)
                self.lba+=1
                self.data=[]
            if not self.remaining:
                self.busy=5
                self.reg[68]|=0x80 if self.fault=='write_crc' else 8|self.auto_stop
            return
        if off==0 and not v and self.reg.get(0,0)&32 and self.reg[68]&8:
            assert not self.busy
        if off==0 and v==7:
            self.reg[0]=self.remaining=self.blocks=self.busy=0
            return
        if off==24:
            assert v in (0,1,65536)
        if off==68:
            self.reg[off]=self.reg.get(off,0)&~v
            return
        if off==44 and v==0x80202000:
            self.reg[44]=0
            return
        self.reg[off] = v
        if off != 44: return
        cmd,arg=v&63,self.reg[40]
        mmc=bool(self.origin)
        app,self.app=self.app,cmd==55
        self.reg[68],self.reg[48]=4,0x900
        self.ops.append((cmd,arg,self.reg[24],self.reg[8]))
        if cmd==12:
            assert not mmc and v&(1<<14) and not v&(1<<13)
            assert not self.reg[0]&32
            self.remaining=self.busy=self.blocks=0
            return
        if self.blocks: assert cmd in (18,25)
        self.auto_stop=0
        if cmd==0:
            self.hs=False
            self.wide=False
            self.block_len=0
            return
        if self.sdsc and cmd==16:
            assert arg==512
            self.block_len=arg
            return
        if cmd==55:
            assert not mmc and arg in (0,0x12340000)
            self.reg[48]|=32
            return
        if cmd==6:
            if mmc:
                if arg in (0x03b90000,0x03b90100):
                    assert self.clock==128 and self.wide
                    if self.fault=='hs_reject': self.reg[48]|=128
                    else: self.hs=bool(arg&256)
                    return
                assert arg in (0x03b70000,0x03b70100,0x03b70200)
                width=(arg>>8)&255
                self.switches.append(width)
                if self.fault=='mmc_reject' and width:
                    self.reg[48]|=128
                else:
                    self.wide=(0,1,65536)[width]
                return
            if not app:
                assert self.wide and v&512 and self.reg[28]==self.reg[32]==64
                assert arg in (0x00fffff1,0x80fffff1)
                self.data=[0]*16
                if self.fault!='unsupported': self.data[3]=2<<8
                if arg>>31 and self.fault!='decline':
                    self.hs=True
                    self.data[4]=1
                self.writing=False
                self.remaining=16
                return
            assert app and arg in (0,2)
            assert cpu.mem_read(0x50010024,4)==pack('<I',0x003f0015)
            self.switches.append(arg)
            if self.fault=='reject' or (self.fault=='exit' and not arg):
                self.reg[48]|=1<<22
            else:
                self.reg[48]|=32
                self.wide=bool(arg)
            return
        if cmd in (1,2,3,7,9,41) or (cmd==8 and not mmc):
            if cmd in (7,9): assert arg==(65536 if mmc else 0x12340000)
            if cmd==41: assert app
            self.reg[48]={1:0xc0ff8000,3:0x12340000,8:0x1aa,41:0xc0ff8000}.get(cmd,0x900)
            if self.sdsc and cmd==41:
                self.reg[48]=0x80ff8000
            if self.sdsc and cmd==9:
                # Same 2 GB geometry as the physical SDSC, CSD v1.
                csd=(10<<80)|((self.count//1024-1)<<62)|(7<<47)
                for i in range(4): self.reg[48+i*4]=(csd>>(32*i))&0xffffffff
                return
            if cmd==2 and mmc:
                self.reg[52]=0x10ab
                self.reg[48]=0xcd230000
            if cmd==9 and not mmc:
                self.reg[60]=1<<30
                self.reg[56]=(self.count//1024-1)>>16
                self.reg[52]=((self.count//1024-1)&65535)<<16
            return
        assert self.wide==self.reg[24]
        if cmd==13:
            assert not self.busy and arg==(65536 if mmc else 0x12340000)
            if self.fault=='status' and self.writing: self.reg[48]|=1<<19
            return
        if cmd==23 and not mmc:
            assert app and 16<=arg<=128
            if self.fault=='no_hint': self.reg[48]|=1<<22
            else:
                self.reg[48]|=32
                self.blocks=arg
            return
        if cmd==23:
            assert mmc and 2<=arg<=32
            if self.fault=='cmd23':
                self.reg[48]|=1<<22
                return
            self.blocks=arg
            return
        self.writing=cmd in (24,25)
        if cmd==8:
            assert mmc and not arg
            self.data=[0]*128
            self.data[49]=0 if self.fault=='unsupported' else 3
            self.data[46]=int(self.hs and self.fault!='hs_mismatch')<<8
            self.data[53]=0 if self.fault=='bad8' and self.wide==65536 else 0xe90000
            self.remaining=128
            self.reg[68]=12
            return
        assert cmd in (17,18,24,25) and not self.remaining
        if self.sdsc:
            assert self.block_len==512 and arg%512==0, (cmd,arg)
            arg//=512
        n=self.reg[32]//512
        assert 1<=n<=(128 if cmd==25 and not mmc else 32) and self.reg[28]==512 and (cmd in (18,25))==(n>1)
        assert bool(v&1024)==self.writing
        assert self.origin<=arg and arg+n<=self.origin+self.count
        if mmc:
            assert arg+n<=0x800000 or arg>=0x864000
            assert not v&4096 and self.blocks==(n if n>1 else 0)
            self.blocks=0
        elif n>1:
            if self.blocks:
                assert cmd==25 and n>=self.blocks and self.ops[-2][:2]==(23,self.blocks)
                self.blocks=0
            assert v&4096
            self.auto_stop=0x4000
            self.reg[52]=0
        sel=self.clock
        if not sel&128:
            assert sel==5 and self.hs and self.wide
            if self.writing: self.fast_writes+=1
            if not mmc:
                if cmd==18:
                    self.fast_reads+=1
                    if self.fault=='mid_crc' and self.fast_reads==2: self.mid_fault=True
                    if self.fault=='late_crc' and self.fast_reads==2:
                        self.reg[68]|=0x80
                        return
        if self.fail or (self.wide and self.fault=='crc' and cmd==18):
            self.reg[68]=0x80
            return
        if cmd==18: self.groups.append((arg,n))
        self.remaining=128*n
        self.lba=arg
        self.data=[] if self.writing else list(unpack('<%dI'%self.remaining,b''.join(
            self.pages.get(i,bytes(512)) for i in range(arg,arg+n))))
        if self.wide and self.fault=='mismatch' and cmd==17: self.data[15]^=1
        if self.hs and self.fault=='clock' and cmd==17 and not sel&128: self.data[12]^=1


def check(sym, segment, slot):
    cpu = uc.Uc(uc.UC_ARCH_ARM, uc.UC_MODE_THUMB | uc.UC_MODE_MCLASS)
    cpu.mem_map(0x03000000, 0x90000)
    cpu.mem_write(segment[0], segment[1])
    for addr in [0x40180000,0x40120000,0x40160000,0x50010000]:
        cpu.mem_map(addr,4096)
    for name,value in [('mounted',1),('capacity',SD),('owned',1),('mmc_ready',1),('usb_cid',0x10abcd23)]:
        cpu.mem_write(sym[name],pack('<I',value))
    cpu.mem_write(sym['active_pll'],pack('<I',288))
    cpu.mem_write(0x40180010,pack('<I',1))
    sd = Card(cpu, 0x60020000, 0, SD)
    mmc = Card(cpu, 0x60030000, FIRST, COUNT+GAP)
    bus = Controller(cpu)
    dma=Dma(cpu,sd,mmc)
    dma.write_base=sym['usb_write_banks']
    assert dma.write_base%32==0 and dma.write_base+131072<=sym['native_state_end']
    traces={}
    marks=[]
    def record_mark(u,address,size,ctx):
        marks.append(u.reg_read(arm.UC_ARM_REG_R0))
    def record_trace(u,address,size,ctx):
        key,val=u.reg_read_batch([arm.UC_ARM_REG_R0,arm.UC_ARM_REG_R1])
        traces[key]=val
    trace_pc=sym['usb_trace']&~1
    cpu.hook_add(uc.UC_HOOK_CODE,record_trace,begin=trace_pc,end=trace_pc)
    mark_pc=sym['usb_mark']&~1
    cpu.hook_add(uc.UC_HOOK_CODE,record_mark,begin=mark_pc,end=mark_pc)
    bus.transferring=lambda: bool(dma.reg[0x3a0] or sd.remaining or mmc.remaining or sd.busy or mmc.busy)
    def clock_sel(u,kind,address,size,v,ctx):
        assert v>>16 in (0x9f,0x9f00)
        card=mmc if v>>24 else sd
        if not v&0x8080: assert not card.reg.get(16,0)
        card.clock=(v>>(8 if card.origin else 0))&255
        assert card.clock==128 or (card.clock==5 and card.hs)
    cpu.hook_add(uc.UC_HOOK_MEM_WRITE,clock_sel,begin=0x40180030,end=0x40180030)
    ticks = 0
    slow_hint=0
    def hint_delay(u,kind,address,size,v,ctx):
        nonlocal ticks
        if slow_hint and v&63==23 and sd.reg[40]==slow_hint: ticks+=480000
    cpu.hook_add(uc.UC_HOOK_MEM_WRITE,hint_delay,begin=0x6002002c,end=0x6002002c)
    def timer(*args):
        nonlocal ticks
        ticks += 1200
        return ~ticks&0xffffffff
    cpu.mmio_map(0x400e0000,4096,timer,None,None,None)
    # Fetch the selected resource from the reconstructed slot. The core
    # verifies its CRC and calls the real entry at decoder_base.
    def resource(u, address, size, ctx):
        off,dst,n = u.reg_read_batch([arm.UC_ARM_REG_R0+i for i in range(3)])
        assert dst==sym['decoder_base'] and off>=0x72000
        u.mem_write(dst,slot[off:off+n])
        u.reg_write(arm.UC_ARM_REG_R0,1)
        u.reg_write(arm.UC_ARM_REG_PC,u.reg_read(arm.UC_ARM_REG_LR))
    addr = sym['native_resource_read']&~1
    cpu.hook_add(uc.UC_HOOK_CODE,resource,begin=addr,end=addr)

    def call(op=1, *args):
        cpu.reg_write(arm.UC_ARM_REG_SP,sym['stack_top'])
        cpu.reg_write(arm.UC_ARM_REG_LR,0x0308f001)
        for i,v in enumerate((op,*args)):
            cpu.reg_write(arm.UC_ARM_REG_R0+i,v)
        cpu.emu_start(sym['sd_start' if op==-1 else 'sd_changed' if op==-2 else 'usb_sector' if args else 'msc_run'],0x0308f000,count=3000000)
        assert cpu.reg_read(arm.UC_ARM_REG_PC)==0x0308f000
        return cpu.reg_read(arm.UC_ARM_REG_R0)

    def control(kind,op,value=0,count=0,index=0):
        bus.send(0,pack('<BBHHH',kind,op,value,index,count),True)
        assert call() and len(bus.tx)==1, bus.tx
        ep,payload = bus.tx.pop()
        assert ep==0 and len(payload)<=count
        if count:
            bus.send(0,b'')
            assert call()
        return payload

    def connect(packet,words=512,widths=0x68):
        marks.clear()
        traces.clear()
        if not cpu.mem_read(0x40160050,4)[1]:
            assert call(-1)
            assert sd.reg[40]==(512 if sd.sdsc else 0x12340000)
            cpu.mem_write(0x50010024,pack('<I',0x8029))
        bus.reg[0x4c]=(words<<16)|widths
        bus.reg[0x50] = (packet==512)<<25
        layout=lambda: tuple(bus.reg.get(r) for r in (0x24,0x28,0x104))
        prior=layout()
        assert call(0)
        if words<512:
            assert layout()==prior
        else:
            assert bus.reg[0x24]==words//2 and bus.reg[0x28]>>16==(128 if packet==512 else words//2)
            if packet==512:
                assert bus.reg[0x104]==(words//2+128)|((words//2-128)<<16)
        bus.reg[0x14]=4096
        assert call()
        bus.reg[0x808]=0 if packet==512 else 2
        bus.reg[0x14]=8192
        assert call()
        desc=control(128,6,256,64)
        assert desc[8:12]==bytes.fromhex('1b070332') and desc[16]==3
        assert control(128,6,0x303,255,0x409)[2:].decode('utf-16le')=='901410ABCD23'
        control(0,5,7)
        assert (bus.reg[0x800]>>4)&127==7
        config=control(128,6,512,255)
        assert config[14:17]==bytes([8,6,80])
        assert config[22:24]==config[29:31]==pack('<H',packet)
        control(0,9,1)
        # Unsupported Microsoft OS string, then a short class response.
        bus.send(0,pack('<BBHHH',128,6,0x3ee,0,18),True)
        assert call() and bus.reg[0x900]&(1<<21) and not bus.tx
        assert control(161,254,0,1)==b'\1'
        assert not (bus.reg[0x900]|bus.reg[0xb00])&(1<<21)
        assert control(161,254,0,64)==b'\1'

    def cbw(lun,cdb,n=0,out=False):
        return pack('<4sIIBBB16s',b'USBC',0xdeadbeef,n,0 if out else 128,lun,len(cdb),cdb)

    def command(lun,cdb,n=0,data=b'',error=0,eject=False):
        bus.send(1,cbw(lun,cdb,n,bool(data)))
        ok=call()
        for i in range(0,len(data),packet):
            for _ in range(512):
                if bus.reg[0xb20]>>31: break
                assert call()
            bus.send(1,data[i:i+packet])
            ok=call()
        if ok and not (bus.reg[0xb20]>>31):
            ok=call()
        if n>=4096 and not data:
            for _ in range(n//packet+2):
                if not ok or bus.reg[0xb20]>>31: break
                ok=call()
        assert bool(ok)!=eject
        assert all(ep==1 for ep,_ in bus.tx)
        reply=b''.join(p for _,p in bus.tx[:-1])
        residue=n if error else n-len(data or reply)
        assert bus.tx[-1][1]==pack('<4sIIB',b'USBS',0xdeadbeef,residue,error),bus.tx[-1]
        bus.tx.clear()
        return reply

    def rw(op,lba,n=1):
        return pack('>BBIBHB',op,0,lba,0,n,0)

    sd.sdsc, sd.count = True, 3854336
    packet=512
    connect(packet)
    for _ in range(3):
        assert not call(-2)
    sd.ops.clear()
    for lba,n in ((355375,1),(sd.count-128,128)):
        payload=pack('<I',lba)*128*n
        command(0,rw(42,lba,n),len(payload),payload)
        assert command(0,rw(40,lba,n),len(payload))==payload
        assert sd.pages[lba]==payload[:512]
    assert {17,18,24,25} <= {cmd for cmd,*_ in sd.ops}
    assert call(2)==1
    sd.sdsc, sd.count = False, SD
    assert call(-1) and not call(-2)
    for lun,limit in enumerate((SD,COUNT)):
        for bad in (limit,0xffffffff):
            for wr in (0,1):
                assert call(lun,bad,wr,0x0308e000)==0xffffffff
    assert call(2,0,1,0x0308e000)==0xffffffff
    for packet in (512,64):
        connect(packet)
        count=2048 if packet==512 else 131
        start=SD-count
        for i in range(count):
            sd.pages[start+i]=pack('<I',i)*128
        sd.ops.clear()
        sd.groups.clear()
        sd.fast_reads=0
        expected=b''.join(sd.pages[start+i] for i in range(count))
        assert command(0,rw(40,start,count),len(expected))==expected
        assert sd.wide and sd.reg[24]==1
        assert sd.groups==[(start+i,min(32,count-i)) for i in range(0,count,32)]
        assert sd.fast_reads==len(sd.groups)
        # Compare the first requested sector at both widths and at 48 MHz
        # before probing DMA. No SD bus changes on later I/O in this session.
        assert sd.ops[:7]==[(17,start,0,2),(55,0x12340000,0,2),(6,2,0,2),
                            (17,start,1,0),(6,0x00fffff1,1,0),(6,0x80fffff1,1,0),
                            (17,start,1,0)]
        assert sd.clock==5
        if packet==512:
            # One stalled IN packet must not cause another FIFO submission
            # or allow the next LUN to consume data from the SD buffer.
            bus.hold_in=True
            bus.send(1,cbw(0,rw(40,start,2),1024))
            assert call() and call() and sd.lba==start and not sd.remaining
            assert bus.tx==[(1,expected[:512])]
            bus.hold_in=False
            bus.reg[0x928]=1
            assert call() and call()
            assert bus.tx==[(1,expected[:512]),(1,expected[512:1024]),
                            (1,pack('<4sIIB',b'USBS',0xdeadbeef,0,0))]
            bus.tx.clear()
            # Hold the first packet of a larger READ. Only two bounded
            # groups may be fetched. A reset discards the next bank.
            bus.hold_in=True
            sd.groups.clear()
            bus.send(1,cbw(0,rw(40,start,96),96*512))
            assert call() and call()
            assert sd.groups==[(start,32),(start+32,32)]
            assert bus.tx==[(1,expected[:512])]
            bus.tx.clear()
            bus.hold_in=False
            control(33,255)
            assert command(0,rw(40,start+64,64),32768)==expected[32768:65536]
            for i in range(8):
                command(1,bytes(6))
                assert command(1,rw(40,4096+128*i,128),65536)==bytes(65536)
                command(0,bytes(6))
                assert command(0,rw(40,start+256*i,256),131072)==expected[i*131072:(i+1)*131072]
        command(0,rw(42,start,1),512,b'A'*512)
        assert sd.reg[8]==0 and sd.wide and sd.switches[-1]==2
        assert command(0,rw(40,start,8),4096)==b'A'*512+expected[512:4096]
        assert not any(cmd in (0,6) for cmd,*_ in sd.ops[7:])
        assert command(1,rw(40,4096,128),65536)==bytes(65536)
        boot=command(1,rw(40,0),512)
        assert boot[82:90]==b'FAT32   ' and boot[510:]==b'\x55\xaa'
        assert unpack_from('<I',boot,32)[0]==COUNT
        for lun,limit in enumerate((SD,COUNT)):
            assert b'HM901R' in command(lun,b'\x12\0\0\0\x24\0',36)
            assert command(lun,b'\x25'+bytes(9),8)==pack('>II',limit-1,512)
            # Exact Windows probes from ClassPnP event 507 on 0004.
            pages=command(lun,bytes.fromhex('12010000ff00'),255)
            assert pages==bytes.fromhex('00000003008083')
            serial=b'901410ABCD23'+bytes([48+lun])
            assert command(lun,bytes.fromhex('12018000ff00'),255)[4:]==serial
            assert command(lun,bytes.fromhex('12018300ff00'),255)[16:]==serial
            cap=command(lun,bytes.fromhex('9e100000000000000000000000200000'),32)
            assert cap==pack('>QI',limit-1,512)+bytes(20)
            report=command(lun,bytes.fromhex('a00000000000000000400000'),64)
            assert report==pack('>I4xQQ',16,0,1<<48)
            def cdb16(op,lba,count=1): return pack('>BBQIH',op,0,lba,count,0)
            command(lun,cdb16(0x88,1<<32),512,error=1)
            command(lun,rw(40,limit-1,2),1024,error=1)
            assert command(lun,b'\3\0\0\0\x12\0',18)[12]==0x21
            command(lun,rw(40,0xffffffff),512,error=1)
            data=bytes((i+lun+packet)%251 for i in range(1024))
            command(lun,rw(42,limit-2,2),1024,data)
            assert command(lun,rw(40,limit-2,2),1024)==data
            command(lun,cdb16(0x8a,limit-1),512,data[:512])
            assert command(lun,cdb16(0x88,limit-1),512)==data[:512]
            command(lun,b'\x35'+bytes(9))
        # Multiple bounded groups, a short tail and the physical gap.
        for lun,card,lba,groups in ((0,sd,800,[65]),
                                    (1,mmc,0x2a0000-17,[17,32,16])):
            payload=b''.join(pack('<I',i+lun*100)*128 for i in range(65))
            card.ops.clear()
            bus.out_sizes.clear()
            assert card.clock==5
            assert 37+lun in marks and 33 not in marks
            old=card.fast_writes
            command(lun,cdb16(0x8a,lba,65),len(payload),payload)
            assert card.fast_writes==old+len(groups)
            window=8*packet
            sizes=[min(window,n*512-pos) for n in groups for pos in range(0,n*512,window)]
            assert bus.out_sizes[:-1]==sizes,bus.out_sizes
            ops=[c for c,a,w,div in card.ops if c in (17,18,24,25,13)]
            assert ops==[op for n in groups for op in (25 if n>1 else 24,13)],ops
            assert all(w==(65536 if lun else 1) and not div for c,a,w,div in card.ops)
            assert command(lun,cdb16(0x88,lba,65),len(payload))==payload
        assert mmc.pages[FIRST]==boot
        assert mmc.pages[FIRST+32]==mmc.pages[FIRST+1056]
        assert mmc.pages[FIRST+2080][:11]==b'HM901R INT '
        assert 0xdc3fff in mmc.writes
        cross=bytes([0x55])*512+bytes([0xaa])*512
        command(1,rw(42,0x29ffff,2),1024,cross)
        assert mmc.writes[-2:]==[0x7fffff,0x864000]
        assert command(1,rw(40,0x29ffff,2),1024)==cross
        before=len(mmc.writes)
        bus.send(1,cbw(1,rw(42,COUNT-1,2),1024,True))
        call()
        assert bus.reg[0xb20]&(1<<21) and len(mmc.writes)==before
        assert bus.tx.pop()[1][-1]==1
        control(2,1,index=1)
        bus.send(1,b'bad')
        call()
        assert bus.reg[0x920]&(1<<21) and bus.reg[0xb20]&(1<<21)
        control(33,255)
        control(2,1,index=129)
        control(2,1,index=1)
        # Reset in the middle of a group, after a whole sector arrived.
        bus.send(1,cbw(1,rw(42,128,32),16384,True))
        call()
        for _ in range(512//packet):
            bus.send(1,bytes(packet))
            call()
        control(33,255)
        assert len(mmc.writes)==before
        # Cancel a partial OUT transfer before a complete sector exists.
        bus.send(1,cbw(1,rw(42,64),512,True))
        call()
        if packet==64:
            bus.send(1,bytes(64))
            call()
        control(33,255)
        assert len(mmc.writes)==before
        command(1,b'\x1e\0\0\0\1\0')
        assert not call(3)
        command(1,b'\x1b\0\0\0\2\0',error=1)
        command(1,b'\x1e\0\0\0\0\0')
        assert call(3)
        sd.fail=True
        command(0,rw(40,1),512,error=1)
        sd.fail=False
        for lun in range(2):
            command(lun,b'\x1b\0\0\0\2\0',eject=bool(lun))
        assert call(2)==3
        assert sd.clock==mmc.clock==128 and not mmc.hs
        assert not mmc.wide and mmc.reg[8]==2 and mmc.switches[-2:]==[2,0]
    packet=512
    for sd.fault in ('reject','mismatch','crc','exit',None):
        connect(packet)
        probe=b''.join(sd.pages[start+i] for i in range(32))
        assert command(0,rw(40,start,32),len(probe))==probe
        assert sd.wide==(sd.fault in ('exit','crc',None))
        if sd.fault=='exit':
            command(0,rw(42,start),512,probe[:512])
            assert sd.wide
        assert call(2)==(1 if sd.fault=='exit' else 0)
        assert not sd.wide and sd.reg[24]==0 and sd.clock==128 and sd.reg[8]==2
        assert cpu.mem_read(0x50010024,4)==pack('<I',0x003f0029)
    for sd.fault in ('unsupported','decline','clock','late_crc','mid_crc'):
        connect(packet)
        sd.fast_reads=0
        if sd.fault=='mid_crc': dma.occupied=True
        data=b''.join(sd.pages[start+i] for i in range(96))
        assert command(0,rw(40,start,96),len(data))==data
        dma.occupied=False
        assert sd.fast_reads==(2 if sd.fault in ('late_crc','mid_crc') else 0)
        assert sd.wide and sd.clock==128 and sd.reg[8]==0
        assert call(2)==0 and not sd.wide and sd.clock==128 and sd.reg[8]==2
    sd.fault=None
    cpu.mem_write(0x40180010,pack('<I',0))
    connect(packet)
    sd.fast_reads=0
    assert command(0,rw(40,start,96),len(data))==data
    assert not sd.fast_reads and sd.wide and sd.clock==128 and sd.reg[8]==0
    assert call(2)==0 and not sd.wide and sd.reg[8]==2
    cpu.mem_write(0x40180010,pack('<I',1))
    for mmc.fault,width in [('bad8',1),('mmc_reject',0)]:
        connect(packet)
        payload=bytes(range(256))*16
        command(1,rw(42,9000,8),4096,payload)
        assert mmc.wide==width and command(1,rw(40,9000,8),4096)==payload
        assert call(2)==2 and not mmc.wide
    mmc.fault=None
    for lun,card in enumerate((sd,mmc)):
        for card.fault in ('write_crc','status'):
            connect(packet)
            before=len(card.writes)
            command(lun,rw(42,10000,8),4096,bytes(4096),error=1)
            assert len(card.writes)==before+8 and card.clock==128
            assert command(lun,bytes.fromhex('030000001200'),18)[12:14]==bytes.fromhex('0c02')
            call(2)
        card.fault=None
    # Continuous OUT with no foreground call between packets. Check DMA
    # block sizes and bank ownership in both directions across the gap.
    for lun,card,lba in ((0,sd,12000),(1,mmc,0x2a0000-32)):
        connect(packet,1024)
        sectors=96 if lun else 288
        payload=b''.join(pack('<I',0x90140000+i)*128 for i in range(sectors))
        def stream():
            bus.send(1,cbw(lun,rw(42,lba,sectors),len(payload),True))
            bus.feed=[payload[i:i+packet] for i in range(0,len(payload),packet)]
            for _ in range(64):
                assert call()
                if bus.tx or not bus.feed or bus.reg.get(0xb20,0)&(1<<21): break
                if not bus.reg.get(0xb20,0)>>31 and bus.reg.get(0x81c)==0x10001: break
            bus.feed.clear()
            assert call()
        before=bus.overlap
        dma.moves.clear()
        stream()
        assert bus.overlap>before and bus.tx.pop()==(1,pack('<4sIIB',b'USBS',0xdeadbeef,0,0))
        bus.in_sizes.clear()
        assert command(lun,rw(40,lba,sectors),len(payload))==payload
        assert bus.in_sizes==[16384]*(sectors//32)+[13],bus.in_sizes
        for direction in (False,True):
            if direction and not lun:
                moves=[(n,addr) for m,w,n,addr in dma.moves if not m and w]
                assert moves==[(n,dma.write_base+bank*65536+i*3968*4)
                               for bank in (0,1) for i,n in enumerate([3968]*4+[512])]+[
                               (2048,dma.write_base),(2048,dma.write_base+8192)],moves
                continue
            banks=[addr for m,w,n,addr in dma.moves if w==direction and n==2048 and m==lun]
            assert len(banks)==sectors//16 and banks[0]==banks[4]!=banks[2]
            assert all(b-a==8192 for a,b in zip(banks[::2],banks[1::2]))
        assert not dma.reg[0x3a0] and not card.reg[0]&32
        assert call(2)==1<<lun

        connect(packet)
        before=len(card.writes)
        bus.reset_after=bus.overlap+2
        stream()
        assert bus.reset_after is None and not bus.tx
        assert len(card.writes)==before+(32 if lun else 128)
        assert call(2)==1<<lun
        # Reject the first group after OUT has already accepted packets
        # of the next. Neither retry nor submit the second group.
        connect(packet)
        card.fault='write_crc'
        before=len(card.writes)
        old=bus.overlap
        stream()
        assert bus.overlap>old and len(card.writes)==before+(32 if lun else 128)
        assert bus.tx.pop()==(1,pack('<4sIIB',b'USBS',0xdeadbeef,len(payload),1))
        assert bus.reg[0xb20]&(1<<21)
        control(33,255)
        assert call(2)==0
        for card.fault in ('dma_probe','dma_corrupt','dma_write'):
            connect(packet)
            before=len(card.writes)
            dma.moves.clear()
            failed=card.fault=='dma_write'
            command(lun,rw(42,lba,8),4096,payload[:4096],int(failed))
            assert not dma.reg[0x3a0] and not card.reg[0]&32
            assert not any(w for m,w,n,a in dma.moves)
            assert len(card.writes)==before+(0 if failed else 8)
            assert 39+lun in marks
            if card.fault=='dma_probe':
                assert card.clock==5 and 41+lun in marks and 33 not in marks
            if failed: assert 49 in marks
            assert command(lun,rw(40,lba,8),4096)==payload[:4096]
            assert call(2)==(0 if failed else 1<<lun)
        card.fault=None
    # Windows WRITE(10) from the B2F2D350 timeout, including PIO after
    # a failed probe, completed OUT status without XFRC and early XFRC.
    for mmc.fault in (None,'dma_probe','dma_corrupt'):
        connect(512)
        data=b''.join(pack('<I',i^0xdeadbeef)*128 for i in range(128))
        bus.drop_xfrc=True
        bus.early_xfrc=True
        before=len(mmc.writes)
        command(1,bytes.fromhex('2A000000092000008000'),65536,data)
        assert len(mmc.writes)==before+128 and mmc.clock==5
        assert mmc.writes[before:]==list(range(FIRST+0x920,FIRST+0x9a0))
        bus.drop_xfrc=bus.early_xfrc=False
        assert command(1,rw(40,0x920,128),65536)==data
        assert call(2)==2
    # Replay the actual Windows CBW payloads on both LUNs. Include the
    # successful small writes preceding the failed SD transfer. A 14-bit
    # transfer counter and 5-bit packet counter cannot represent 16 KiB.
    mmc.fault=None
    for lun,card,lba,trace in ((0,sd,0x35a00,'2A0000035A0000008000'),
                               (1,mmc,0x920,'2A000000092000008000')):
        phys=lba+(FIRST if lun else 0)
        for widths,pause in ((0x13,None),(0,None),(0x68,'clipped'),(0x68,0),
                             (0x68,7),(0x68,32),(0x68,65),(0x68,127)):
            connect(512,widths=widths)
            assert traces[50]==(512<<16)|widths
            if not lun:
                command(0,rw(42,0x2e000,8),4096,bytes(4096))
                command(0,rw(42,0x102ac),512,bytes(512))
            before=len(card.writes)
            dma.moves.clear()
            bus.out_sizes.clear()
            if pause=='clipped':
                bus.out_mask=0x1ff807ff
            bus.send(1,cbw(lun,bytes.fromhex(trace),len(data),True))
            assert call()
            stops=bus.stops
            for i in range(128):
                if pause==i:
                    assert call()
                    ticks+=6500000
                    assert call() and bus.stops==stops+1 and not bus.reg[0x14]&128
                    assert traces[53]==((1<<31)|(16384<<16)|((i%32)*512) if lun else
                                        (1<<17)|(128<<18)|(i*512))
                    assert traces[52]>>31 and traces[51]&0x7ffff
                bus.send(1,data[i*512:(i+1)*512])
                assert call()
            assert call()
            bus.out_mask=0x1fffffff
            assert bus.tx==[(1,pack('<4sIIB',b'USBS',0xdeadbeef,0,0))]
            bus.tx.clear()
            # Disabled endpoints have an unconsumed portion of their
            # original grant. Only bytes actually received count.
            unused=(8-pause%8)*512 if isinstance(pause,int) else 0
            assert sum(bus.out_sizes[:-1])-unused==65536 and max(bus.out_sizes)<=4096, (lun,widths,pause,bus.out_sizes)
            if pause is None:
                assert 47 not in marks and 54 not in marks
                if widths==0x13: assert bus.out_sizes[:-1]==[4096]*16
                else: assert max(bus.out_sizes)==1536
            elif pause=='clipped':
                assert 54 in marks and bus.out_sizes[:-1]==[512]*128
            else:
                assert all(x in marks for x in (47,54,55)) and 48 not in marks
                assert bus.out_sizes[-2]==512
            assert card.writes[before:]==list(range(phys,phys+128))
            assert card.clock==5 and card.wide==(65536 if lun else 1)
            moved=[n for m,w,n,a in dma.moves if w and m==lun]
            buffered=not lun and pause in (0,7)
            assert moved==([3968]*4+[512] if buffered else [2048]*8),moved
            if not lun:
                assert traces[61]==1 and all(traces[k]>0 for k in (58,59,60))
                assert 56 in marks and 57 not in marks
            assert command(lun,rw(40,lba,128),65536)==data
            assert call(2)==1<<lun

    # Real GHWCFG3 from Native 0005 (9A06B523). Before the read probe
    # stay on the buffered path. No ACMD23 or CMD25
    # until all 128 sectors have arrived. Check the last legal range.
    for sd.fault in (None,'no_hint','dma_corrupt','dma_tail'):
        connect(512,308,0x480)
        assert traces[50]==0x01340480
        lba=SD-128
        sd.ops.clear()
        before=len(sd.writes)
        bus.send(1,cbw(0,rw(42,lba,128),65536,True))
        assert call()
        for i in range(127):
            bus.send(1,data[i*512:(i+1)*512])
            assert call()
        assert len(sd.writes)==before and not any(op in (23,25) for op,*_ in sd.ops)
        control(33,255)
        assert len(sd.writes)==before
        dma.moves.clear()
        bus.out_sizes.clear()
        failed=sd.fault=='dma_tail'
        command(0,rw(42,lba,128),65536,data,int(failed))
        assert bus.out_sizes[:-1]==[1536]*42+[1024],bus.out_sizes
        assert sd.writes[before:]==list(range(lba,lba+(124 if failed else 128)))
        assert [a for c,a,*_ in sd.ops if c==25]==[lba]
        assert [a for c,a,*_ in sd.ops if c==23]==[128]
        if failed:
            assert 39 in marks and 49 in marks and 61 not in traces
            assert call(2)==0
            continue
        assert sd.clock==5 and sd.wide and traces[61]==1
        assert command(0,rw(40,lba,128),65536)==data
        if sd.fault=='no_hint':
            assert 57 in marks and 56 not in marks
            command(0,rw(42,lba,128),65536,data)
            assert [a for c,a,*_ in sd.ops if c==23]==[128]
        elif sd.fault=='dma_corrupt':
            assert 39 in marks and not any(w for m,w,n,a in dma.moves)
        else:
            assert 56 in marks and 37 in marks and 39 not in marks
            assert [c for c,*_ in sd.ops if c in (23,25,13)]==[23,25,13]
        assert call(2)==1
    sd.fault=None

    # Exercise both SD timing decisions while eMMC always alternates its
    # two 16 KiB banks, including the first 64 commands and the next one.
    def exercise_write(lun,card,addr,early=False):
        phys=addr+(FIRST if lun else 0)
        begin=len(card.ops)
        dma.moves.clear()
        old=bus.overlap
        fragments=[pack('<I',(phys+i)^0x711f0000)*128 for i in range(128)]
        bus.send(1,cbw(lun,rw(42,addr,128),65536,True))
        bus.feed=fragments.copy()
        dma.out_left=lambda: len(bus.feed)
        for _ in range(50):
            assert call()
            if bus.tx: break
        dma.out_left=None
        assert not bus.feed and bus.tx==[(1,pack('<4sIIB',b'USBS',0xdeadbeef,0,0))]
        bus.tx.clear()
        assert call()
        ops=[(c,a) for c,a,*_ in card.ops[begin:]]
        if lun:
            assert ops==[op for a in range(phys,phys+128,32) for op in
                         ((23,32),(25,a),(13,65536))],(addr,ops)
            banks=[a for m,w,n,a in dma.moves if m and w and n==2048]
            assert len(banks)==8 and banks[:4]==banks[4:]
            assert abs(banks[2]-banks[0])>=16384
            assert all(b-a==8192 for a,b in zip(banks[::2],banks[1::2]))
            assert bus.overlap>old and mmc.wide==65536 and mmc.clock==5
        else:
            assert ops==[(55,0x12340000),(23,16 if early else 128),(25,addr),(13,0x12340000)],ops
            assert (bus.overlap>old)==early
        assert all(card.pages[phys+i]==part for i,part in enumerate(fragments))

    lba=0x35a00
    for slow_hint in (16,128):
        connect(512,308,0x480)
        for lun in (0,1): command(lun,rw(40,lba),512)
        starts=[len(c.writes) for c in (sd,mmc)]
        for block in range(65):
            addr=lba+block*128
            exercise_write(0,sd,addr,not (block&8) if block<64 else slow_hint==128)
            exercise_write(1,mmc,addr)
            assert 68 not in traces and traces[69]>>31==1
        assert (traces[63]>>31)==(slow_hint==16),traces
        assert (traces[62]>(traces[63]&0x7fffffff))==(slow_hint==16)
        assert 0<=(traces[69]&0x7fffffff)-sum(traces[k] for k in (64,65,66))<=5
        for lun,card,stage in ((0,sd,63),(1,mmc,69)):
            phys=lba+(FIRST if lun else 0)
            assert card.writes[starts[lun]:]==list(range(phys,phys+65*128))
            assert traces[stage-2]==16 and all(traces[k]>0 for k in range(stage-5,stage-2))
        assert call(2)==3
    slow_hint=0

    # Check every physical LBA either side of the gap. Requests must
    # split exactly at the translation boundary, even with one sector left.
    connect(512,308,0x480)
    split=0x2a0000
    command(1,rw(40,lba),512)
    for addr in (split-128,split,COUNT-128,split-1,split-64,split-127):
        before=len(mmc.writes)
        mmc.ops.clear()
        command(1,rw(42,addr,128),65536,data)
        expected=[FIRST+x+(GAP if x>=split else 0) for x in range(addr,addr+128)]
        assert mmc.writes[before:]==expected
        groups=[a for c,a,*_ in mmc.ops if c==23]
        assert max(groups)<=32 and sum(groups)+sum(c==24 for c,*_ in mmc.ops)==128
        assert command(1,rw(40,addr,128),65536)==data
    assert call(2)==2

    # A reset, cable loss or timeout can leave only the delivered prefix.
    # No automatic retry of any LBA, including on a later DMA error.
    for lun,card,phys in ((0,sd,lba),(1,mmc,FIRST+lba)):
        for cause in ('bot','unplug','bus','timeout','dma_middle','status','write_crc'):
            connect(512,308,0x480)
            command(lun,rw(40,lba),512)
            before=len(card.writes)
            card.ops.clear()
            card.fault=cause
            bus.send(1,cbw(lun,rw(42,lba,128),65536,True))
            assert call()
            error=cause in ('status','write_crc','dma_middle')
            n=47
            if error: n=32 if lun else 48 if cause=='dma_middle' else 128
            for i in range(n):
                bus.send(1,data[i*512:(i+1)*512])
                assert call()
            assert [a for c,a,*_ in card.ops if c==23]==[32 if lun else 16]
            assert [a for c,a,*_ in card.ops if c==25]==[phys]
            if cause=='bot':
                control(33,255)
            elif cause=='bus':
                bus.reg[0x14]|=4096
                assert call()
            elif cause=='timeout':
                ticks+=6500000
                assert call()
                ticks+=67000000
                assert call() and 48 in marks
            if cause in ('timeout','dma_middle','status','write_crc'):
                for _ in range(3):
                    if bus.tx: break
                    assert call()
                residue=96*512 if lun and cause=='timeout' else 65536
                assert bus.tx==[(1,pack('<4sIIB',b'USBS',0xdeadbeef,residue,1))],(cause,bus.tx)
                bus.tx.clear()
                if cause=='dma_middle': assert 39+lun in marks
                if cause!='timeout': assert 49 in marks
                control(33,255)
            else:
                assert not bus.tx
            assert ((45+lun) in marks)==bool(lun and not error)
            assert 61+6*lun not in traces
            assert call(2)==(0 if lun and error else 1<<lun)
            assert not dma.reg[0x3a0] and not card.reg[0]&32 and not card.remaining
            if n<128: assert [c for c,*_ in card.ops].count(12)==(0 if lun else 1)
            expected=16 if lun and cause=='dma_middle' else 128 if n==128 else 32
            assert card.writes[before:]==list(range(phys,phys+expected)),cause
            assert all(card.pages[phys+i]==data[i*512:(i+1)*512] for i in range(expected))
            card.fault=None

    # Rejecting the eMMC count must not launch CMD25. A class reset
    # during the second bank must not resume stale data in the next CDB.
    for cause in ('cmd23','bot'):
        connect(512,308,0x480)
        command(1,rw(40,lba),512)
        mmc.ops.clear()
        before=len(mmc.writes)
        mmc.fault=cause
        bus.send(1,cbw(1,rw(42,lba,128),65536,True))
        assert call()
        for i in range(32 if cause=='cmd23' else 47):
            bus.send(1,data[i*512:(i+1)*512])
            assert call()
        if cause=='cmd23':
            for _ in range(3):
                if bus.tx: break
                assert call()
            assert bus.tx==[(1,pack('<4sIIB',b'USBS',0xdeadbeef,65536,1))]
            bus.tx.clear()
            assert not any(c==25 for c,*_ in mmc.ops) and len(mmc.writes)==before
        control(33,255)
        assert not dma.reg[0x3a0] and not mmc.remaining
        mmc.fault=None
        command(1,rw(40,lba),512)
        mmc.ops.clear()
        fresh=lba+256
        command(1,rw(42,fresh,128),65536,data)
        assert [a for c,a,*_ in mmc.ops if c==23]==[32]*4
        assert command(1,rw(40,fresh,128),65536)==data
        assert call(2)==2

    # A missing packet must not hold Windows until its SCSI timeout.
    mmc.fault=None
    connect(packet)
    before=len(mmc.writes)
    bus.send(1,cbw(1,rw(42,0x920,128),65536,True))
    assert call()
    bus.send(1,bytes(512))
    assert call()
    stops=bus.stops
    ticks+=6500000
    assert call() and bus.stops==stops+1 and bus.out_sizes[-1]==512
    ticks+=67000000
    assert call() and bus.reg[0xb20]&(1<<21)
    assert 47 in marks and 48 in marks and len(mmc.writes)==before
    assert bus.tx.pop()==(1,pack('<4sIIB',b'USBS',0xdeadbeef,65536,1))
    control(33,255)
    assert command(1,rw(40,0x920),512)==data[:512]
    assert call(2)==0
    for mmc.fault in ('unsupported','hs_reject','hs_mismatch','clock'):
        connect(packet)
        command(1,rw(42,12345,8),4096,payload[:4096])
        assert mmc.clock==128 and mmc.wide==65536 and not mmc.hs
        assert command(1,rw(40,12345,8),4096)==payload[:4096]
        assert call(2)==2
    mmc.fault=None
    # No SD: the internal unit still works. A nonblank boot sector must
    # pass through unchanged, even if it is not a FAT filesystem.
    cpu.mem_write(0x40160050,pack('<I',0x800))
    stored=bytes(range(256))*2
    mmc.pages[FIRST]=stored
    packet=512
    connect(packet)
    command(0,bytes(6),error=1)
    assert command(0,b'\3\0\0\0\x12\0',18)[12]==0x3a
    assert command(1,rw(40,0),512)==stored
    command(1,rw(42,12345),512,stored)
    assert command(1,rw(40,12345),512)==stored
    assert mmc.pages[FIRST]==stored and call(2)==2
    # Blank primary with an unexpected sector in the proposed root:
    # abort before the first metadata write, including the backup FAT.
    mmc.pages={FIRST+2142:stored}
    before=len(mmc.writes)
    connect(packet)
    bus.send(1,cbw(1,rw(42,10000),512,True))
    call()
    assert bus.tx.pop()[1][-1]==1 and len(mmc.writes)==before
    assert call(2)==0
    return dict(mmc_double_buffer=True,mmc_write_reset=True,mmc_write_recovery=True,mmc_timing=True,mmc_write_gap=True,
                sd_stream_cmd25=True,sd_stream_reset=True,sd_compare_modes=True,
                sd_write_sectors=128,sd_acmd23=True,sd_hint_fallback=True,sd_dma_tail_error=True,
                out_widths=True,out_readback=True,out_resume=[0,7,32,65,127],
                windows_write_lbas=[0x35a00,0x920],out_timeout=True,raw_dma=True,write_64k=True,out_status=True,burst_in=True,dma_rw_both=True,dma_fallback=True,write_overlap_both=True,mid_write_reset=True,
                mmc_high_speed=True,mmc_clock_fallback=True,sd_fast_write=True,sd_high_speed=True,sd_pipeline=True,sd_clock_fallback=True,cmd25=True,mmc_widths=[8,4,1],burst_out=True,write_errors=True,interleaved_scans=True,delayed_in=True,sd_4bit=True,sd_width_fallback=True,sd_mib_cmd18=64,internal_scan=True,windows_probes=True,vpd_ids=True,ep0_stall_recovery=True,rw16=True,no_sd=True,conflicting_metadata=True,packets=[512,64],luns=2,sd_writes=len(sd.writes),emmc_writes=len(mmc.writes),
                trim_gap=True,partial_write_cancel=True,range_checks=True,reset_recovery=True,safe_eject=True)


def reconnect(cpu,mmc,vbus,step):
    """Use one live core and one controller throughout. Do not restore RAM
    between cables. Supply a host reset only after a fresh device attach."""
    bus=mmc.usb
    cru=0x40180000
    events=[]
    def record(u,kind,address,size,value,ctx):
        if address in (cru+0xc0,cru+0x80,cru+0x98,BASE+0x10,BASE+0xe00,BASE+0x804):
            events.append((address,value,mmc.ticks))
    hooks=[cpu.hook_add(uc.UC_HOOK_MEM_WRITE,record,begin=a,end=b)
           for a,b in [(cru+0x80,cru+0xc0),(BASE,BASE+0xe00)]]

    def sequence(up):
        mask=0x10000 if up else 0x10001
        resets=[(v,t) for a,v,t in events if a==cru+0xc0]
        assert [v for v,t in resets]==[mask*2,mask*4,mask],events
        assert resets[0][1]<resets[1][1]<resets[2][1],resets
        expected=[(cru+0x80,0x800000),(cru+0x98,0x4000000)] if up else [
                  (cru+0x80,0x800080),(cru+0x98,0x4000400)]
        gates=[(a,v) for a,v,t in events if a in (cru+0x80,cru+0x98) and v in
               (0x800000,0x4000000,0x800080,0x4000400)]
        assert gates==expected,events
        if up:
            writes=[(a-BASE,v) for a,v,t in events if a>=BASE]
            assert writes==[(0x804,2),(0x10,1),(0xe00,15),(0xe00,0),(0x804,0)],events
            times=[t for a,v,t in events if a==BASE+0xe00]
            assert times[1]-times[0]>=10
        else:
            assert [v for a,v,t in events if a==BASE+0x804][-1]==2,events
            assert bus.reg.get(0x18,0)==0
        events.clear()

    def wait_for_cbw():
        # The host can see the CSW before EP1 OUT is rearmed. TIMER0
        # advances by a millisecond on every read in this board model.
        for _ in range(8):
            step(1)
            if len(bus.tx)==2 and bus.reg[0xb20]>>31:
                assert not bus.reg[0xb20]&(1<<21) and not bus.rx
                return
        raise AssertionError((case,bus.tx,bus.reg))

    def enumerate_both():
        bus.reg[0x14]=4096
        step(1)
        assert bus.reg[0x18]==0xc00c3c10
        bus.reg[0x14]=4096|8192
        step(1)
        bus.send(0,pack('<BBHHH',128,6,256,0,18),True)
        step(1)
        step(1)  # Virtual TIMER0 advances 1 ms per read, one FIFO event per pass.
        assert bus.tx.pop()[1][8:12]==bytes.fromhex('1b070332')
        bus.send(0,b'')
        for _ in range(2): step(1)  # Drain the status packet, then acknowledge XFRC.
        bus.send(0,pack('<BBHHH',0,9,1,0,0),True)
        for _ in range(3): step(1)
        assert bus.tx.pop()==(0,b'')
        bus.send(0,pack('<BBHHH',161,254,0,0,1),True)
        for _ in range(3): step(1)
        assert bus.tx.pop()==(0,b'\1')
        bus.send(0,b'')
        for _ in range(2): step(1)
        for lun in (0,1):
            bus.send(1,pack('<4sIIBBB16s',b'USBC',lun,36,128,lun,6,bytes.fromhex('120000002400')))
            wait_for_cbw()
            assert bus.tx.pop()==(1,pack('<4sIIB',b'USBS',lun,0,0))
            assert (b'INTERNAL' if lun else b'SD') in bus.tx.pop()[1]

            bus.send(1,pack('<4sIIBBB16s',b'USBC',lun,8,128,lun,10,bytes([0x25])))
            wait_for_cbw()
            assert bus.tx.pop()==(1,pack('<4sIIB',b'USBS',lun,0,0))
            assert bus.tx.pop()==(1,pack('>II',(COUNT if lun else SD)-1,512))
        events.clear()

    cycles=['eject','unplug','missed_reset','ahb_timeout','eject_again']
    for case in cycles:
        vbus(1)
        if case=='ahb_timeout':
            bus.reg[0x10]=0
            step(1)
            assert bus.reg[0x804]==2 and not any(a==BASE+0x10 for a,v,t in events)
            bus.reg[0x10]=1<<31
            events.clear()
            step(1300)
        else:
            step(1)
        sequence(True)
        if case=='missed_reset':
            step(1300)
            # One power cycle while VBUS stays high. Split at clock enable.
            start=next(i for i,e in enumerate(events) if e[:2]==(cru+0x80,0x800000))
            second=events[start:]
            del events[start:]
            sequence(False)
            events.extend(second)
            sequence(True)
            step(1500)
            assert not events,events
        enumerate_both()
        if case.startswith('eject'):
            for lun in (0,1):
                bus.send(1,pack('<4sIIBBB16s',b'USBC',lun,0,0,lun,6,bytes.fromhex('1b0000000200')))
                for _ in range(5): step(1)
                assert bus.tx.pop()==(1,pack('<4sIIB',b'USBS',lun,0,0))
            sequence(False)
            step(2000)
            assert not events,events
        vbus(0)
        step(1)
        if not case.startswith('eject'):
            sequence(False)
        assert not events and not bus.tx and not bus.rx
    for hook in hooks: cpu.hook_del(hook)
    return cycles
