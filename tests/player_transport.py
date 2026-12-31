"""Cortex-M3 player transport and IRQ24 with a 32-byte UART2 FIFO.

The API boundary captures requests and supplies an immutable, seekable
response. No Bluetooth socket or physical medium is opened.
"""
from binascii import crc_hqx
from pathlib import Path
from struct import pack, unpack, unpack_from
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(ROOT), str(ROOT/'local')]
import unicorn as uc
from unicorn import arm_const as arm
from tools.build import compiler
from tools.diagnostics import fatfs
from tools.player.transport import Transport, Faults, TX, RX, COMMAND, CHECK, WINDOW, SYNC

UART = 0x400c0000
R0 = arm.UC_ARM_REG_R0
TOKEN = bytes(range(1, 9))
SERVICE = ('api_command', 'api_read', 'api_cancel', 'native_ms', 'native_ticks24',
           'native_log', 'native_stage', 'delay_us', 'radio_reset_wait', 'clock_mhz',
           'clock_fast_mhz', 'clock_uart_fallback')


def build():
    """Use the production Thumb sources, memory primitives and compiler options."""
    src = ROOT/'src/bluetooth'
    (ROOT/'tmp').mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(dir=ROOT/'tmp', ignore_cleanup_errors=True) as td:
        work = Path(td)
        config = fatfs.sources(work)
        fatfs.configure(work, config, *fatfs.PROFILES['private'], unicode=1, fastseek=True)
        script = work/'transport.ld'
        script.write_text('''
            SECTIONS {
                .image 0x03020000 : { *(.text*) *(.rodata*) *(.data*) }
                .state ALIGN(32) (NOLOAD) : { *(.bss*) *(COMMON) }
                /DISCARD/ : { *(.ARM.exidx*) *(.comment) }
            }
        ''' + ''.join(f'{name} = {0x03018001+i*4};\n' for i, name in enumerate(SERVICE)))
        args = ['cc', '-target', 'thumb-freestanding-eabi', '-mcpu=cortex_m3', '-std=gnu11',
                '-Oz', '-g', '-Werror', '-ffreestanding', '-fno-stack-protector', '-fno-builtin',
                '-nostdlib', '-ffunction-sections', '-fdata-sections', '-DMEDIA_FATFS',
                '-I', work, '-I', fatfs.PORT, '-Wl,-T,'+str(script), '-Wl,-e,transport_poll',
                '-Wl,-u,radio_start,-u,radio_irq,-u,transport_event,-u,transport_busy',
                '-Wl,-u,transport_reply,-u,transport_disconnect,-u,transport_space',
                src/'transport.c', src/'radio.c', fatfs.PORT/'port.c']
        return compiler.read_elf(compiler.compile_elf('player-transport', args, source_root=work))


def frame(kind, seq, body=b''):
    data = bytes([kind, seq]) + body.ljust(20, b'\0')
    assert len(data) == 22
    return b'\x9c\0\x30' + data + pack('<H', crc_hqx(data, 0xffff)) + b'\xff\x04'


def command(seq, request, index=0):
    p = len(request).to_bytes(3, 'little') + request
    return frame(COMMAND, seq, bytes([index & 255]) + p[index*19:index*19+19])


def result(seq, index, payload):
    p = bytes([seq, index & 255]) + payload.ljust(54, b'\0')
    assert len(p) == 56
    return b'\x8c\x3b\x80\x5a' + p + pack('<H', crc_hqx(p, 0xffff)) + b'\xff\x04'


def ack(seq, window, mask):
    return result(seq, 0, bytes(3) + pack('<HH', window, mask))


def pattern(n):
    return bytes((37*i ^ i >> 8 ^ i >> 16) & 255 for i in range(n))


