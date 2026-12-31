"""Exercise linked Native decoders through virtual SD and DMA."""
from contextlib import contextmanager
from pathlib import Path
from struct import pack, iter_unpack
from tests.fatfs import FAT, HEAP
from tests.native_flac import BB_LOAD, SPAN_CYCLES, bb_cpu
from tools.build.native_core import dsd_taps

STREAM_BOX = 0x01018000


def preroll_frames(rate,dsd=False):
    return (rate*(500 if dsd else 600)+999)//1000


def preroll_blocks(rate,dsd=False):
    return (preroll_frames(rate,dsd)+511)//512


def music_blocks(transfers, rate=44100, dsd=False):
    count=preroll_blocks(rate,dsd)
    assert len(transfers)>count, (rate,len(transfers))
    assert b''.join(transfers[:count])==bytes(preroll_frames(rate,dsd)*8), rate
    return transfers[count:]


def first_music_block(transfers, complete, rate=44100, dsd=False):
    # Drain queued silence via IRQ6 without any foreground refill.
    for _ in range(preroll_blocks(rate)+1):
        if len(transfers)>preroll_blocks(rate,dsd): break
        complete()
    return music_blocks(transfers,rate,dsd)[0]


def wave(bits, frames, tag=1):
    width=bits//8
    stride=2*width
    fmt=pack('<4sIHHIIHH',b'fmt ',16,tag,2,44100,44100*stride,stride,bits)
    raw=bytes((17*i+123)&255 for i in range(frames*stride))
    body=b'WAVEJUNK'+pack('<I',3)+b'xyz\0'+fmt+b'data'+pack('<I',len(raw))+raw
    return (b'RIFF'+pack('<I',len(body))+body,
            b''.join(bytes(4-width)+raw[i:i+width] for i in range(0,len(raw),width)))


