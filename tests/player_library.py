"""Exercise the linked Native player library against sparse SD and eMMC."""
from struct import pack, pack_into, unpack_from
import zlib
from collections import defaultdict
from contextlib import contextmanager

from tests.fatfs import FAT, HEAP, NAME, LARGE, TAIL, ABOVE_4G, directory_entry, ex_entry, media
from tests.recovery_image import Port, SD, MMC, arm, uc

CATALOG = 0x60000  # physical eMMC offset, including the 64 MiB prefix
BANK = 0x80000
# Keep the return sentinel outside the Native image and shared buffers.
BUFFER, RETURN, STACK = 0x03005000, 0x030ff000, 0x0301fd08


def flac():
    comments = ['TITLE=Полёт', 'ARTIST=A', 'ALBUM=Z', 'ALBUMARTIST=D', 'GENRE=Rock',
                'TRACKNUMBER=25/30', 'DISCNUMBER=3/4', 'DATE=2020-03']
    body = pack('<II', 0, len(comments))
    for value in comments:
        text = value.encode()
        body += pack('<I', len(text)) + text
    audio = (44100 << 44) | (1 << 41) | (15 << 36) | 88200
    return (b'fLaC\0\0\0\x22' + pack('>HH6xQ16x', 4096, 4096, audio)
            + pack('>I', 0x84000000 | len(body)) + body).ljust(512, b'\0')


FLAC_HEADER = len(flac().rstrip(b'\0'))