class Player:
    def __init__(self, elf):
        cpu = self.cpu = uc.Uc(uc.UC_ARCH_ARM, uc.UC_MODE_THUMB | uc.UC_MODE_MCLASS)
        cpu.mem_map(0x03000000, 0xa0000)
        for addr in (UART, 0x40160000, 0x40180000, 0x50010000, 0x50030000, 0xe000e000):
            cpu.mem_map(addr, 4096)
        image = elf.get_section_by_name('.image')
        cpu.mem_write(image['sh_addr'], image.data())
        self.sym = {s.name: s['st_value'] for s in elf.get_section_by_name('.symtab').iter_symbols()}
        for name in SERVICE:
            pc = self.sym[name] & ~1
            cpu.mem_write(pc, b'\x70\x47')  # bx lr after the external service
            cpu.hook_add(uc.UC_HOOK_CODE, self.service, name, begin=pc, end=pc)
        self.now = 0
        self.rep_soc = -1
        self.tx, self.rx = bytearray(), bytearray()
        self.commands, self.reads = [], []
        self.draft = bytearray()
        self.answer = b'\x07\0'
        self.room = self.fault = 0
        self.call('radio_start')
        assert self.cpu.mem_read(UART+12, 1) == b'\3'
        cpu.hook_add(uc.UC_HOOK_MEM_READ | uc.UC_HOOK_MEM_WRITE, self.fifo,
                     begin=UART, end=UART+0x7f)

    def service(self, cpu, pc, size, name):
        a, b, c, d = (cpu.reg_read(R0+i) for i in range(4))
        if name == 'api_cancel':
            self.draft.clear()
        elif name == 'api_command':
            assert c == len(self.draft) and b == min(d-c, 304 if c else 301)
            self.draft += cpu.mem_read(a, b)
            if len(self.draft) == d:
                self.commands.append(bytes(self.draft))
                if self.answer is not None:
                    cpu.reg_write(R0, len(self.answer))
                    cpu.reg_write(arm.UC_ARM_REG_PC, self.sym['transport_reply'])
        elif name == 'api_read':
            assert 0 < c <= 54 and b+c <= len(self.answer)
            self.reads.append((b, c))
            cpu.mem_write(a, self.answer[b:b+c])
            cpu.reg_write(R0, 1)
        else:
            cpu.reg_write(R0, 0)

    def call(self, name, *args):
        for i, arg in enumerate(args):
            self.cpu.reg_write(R0+i, arg)
        self.cpu.reg_write(arm.UC_ARM_REG_SP, 0x0301f800)
        self.cpu.reg_write(arm.UC_ARM_REG_LR, 0x03010001)
        self.cpu.emu_start(self.sym[name] | 1, 0x03010000, count=50000)
        assert self.cpu.reg_read(arm.UC_ARM_REG_PC) == 0x03010000, name
        return self.cpu.reg_read(R0)

    def fifo(self, cpu, kind, addr, size, value, ctx):
        assert size == 4
        if kind == uc.UC_MEM_WRITE:
            if addr == UART+4:
                assert value in (0, 1, 3)
                return
            assert addr == UART and self.room > 0
            self.room -= 1
            self.tx.append(value)
        elif addr == UART+0x7c:
            cpu.mem_write(addr, pack('<I', (8 if self.rx else 0) | (2 if self.room else 0)))
        elif addr == UART:
            cpu.mem_write(addr, pack('<I', self.rx.pop(0)))
        elif addr == UART+0x14:
            cpu.mem_write(addr, pack('<I', self.fault))
        else:
            assert addr in (UART+4, UART+12)

    def tick(self, raw=b'', *, room=32, poll=True):
        assert len(self.rx)+len(raw) <= 32 and 0 <= room <= 32
        self.rx.extend(raw)
        self.room = room
        ier = self.cpu.mem_read(UART+4, 1)[0]
        if (ier & 1 and self.rx) or (ier & 2 and room):
            self.call('radio_irq')
        if poll:
            self.change = self.call('transport_poll', self.now, self.rep_soc)
        self.now += 1

    def drain(self):
        for _ in range(80):
            before = len(self.tx)
            self.tick()
            if len(self.tx) == before:
                break
        assert not self.rx and len(self.tx) % 64 == 0
        frames = [bytes(self.tx[i:i+64]) for i in range(0, len(self.tx), 64)]
        self.tx.clear()
        return frames

    def send(self, raw):
        self.tick(raw)
        return self.drain()

    def event(self, data):
        self.cpu.mem_write(0x03004000, data)
        return self.call('transport_event', 0x03004000, len(data))

    def stats(self):
        return unpack('<9I', self.cpu.mem_read(self.sym['transport_stats'], 36))

    # Bridge the real PC client's GAIA stream to and from the emulated UART.
    def sendall(self, packet):
        assert len(packet) == 34 and packet.startswith(TX)
        self.tick(b'\x9c\0\x30' + packet[10:] + b'\xff\x04')

    def recv(self, timeout):
        for _ in range(4):
            if len(self.tx) >= 64:
                data = self.tx[:64]
                del self.tx[:64]
                assert data[:4] == b'\x8c\x3b\x80\x5a' and data[-2:] == b'\xff\x04'
                return RX + data[4:62]
            self.tick()
        self.now += int(timeout * 1000)
        raise TimeoutError