def dsf(ratio, order, groups, size):
    frames=groups*32768//ratio-7
    payload=bytes((i*37+(i>>5)*17+(i>>12)*29)&255 for i in range(groups*8192))
    h=pack('<4sQQQ4sQ6IQII4sQ',b'DSD ',28,size,92+len(payload),
           b'fmt ',52,1,0,2,2,88200*ratio,order,frames*ratio,4096,0,b'data',12+len(payload))
    # Independent reference, direct convolution of individual signed bits.
    taps=dsd_taps(ratio)
    pcm=bytearray(frames*8)
    for ch in range(2):
        data=b''.join(payload[i:i+4096] for i in range(ch*4096,len(payload),8192))
        bits=[-1,1]*(5*ratio//2)
        bits.extend(1 if x&(1<<i) else -1 for x in data for i in (range(8) if order==1 else range(7,-1,-1)))
        for frame in range(frames):
            end=(frame+6)*ratio
            total=sum(x*c for x,c in zip(bits[end-len(taps):end],taps,strict=True))
            pos=frame*8+4*ch
            pcm[pos:pos+4]=pack('<i',total*40330)
    return h+payload, bytes(pcm)


def dff(data, frames, ratio, pad=0):
    # Repack the two MSB-first DSF planes as interleaved DSD64 or DSD128 bytes.
    def chunk(tag, body):
        return tag+pack('>Q',len(body))+body
    props=chunk(b'FS  ',pack('>I',88200*ratio))+chunk(b'CHNL',b'\x00\x02SLFTSRGT')
    props+=chunk(b'CMPR',b'DSD '+bytes(2))
    raw=bytearray()
    for pos in range(92,len(data),8192):
        for pair in zip(data[pos:pos+4096],data[pos+4096:pos+8192],strict=True):
            raw.extend(pair)
    extra=chunk(b'JUNK',bytes(pad)) if pad else b''
    return chunk(b'FRM8',b'DSD '+extra+chunk(b'PROP',b'SND '+props)+chunk(b'DSD ',raw[:frames*(ratio//4)]))


def flac(bits,n,blocks=2,lpc8=False,verbatim=False,quiet=False,rate=44100):
    # Independent FLAC fixture. Mid = ramp, side = 1. Fixed or LPC
    # order one, Rice parameter one, positive unit residuals.
    def check(data,width,poly):
        v=0
        for b in data:
            v^=b<<(width-8)
            for _ in range(8):
                v=((v<<1)^(poly if v&(1<<(width-1)) else 0))&((1<<width)-1)
        return (v% (1<<width)).to_bytes(width//8,'big')
    def binary(x,width):
        return format(x,f'0{width}b')
    info=(rate<<44)|(1<<41)|((bits-1)<<36)|(n*blocks)
    stream=b'fLaC'+pack('>IHH',0x80000022,n,n)+bytes(6)+pack('>Q',info)+bytes(16)
    pcm=bytearray()
    for block in range(blocks):
        frame=pack('>HBBBH',0xfff8,0x73 if rate==192000 else 0x79,0xa8 if bits==16 else 0xac,block,n-1)
        frame+=check(frame,8,7)
        start=1 if quiet and block==0 else 10000+block
        if verbatim:
            assert bits==24
            frame=frame[:3]+bytes([0x1c])+frame[4:-1]
            frame+=check(frame,8,7)
            for channel in (1,0):
                frame+=b'\x02'+b''.join((i+channel).to_bytes(3,'big') for i in range(start,start+n))
        elif lpc8:
            # Predictor = (9*x[-1] - x[-2] - x[-7] + x[-8]) / 8.
            # The two lag differences cancel on the ramp.
            body=binary(78,8)+''.join(binary(start+j,bits) for j in range(8))
            body+='010000011'+''.join(binary(c&31,5) for c in (9,-1,0,0,0,0,-1,1))
        else:
            body=binary(64 if block else 18,8)+binary(start,bits)
            if block: body+='00010000001'  # precision 2, shift 0, coefficient 1
        if not verbatim:
            body+='0000000001'+'010'*(n-(8 if lpc8 else 1))+'00000000'+binary(1,bits+1)
            body+='0'*(-len(body)%8)
            frame+=int(body,2).to_bytes(len(body)//8,'big')
        stream+=frame+check(frame,16,0x8005)
        for i in range(start,start+n):
            pcm+=pack('<ii',(i+1)<<(32-bits),i<<(32-bits))
    return stream,bytes(pcm)


def check_ape(cpu, install, invoke, root, transfers, complete, ms_addr, worker):
    """Run linked APE code with delayed, stateful stand-ins for the two filter channels."""
    from unittest.mock import patch
    from tests.catalog_ota import arm, uc
    from tests.native_flac import word
    shared=0x01010000
    bb=None
    dma=0x01070000
    pending=None
    from tests.rockbox_ape import extra_high
    history=[0,0]
    filters=[]
    buffers=[]
    corrupt=None
    writes=[]

    def reset(u,kind,address,size,value,ctx):
        if value & 0x200000:
            assert pending is None
            history[:]=[0,0]
            filters[:]=[extra_high(),extra_high()] if value==0xa82ad000 else []

    def cru(u,kind,address,size,value,ctx):
        offset=address-0x40180000
        if offset in (0x8c,0x90,0xcc,0xc8):
            writes.append((offset,value))
        if offset==0xcc and value==0x40000:
            # Stock 78A open at 0x0228. BB must stay in reset through both pulses.
            assert writes[-8:]==[(0xcc,0x40004),(0x8c,0x02000000),(0x90,0x08000000),
                                (0xcc,0x00800080),(0xc8,0x00080008),(0xcc,0x00800000),
                                (0xc8,0x00080000),(0xcc,0x40000)], writes[-8:]

    cru_hook=cpu.hook_add(uc.UC_HOOK_MEM_WRITE,cru,begin=0x4018008c,end=0x401800cc)

    def launch(u,kind,address,size,value,ctx):
        nonlocal pending
        if word(u,dma+0x3a0)&3!=3: return
        assert pending is None
        src=word(u,dma+0x58)
        n=word(u,dma+28)
        assert word(u,dma+8)==src and word(u,dma+0x74)==n==block_size
        assert word(u,dma)==0x10600a0 and word(u,dma+0x60)==0x1060040
        channel=(word(u,0x106000c)>>29)&1
        assert channel==len(buffers)%2
        buffers.append(src)
        pending=(src,channel,bytes(u.mem_read(src,4*n)))

    def finish(u,kind,address,size,value,ctx):
        nonlocal pending
        if pending is None: return
        src,ch,data=pending
        assert u.mem_read(src,len(data))==data
        # Apply the result only at the first poll. Prediction must not
        # consume this plane before DMA finishes.
        if filters:
            data=filters[ch](data)
            if corrupt==ch:
                data=bytes([data[0]^1])+data[1:]
            u.mem_write(src,data)
        else:
            history[ch]+=ch+1
            u.mem_write(src,pack('<I',(int.from_bytes(data[:4],'little')+history[ch])&0xffffffff))
        u.mem_write(dma+0x3a0,bytes(4))
        pending=None

    def advance(count):
        bb.mem_write(shared,bytes(cpu.mem_read(shared,0x50000)))
        bb.emu_start(bb.reg_read(arm.UC_ARM_REG_PC)|1,65536,count=count)
        cpu.mem_write(shared,bytes(bb.mem_read(shared,0x50000)))

    def start():
        nonlocal bb
        bb=bb_cpu()
        bb.hook_add(uc.UC_HOOK_MEM_WRITE,reset,begin=0x1060020,end=0x1060020)
        bb.mem_map(0,65536)
        bb.mem_map(shared,0x61000)
        bb.hook_add(uc.UC_HOOK_MEM_WRITE,launch,begin=dma+0x3a4,end=dma+0x3a4)
        bb.hook_add(uc.UC_HOOK_MEM_READ,finish,begin=dma+0x3a0,end=dma+0x3a0)
        bb.mem_write(0,bytes(cpu.mem_read(0x01000000,65536)))
        sp,entry=word(bb,0),word(bb,4)
        assert sp==0x01049f80
        bb.reg_write(arm.UC_ARM_REG_SP,sp)
        bb.reg_write(arm.UC_ARM_REG_PC,entry)
        advance(500)
        assert word(cpu,shared)==0x31455041

    def ack(*args):
        if word(cpu,shared+8)!=word(cpu,shared+12):
            advance(150000)
            assert word(cpu,shared+8)==word(cpu,shared+12)

    # One 6.69 s frame with both channel silence flags set.
    total=294912
    desc=pack('<4sHH5I',b'MAC ',3990,0,52,24,4,0,16).ljust(52,bytes(1))
    header=pack('<HHIIIHHII',4000,0,total,total,1,16,2,44100,80)
    install(desc+header+pack('<II',0x80000000,3)+bytes(8))
    transfers.clear()
    now=word(cpu,ms_addr)
    def clock(dt):
        cpu.mem_write(ms_addr,pack('<I',now+dt))
    hook=cpu.hook_add(uc.UC_HOOK_MEM_READ,ack,begin=shared+12,end=shared+12)
    with patch.object(worker,'start',start):
        assert invoke('native_prepare',root,2)==5
        assert invoke('decoder_begin',5,0)
        assert invoke('decoder_seek',5000,0)
        assert invoke('decoder_step',0,0)==0
        for dt in (900,1800,2700):
            advance(100000)
            clock(dt)
            assert invoke('decoder_step',0,0)==0 and not transfers
        for _ in range(250+preroll_blocks(44100)):
            advance(250000)
            rc=invoke('decoder_step',0,0)
            if rc==3: break
            assert rc in (0,1)
            complete()
        assert rc==3
        assert b''.join(music_blocks(transfers))==bytes((total-5*44100)*8)
        # Freeze the worker after the second RUN acknowledgement.
        assert invoke('decoder_seek',4000,0)
        assert invoke('decoder_step',0,0)==0
        assert invoke('decoder_step',0,0)==0
        clock(4701)
        assert invoke('decoder_step',0,0)==0xffffffff
        invoke('native_close',0,0)
        # Synthetic Fast stereo residuals. Compare a partial-chunk seek
        # against sequential decoding, including the predictor history.
        clock(0)
        frames=2048
        # First residual 101 in the initial interval (19578 * 32768 / 512),
        # then zeros. APE reads each four-byte word in reverse order.
        residuals=pack('<I',(101*19578*64*2)>>8)+bytes(8184)
        desc=pack('<4sHH5I',b'MAC ',3990,0,52,24,4,0,8192).ljust(52,bytes(1))
        block_size=512
        for compression in (1000,2000,3000,4000,5000):
            header=pack('<HHIIIHHII',compression,0,frames,frames,1,16,2,44100,80)
            install(desc+header+bytes(4)+residuals)
            assert invoke('native_prepare',root,2)==5
            assert invoke('decoder_begin',5,0)
            for target in (0,1,29,40):
                buffers.clear()
                transfers.clear()
                if target:
                    assert invoke('decoder_seek',target,0)
                for _ in range(50+preroll_blocks(44100)):
                    rc=invoke('decoder_step',0,0)
                    if rc==3: break
                    assert rc in (0,1)
                    advance(1000000 if filters and not transfers else 250000)
                    complete()
                assert rc==3
                assert pending is None
                if compression!=1000:
                    assert len(buffers)==8
                    assert len(set(buffers))==(4 if target>=29 else 2)
                else:
                    assert not buffers
                if not target:
                    pcm=b''.join(music_blocks(transfers))
                    assert len(pcm)==frames*8 and any(pcm)
                    reference=pcm
                else:
                    assert transfers[0]==bytes(64*8)
                    pcm=b''.join(transfers[1:])
                    assert pcm==reference[8*(target*44100//1000):]
                    if target==1: assert any(pcm)
            invoke('native_close',0,0)
        # MAC 3990 edge vector, first 401 samples per channel. Reopen on
        # shared RAM after a one-bit fault on either filtered plane.
        block_size=401
        fixtures=Path(__file__).with_name('fixtures')
        extra=(fixtures/'ape-extra.ape').read_bytes()
        left=(32767,-32768,1,-1,0,2,-2)
        right=(-32768,32767,-2,2,1,-1,0)
        expected=b''.join(pack('<ii',left[i%7]<<16,right[i%7]<<16) for i in range(block_size))
        for corrupt,data,error in ((None,extra,0),(0,extra,4),(1,extra,4),
                                   (None,(fixtures/'ape-rice.ape').read_bytes()[:188],5),
                                   (None,extra,0)):
            buffers.clear()
            transfers.clear()
            install(data,exact=True)
            assert invoke('native_prepare',root,2)==5
            assert invoke('decoder_begin',5,0)
            for _ in range(120):
                rc=invoke('decoder_step',0,0)
                if rc in (3,0xffffffff): break
                assert rc in (0,1)
                advance(1000000 if not transfers else 250000)
                complete()
            assert word(cpu,shared+20)==error
            if error:
                assert rc==0xffffffff and not word(cpu,shared+36) and not transfers
            else:
                assert rc==3 and b''.join(music_blocks(transfers))==expected
            invoke('native_close',0,0)
        from tests.rockbox_ape import check_ape_regressions
        check_ape_regressions(install, invoke, root, transfers, complete, advance, music_blocks)
    cpu.hook_del(hook)
    cpu.hook_del(cru_hook)
    clock(0)
    transfers.clear()


@contextmanager
def dual_worker(worker,codec,magic,shared,intercept=None):
    """Run both linked CPUs. Yield at command or reverse file-I/O boundaries."""
    from unittest.mock import patch
    from tests.catalog_ota import arm, uc
    from tests.native_flac import word, BASE, ACC
    cpu=worker.cpu
    bb=None
    def advance():
        # Include the worker's mutable state and stack in the shared SRAM.
        bb.mem_write(shared,bytes(cpu.mem_read(shared,ACC-shared)))
        bb.emu_start(bb.reg_read(arm.UC_ARM_REG_PC)|1,shared-BASE,count=8000000)
        cpu.mem_write(shared,bytes(bb.mem_read(shared,ACC-shared)))

    def idle(u,kind,address,size,value,ctx):
        if address==shared+8 and word(u,shared+8)==word(u,shared+12):
            u.emu_stop()
        if codec in (0,4,8,9) and address==shared+28 and word(u,shared+24)!=word(u,shared+28):
            u.emu_stop()

    def start():
        nonlocal bb
        bb=bb_cpu()
        bb.mem_map(0,shared-BASE)
        bb.mem_write(0,bytes(cpu.mem_read(BASE,shared-BASE)))
        bb.mem_map(shared,ACC+0x11000-shared)
        sp,entry=word(bb,0),word(bb,4)
        assert shared<sp<=ACC and entry&1 and entry<shared-BASE
        bb.reg_write(arm.UC_ARM_REG_SP,sp)
        bb.reg_write(arm.UC_ARM_REG_PC,entry)
        bb.mem_write(shared,bytes(cpu.mem_read(shared,ACC-shared)))
        # Give SYS the first available turn as soon as the worker publishes
        # readiness. A second read of cmd_seq after magic could lose OPEN.
        if codec in (1, 2, 4, 7):
            ready = bb.hook_add(uc.UC_HOOK_MEM_WRITE, lambda u, *args: u.emu_stop(),
                                begin=shared, end=shared)
            bb.emu_start(entry,shared-BASE,count=800000)
            bb.hook_del(ready)
        else:
            bb.emu_start(entry,shared-BASE,count=800000)
        cpu.mem_write(shared,bytes(bb.mem_read(shared,ACC-shared)))
        assert word(cpu,shared)==magic, (codec,hex(word(cpu,shared)))
        bb.hook_add(uc.UC_HOOK_MEM_READ,idle,begin=shared+8,end=shared+8)
        if codec in (0,4,8,9): bb.hook_add(uc.UC_HOOK_MEM_READ,idle,begin=shared+28,end=shared+28)

    dsf_reads=[]
    def ack(*args):
        if bb and word(cpu,shared+8)!=word(cpu,shared+12):
            if intercept and intercept(word(cpu,shared+4)):
                return
            if magic==0x31525453 and word(cpu,shared+20)==9 and word(cpu,shared+4)==3:
                # The pending NEXT still exposes the plan consumed by SYS.
                dsf_reads.append(word(cpu,shared+88))  # BbStream.ahead.bytes
            before=word(cpu,BB_LOAD)
            advance()
            # DSD NEXT must finish without waiting for foreground file I/O.
            if magic==0x31525453 and word(cpu,shared+20) in (8,9) and word(cpu,shared+4)==3:
                assert (word(cpu,BB_LOAD)-before)&0xffffffff==SPAN_CYCLES
                assert word(cpu,shared+24)==word(cpu,shared+28)
            assert word(cpu,shared+8)==word(cpu,shared+12) or (
                codec in (0,4,8,9) and word(cpu,shared+24)!=word(cpu,shared+28)), (codec,hex(word(cpu,shared+20)))

    watch=shared+12
    hook=cpu.hook_add(uc.UC_HOOK_MEM_READ,ack,begin=watch,end=watch)
    try:
        with patch.object(worker,'start',start):
            yield dsf_reads
    finally:
        cpu.hook_del(hook)


MP3_FRAME=bytes.fromhex('ff fb 90 00')+bytes(417-4)
MP3_MONO=MP3_FRAME[:3]+b'\xc0'+MP3_FRAME[4:]
MP3_PCM_SHA256='3c9175b2dbfeff4a54f26da08374961a77bff67ba4764e74130107b1f0677b1f'
AAC_PCM_SHA256='1a5099eb106b2e7b32b1951084040371c2f91aef03ceea322edf8f9e085c7069'


# Table 1 encodes (+1,0) as 010 or (-1,0) as 011. Only the
# first granule of channel 0 has data. Side info starts with
# main_data_begin, private bits and scfsi, then length, pair
# count, global gain, scalefac_compress and table selection.
def impulse(base, gain, code, back=0, pairs=1):
    size,offset=(17,18) if base==MP3_MONO else (32,20)
    side=f'{back:09b}'.ljust(offset,'0')+f'{pairs+2:012b}{pairs:09b}{gain:08b}'+'0'*5+'00001'*3
    info=int(side.ljust(size*8,'0'),2).to_bytes(size,'big')
    return (base[:4]+info+code).ljust(len(base),b'\0')


MP3_PULSE=impulse(MP3_FRAME,200,b'\x40')


def pulse_file(ext):
    if ext=='mp3':
        return MP3_PULSE+MP3_FRAME*5
    return (Path(__file__).parent/'fixtures'/('pulse.'+ext)).read_bytes()


def aac_drc(samples, steps):
    # Prepend a 31-bit FIL element to each AAC-LC access unit. The three
    # payload bytes carry EXT_DYNAMIC_RANGE, a reference level of 80 and
    # a single signed gain in steps of 1/24 octave. Retain the CPE and END.
    gain=abs(steps) | (0x80 if steps<0 else 0)
    prefix=(0b110_0011<<24) | (0xb1<<16) | (80<<9) | gain
    stream=bytearray()
    for sample in samples:
        bits=(prefix<<(8*len(sample))) | int.from_bytes(sample,'big')
        assert sample[-1]&0x7f  # Room for one more pad bit after END in this fixture.
        n=len(sample)+4
        body=(bits<<1).to_bytes(n,'big')
        stream+=bytes.fromhex('ff f1 50')+(0x800000 | ((n+7)<<5) | 31).to_bytes(3,'big')+b'\xfc'
        stream+=body
    return bytes(stream)


def check_aac(data, pcm, decode):
    from hashlib import sha256
    assert len(pcm)==9*1024*8
    assert sha256(pcm).hexdigest()==AAC_PCM_SHA256
    assert all(not (v&3) for v, in iter_unpack('<I',pcm))
    assert any(v&0xfffc for v, in iter_unpack('<I',pcm))

    # Rewrap the same access units with a CRC field, then as raw MP4 samples.
    samples=[]
    crc=bytearray()
    while data:
        n=(int.from_bytes(data[3:6],'big')>>5)&8191
        assert data[:3]==bytes.fromhex('ff f1 50') and 7<n<=len(data)
        samples.append(data[7:n])
        crc+=b'\xff\xf0'+data[2:3]+((n+2)<<5|31|0x800000).to_bytes(3,'big')+data[6:7]
        crc+=bytes(2)+samples[-1]
        data=data[n:]
    assert len(samples)==9
    # Exercise both integer-shift branches and a fractional Q28 gain.
    # Allow for quantization of the spectrum before the inverse transform.
    reference=[v for v, in iter_unpack('<i',pcm)]
    # Preserve the corrected Q31 output including bits below the gain tolerance.
    for steps,digest in ((12,'a3eb7c29a24cfe1bf5a5df7adb9bd37f501ce4b66c9b7552718986feec1637b2'),
                         (-36,'4dd0048919aad20961e5afa09d83ddb6d8a936630e279c4979ba53b20687976d')):
        scaled=decode(aac_drc(samples,steps))
        assert len(scaled)==len(pcm)
        assert sha256(scaled).hexdigest()==digest, steps
        gain=2**(steps/24)
        error=sum((y-x*gain)**2 for x,(y,) in zip(reference,iter_unpack('<i',scaled)))
        assert error < 1e-8*gain**2*sum(x*x for x in reference), (steps,error)
    # The third lap crosses the 8192-byte refill boundary. Only its first
    # packet (like the second lap's) inherits overlap from the previous lap.
    repeated=decode(bytes(crc)*3)
    assert len(repeated)==3*len(pcm) and repeated[:len(pcm)]==pcm
    for ms in (101, 501, 626):
        assert decode(bytes(crc)*3,seek=ms)==repeated[8*(ms*44100//1000):], ms
    # More than 128 KiB. The shorter final packets put the requested
    # sample past the estimated duration but inside the final packet.
    second=crc[len(samples[0])+9:len(samples[0])+len(samples[1])+18]
    stream=bytes(second)*320+bytes(crc)*2
    ms=(338*1024-100)*1000//44100
    for live in (False,True):
        assert decode(stream,seek=ms,live=live)==pcm[8*(ms*44100//1000-329*1024):]
    for i in (1,2):
        assert repeated[i*len(pcm)+8192:(i+1)*len(pcm)]==pcm[8192:]
    decode(bytes(crc[:-1]),truncated=True)

    def words(*values):
        return pack('>'+len(values)*'I',*values)
    def box(tag,body):
        return words(8+len(body))+tag+body
    def desc(tag,body):
        return bytes([tag,len(body)])+body
    # AAC-LC, 44100 Hz stereo. A single chunk and two time-to-sample runs.
    asc=desc(5,bytes.fromhex('12 10 56 e5 00'))
    config=desc(4,b'@\x15'+bytes(11)+asc)
    esds=box(b'esds',words(0)+desc(3,b'\0\1\0'+config+desc(6,b'\2')))
    entry=box(b'mp4a',pack('>6xH8xHH4xI',1,2,16,44100<<16)+esds)
    ftyp=box(b'ftyp',b'M4A '+words(0)+b'isom')
    tail=137
    frames=8*1024+tail
    tables=(box(b'stsd',words(0,1)+entry)+box(b'stsz',words(0,0,9,*map(len,samples)))+
            box(b'stco',words(0,1,len(ftyp)+8))+box(b'stsc',words(0,1,1,9,1))+
            box(b'stts',words(0,2,8,1024,1,tail)))
    mdia=box(b'mdhd',words(0,0,0,44100,frames,0))+box(b'minf',box(b'stbl',tables))
    head=ftyp+box(b'mdat',b''.join(samples))
    m4a=head+box(b'moov',box(b'trak',box(b'mdia',mdia)))
    assert decode(m4a)==pcm[:frames*8]
    assert decode(m4a,seek=101)==pcm[(101*44100//1000)*8:frames*8]
    # A single edit skips encoder delay and cuts the tail. The movie clock
    # runs in milliseconds while media time is in samples.
    mvhd=box(b'mvhd',words(0,0,0,1000,150,0))
    first=1024+53
    end=first+150*44100//1000
    for version,times in ((0,words(150,first)),(1,pack('>QQ',150,first))):
        elst=box(b'elst',words(version<<24,1)+times+words(1<<16))
        trak=box(b'trak',box(b'edts',elst)+box(b'mdia',mdia))
        edited=head+box(b'moov',mvhd+trak)
        seek=101 if version else 0
        assert decode(edited,seek=seek)==pcm[(first+seek*44100//1000)*8:end*8]


def check_dual(worker, install, invoke, root, transfers, complete, timer, run, ms_addr):
    from tests.native_errors import check_worker
    from tests.native_flac import word
    cpu=worker.cpu
    # Synthetic stereo impulses, 8192 s16le frames at 44100 Hz. Frame k is
    # (12000,-7000) for k%157==0, zero otherwise. Encoded by FFmpeg 9.1
    # with +bitexact, wmav2, libvorbis, aac (ADTS) and alac (+faststart).
    for codec,ext,magic in [(1,'wma',0x31414d57),(4,'ogg',0x3147474f),
                            (2,'aac',0x31434141),(7,'m4a',0x31434c41)]:
        shared=0x01010000 if codec==7 else 0x01020000
        data=pulse_file(ext)
        def decode(data,seek=0,truncated=False,rate=44100,live=False):
            install(data,exact=True)
            transfers.clear()
            with dual_worker(worker,codec,magic,shared):
                assert invoke('native_prepare',root,2)==codec,ext
                assert invoke('decoder_begin',codec,0), (ext,hex(word(cpu,shared+20)))
                if seek:
                    assert invoke('decoder_step',0,0)==0
                    assert invoke('decoder_live_seek' if live else 'decoder_seek',seek,0)
                for _ in range(160+preroll_blocks(rate)):
                    rc=invoke('decoder_step',0,0)
                    if rc==3 or (truncated and rc==0xffffffff): break
                    assert rc in (0,1), (ext,rc,hex(word(cpu,shared+20)))
                    complete()
                assert rc==(0xffffffff if truncated else 3), (ext,rc,len(transfers))
                assert word(cpu,BB_LOAD)>0 and not word(cpu,BB_LOAD+4)
                pcm=None if truncated else b''.join(music_blocks(transfers,rate))
                invoke('native_close',0,0)
            return pcm
        pcm=decode(data)
        assert len(pcm)>=4096*8 and any(pcm),(ext,len(pcm))
        if codec==1:
            from tests.rockbox_wma import check_wma
            check_wma(decode)
        if codec==7:
            from tests.rockbox_alac import check_alac
            expected=b''.join(pack('<ii',12000<<16,-7000<<16) if k%157==0 else bytes(8)
                              for k in range(8192))
            assert pcm==expected,(len(pcm),pcm[:8],expected[:8])
            check_alac(decode)
        if codec==4:
            from tests.vorbis_pcm import check_vorbis
            check_vorbis(decode)
        if codec==2:
            check_aac(data,pcm,decode)
        check_worker(worker, timer, invoke, root, codec, data, magic, shared, install, run, transfers, ms_addr, complete)
    check_worker(worker, timer, invoke, root, 6, flac(16, 1408)[0], None, None, install, run, transfers, ms_addr, complete)


def check_pcm(call, root, sd, slot, invoke, transfers, complete, pumps,
              flac_bb, mmc, ms_addr, key_log, charge_trial, power_action, locked_power, poll, event,
              switch_playing):
    from tests.native_flac import SHARED, word
    spc=2048 if slot else 8
    size=3*spc*512
    old=sd.storage
    def install(data,exact=False):
        chain=(37,39,38)
        sd.storage=old.copy()
        # Most cases include read-ahead padding. Container EOF tests
        # use the exact FAT file size and terminate its cluster chain.
        if exact:
            assert not slot
            entry=bytearray(sd.storage[HEAP])
            entry[60:64]=pack('<I',len(data))
            sd.storage[HEAP]=bytes(entry)
            # Keep the fragmented prefix. Large raw ALAC packets and APE
            # seek tables need more than the original three clusters.
            count=(len(data)+spc*512-1)//(spc*512)
            assert 0<count<=512//4-chain[0]  # One FAT32 sector, starting at cluster 37.
            chain=(chain+tuple(range(40,40+max(0,count-3))))[:count]
            fat=bytearray(sd.storage[FAT])
            for cluster,nxt in zip(chain,chain[1:]+(0x0fffffff,)):
                fat[4*cluster:4*cluster+4]=pack('<I',nxt)
            sd.storage[FAT]=bytes(fat)
        assert len(data)<=len(chain)*spc*512
        for i in range(0,len(chain)*spc*512,512):
            cluster,sector=divmod(i//512,spc)
            sd.storage[HEAP+(chain[cluster]-2)*spc+sector]=data[i:i+512].ljust(512,b'\0')

    def metadata():
        call('REBUILD_LIBRARY')
        for _ in range(120):
            state=call('GET_STATE')
            if state['library_stage'] in (0,6):
                break
        assert state['library_stage']==0 and state['library_version']
        return call('GET_TRACK_INFO',[1])['tracks'][0]

    def play():
        assert call('PLAY',[(1,1)],0,False,0)=={}
        # IRQs are held. Neither the command ACK nor a GET_STATE during
        # preroll is allowed to start the remote's clock.
        assert call('GET_STATE')['playback']==2

    def started(position=0):
        poll()
        state=call('GET_STATE')
        assert state['playback']==1 and state['position_ms']==position,state
        playing=[v for name,v in mmc.take_events() if name=='PLAYBACK_CHANGED' and v['playback']==1]
        assert playing==[dict(playback=1,position_ms=position)],playing

    def wait_for_preroll():
        # Early silent DMA does not imply the WAV fill is complete.
        # Hold IRQ6 while the foreground queues nine source blocks.
        for _ in range(50):
            if transfers: break
            poll()
        assert transfers==[bytes(512*8)]
        for _ in range(9): poll()

    def stop():
        assert call('STOP')=={} and call('GET_STATE')['playback']==0

    def run(codec, data, expected, seek=0, *, rate=None, exact=False):
        transfers.clear()
        install(data,exact=exact)
        assert invoke('native_prepare',root,2)==codec
        assert not sd.width
        pins=word(flac_bb.cpu,0x50010024)&63
        assert invoke('decoder_begin',codec,0)
        wide=sd.profile not in ('narrow','bad_wide_data','lost_width_ack')
        assert sd.width==wide and sd.reg[2]==0
        assert word(flac_bb.cpu,0x50010024)&63==(21 if wide else pins)
        if sd.profile!='bad_hs_burst':
            high=wide and sd.profile not in ('standard','bad_hs','bad_hs_data')
            assert sd.source==((5 if slot else 2) if high else 128),(codec,sd.profile,sd.source)
        if seek:
            assert invoke('decoder_step',0,0)==0
            assert invoke('decoder_live_seek' if codec==0 else 'decoder_seek',seek,0)
        if codec in (0,8,9):
            # The next clock service includes time spent opening the file.
            now=word(flac_bb.cpu,ms_addr)
            flac_bb.cpu.mem_write(ms_addr,pack('<I',now+270))
            assert invoke('decoder_step',0,0)==0 and not transfers, (codec,'prime only')
            if codec in (8,9) and not seek and len(expected)>=3072*8:
                for _ in range(11):
                    assert invoke('decoder_step',0,0)==0 and not transfers
                assert invoke('decoder_step',0,0)==1 and transfers==[bytes(512*8)]
                complete()
        if rate is None:
            rate=88200 if codec in (8,9) else 44100
        for _ in range(180+preroll_blocks(rate)):
            rc=invoke('decoder_step',0,0)
            if rc==3: break
            assert rc in (0,1), (codec,rc)
            complete()
        assert rc==3
        if codec in (0,6,8,9):
            assert word(flac_bb.cpu,BB_LOAD)>0 and not word(flac_bb.cpu,BB_LOAD+4)
        pcm=b''.join(music_blocks(transfers,rate,codec in (8,9)))
        assert pcm==expected[8*(seek*rate//1000):], (codec,seek,len(pcm),pcm[:8],expected[:8])
        if sd.profile=='bad_hs_burst':
            assert sd.width and sd.source==128 and sd.reg[2]==0
        invoke('native_close',0,0)
        assert not sd.width and sd.source==128 and sd.reg[2]==2
        assert word(flac_bb.cpu,0x50010024)&63==pins
        if codec in (0,8,9):
            flac_bb.cpu.mem_write(ms_addr,pack('<I',now))

    if not slot:
        # A long FAT32 chain covering 81 sectors. Validate the final link
        # even when it comes from the last read-ahead group.
        install(wave(16,100)[0])
        end=81*128-1
        root_page=bytearray(sd.storage[HEAP])
        root_page[60:64]=pack('<I',(end-37+1)*spc*512)
        sd.storage[HEAP]=bytes(root_page)
        chain=bytearray(sd.storage[FAT])+bytearray(80*512)
        for cluster in range(37,end):
            chain[4*cluster:4*cluster+4]=pack('<I',cluster+1)
        for i in range(81):
            sd.storage[FAT+i]=bytes(chain[512*i:512*i+512])
        # The preceding FAT free-space scan uses the fast SD path too.
        assert sd.max_sd_read>=8*512 and not sd.reject_burst
        assert invoke('native_prepare',root,2)==255
        sd.storage[FAT+80]=sd.storage[FAT+80][:-4]+pack('<I',0x0fffffff)
        start=len(sd.commands)
        assert invoke('native_prepare',root,2)==3
        commands=sd.commands[start:]
        assert commands.count(18)==5 and commands.count(17)<10, commands
        invoke('native_close',0,0)
        # Reject the first multi-sector command and finish via single reads.
        sd.reject_burst=True
        assert invoke('native_prepare',root,2)==3 and not sd.reject_burst
        invoke('native_close',0,0)
        # Clear the deliberate single-sector fallback before testing codecs.
        sd.storage=old.copy()
        invoke('card_remount',0,0)

    if not slot:
        check_ape(flac_bb.cpu,install,invoke,root,transfers,complete,ms_addr,flac_bb)

    # Exercise the production loader with BB held in reset. Check both
    # images on a warm load and force independent recovery of each copy.
    cpu=flac_bb.cpu
    mmc_start=len(mmc.commands)
    for idx in (1,2,3,0,1):
        assert invoke('dual_load',idx,0)==1
        mark=len(mmc.commands)
        assert invoke('dual_load',idx,0)==1 and len(mmc.commands)==mark
        for address in (0x01000000,0x03014000):
            original=bytes(cpu.mem_read(address,4))
            cpu.mem_write(address,bytes([original[0]^1])+original[1:])
            assert invoke('dual_load',idx,0)==1
            assert bytes(cpu.mem_read(address,4))==original
    assert 18 in mmc.commands[mmc_start:]
    if not slot:
        # A refused CMD23 must revalidate the slot and reload via CMD17.
        mark=len(mmc.commands)
        previous=mmc.mode
        mmc.mode='reject_count'
        try:
            assert invoke('dual_load',2,0)==1
        finally:
            mmc.mode=previous
        fallback=mmc.commands[mark:]
        assert fallback.count(23)==1 and 18 not in fallback and fallback.count(17)>16

    if not slot:
        check_dual(flac_bb,install,invoke,root,transfers,complete,mmc,run,ms_addr)

    with dual_worker(flac_bb,0,0x31525453,STREAM_BOX):
        # Silent MPEG-1 Layer III stereo frames at 128 kbps. The third lap
        # reaches the last KiB of the PCM ring. Keep decoding past wrap.
        frame=MP3_FRAME
        if not slot:
            run(0,frame*28,bytes(28*1152*8))

            from hashlib import sha256

            def read_mp3(entry, frames, announced=None):
                transfers.clear()
                assert invoke('native_prepare',root,entry)==0, entry
                assert invoke('decoder_begin',0,0), entry
                assert word(flac_bb.cpu,STREAM_BOX+60)==29
                if announced is not None:
                    assert word(flac_bb.cpu,STREAM_BOX+64)==announced
                for _ in range(120+preroll_blocks(44100)):
                    rc=invoke('decoder_step',0,0)
                    if rc==3: break
                    assert rc in (0,1)
                    complete()
                pcm=b''.join(music_blocks(transfers))
                assert rc==3 and len(pcm)==frames*1152*8
                invoke('native_close',0,0)
                return pcm

            mono=MP3_MONO
            install(pulse_file('mp3'),exact=True)
            reference=read_mp3(2,6)
            left,right=zip(*iter_unpack('<ii',reference))
            assert (min(left),max(left))==(-324038192,55791704) and not any(right)
            assert all(x&7==0 for x in left) and sum(bool(x&8) for x in left)>700
            # Rockbox libmad FPM_64BIT + OPT_ACCURACY, raw synthesis
            # samples saturated to [-2^28, 2^28-1] and shifted left by 3.
            assert sha256(reference).hexdigest()==MP3_PCM_SHA256

            # LAME VBR quality 2, 44.1 kHz stereo noise (seed 901).
            # The last 13 frames use the reservoir. Check every Q31 bit
            # against the corrected libmad worker before optimization.
            vbr_data=(Path(__file__).parent/'fixtures/mp3-vbr.mp3').read_bytes()
            install(vbr_data,exact=True)
            vbr_pcm=read_mp3(2,14)
            assert sha256(vbr_pcm).hexdigest()==(
                '59bd46d139f2b445091648ad9e685a3071f31aedce87d67d3e9fd77393ddd01c')
            for ms in (1, 237, 365):
                run(0,vbr_data,vbr_pcm,seek=ms,exact=True)

            # Nine zero pairs (one bit each) put the pulse in subband 1.
            # Unlike subband 0 this exercises DCT coefficient cos(12*pi/64).
            install(impulse(frame,200,b'\xff\xa0',pairs=10)+frame*5,exact=True)
            assert sha256(read_mp3(2,6)).hexdigest()=='9073d9bcc7fa192a1e5f5096101069f2cc4cfbd7013f7e00bc557ed29f2f9fe0'

            # All three Huffman bits are in the previous frame's last byte.
            install(frame[:-1]+b'\x40'+impulse(frame,200,b'',back=1)+frame*4,exact=True)
            assert read_mp3(2,6)==bytes(1152*8)+reference[:-1152*8]

            # Increase gain by 12 (8x), then reverse polarity after decay.
            install(impulse(mono,212,b'\x40')+mono*2+impulse(mono,212,b'\x60')+mono*2,exact=True)
            left,right=zip(*iter_unpack('<ii',read_mp3(2,6)))
            assert left==right and min(left)==-0x80000000 and max(left)==0x7ffffff8

            # The first frame starts six bytes before the 4 KiB boundary.
            # Its Xing frame count must survive refilling the input buffer.
            xing=frame[:36]+b'Xing'+pack('>II',1,5)+frame[48:]
            install(bytes(4090)+xing+frame*5,exact=True)
            assert read_mp3(2,6,6*1152)==bytes(6*1152*8)

            # Untagged VBR starts at 320 kb/s, then uses five 128 kb/s
            # frames. The first header alone underestimates duration by half.
            untagged=bytes.fromhex('ff fb e0 00')+bytes(1040)+frame*5
            install(untagged,exact=True)
            assert read_mp3(2,6,len(untagged)*8*44100//160000)==bytes(6*1152*8)
            run(0,untagged,bytes(6*1152*8),seek=100,exact=True)

            # Keep untagged sync words before the old midpoint shortcut.
            # Use real MP3 directory entries and exact file sizes.
            from tests.fs_api_tags import catalog
            # ID3v2.3 with a two-byte TIT2 payload and synchsafe tag size 32758.
            tag = b'ID3\x03\0\0\0\x01\x7f\x76TIT2\0\0\0\x02\0\0\0x'.ljust(32768, b'\0')
            prefixes = (b'', bytes(3584), bytes(4096), bytes(8192), tag, tag+bytes(8192))
            tracks = {f'mp3_{i}': (prefix+MP3_PULSE+frame*23, {}) for i, prefix in enumerate(prefixes)}
            sd.storage = old.copy()
            for lba, sector in catalog(False, tracks).items():
                if lba == FAT or lba >= HEAP:
                    sd.storage[lba] = sector
            expected=reference+bytes(18*1152*8)
            for entry,prefix in enumerate(prefixes,1):
                assert read_mp3(entry,24)==expected, len(prefix)

        # Legal ancillary fill contains hundreds of apparent sync words.
        # Only the first PCM slice may be short after an intra-frame seek.
        def mp3_seeks(data, targets, gap=0):
            install(data)
            assert invoke('native_prepare',root,2)==0
            assert invoke('decoder_begin',0,0)
            for index,ms in enumerate(targets):
                silent=1 if index else preroll_blocks(44100)
                transfers.clear()
                assert invoke('decoder_seek',ms,0)==1
                for _ in range(40+silent):
                    rc=invoke('decoder_step',0,0)
                    assert rc in (0,1), ('MP3 seek',ms,rc,[len(t) for t in transfers])
                    complete()
                    if len(transfers)>=silent+4: break
                assert len(transfers)>=silent+4
                if index: assert transfers[0]==bytes(64*8)
                else: music_blocks(transfers)
                first=ms*44100//1000
                assert len(transfers[silent])==8*min(512,1152-first%1152)
                assert all(len(t)>512 for t in transfers[silent+1:])
                from tools.diagnostics.journal import native_event
                raw=flac_bb.cpu.mem_read(key_log+225*14,24*14)
                events=sorted(iter_unpack('<IIHI',raw),key=lambda row:row[0]&0xffffff)
                trace={native_event(row[0],row[1],row[2]|65536,row[3])['action']:row[3] for row in events if row[0]}
                assert trace['sent']==ms and trace['mp3_ready_byte']>=trace['mp3_seek_byte'], trace
                ordinal=first//1152
                offset=ordinal*417+(ordinal//2*105 if data[36:40]==b'Xing' else 0)
                assert trace['mp3_ready_byte']==offset+gap, trace
                if ms>=5000:
                    # The distant jump must start in the target window.
                    assert offset-trace['mp3_seek_byte']<=16384, trace
                if gap:
                    assert trace['mp3_rejected']>64, trace
            invoke('native_close',0,0)

        filled=frame[:40]+bytes([255])*377
        if not slot:
            mp3_seeks(filled*28,[88,200,0])
            mp3_seeks(filled*2+bytes([255])*377+filled*26,[88],gap=377)
        else:
            targets=[68000,66000,90000,5000,38000,0]
            mp3_seeks(filled*(size//417),targets)
            frame160=bytes.fromhex('ff fb a0 00')+bytes(36)+bytes([255])*482
            vbr=bytearray((filled+frame160)*3000)
            xing=b'Xing'+pack('>III',7,5999,len(vbr))+bytes(i*256//100 for i in range(100))
            vbr[36:36+len(xing)]=xing
            mp3_seeks(bytes(vbr),targets)

    from tools import full_ota as wire
    sample,pcm=flac(16,1408)
    install(sample)
    # A transfer completes while output selection has paused the queue.
    # TIMER0 advances during the switch, but clock_service only catches up
    # after decoder_step has submitted the first new DMA descriptor.
    assert invoke('native_prepare',root,2)==6 and invoke('decoder_begin',6,0)
    transfers.clear()
    for _ in range(10):
        if invoke('decoder_step',0,0)==1: break
    assert transfers==[bytes(512*8)]
    assert invoke('decoder_pause',1,0)
    complete()
    assert len(transfers)==1
    now=word(flac_bb.cpu,ms_addr)
    mmc.ticks+=1612
    assert invoke('decoder_pause',0,0)
    assert invoke('decoder_step',0,0)==1 and len(transfers)==2
    flac_bb.cpu.mem_write(ms_addr,pack('<I',now+1612))
    assert invoke('decoder_step',0,0)==1
    # A real stall must still time out even if the foreground clock stops.
    mmc.ticks+=1001
    assert invoke('decoder_step',0,0)==0xffffffff
    invoke('native_close',0,0)
    flac_bb.cpu.mem_write(ms_addr,pack('<I',now))
    transfers.clear()

    # Corrupt resource sectors while leaving both the boot receipt and file valid.
    read=mmc.scan_read
    def damaged(lba):
        data=read(lba)
        if lba>(wire.B if slot else wire.A)+0x200:
            return bytes([data[0]^1])+data[1:]
        return data
    assert invoke('native_prepare',root,2)==6
    mmc.scan_read=damaged
    assert not invoke('decoder_begin',6,0)
    mmc.scan_read=read
    assert flac_bb.bb is None
    invoke('native_close',0,0)

    # A worker that stops answering before the first frame cannot stall PLAY forever.
    assert invoke('native_prepare',root,2)==6 and invoke('decoder_begin',6,0)
    flac_bb.fault='stalled'
    assert invoke('decoder_step',0,0)==0
    now=word(flac_bb.cpu,ms_addr)
    transfers.clear()
    flac_bb.cpu.mem_write(ms_addr,pack('<I',now+430))
    assert invoke('decoder_step',0,0)==0 and not transfers
    flac_bb.cpu.mem_write(ms_addr,pack('<I',now+2100))
    assert invoke('decoder_step',0,0)==0xffffffff
    flac_bb.cpu.mem_write(ms_addr,pack('<I',now))
    flac_bb.fault=None
    invoke('native_close',0,0)

    if slot:
        # Simulate the old 430 ms startup delay at 192 kHz. A valid block
        # must still build up 6144 source frames before releasing music.
        data,expected=flac(24,17764,1,quiet=True,rate=192000)
        install(data)
        assert invoke('native_prepare',root,2)==6 and invoke('decoder_begin',6,0)
        assert invoke('decoder_step',0,0)==0
        now=word(flac_bb.cpu,ms_addr)
        flac_bb.cpu.mem_write(ms_addr,pack('<I',now+430))
        for _ in range(5):
            assert invoke('decoder_step',0,0)==0 and transfers==[bytes(512*8)]
        assert invoke('decoder_step',0,0)==1 and transfers==[bytes(512*8)]
        for _ in range(50+preroll_blocks(192000)):
            complete()
            if invoke('decoder_step',0,0)==3: break
        else: raise AssertionError('FLAC startup did not drain')
        assert b''.join(music_blocks(transfers,192000))==expected
        invoke('native_close',0,0)
        flac_bb.cpu.mem_write(ms_addr,pack('<I',now))

    if not slot:
        from tests.flac_seek import check_flac_refill, check_flac_seek
        check_flac_seek(run)
        check_flac_refill(flac_bb.cpu, run, *flac(24,4096,14,verbatim=True))
    for depth in (16,24):
        sample,pcm=flac(depth,1408)
        run(6,sample,pcm)
        run(6,sample,pcm,seek=40)
    # The first 4096 nonzero samples are below the old -60 dBFS gate.
    # Require exact DMA output including the entire quiet first frame.
    run(6,*flac(24,4096,quiet=True))
    run(6,*flac(24,256,1,quiet=True))
    run(6,*flac(24,17764,1))
    # Cross the 16 KiB compressed window and alternate planes while DMA
    # retires one slice per turn. Also exercise the full-plane fallback.
    run(6,*flac(24,17764 if slot else 8882,3,True))
    assert word(flac_bb.cpu,SHARED+40)>0 and word(flac_bb.cpu,SHARED+44)==0
    if slot:
        run(6,*flac(24,32768,2,True))
        # One compressed frame exceeds both the seek window and the BB input ring.
        large=flac(24,17764,3,verbatim=True)
        run(6,*large)
        run(6,*large,seek=450)
        for fault, code in [('timeout',1),('mismatch',2)]:
            flac_bb.fault=fault
            run(6,*flac(24,8882,2,True))
            assert word(flac_bb.cpu,SHARED+44)==code
        flac_bb.fault=None
    install(sample[:-1]+bytes([sample[-1]^1]))
    assert invoke('native_prepare',root,2)==6 and invoke('decoder_begin',6,0)
    for _ in range(10):
        if invoke('decoder_step',0,0)==0xffffffff: break
    else: raise AssertionError('FLAC CRC16 accepted')
    invoke('native_close',0,0)
    data,pcm=wave(16,2200)
    a=data.index(b'data')+8
    quiet=data[:a]+bytes(1536*4)+data[a+1536*4:]
    run(3,quiet,bytes(1536*8)+pcm[1536*8:])
    # Quiet but nonzero stereo samples must survive the common PCM producer.
    intro=pack('<hh',1,-2)*1536
    expected=pack('<ii',1<<16,-2<<16)*1536+pcm[1536*8:]
    run(3,data[:a]+intro+data[a+len(intro):],expected)
    run(3,data[:a]+bytes(2200*4),bytes(2200*8))
    # AIFF uses the same queue with big-endian source words.
    raw=b''.join(pack('>hh',l>>16,r>>16) for l,r in iter_unpack('<ii',expected))
    comm=pack('>4sIHIH',b'COMM',18,2,2200,16)+bytes.fromhex('400eac44000000000000')
    body=b'AIFF'+comm+pack('>4sIII',b'SSND',len(raw)+8,0,0)+raw
    run(10,b'FORM'+pack('>I',len(body))+body,expected)
    # AIFC NONE with a false MP3 sync word in the first PCM sample.
    raw = pack('>hh', -1, 0) * 2200
    body = (b'AIFC' + pack('>4sII', b'FVER', 4, 0xa2805140)
            + b'COMM' + pack('>I', 24) + comm[8:] + b'NONE\0\0'
            + pack('>4sIII', b'SSND', len(raw)+8, 0, 0) + raw)
    run(10, b'FORM'+pack('>I', len(body))+body, pack('<ii', -65536, 0)*2200)
    run(3,quiet,bytes(1536*8)+pcm[1536*8:],seek=10)
    for depth in (16,24,32):
        run(3,*wave(depth,8357 if slot else 1107))
    run(3,*wave(24,1111),seek=10)
    # A FLAC picture block must leave both the metadata and the zlib boundary intact.
    from tests.player_library import flac as tag_fixture
    from io import BytesIO
    from tools.player import api
    pic=pack('>II',3,10)+b'image/jpeg'+pack('>6I',0,8,8,8,0,4)+b'\xff\xd8\xff\xd9'
    install(tag_fixture()[:42]+pack('>I',0x86000000+len(pic))+pic)
    before=call('GET_SYSTEM_STATS')['cpu_mhz']
    track=metadata()
    info=call('GET_LIBRARY_INFO')
    data=call('GET_LIBRARY',0,info['size'])['data']
    assert api.library(BytesIO(data),info)[1][1]==track
    assert call('GET_SYSTEM_STATS')['cpu_mhz']==before
    with dual_worker(flac_bb,0,0x31525453,STREAM_BOX) as dsf_reads:
        if not slot:
            from tests.dsd_start import check_dsd_start
            check_dsd_start(run)
        for ratio,order in ((32,1),(32,8),(64,8),(64,1)):
            data,ref=dsf(ratio,order,4 if slot else 1,size)
            dsf_reads.clear()
            run(9,data,ref)
            if slot:
                # Four groups. Only the final right plane excludes the
                # following 420 bytes. No read is needed in group four.
                idle=[0]*(32768//ratio//256-2)
                expected=(idle+[4096,4096])*2+idle+[4096,4096-420]+idle+[0,0]
                assert dsf_reads==expected,(ratio,dsf_reads)
            if order==8:
                interleaved=dff(data,len(ref)//8,ratio)
                previous_max=getattr(sd,'max_sd_read',0)
                sd.max_sd_read=0
                run(8,interleaved,ref)
                if slot: assert sd.max_sd_read==8192, sd.max_sd_read
                sd.max_sd_read=max(previous_max,sd.max_sd_read)
                run(8,interleaved,ref,seek=13 if slot else 2)
                if slot and ratio==64:
                    # Final group fits entirely inside the carried partial sector.
                    frames=3*512+10
                    short=dff(data,frames,ratio,2)
                    run(8,short,ref[:frames*8])
                    run(8,short,ref[:frames*8],seek=17)
                    # Seek into the last slice before the first bank swap.
                    run(8,interleaved,ref,seek=5)
                    run(9,data,ref,seek=5)
            if ratio==64 and order==1:
                run(9,data,ref,seek=6 if slot else 2)
        if slot:
            # Compare the same DSD128 output across all bus fallbacks.
            profile=sd.profile
            for sd.profile in ('narrow','lost_width_ack','bad_wide_data','standard',
                               'bad_hs','bad_hs_data','bad_hs_burst'):
                start=len(sd.commands)
                sd.modes.clear()
                run(9,data,ref)
                commands=sd.commands[start:]
                assert 6 in commands and (0 in commands)==(sd.profile!='standard')
                assert ((4,48) in sd.modes)==(sd.profile in ('bad_hs_data','bad_hs_burst'))
            sd.profile=profile
            run(9,data,ref)
        for codec,bad in ((3,wave(32,60,3)[0]),(9,data[:72]+bytes(4)+data[76:])):
            install(bad)
            assert invoke('native_prepare',root,2)==codec
            assert not invoke('decoder_begin',codec,0)
            invoke('native_close',0,0)

        # Check metadata while DMA is frozen, then exercise actual completions.
        # The journal retains the last DMA window per codec, including zero.
        if slot:
            pumps.clear()
            for ratio in (32,64):
                data,ref=dsf(ratio,8,4,size)
                for container,sample in ((3,data),(4,dff(data,len(ref)//8,ratio))):
                    install(sample)
                    live=metadata()
                    assert live['format']==container and live['channels']==2,live
                    assert live['sample_rate']==88200*ratio and live['bitrate']==2*88200*ratio
                    play()
                    stop()

        # Interleave API state requests with real DSD128 decoding and synthetic DMA IRQs.
        if slot:
            install(dsf(64,8,48,size)[0])
            pumps.clear()
            transfers.clear()
            play()
            wait_for_preroll()
            first_music_block(transfers,complete,88200,dsd=True)
            started()
            every=[0]
            def dma_tick():
                every[0]+=1
                if every[0]%16==0: complete()
            pumps.append(dma_tick)
            transfers.clear()
            for _ in range(6): assert call('GET_STATE')['playback']==1
            assert transfers and call('GET_STATE')['playback']==1
            stop()
            transfers.clear()

    # Keep DMA busy while exercising the foreground playback state machine.
    pumps.clear()
    if not slot:
        # Pause during preroll, then verify every cold start and a warm seek.
        for rate,op in ((44100,'NEXT'),(192000,'NEXT'),(44100,'PLAY')):
            data,ref=flac(24,4096,4,quiet=True,rate=rate)
            install(data)
            metadata()
            transfers.clear()
            mmc.take_events()
            call('PLAY',[(1,1)]*4,0,False,0)
            assert transfers and not any(transfers[0])
            assert call('GET_STATE')['position_ms']==0
            call('PAUSE')
            complete()
            assert len(transfers)==1
            call('RESUME')
            assert call('GET_STATE')['playback']==2
            block=first_music_block(transfers,complete,rate)
            assert block==ref[:len(block)]
            started()
            # Both commands retain the in-flight block and fade only the
            # end of published PCM. The next entry starts at sample zero.
            transfers.clear()
            if op=='PLAY':
                call('PLAY',[(1,1)]*5,2,False,0)
                assert call('GET_QUEUE',0,5)==dict(total=5,cursor=2,tracks=[1]*5)
            else:
                call('NEXT')
            assert call('GET_STATE')['playback']==2
            for _ in range(32):
                for _ in range(3): poll()
                complete()
                if transfers and transfers[-1]==ref[:len(transfers[-1])]:
                    break
            assert len(transfers)>1 and transfers[-1]==ref[:len(transfers[-1])]
            from tests.native_transition import faded
            outgoing=block+b''.join(transfers[:-1])
            assert outgoing==faded(ref[:len(outgoing)],rate), (rate,len(outgoing))
            started()
            transfers.clear()
            call('SEEK',1,0)
            assert call('GET_STATE')['playback']==1
            assert transfers==[bytes(64*8)]
            complete()
            assert transfers[1]==ref[:len(transfers[1])]
            # The next entry must start on the very next stereo frame.
            # Compare three complete streams across ring and slot wraps.
            for _ in range(150):
                for _ in range(4): poll()
                if sum(map(len,transfers))>=64*8+3*len(ref): break
                complete()
            assert b''.join(transfers[1:])==ref*3, (rate,len(transfers))
            assert call('GET_QUEUE',0,0)['cursor']==(4 if op=='PLAY' else 3)
            # One seek event plus two gapless joins, even for repeated IDs.
            changes=[v for k,v in mmc.take_events() if k=='PLAYBACK_CHANGED' and v['playback']==1]
            assert len(changes)==3,changes
            complete()
            for _ in range(5): poll()
            assert call('GET_STATE')['playback']==0
            transfers.clear()
        # Exercise the actual queue with distinct files. Delay the foreground
        # while IRQ6 drains the last FLAC slots, or pause during a rate change.
        from tests.fs_api_tags import catalog
        for case in ('same','late','retune','stop','seek'):
            first,tail=flac(16,4096,4)
            rate=192000 if case=='retune' else 44100
            second,head=flac(24,1408,4,quiet=True,rate=rate)
            sd.storage=old.copy()
            for lba,sector in catalog(False,dict(flac_a=(first,{}),flac_b=(second,{}))).items():
                if lba==FAT or lba>=HEAP: sd.storage[lba]=sector
            metadata()
            transfers.clear()
            call('PLAY',[(1,2)],0,False,0)
            first_music_block(transfers,complete)
            for _ in range(60):
                poll()
                if not flac_bb.bb: break
                complete()
            assert not flac_bb.bb and word(flac_bb.cpu,0x4003001c)==1,case
            start=preroll_blocks(44100)
            before=b''.join(transfers[start:])
            assert tail.startswith(before) and len(before)<len(tail),case
            if case=='late':
                for _ in range(32):
                    if sum(map(len,transfers[start:]))>=len(tail): break
                    complete()
                assert b''.join(transfers[start:])==tail
                complete()
                assert transfers[-1]==bytes(256*8)
            for _ in range(12): poll()
            assert call('GET_QUEUE',0,0)['cursor']==1,case
            if case=='stop':
                stop()
                complete()
                assert not word(flac_bb.cpu,0x4003001c)
                continue
            if case=='seek':
                transfers.clear()
                call('SEEK',2,0)
                assert transfers==[bytes(64*8)]
                complete()
                assert transfers[1]==head[:len(transfers[1])]
                stop()
                continue
            if case=='retune':
                call('PAUSE')
                complete()
                call('RESUME')
            for _ in range(280):
                for _ in range(3): poll()
                complete()
                if not word(flac_bb.cpu,0x4003001c) and not call('GET_STATE')['playback']: break
            pcm=b''.join(transfers[start:])
            assert pcm.startswith(tail) and pcm.endswith(head), (case,len(pcm))
            extra=len(pcm)-len(tail)-len(head)
            assert extra>=0 and pcm[len(tail):len(pcm)-len(head)]==bytes(extra)
            if case=='same': assert extra==0
            elif case=='late': assert extra==256*8
            else: assert preroll_frames(rate)*8<=extra<=(preroll_frames(rate)+256)*8
            assert call('GET_STATE')['playback']==0
        transfers.clear()
    # The reported SE -> Line Out -> SE fault skipped to the next FLAC.
    # Repeated track IDs make the queue cursor essential to this check.
    install(flac(24,4096,6)[0])
    metadata()
    transfers.clear()
    call('PLAY',[(1,1)]*2,0,False,0)
    mmc.take_events()
    assert call('GET_STATE')['output']==1
    first_music_block(transfers,complete)
    for route in (3,1):
        complete()
        switch_playing(route)
        state=call('GET_STATE')
        assert state['playback']==1 and state['output']==route,state
        assert call('GET_QUEUE',0,64)==dict(total=2,cursor=0,tracks=[1,1])
        assert not any(name in ('PLAYBACK_ERROR','TRACK_CHANGED') for name,_ in mmc.take_events())
    stop()
    transfers.clear()
    if not slot:
        from unittest.mock import patch
        from tools.player.scenarios import report
        # The diagnostic KEY1 table retains one format event per decoder.
        # WAV, DSF and FLAC use their historical software decoder keys.
        keys=report(0,call('GET_DIAGNOSTICS',0)['data'])['keys']
        formats={e['codec_id'] for e in keys if e['event']=='format'}
        assert formats=={0,1,2,4,5,7,8,10,11,12,13},formats

        # The same valid file appears twice. Hold BB silent during the
        # first open and let the next queue entry start the real FLAC worker.
        install(flac(16,1408)[0])
        metadata()
        transfers.clear()
        mmc.take_events()
        queue=[(1,1)]*2
        start=flac_bb.start
        attempts=[]
        def delayed_worker():
            attempts.append(True)
            if len(attempts)>1: start()
        with patch.object(flac_bb,'start',delayed_worker):
            call('PLAY',queue,0,False,0)
            errors=[v['queue_index'] for name,v in mmc.take_events() if name=='PLAYBACK_ERROR']
            assert errors==[0] and len(attempts)==2,(errors,attempts)
            assert call('GET_STATE')['playback']==2 and transfers
            first_music_block(transfers,complete)
            started()
            assert call('GET_QUEUE',0,64)==dict(total=len(queue),cursor=1,tracks=[1]*len(queue))
            stop()
        assert flac_bb.bb is None
    install(wave(16,2800)[0])
    live=metadata()
    assert live['format']==2 and live['codec']==2 and live['sample_rate']==44100,live
    assert live['bit_depth']==16 and live['channels']==2 and live['bitrate']==1411200
    transfers.clear()
    mmc.take_events()
    play()
    first_music_block(transfers,complete)
    started()
    locked_power()
    stop()
    transfers.clear()
    play()
    first_music_block(transfers,complete)
    started()
    charge_trial()
    call('RESUME')
    assert call('GET_STATE')['playback']==1
    stop()
    if slot:
        from tests.native_radio import rejected
        # The catalog probe ends before fmt. Only the decoder knows the length.
        body=b'WAVE'+(b'JUNK'+pack('<I',504)+bytes(504))*6+wave(16,44100*4)[0][24:]
        install(b'RIFF'+pack('<I',len(body))+body)
        assert metadata()['duration_ms']==0
        queue=[(1,1)]*3
        call('PLAY',queue,0,False,0)
        call('PAUSE')
        call('NEXT')
        call('SEEK',1,1000)
        assert call('GET_STATE')['position_ms']==1000

        # The target is valid, but the filesystem refuses this one seek
        # while the decoder is priming. Reopen at the confirmed cursor.
        from tests.catalog_ota import arm, uc
        attempted=[]
        def fail_seek(u,addr,size,data):
            attempted.append(u.reg_read(arm.UC_ARM_REG_R1))
            u.reg_write(arm.UC_ARM_REG_R0,0)
            u.reg_write(arm.UC_ARM_REG_PC,u.reg_read(arm.UC_ARM_REG_LR))
        mmc.take_events()
        hook=cpu.hook_add(uc.UC_HOOK_CODE,fail_seek,begin=mmc.file_seek,end=mmc.file_seek)
        try:
            rejected(call,'SEEK',1,2000)
        finally:
            cpu.hook_del(hook)
        assert attempted==[8+body.index(b'data')+8+2*44100*4],attempted
        state=call('GET_STATE')
        assert state['playback']==2 and state['position_ms']==1000,state
        assert call('GET_QUEUE',0,64)==dict(total=len(queue),cursor=1,tracks=[1]*len(queue))
        assert not any(name in ('PLAYBACK_ERROR','TRACK_CHANGED','PLAYBACK_CHANGED')
                       for name,_ in mmc.take_events())
        call('SEEK',1,500)
        assert call('GET_STATE')['position_ms']==500

        call('PREV')
        call('NEXT')
        mmc.take_events()
        rejected(call,'SEEK',1,10000,status='INVALID_ARGUMENT')
        state=call('GET_STATE')
        assert state['playback']==2 and state['position_ms']==0,state
        assert call('GET_QUEUE',0,64)==dict(total=len(queue),cursor=1,tracks=[1]*len(queue))
        assert not any(name in ('PLAYBACK_ERROR','TRACK_CHANGED','PLAYBACK_CHANGED')
                       for name,_ in mmc.take_events())
        call('PREV')
        call('NEXT')
        mapping=call('GET_BUTTONS')
        call('SET_BUTTONS',dict(mapping,input_short=13,input_long=13))
        pins=word(cpu,0x40160050)
        def sample_input(down,ms):
            cpu.mem_write(0x40160050,pack('<I',0x1600000^((1<<21) if down else 0)))
            mmc.ticks+=ms
            poll()
            return word(cpu,ms_addr)
        sample_input(False,1)
        sample_input(False,30)
        mmc.take_events()
        for down,ms in [(True,1),(True,30),(False,50),(False,30)]:
            sample_input(down,ms)
        assert event('PLAYBACK_CHANGED')==dict(playback=2,position_ms=3999)
        call('RESUME')
        assert call('GET_STATE')['playback']==2
        assert call('GET_QUEUE',0,64)==dict(total=len(queue),cursor=1,tracks=[1]*len(queue))
        call('PAUSE')
        for hold in (700,815):
            call('SEEK',1,0)
            mmc.take_events()
            sample_input(True,1)
            start=sample_input(True,30)
            sample_input(True,hold)
            sample_input(False,35)
            elapsed=sample_input(False,30)-start-700
            assert hold-700<elapsed<hold-600,elapsed
            changes=[v for name,v in mmc.take_events() if name=='PLAYBACK_CHANGED']
            assert changes==[dict(playback=2,position_ms=10*elapsed)],(elapsed,changes)
        cpu.mem_write(0x40160050,pack('<I',pins))
        call('SET_BUTTONS',mapping)
        stop()
        transfers.clear()

        # Genuine decoder errors still visit each position exactly once,
        # even with repeat one and three references to the same bad file.
        install(wave(32,60,3)[0])
        mmc.take_events()
        # Select the last original occurrence first so the reported
        # positions must follow playback order, even after errors.
        call('PLAY',queue,2,True,1)
        errors=[v['queue_index'] for name,v in mmc.take_events() if name=='PLAYBACK_ERROR']
        assert errors==[0,1,2],errors
        assert call('GET_STATE')['playback']==0
        assert call('GET_QUEUE',0,64)==dict(total=len(queue),cursor=0,tracks=[1]*len(queue))

    # Persist a paused seek and the original repeated ranges. A cold read
    # must leave DMA stopped until an explicit resume.
    sample,expected=wave(16,90000 if slot else 1900)
    install(sample)
    metadata()
    # Radio notifications never steal a playing track. PAUSE relinquishes
    # DMA and RESUME must reopen the parked track at its exact position.
    mmc.radio_audio(5)
    assert mmc.audio_source()==7
    play()
    mmc.radio_audio(13)
    assert call('GET_STATE')['playback']==2 and mmc.audio_source()==6
    call('PAUSE')
    assert mmc.audio_source()==7
    call('SEEK',1,20)
    paused=call('GET_STATE')
    assert paused['playback']==2 and paused['position_ms']==20,paused
    transfers.clear()
    call('RESUME')
    assert mmc.audio_source()==6
    # RESUME acknowledges the request before the decoder has filled the
    # preroll on a long track. Run the foreground until DMA is primed.
    wait_for_preroll()
    assert call('GET_STATE')['playback']==2
    block=first_music_block(transfers,complete)
    assert block==expected[882*8:882*8+len(block)]
    started(20)
    stop()
    assert mmc.audio_source()==7
    mmc.radio_audio(1)
    assert mmc.audio_source()==6
    transfers.clear()
    ranges=[(1,1)]*3
    assert call('PLAY',ranges,1,False,0)=={}
    call('PAUSE')
    call('SEEK',1,1000*slot)
    state=call('GET_STATE')
    assert state['playback']==2 and state['track_id']==1
    queue=call('GET_QUEUE',0,64)
    assert queue==dict(total=len(ranges),cursor=1,tracks=[1]*len(ranges))
    assert invoke('session_save',0,0)
    transfers.clear()
    mmc.remount_session()
    restored=call('GET_STATE')
    assert restored['position_ms']==slot*1000
    for field in ('playback','track_id','position_ms','library_version'):
        assert restored[field]==state[field],(state,restored)
    assert call('GET_QUEUE',0,64)==queue and not transfers
    if slot:
        # A full TX FIFO allows the next request to arrive while the
        # restored WAV decoder is priming, before its first music block.
        mmc.tx_space=32
        try:
            call('RESUME')
            call('PAUSE')
            paused=call('GET_STATE')
            assert paused['playback']==2 and paused['position_ms']==1000,paused
            assert transfers in ([],[bytes(512*8)])
        finally:
            mmc.tx_space=13
    mmc.take_events()
    power_action()
    assert call('GET_STATE')['playback']==2
    wait_for_preroll()
    block=first_music_block(transfers,complete)
    started(slot*1000)
    offset=44100*8 if slot else 0
    assert block==expected[offset:offset+len(block)], (restored,block[:8],expected[offset:offset+8])
    stop()
    transfers.clear()
    power_action()
    assert call('GET_STATE')['playback']==2
    wait_for_preroll()
    first_music_block(transfers,complete)
    started()
    assert call('GET_STATE')['track_id']==1
    stop()
    # A new library version invalidates the previously saved queue.
    previous=call('GET_STATE')['library_version']
    install(sample[:120]+bytes(16)+sample[136:])
    metadata()
    mmc.remount_session()
    assert call('GET_STATE')['library_version']!=previous
    assert not call('GET_QUEUE',0,64)['total']
    pumps.append(complete)
    sd.storage=old
    transfers.clear()