def fixture(ex):
    sd, _, size = media(ex, True)
    ext = 2048 if ex else 8
    sd[HEAP+35*ext] = flac()
    if ex:
        # Keep the large NoFatChain file. Allocate one more directory in
        # the free region above it and a short child file inside.
        child = 4200
        root = sd[HEAP][:64+len(ex_entry(NAME, 37, size))+len(ex_entry(LARGE, 40, ABOVE_4G+len(TAIL)))]
        root += ex_entry('Album', child, ext*512, True, 16)
        sd[HEAP] = root.ljust(512, b'\0')
        folder = HEAP+(child-2)*ext
        sd[folder] = ex_entry('Child.flac', child+1, 512, True).ljust(512, b'\0')
        sd[folder+ext] = flac()
        bitmap = bytearray(sd[HEAP+ext] + sd[HEAP+ext+1])
        for number in [child, child+1]:
            bitmap[(number-2)//8] |= 1 << ((number-2) % 8)
        sd[HEAP+ext], sd[HEAP+ext+1] = bytes(bitmap[:512]), bytes(bitmap[512:])
        unit = 2048*512
        return sd, (2, 4352*unit, (4352-sum(v.bit_count() for v in bitmap))*unit)

    boot = bytearray(sd[0])
    clusters = 65536
    pack_into('<I', boot, 32, HEAP+ext*clusters)
    sd[0] = bytes(boot)
    sd[HEAP] = (sd[HEAP][:64] + directory_entry(b'ALBUM', 40)).ljust(512, b'\0')
    # Many similar names exercise index paging, dictionary wrap and long
    # distance matches, with data spanning multiple 512-byte sectors.
    directory = bytearray(directory_entry(b'.', 40) + directory_entry(b'..', 0))
    fat = bytearray(sd[FAT])
    count = 70
    for i in range(count):
        directory += directory_entry(f'TEST{i:04}FLA'.encode(), 41+i, 32, 512)
        sd[HEAP+(39+i)*ext] = flac()
        pack_into('<I', fat, (41+i)*4, 0x0fffffff)
    pack_into('<I', fat, 40*4, 0x0fffffff)
    sd[FAT] = bytes(fat)
    for i in range(0, len(directory), 512):
        sd[HEAP+38*ext+i//512] = bytes(directory[i:i+512]).ljust(512, b'\0')
    unit = 8*512
    return sd, (1, clusters*unit, (clusters-count-5)*unit)


def string(text):
    s = text.encode()
    return pack('<H', len(s))+s


def track_bytes(track, folder, name, size, tagged=True):
    names = ('Полёт', 'A', 'Z', 'D', 'Rock') if tagged else ('',)*5
    bps = (size - FLAC_HEADER) * 8000 // 2000 if tagged else 0
    info = (2020, 3, 25, 2000, 1, 1, 44100, 16, 2, bps) if tagged else (0,)*10
    return (pack('<II', track, folder)+string(name)+pack('<Q', size)
            + b''.join(map(string, names)) + pack('<HHHIBBIBBI', *info))


def scan_pll(cpu):
    """Supply PLL lock and SysTick samples for scan and boot dividers."""
    first = True
    def read(u, kind, address, size, value, ctx):
        nonlocal first
        if address == 0x40180004:
            u.mem_write(address, pack('<I', 1024))
            return
        divider = unpack_from('<H', u.mem_read(0x40180014, 2))[0]
        mhz = {0x3002: 200, 0x1001: 144, 0x4001: 120, 0x3001: 96, 0x2001: 72}[divider]
        u.mem_write(address, pack('<I', 0xffffff if first else 0xffffff-2000*mhz))
        first = not first
    for address in (0x40180004, 0xe000e018):
        cpu.hook_add(uc.UC_HOOK_MEM_READ, read, begin=address, end=address)


class Board:
    def __init__(self, symbols, segment, *, model_clock=True):
        self.sym = symbols
        self.cpu = cpu = uc.Uc(uc.UC_ARCH_ARM, uc.UC_MODE_THUMB | uc.UC_MODE_MCLASS)
        cpu.mem_map(0x03000000, 0x100000)
        cpu.mem_write(segment[0], segment[1])
        self.store = {}
        self.now = 0
        self.events = []
        self.failure = None
        self.reply = None
        for addr in (0x40120000,0x40180000,0x50010000,0x40160000,0xe000e000):
            cpu.mem_map(addr,4096)
        if model_clock:
            scan_pll(cpu)
        self.card = Port(cpu,SD,{},'ok')
        self.card.sd_capacity = 0x2000000
        self.card.native_sd = True
        self.mmc = Port(cpu,MMC,{},'ok')
        self.mmc.scan_read = self.read
        self.mmc.put_blocks = self.write
        self.mmc.single_write = self.mmc.selected = True
        self.mmc.reg[1] = self.mmc.reg[4] = self.mmc.ticks = 1
        self.mmc.reg[2] = 2
        cpu.mem_write(0x400e0010,pack('<I',1))
        # Application after preboot ownership validation. CMD17/CMD24
        # and their readback and status checks run on the Cortex-M3.
        for name in ('owned','mmc_ready'):
            cpu.mem_write(symbols[name],b'\x01')
        self.bind('transport_reply', self.stream)
        self.bind('transport_event', self.event)

    def insert(self, sd):
        self.card.storage = defaultdict(lambda:bytes(512),sd or {})
        self.cpu.mem_write(0x40160050,pack('<I',2048 if sd is None else 0))

    def bind(self, name, func):
        def hook(cpu, pc, length, context):
            result = func(*(cpu.reg_read(arm.UC_ARM_REG_R0+i) for i in range(4)))
            cpu.reg_write(arm.UC_ARM_REG_R0, result or 0)
            cpu.reg_write(arm.UC_ARM_REG_PC, cpu.reg_read(arm.UC_ARM_REG_LR))
        address = self.sym[name] & ~1
        self.cpu.hook_add(uc.UC_HOOK_CODE, hook, begin=address, end=address)

    def call(self, name, *args):
        cpu = self.cpu
        for i, value in enumerate(args):
            cpu.reg_write(arm.UC_ARM_REG_R0+i, value)
        cpu.reg_write(arm.UC_ARM_REG_SP, STACK)
        cpu.reg_write(arm.UC_ARM_REG_LR, RETURN+1)
        cpu.emu_start(self.sym[name], RETURN, count=2000000)
        assert cpu.reg_read(arm.UC_ARM_REG_PC)==RETURN, name
        return cpu.reg_read(arm.UC_ARM_REG_R0)

    def read(self, lba):
        assert CATALOG<=lba<CATALOG+2*BANK, hex(lba)
        return self.store.get(lba,bytes(512))

    @contextmanager
    def fail_reads(self, matches, count=1):
        read = self.mmc.scan_read
        missed = []

        def inject(lba):
            data = read(lba)
            if len(missed)<count and matches(lba,data):
                missed.append(lba)
                return None
            return data

        self.mmc.scan_read = inject
        try:
            yield
            assert len(missed)==count
        finally:
            self.mmc.scan_read = read

    def write(self, lba, data):
        assert CATALOG<=lba<CATALOG+2*BANK and len(data)==512, hex(lba)
        if self.failure=='header' and (lba-CATALOG)%BANK==0 and data[:4]==b'LIB2':
            return
        self.store[lba] = data

    def event(self, ptr, n, *_):
        self.events.append(bytes(self.cpu.mem_read(ptr,n)))
        return 1

    def stream(self, length, *_):
        self.reply = length

    def begin_command(self, raw):
        self.reply = None
        self.call('api_cancel')
        offset = 0
        while offset<len(raw):
            part = raw[offset:offset+(304 if offset else 301)]
            self.cpu.mem_write(BUFFER, part)
            self.call('api_command', BUFFER, len(part), offset, len(raw))
            offset += len(part)
            if offset<len(raw):
                assert self.reply is None

    def command(self, op, args=b'', status=0):
        self.begin_command(bytes([op])+args)
        return self.response(op,status)

    def response(self,op,status):
        assert self.reply and self.call('api_read',BUFFER,0,2)
        header = bytes(self.cpu.mem_read(BUFFER,2))
        assert header==bytes([op,status]),(op,header,status)
        if status:
            assert self.reply==2
            return b''
        return self.reply-2 if op in (3,0x22) else self.get(0,self.reply-2)

    def get(self, offset, n):
        assert n<=54 and self.call('api_read', BUFFER, offset+2, n)
        return bytes(self.cpu.mem_read(BUFFER,n))

    def data(self, n):
        return b''.join(self.get(i,min(54,n-i)) for i in range(0,n,54))

    def step(self, delta=5):
        self.now += delta
        self.cpu.mem_write(self.sym['status']+16,pack('<I',self.now))
        self.call('library_poll', self.now)

    def advance_until(self, stage=None):
        for _ in range(5000):
            self.step()
            last = self.events[-1]
            if last[0]==0x8c or last[:2]==b'\x8b\x06':
                assert stage is None
                return
            if stage is not None and last[:2]==bytes([0x8b,stage]):
                return
        raise AssertionError('No library completion')

    def finish(self):
        self.advance_until()


def requests(board, names, compressed):
    tracks = len(names)
    for op in range(0x20,0x25):
        board.command(op,b'\0',2)
    for ids in (b'',pack('<I',0xffffffff),pack('<II',1,0),pack('<II',1,tracks+1),pack('<II',0,1)):
        board.command(3,ids,2)
    assert board.data(board.command(3,pack('<I',0)))==bytes(4)
    for at, count in ((len(compressed),1),(0xffffffff,0xffffffff),(0,0)):
        board.command(0x22,pack('<II',at,count),2)
    for at, count in ((0,1),(3,len(compressed)),(len(compressed)-1,0xffffffff),(0,513)):
        part = compressed[at:at+count]
        assert board.data(board.command(0x22,pack('<II',at,count)))==pack('<I',len(part))+part

    # Input window after the five-byte header holds 74 IDs. A command
    # can cancel a partially staged list without changing the live library.
    for count in (1,63,64,74,75,127,128,255,381):
        ids = [(i*47)%tracks+1 for i in range(count)]
        payload = pack(f'<{count+1}I',count,*ids)
        expected = pack('<I',count)+b''.join(names[i-1] for i in ids)
        n = board.command(3,payload)
        assert n==len(expected)
        assert board.data(n)==expected
        for offset in (n-1,n//2,n//3,4,0,n//2,1):
            part = expected[offset:offset+54]
            before = len(board.mmc.commands)
            assert board.get(offset,len(part))==part
            assert len(board.mmc.commands)-before<=4
    board.command(3,payload[:-4]+bytes(4),2)
    if tracks>16:
        # Cross the idle USB bank, then repair a missing fragment on each
        # side of the spill boundary and inside a different overflow page.
        count = 8221
        ids = [(i*47)%tracks+1 for i in range(count)]
        expected = pack('<I',count)+b''.join(names[i-1] for i in ids)
        n = board.command(3,pack(f'<{count+1}I',count,*ids))
        assert n==len(expected)
        edge = 4+sum(len(names[i-1]) for i in ids[:8001])
        for offset in (n-163,edge-28,edge+5200,edge,4,n//2):
            board.get(offset+108,54)
            before = len(board.mmc.commands)
            assert board.get(offset,54)==expected[offset:offset+54]
            assert len(board.mmc.commands)-before<=6
    for track in (1,tracks):
        assert board.call('library_target',track,BUFFER)
    for track in (0,tracks+1):
        assert not board.call('library_target',track,BUFFER)


def rebuilds(b, info, names, compressed):
    # Explicit cancellation, failure during publish and controller loss
    # all preserve the previous library until the next successful commit.
    b.events.clear()
    b.command(0x23)
    b.step(1000)
    assert b.events[:2]==[b'\x8b\x01'+bytes(12)]*2
    b.command(0x24)
    assert b.events[-1][:2]==b'\x8b\0'
    count = len(b.events)
    b.command(0x24)
    assert len(b.events)==count and b.command(0x21)==info
    b.failure = 'header'
    b.command(0x23)
    b.finish()
    assert b.events[-1][:2]==b'\x8b\x06'
    b.failure = None
    b.command(0x24)
    assert b.command(2)[23]==6 and b.command(0x21)==info
    b.call('card_remount')
    assert b.command(0x21)==info
    assert b.data(b.command(0x22,pack('<II',0,0xffffffff)))==compressed
    b.command(0x23)
    b.step()
    b.call('api_cancel')
    n = b.command(3,pack('<I',128)+pack('<I',1)*128)
    b.finish()
    assert b.data(n)==pack('<I',128)+names[0]*128
    new = b.command(0x21)
    assert new[:4]!=bytes(4) and new[:4]!=info[:4] and new[4:]==info[4:]
    return new


def mp4(alac, object_type=0x40, bps=None):
    def box(kind, data):
        return pack('>I4s',len(data)+8,kind)+data

    if alac:
        cookie = pack('>IBBBBBBHIII',4096,0,24,40,10,14,2,255,0,910000 if bps is None else bps,96000)
        config = box(b'alac',bytes(4)+cookie)
        timing = pack('>B19xIQ',1,96000,288000)
    else:
        def descriptor(kind, data):
            return bytes((kind,128,128,128,len(data)))+data

        decoder = pack('>BB3xII',object_type,21,192000,128000 if bps is None else bps)+descriptor(5,b'\x12\x10')
        config = box(b'esds',bytes(4)+descriptor(3,bytes(3)+descriptor(4,decoder)))
        timing = pack('>12xII',44100,88200)
    entry = box(b'alac' if alac else b'mp4a',bytes(28)+config)
    stsd = box(b'stsd',pack('>II',0,1)+entry)
    media = box(b'mdhd',timing+bytes(4))+box(b'minf',box(b'stbl',stsd))
    return box(b'ftyp',b'M4A '+bytes(4))+box(b'moov',box(b'trak',box(b'mdia',media)))


def asf():
    def obj(guid, data):
        return bytes.fromhex(guid)+pack('<Q',24+len(data))+data

    file = obj('a1dcab8c47a9cf118ee400c00c205365',pack('<40xQ8xQ16x',85000000,1500))
    wave = pack('<HHIIHHH',0x161,2,48000,20000,1024,16,0)
    audio = bytes.fromhex('409e69f84d5bcf11a8fd00805f5c442b')
    stream = obj('9107dcb7b7a9cf118ee600c00c205365',audio+pack('<24xI10x',len(wave))+wave)
    return obj('3026b2758e66cf11a6d900aa0062ce6c',pack('<IBB',2,1,2)+file+stream)


def audio_headers(board):
    card,_ = fixture(False)
    # Keep the sample table across two sectors, after a skipped data box.
    alac = mp4(True)
    data = alac[:16]+pack('>I4s',400,b'mdat')+bytes(392)+alac[16:]
    first = HEAP+35*8
    card[first],card[first+1] = data[:512],data[512:].ljust(512,b'\0')
    alac_zero = mp4(True, bps=0)
    tail_moov = alac_zero[:16]+pack('>I4s',300,b'mdat')+bytes(292)+alac_zero[16:]
    fast_moov = alac_zero+pack('>I4s',150,b'mdat')+bytes(142)
    ogg = b'OggS\0\2'+bytes(20)+b'\1\x1e\1vorbis'+bytes(4)+pack('<BIIII',2,44100,0,192000,0)+b'\xb8\x01'
    card[HEAP+39*8] = mp4(False).ljust(512,b'\0')
    card[HEAP+40*8] = asf().ljust(512,b'\0')
    card[HEAP+41*8] = mp4(False,0x6b).ljust(512,b'\0')
    card[HEAP+42*8] = mp4(True)[:100].ljust(512,b'\0')
    card[HEAP+43*8] = tail_moov.ljust(512,b'\0')
    card[HEAP+44*8] = fast_moov.ljust(512,b'\0')
    card[HEAP+45*8] = ogg.ljust(512,b'\0')
    board.insert(card)
    board.call('card_remount')
    board.command(0x23)
    board.finish()
    assert board.events[-1][0]==0x8c
    expected = [(3000,8,10,96000,24,2,392*8000//3000), (2000,8,9,44100,0,2,128000),
                (7000,10,12,48000,16,2,160000), (0,8,0,0,0,0,0), (0,8,0,0,0,0,0),
                (3000,8,10,96000,24,2,292*8000//3000),
                (3000,8,10,96000,24,2,142*8000//3000),
                (0,9,11,44100,0,2,192000)]
    for track,values in enumerate(expected,1):
        reply = board.data(board.command(3,pack('<II',1,track)))
        assert unpack_from('<IBBIBBI',reply,len(reply)-16)==values, (track,reply)


def recovery(symbols,segment):
    b = Board(symbols,segment)
    card,expected = fixture(False)
    b.insert(card)
    b.call('card_remount')
    b.command(0x23)
    b.finish()
    assert b.events[-1]==b'\x8c'+pack('<I',1)
    # An incompatible commit must never be served. Retain the reservation
    # and keep its bank intact while publishing fresh metadata opposite it.
    fresh = Board(symbols,segment)
    fresh.store = b.store.copy()
    header = bytearray(fresh.store[CATALOG+BANK])
    header[:4] = b'BAD!'
    pack_into('<I',header,508,zlib.crc32(header[:508]))
    fresh.store[CATALOG+BANK] = bytes(header)
    fresh.insert(card)
    fresh.call('card_remount')
    fresh.command(0x21,status=3)
    fresh.command(0x23)
    fresh.finish()
    assert fresh.command(0x21)[:4]==pack('<I',2)
    assert fresh.store[CATALOG+BANK]==header and fresh.store[CATALOG][:4]==b'LIB2'
    # CMD24 committed version 2. Lose only its verification, after the
    # invalidation write but before the final header is made visible.
    with b.fail_reads(lambda lba,data:lba==CATALOG and data[:4]==b'LIB2'):
        b.command(0x23)
        b.finish()
    assert b.events[-1]==b'\x8c'+pack('<I',2)
    version2 = b.command(0x21)
    b.call('card_remount')
    assert b.command(0x21)==version2
    b.command(0x23)
    b.finish()
    version3 = b.command(0x21)
    assert version3[:4]==pack('<I',3)
    for sector in (CATALOG,CATALOG+1,CATALOG+BANK,CATALOG+BANK+1):
        with b.fail_reads(lambda lba,data:lba==sector):
            b.call('card_remount')
        assert b.command(0x21)==version3
    # Never present the earlier bank after a persistent I/O failure.
    # A new rebuild can retry discovery once the reader recovers.
    with b.fail_reads(lambda lba,data:lba==CATALOG+BANK,2):
        b.call('card_remount')
    assert b.command(2)[19:23]==bytes(4)
    b.command(0x21,status=3)
    b.command(0x23)
    b.command(0x24)
    assert b.command(0x21)==version3

    # A same-capacity replacement during a failed burst must not finish
    # A's catalog using B's FAT. No absence is visible at the GPIO.
    other = card.copy()
    boot = bytearray(other[0])
    pack_into('<I',boot,67,43)
    other[0] = bytes(boot)
    fat = bytearray(other[FAT])
    pack_into('<I',fat,120*4,0x0fffffff)
    other[FAT] = bytes(fat)
    b.command(0x23)
    for _ in range(5000):
        b.step()
        if b.events[-1][:2]==b'\x8b\x03':
            break
    assert b.events[-1][:2]==b'\x8b\x03'
    b.insert(other)
    b.card.reject_burst = True
    b.step()
    b.step(1001)
    assert not b.card.reject_burst
    assert b.events[-2][:2]==b'\x8b\0' and b.events[-1]==b'\x8a\x01'+bytes(5)
    assert unpack_from('<BQQ',b.command(0x20))==(*expected[:2],0)
    b.insert(card)
    b.card.mode = 'replaced'
    b.step(1001)
    assert b.events[-1]==b'\x8a\x01'+version3[:4]+b'\0'
    assert b.command(0x21)==version3
    assert unpack_from('<BQQ',b.command(0x20))==expected


def allocation_boundaries(symbols, segment):
    for ex in (False, True):
        sd, (_, size, free) = fixture(ex)
        boot = bytearray(sd[0])
        if ex:
            # Three extra clusters in the final bitmap byte, with dirty padding.
            unit = 2048*512
            pack_into('<Q', boot, 72, HEAP+4355*2048)
            pack_into('<I', boot, 92, 4355)
            root = bytearray(sd[HEAP])
            pack_into('<Q', root, 24, 545)
            sd[HEAP] = bytes(root)
            tail = bytearray(sd[HEAP+2049])
            tail[32] = 0xf9
            sd[HEAP+2049] = bytes(tail)
            free += 2*unit
            size += 3*unit
        else:
            # Only FAT #2 is active. Ignore stale FSInfo and reserved high bits.
            boot[16] = 2
            pack_into('<IH', boot, 36, 4096, 0x81)
            pack_into('<H', boot, 48, 1)
            hint = bytearray(512)
            for off, value in ((0,0x41615252), (484,0x61417272), (488,123), (508,0xaa550000)):
                pack_into('<I', hint, off, value)
            sd[1] = bytes(hint)
            active = bytearray(sd[FAT])
            pack_into('<II', active, 12, 0xf0000000, 0x0ffffff7)
            sd[FAT+4096] = bytes(active)
            free -= 4096
        sd[0] = bytes(boot)
        board = Board(symbols, segment)
        board.insert(sd)
        board.call('card_remount')
        board.command(0x23)
        board.finish()
        assert board.events[-1][0] == 0x8c
        assert unpack_from('<BQQ', board.command(0x20)) == (1+ex, size, free)


@contextmanager
def pll_model(cpu, *rates, reject=(), reject_timing=False):
    """Inject only lock and cycle samples, leaving the ARM switch and timers live."""
    samples=iter(v for rate in rates for v in (0xffffff,0xffffff-2000*rate))
    writes=[]
    grf=0x500100c4
    value_before=unpack_from('<I',cpu.mem_read(grf,4))[0]
    timing=value_before
    def clock(u,kind,address,size,value,ctx):
        nonlocal timing
        if kind==uc.UC_MEM_WRITE:
            writes.append((address,value))
            if address==grf:
                mask=value>>16
                if not (reject_timing and value&mask):
                    timing=(timing&~mask)|(value&mask)
        elif address==grf:
            u.mem_write(address,pack('<I',timing))
        elif address==0xe000e018:
            u.mem_write(address,pack('<I',next(samples)))
        elif unpack_from('<I',u.mem_read(0x40180000,4))[0] not in reject:
            u.mem_write(address,pack('<I',1024))
    hooks=[cpu.hook_add(uc.UC_HOOK_MEM_READ,clock,begin=a,end=a) for a in (0xe000e018,0x40180004)]
    hooks.append(cpu.hook_add(uc.UC_HOOK_MEM_WRITE,clock,begin=0x40180000,end=0x40180018))
    hooks.append(cpu.hook_add(uc.UC_HOOK_MEM_READ|uc.UC_HOOK_MEM_WRITE,clock,begin=grf,end=grf))
    try:
        yield writes
        assert next(samples,None) is None
        assert timing==value_before,(timing,value_before)
    finally:
        for hook in hooks:cpu.hook_del(hook)


def clock_trials(sym,seg):
    from tests.native_reference import clock
    from tests.native_flac import BB_LOAD
    b=Board(sym,seg,model_clock=False)
    b.cpu.mem_map(0x01000000,0x60000)
    b.cpu.mem_map(0x50020000,4096)
    b.bind('delay_us',lambda *_:None)
    b.insert(fixture(False)[0])
    b.call('card_remount')
    with pll_model(b.cpu,48,144):
        b.call('playback_clock')
    b.cpu.mem_write(0xe000e010,pack('<III',7,143999,0))
    def frequency(mhz=144,pll=288,div=2,profile=0):
        stats=b.command(0x26)
        assert len(stats)==25
        assert unpack_from('<HH',stats,5)==(mhz,pll)
        assert stats[9:16]==bytes([0,div,1,1,1,profile,7 if profile else 6]),stats
        assert unpack_from('<III',b.cpu.mem_read(0xe000e010,12))==(7,mhz*1000-1,0)
        assert not b.cpu.reg_read(arm.UC_ARM_REG_PRIMASK)
    profile,mhz,bb,pll,div=4,200,150,600,4
    frequency()
    b.call('bb_load_start')
    b.cpu.mem_write(BB_LOAD,pack('<I',72000000))
    assert b.call('bb_load_percent',1000)==50
    assert b.call('bb_load_percent',1000)==0
    b.cpu.mem_write(BB_LOAD,pack('<II',0xfffffff0,1))
    assert b.call('bb_load_percent',1000)==255
    b.cpu.mem_write(BB_LOAD,pack('<I',36000000-16))
    b.call('bb_load_stop')
    assert b.call('bb_load_percent',1000)==25
    assert b.call('bb_load_percent',1000)==0
    normal=clock(144,144,timing=True)
    high=clock(mhz,bb,timing=True)
    assert high[-5:-3]==[(0x500100c4,0x30403040),(0x500100c4,0xc0000000)]
    # Only PMU retains the Stock multi-cycle response during scans.
    high[-5]=(0x500100c4,0x30400040)
    with pll_model(b.cpu,mhz,144) as writes:
        b.command(0x23)
        frequency(mhz,pll,div,profile)
        b.call('bb_load_start')
        b.cpu.mem_write(BB_LOAD,pack('<I',75000000))
        b.call('bb_load_stop')
        assert b.call('bb_load_percent',1000)==50
        b.finish()
        frequency()
        assert writes==high+normal,writes
    info=b.command(0x21)
    with pll_model(b.cpu,mhz,144):
        b.command(0x23)
        b.step()
        b.command(0x24)
        frequency()
        assert b.command(0x21)==info
    with pll_model(b.cpu,mhz,144) as writes:
        b.command(0x23)
        b.advance_until(4)
        frequency(mhz,pll,div,profile)
        assert writes==high
        b.command(0x24)
        frequency()
        assert writes==high+normal and b.command(0x21)==info
    con0=next(v for a,v in high if a==0x40180000)
    for rates,reject in [((144,),[con0]),((178,144),[])]:
        with pll_model(b.cpu,*rates,reject=reject) as writes:
            b.command(0x23,status=3)
            frequency()
            assert b.command(2)[23]==0
            if reject:assert writes==high[:-3]+normal
    with pll_model(b.cpu,144,reject_timing=True):
        b.command(0x23,status=3)
        frequency()
    with pll_model(b.cpu,mhz,144):
        b.failure='header'
        b.command(0x23)
        b.finish()
        assert b.command(2)[23]==6
        frequency()
        b.failure=None
    # Preserve pre-existing RAM settings as well as unrelated GRF bits.
    b.cpu.mem_write(0x500100c4,pack('<I',0x4041))
    with pll_model(b.cpu,mhz,144):
        b.command(0x23)
        b.advance_until(4)
        b.insert(None)
        b.step()
        frequency()
        assert b.command(2)[23]==0
    return dict(profile=profile,sys_mhz=mhz,bb_mhz=bb,pll_mhz=pll,restored_mhz=144,
                cases=['publish','pack_cancel','catalog_cancel','removal','lock_timeout',
                       'bad_rate','bad_timing','failed_publish'])


def check(symbols, segment):
    allocation_boundaries(symbols, segment)
    recovery(symbols,segment)
    board = Board(symbols,segment)
    report = {}
    for ex in (False,True):
        card, expected = fixture(ex)
        board.insert(card)
        board.call('card_remount')
        board.events.clear()
        before = board.command(0x20)
        assert unpack_from('<BQQ',before)==(*expected[:2],0)
        board.command(0x21,status=3)
        board.command(0x22,pack('<II',0,1),status=3)
        board.command(0x23)
        board.command(0x23,status=3)
        # Lose the first FAT or exFAT bitmap burst. Re-select at the
        # conservative clock without remounting an unchanged volume.
        board.card.reject_burst=True
        board.finish()
        assert not board.card.reject_burst
        assert all(e[0]!=0x8a for e in board.events)
        info = board.command(0x21)
        version,tracks,folders,size = unpack_from('<4I',info)
        assert unpack_from('<BQQ',board.command(0x20))==expected
        assert version and folders==1 and tracks==(3 if ex else 71)
        assert [e[1] for e in board.events if e[0]==0x8b]==[1,2,3,4,5]
        assert board.events[-2:]==[pack('<BBIII',0x8b,5,folders,tracks,tracks),b'\x8c'+info[:4]]
        n = board.command(0x22,pack('<II',0,0xffffffff))
        compressed = board.data(n)
        assert compressed[:4]==pack('<I',size)
        decoder = zlib.decompressobj()
        raw = decoder.decompress(compressed[4:])
        assert decoder.eof and not decoder.unused_data
        names = [track_bytes(1,0,NAME,3*512*(2048 if ex else 8))]
        if ex:
            names += [track_bytes(2,0,LARGE,ABOVE_4G+len(TAIL),False),
                      track_bytes(3,1,'Child.flac',512)]
        else:
            names += [track_bytes(i+2,1,f'TEST{i:04}.FLA',512) for i in range(70)]
        wanted = pack('<III',1,1,0)+string('Album' if ex else 'ALBUM')+pack('<I',tracks)+b''.join(names)
        assert raw==wanted
        requests(board,names,compressed[4:])
        if ex:
            assert not board.call('library_target',2,BUFFER)  # >4 GiB
            info = rebuilds(board,info,names,compressed)
        report['exfat' if ex else 'fat32'] = dict(tracks=tracks,version=version,compressed=size,raw=len(raw))
    board.command(0x23)
    board.insert(None)
    board.step()
    assert board.events[-1]==b'\x8a'+bytes(6)
    board.command(0x20,status=3)
    board.command(0x21,status=3)
    board.insert({})
    board.step()
    assert board.events[-1]==b'\x8a\x02'+bytes(4)+b'\x02'
    board.command(0x20,status=3)
    count = len(board.events)
    board.step(1001)
    assert len(board.events)==count
    board.insert(card)
    board.card.mode = 'replaced'
    board.step(1001)
    assert board.events[-1]==b'\x8a\x01'+info[:4]+b'\0'
    board.insert(None)
    board.step()
    # Card detection succeeded but initialization failed before CMD7.
    # Recover without observing another physical removal.
    board.card.mode = 'no_probe'
    board.insert(card)
    board.step()
    assert board.events[-1]==b'\x8a\x02'+bytes(4)+b'\x06'
    count = len(board.events)
    board.step(5001)
    assert len(board.events)==count
    board.card.mode = 'ok'
    board.step(5001)
    assert board.events[-1]==b'\x8a\x01'+info[:4]+b'\0'
    assert board.command(0x21)==info
    board.insert(fixture(False)[0])
    board.card.mode = 'replaced'
    board.step(1001)
    assert board.events[-1]==b'\x8a\x01'+bytes(5)
    board.command(0x21,status=3)
    board.card.mode = 'ok'
    audio_headers(board)
    return report