def radio_battery(elf):
    board = Player(elf)
    query = bytes.fromhex('8c 01 55 01 ff')
    def reply(level):
        return bytes([0x8c, 1, 0x90, 0x55, level, 0xff, 4])

    # Unsynchronized, with no controller. Exercise every whole percentage
    # and the first Q8.8 step above each boundary.
    cases = [(p*256, max(0, (p+9)//10-1)) for p in range(101)]
    cases += [(p*256+1, p//10) for p in range(0, 100, 10)]
    cases += [(0x64ff, 9), (0x6500, None), (0xffff, None), (-1, None)]
    for raw, level in cases:
        board.rep_soc = raw
        board.tick(query[:2])
        board.tick(query[2:])
        assert board.tx == (b'' if level is None else reply(level)), (raw, board.tx)
        board.tx.clear()
    board.rep_soc = 70*256
    board.tick(query[:3])
    board.now += 251
    board.tick(query[3:])
    board.tick(query[:-1]+b'\0')
    assert not board.tx
    # A query in the SYNC token or command body is ordinary SPP data.
    token = query + b'abc'
    echo = result(0, 0, bytes(3)+b'\3'+token)
    assert board.send(frame(SYNC, 0, token)) == [echo]
    assert board.send(command(1, query)) == [result(1, 0, b'\2\0\0\7\0')]
    # Both slots occupied. A fragmented short reply must follow the two
    # full frames without padding or disrupting the next sequence.
    for value in (1, 2):
        assert board.event(bytes([0x84, value]))
    board.tick(room=0)
    board.tick(query, room=0)
    for _ in range(135):
        board.tick(room=1)
    expected = b''.join(result(0, 0, bytes([2, 0, 0, 0x84, v])) for v in (1, 2))
    assert board.tx == expected + reply(6)
    board.tx.clear()
    assert not board.call('transport_busy')
    assert board.send(command(2, b'\7')) == [result(2, 0, b'\2\0\0\7\0')]
    assert board.commands == [query, b'\7']
    return len(cases)


def radio_audio(elf):
    b = Player(elf)
    start = bytes.fromhex('8c 01 a0 0d ff')
    stop = bytes.fromhex('8c 01 a0 01 ff')
    ack = bytes.fromhex('8c 01 51 01 ad 04')
    for split in range(1, 5):
        b.tick(start[:split])
        assert not b.change and not b.tx
        b.tick(start[split:])
        assert b.change == 13 and b.tx == ack
        b.tx.clear()
    b.tick(start[:4])
    b.now += 251
    b.tick(start[4:]+start[:-1]+b'\0'+b'\x8c\x02\xa0\x01\xff')
    assert not b.change and not b.tx
    b.tick(start+stop+bytes.fromhex('8c 01 a0 08 ff'), room=0)
    assert b.change == 1 and b.call('transport_busy')
    for _ in range(18):
        b.tick(room=1)
        assert not b.change
    assert b.tx == ack*3 and not b.call('transport_busy')
    b.tx.clear()
    token = start+b'abc'
    assert b.send(start[:3]+frame(SYNC, 0, token)) == [result(0, 0, bytes(3)+b'\3'+token)]
    assert b.send(command(1, stop)) == [result(1, 0, b'\2\0\0\7\0')]
    b.tick(start+bytes.fromhex('8c 01 55 01 ff'))
    assert b.tx == ack and b.change == 13
    b.tx.clear()
    assert b.send(command(2, b'\7')) == [result(2, 0, b'\2\0\0\7\0')]

    # Recorded on Dev FA2BD45E. Windows can announce 48 kHz on a silent
    # reconnect. Phone streaming can resume without repeating the format.
    def notice(*frames):
        return b''.join(bytes((0x8c,1,v>>8,v&255,255)) for v in frames)

    for size in (1,5,30):
        b=Player(elf)
        wire=notice(0x5202,0x5203,0x5302,0x5302,0x5204,0x5301,0xa001,0xa00c,0x5402)
        for i in range(0,len(wire),size):
            b.tick(wire[i:i+size])
            assert b.change<=1
        assert b.tx==ack*2
        b.tick(notice(0x520e))
        assert b.change==12
        b.tick(notice(0x520e))
        assert not b.change
        b.tick(notice(0x5202,0x5203,0x5302,0x5302))
        assert b.change==1
        b.tick(notice(0x5204,0x5301,0x520e))
        assert b.change<=1
        b.tick(notice(0x5204,0x5301,0xa001,0xa00d,0x5400,0x520e))
        assert b.change==13
        b.tick(notice(0x5204))
        assert b.change==1
        b.tick(notice(0x520e))
        assert b.change==13
        b.tick(notice(0x5204,0xa001,0x520e))
        assert b.change==1


def protocol(elf):
    board = Player(elf)
    board.fault = 2
    board.tick()
    board.tick()
    assert board.stats()[2] == 1
    board.fault = 0
    assert frame(SYNC, 0, TOKEN)[-4:] == b'\x4b\x76\xff\x04'
    echo = result(0, 0, bytes(3)+b'\3'+TOKEN)
    assert echo[-4:] == b'\x0d\x55\xff\x04'
    assert not board.send(command(1, b'\7')) and not board.event(b'\x84\x10')
    assert not board.send(frame(SYNC, 1, TOKEN))
    assert not board.send(frame(SYNC, 0, TOKEN+b'!'))
    assert board.send(frame(SYNC, 0, TOKEN)) == [echo]
    assert not board.send(command(2, b'\7'))
    assert not board.send(frame(CHECK, 1, b'\0\0!'))
    assert not board.send(frame(CHECK, 1, b'\1'))
    assert board.send(frame(CHECK, 1)) == [ack(1, 0, 1)]
    assert board.stats()[5] == 1
    # Truncate a frame, then invalidate the header, CRC and trailer in turn.
    q = command(1, b'\7')
    assert not board.send(q[:14])
    for pos in (1, 2, 4, 25, 27, 28):
        broken = bytearray(q)
        broken[pos] ^= 1
        assert not board.send(broken)
    assert not board.send(command(1, b''))
    assert not board.send(frame(COMMAND, 1, b'\0\1\0\0\7!'))
    assert not board.commands
    for seq in range(1, 16):
        request = command(seq, b'\7')
        reply = result(seq, 0, b'\2\0\0\7\0')
        assert board.send(request) == [reply]
    assert request[-4:] == b'\xc2\xef\xff\x04'
    assert reply[-4:] == b'\x36\x87\xff\x04'
    assert not board.send(request)
    assert board.send(frame(CHECK, 15)) == [reply]
    assert board.send(frame(WINDOW, 15, pack('<HH', 0, 1))) == [reply]
    assert len(board.commands) == 15
    for mask in (0, 2, 0xffff):
        assert not board.send(frame(WINDOW, 15, pack('<HH', 0, mask)))
    assert not board.send(frame(WINDOW, 15, pack('<HHB', 0, 1, 1)))

    # All but fragment zero arrived. Keep them across CHECK and reject
    # nonzero final padding, even when it arrived before the length.
    req = pattern(45)
    assert not board.send(command(16, req, 1))
    assert not board.send(frame(COMMAND, 16, b'\2'+req[35:]+b'!'))
    assert board.send(frame(CHECK, 16)) == [ack(16, 0, 1)]
    assert board.send(command(16, req)) == [ack(16, 0, 4)]
    board.answer = None
    assert not board.send(command(16, req, 2))
    assert board.commands[-1] == req
    assert not board.send(frame(CHECK, 16))
    assert not board.send(command(17, b'\7'))
    assert board.call('transport_busy')
    assert board.event(b'\x84\x10')
    board.answer = pattern(110)
    board.call('transport_reply', len(board.answer))
    assert board.event(b'\x84\x11')
    ordered = board.drain()
    assert ordered[0] == result(0, 0, b'\2\0\0\x84\x10')
    assert ordered[-1] == result(0, 0, b'\2\0\0\x84\x11')
    assert [p[4:6] for p in ordered[1:-1]] == [bytes([16, i]) for i in range(3)]
    assert not board.call('transport_busy')

    # The second window of a 600-byte command is missing indices 19 and 23.
    assert ack(15, 1, 0x88)[-4:] == b'\x6c\x94\xff\x04'
    req = pattern(600)
    for i in range(16):
        assert board.send(command(17, req, i)) == ([ack(17, 0, 0)] if i == 15 else [])
    for i in range(16, 32):
        if i not in (19, 23):
            assert board.send(command(17, req, i)) == ([ack(17, 1, 0x88)] if i == 31 else [])
    assert board.send(frame(CHECK, 17)) == [ack(17, 0, 0)]
    assert not board.send(command(17, req, 19))
    assert not board.send(command(17, req, 19))
    assert board.send(frame(CHECK, 17, b'\1')) == [ack(17, 1, 0x80)]
    board.answer = pattern(4*864)
    first = board.send(command(17, req, 23))
    assert len(first) == 16 and board.commands[-1] == req
    assert board.send(frame(CHECK, 17, b'\1')) == first
    assert not board.send(frame(WINDOW, 17, pack('<HH', 2, 1)))
    second = board.send(frame(WINDOW, 17, pack('<HH', 1, 65535)))
    assert len(second) == 16
    assert board.send(frame(WINDOW, 17, pack('<HH', 0, 0xc000))) == first[-2:]
    assert len(board.send(frame(WINDOW, 17, pack('<HH', 2, 65535)))) == 16
    assert not board.send(frame(WINDOW, 17, pack('<HH', 0, 1)))
    assert board.send(frame(WINDOW, 17, pack('<HH', 1, 1))) == [second[0]]
    assert not board.send(command(18, b'\7'))
    assert len(board.commands) == 17

    # SYNC drains already posted UART bytes and retires every unposted
    # frame, including events. Nothing old may follow the echo.
    board.tick(frame(WINDOW, 17, pack('<HH', 3, 65535)), room=7)
    assert board.event(b'\x85\0')
    board.tick(frame(SYNC, 0, TOKEN), room=0)
    assert board.drain()[-1] == echo
    assert not board.send(frame(WINDOW, 17, pack('<HH', 3, 1)))
    assert not board.send(command(1, req))
    assert board.send(frame(SYNC, 0, TOKEN)) == [echo]
    assert not board.draft
    board.call('transport_disconnect')
    assert not board.send(command(1, b'\7'))
    assert board.send(frame(SYNC, 0, TOKEN)) == [echo]

    for _ in range(8):
        assert board.event(b'\x8b'+bytes(13))
    assert not board.event(b'\x85\0')
    assert board.call('transport_space') == 0
    assert len(board.drain()) == 8
    assert board.call('transport_space') == 8
    board.answer = None
    assert not board.send(command(1, b'\7'))
    board.call('transport_reply', 0x1000000)
    assert not board.drain() and not board.send(frame(CHECK, 1))
    board.answer = bytes(0xffffff)
    board.call('transport_reply', len(board.answer))
    assert board.drain()[0][6:9] == b'\xff'*3
    assert board.send(frame(SYNC, 0, TOKEN)) == [echo]
    assert not board.send(frame(COMMAND, 1, b'\0\xff\xff\xff'))
    assert board.send(frame(CHECK, 1)) == [ack(1, 0, 0xfffe)]

    # 32-byte hardware batches fill the 1024-byte ring before the next
    # foreground pass. Count hardware faults separately from lost bytes.
    board.fault = 2
    board.tick(bytes(32), poll=False)
    board.fault = 0
    for _ in range(32):
        board.tick(bytes(32), poll=False)
    rx, tx, faults, dropped, invalid, checks, repairs, dup, lost = board.stats()
    assert rx and tx and faults == 1+32 and dropped == 32 and lost == 1
    assert invalid >= 6 and checks and repairs and dup >= 2
    for _ in range(12):
        board.tick()
    assert board.send(frame(SYNC, 0, TOKEN)) == [echo]


def exchanges(elf):
    board = Player(elf)
    client = Transport(board, clock=lambda: board.now/1000)
    client.sync()

    def exchange(n, m, **faults):
        client.fault = Faults(**faults)
        request, board.answer = pattern(n), pattern(m)
        count = len(board.commands)
        assert client.exchange(request) == board.answer
        assert len(board.commands) == count+1 and board.commands[-1] == request

    for n, m in ((1, 2), (16, 51), (17, 52), (301, 861), (302, 862),
                 (605, 1725), (606, 1726), (19*256, 54*256)):
        exchange(n, m)
    exchange(1, 2, drop=['tx1'])
    exchange(601, 2, drop=[f'tx{i}' for i in range(1, 17)])
    exchange(601, 2, drop=['rx1', 'tx32'])
    exchange(601, 2, drop=['tx1', 'tx5'], corrupt=['tx20', 'tx26'])
    exchange(6000, 2, drop=['tx255', 'tx257'])
    exchange(1, 2, drop=['rx1', 'rx2', 'rx3'])
    exchange(1, 1900, drop=['rx1', 'rx4'], corrupt=['rx12'])
    exchange(1, 17000, drop=['rx255', 'rx256'], corrupt=['rx257'])
    exchange(1, 12000, drop=['tx2'])
    # Losing every reply consumes exactly three CHECKs, never re-executing.
    client.fault = Faults(drop=['rx1', 'rx2', 'rx3', 'rx4'])
    board.answer = b'\7\0'
    before = len(board.commands)
    try:
        client.exchange(b'\7')
        raise AssertionError('no transport timeout')
    except TimeoutError:
        assert len(board.commands) == before+1 and client.fault.count['tx'] == 4
    client.fault = None
    client.sync()
    for _ in range(256):
        exchange(1, 2)
    assert client.seq == 2
    assert board.stats()[5] == client.stats['checks']
    return {'executions': len(board.commands), 'checks': client.stats['checks'],
            'resent': client.stats['resent'], 'requested': client.stats['requested']}


def run():
    elf = build()
    protocol(elf)
    radio_audio(elf)
    return {'state': elf.get_section_by_name('.state').data_size,
            'radio_battery_cases': radio_battery(elf), **exchanges(elf)}


if __name__ == '__main__':
    print(run())
