"""Player OTA over actual Thumb API windows, CMD17/CMD24 and sparse virtual eMMC."""
from binascii import crc32
from struct import pack, pack_into, unpack_from

from tests.native_core import BOOT
from tests.native_ota import CODE, TEXT
from tests.player_library import Board, BUFFER
from tools import full_ota as wire
from tools.build.ota import GOOD, TRIAL

STATUS, BEGIN, DATA, CANCEL, REBOOT, POWER_OFF = range(0x28, 0x2e)
INVALID, ERROR = 2, 3
INSTALLATION = 0x1234abcd
STAGE = wire.STAGE


def slot_header(packet, state=GOOD, source=1, pending=0):
    header = bytearray(packet[:512])
    pack_into("<I", header, 16, state)
    pack_into("<III", header, 52, 1, source, pending)
    return bytes(header)


def identity(packet):
    return pack("<II", len(packet), crc32(packet))


def block(offset, data):
    return pack("<II", offset, len(data)) + data


class Player(Board):
    """The memory card and both slot payloads are out of bounds for every test."""

    def __init__(self, symbols, segment, current, slot=0):
        super().__init__(symbols, segment)
        self.active, self.other = (wire.B, wire.A) if slot else (wire.A, wire.B)
        self.store[self.active] = slot_header(current)
        self.status = current[8:16] + pack("<IBI", GOOD, slot, INSTALLATION)
        self.cpu.mem_write(BOOT, pack("<II", wire.MAGIC, slot) + current[8:16] + pack("<I", INSTALLATION))
        self.writes = []
        self.skip = self.bad_read = self.bad_verify = self.damage = None

    def read(self, lba):
        assert lba in (wire.A, wire.B) or STAGE <= lba < wire.END, hex(lba)
        if lba == self.bad_read:
            self.bad_read = None
            return None
        return self.store.get(lba, bytes(512))

    def write(self, lba, data):
        assert len(data) == 512
        if lba == self.other:
            old = self.store[lba]
            assert unpack_from("<I", old, 16)[0] == TRIAL and unpack_from("<II", old, 56) == (2, 1)
            assert data == old[:60]+bytes(4)+old[64:]
        else:
            assert STAGE <= lba < wire.END, hex(lba)
        self.writes.append(lba)
        if lba == self.skip:
            self.skip = None
            return
        if lba == self.damage:
            self.damage = None
            data = bytes(x ^ 0xff for x in data[:88]) + data[88:]
        self.store[lba] = data
        if lba == self.bad_verify:
            self.bad_verify = None
            self.bad_read = lba

    def check_state(self, state):
        assert self.command(STATUS) == self.status + bytes([state])

    def begin(self, packet, offset=0):
        actual = self.command(BEGIN, identity(packet))
        assert actual == identity(packet[:offset]), (actual, offset)

    def send(self, packet, offset, end):
        actual = self.command(DATA, block(offset, packet[offset:end]))
        assert actual == identity(packet[:end]), (actual, offset, end)

    def staged(self, packet):
        self.check_state(2)
        assert self.writes[-1] == STAGE
        assert b"".join(self.read(STAGE+i) for i in range(len(packet)//512)) == packet
        self.begin(packet, len(packet))

    def cancel(self):
        assert not self.command(CANCEL)
        assert self.read(STAGE) == bytes(512)
        self.check_state(0)


def packages():
    def image(code):
        return wire.native_image([(TEXT, code, len(code))], TEXT+1, abi=2)
    base = image(CODE)
    newer = image(CODE + b"TEST")
    return (wire.make(None, base, 0, 1), wire.make(None, newer, 0, 2),
            wire.make(base, newer, 1, 2), wire.make(base, base, 1, 3))


def corruptions(board, full, delta):
    def altered(packet, pos, value, reseal=True):
        data = bytearray(packet)
        data[pos] = value
        if reseal:
            pack_into("<I", data, 32, wire.rock(data[512:]))
            pack_into("<I", data, 48, wire.rock(data[:48]))
        return bytes(data)

    invalid = (
        altered(full, 48, full[48] ^ 1, False),  # header CRC
        altered(full, 16, 1),                 # state is only for installed slots
        altered(full, 44, 0xfe),
        altered(full, 52, 1),                 # reserved wire word
        altered(full, 64, 1),                 # header padding
        altered(full, 512, full[512] & ~3),   # base copy in a full package
        altered(full, 512, 0xaa),             # wrong number of literal sectors
        altered(delta, 28, 4),                # base release
        altered(delta, 36, delta[36] ^ 1),    # base CRC
        altered(delta, -1, delta[-1] ^ 1, False),  # payload CRC
    )
    for data in invalid:
        board.begin(data)
        board.command(DATA, block(0, data), ERROR)
        board.begin(data)
        assert not any(board.read(STAGE))
        board.cancel()
    # A transport checksum mismatch must not advance the verified prefix.
    board.command(BEGIN, pack("<II", len(full), crc32(full)^1))
    board.send(full, 0, 4097)
    board.command(DATA, block(4097, full[4097:]), ERROR)
    assert board.command(BEGIN, pack("<II", len(full), crc32(full)^1)) == identity(full[:4097])
    assert not any(board.read(STAGE))
    board.cancel()
    return len(invalid)+1


def interrupted(symbols, segment, current, full, delta):
    board = Player(symbols, segment, current)
    board.begin(full)
    board.send(full, 0, 512)
    board.skip = STAGE+1
    board.command(DATA, block(512, full[512:2048]), ERROR)
    board.begin(full, 512)
    board.send(full, 512, 600)
    board.damage = STAGE+1
    board.command(DATA, block(600, full[600:1024]), ERROR)
    assert board.read(STAGE+1)[:88] != full[512:600]
    board.begin(full, 600)
    board.send(full, 600, 2048)
    assert board.read(STAGE+1) == full[512:1024], "Retry used the damaged prefix"
    # A fresh boot forgets incomplete progress even with valid body sectors.
    restart = Player(symbols, segment, current)
    restart.store.update(board.store)
    restart.check_state(0)
    restart.begin(full)
    restart.cancel()

    # Header write did not stick. The previous prefix remains the only
    # accepted one. Next time CMD24 commits but CMD17 transiently fails.
    board.skip = STAGE
    board.command(DATA, block(2048, full[2048:]), ERROR)
    board.begin(full, 2048)
    assert not any(board.read(STAGE))
    board.bad_verify = STAGE
    board.send(full, 2048, len(full))
    board.staged(full)

    # An unretired stage can outlive RAM, e.g. after another delivery
    # from the memory card. Never replace it with a different package.
    restart = Player(symbols, segment, current)
    restart.store.update(board.store)
    restart.check_state(2)
    restart.command(BEGIN, identity(delta), ERROR)
    restart.begin(full, len(full))
    assert not restart.writes
    restart.cancel()
    restart.begin(delta)
    restart.cancel()

    # Rollback leaves a receipt in the inactive slot. Only an explicit
    # cancel and new upload may re-arm it. Preserve the running GOOD.
    rollback = Player(symbols, segment, current)
    rollback.store.update(board.store)
    rollback.store[rollback.other] = slot_header(full, TRIAL, 2, 1)
    rollback.check_state(2)
    rollback.cancel()
    assert rollback.store[rollback.other] == slot_header(full, TRIAL, 2, 1)
    rollback.begin(full)
    rollback.send(full, 0, len(full))
    rollback.staged(full)
    assert rollback.store[rollback.other] == slot_header(full, TRIAL, 2, 0)
    assert rollback.store[rollback.active] == slot_header(current)

    # Cancellation must not leave the old in-memory STAGED result when
    # the erase succeeded but the first readback was lost.
    rollback.bad_verify = STAGE
    rollback.cancel()
    rollback.begin(full)

    # Power was lost while publishing the header, after the magic word.
    torn = Player(symbols, segment, current)
    torn.store[STAGE] = full[:24] + bytes(488)
    torn.cancel()
    torn.begin(full)


def inherited(symbols, segment, current):
    """A retained publication is scanned once. SYNC drops the waiter, not the result."""
    data = CODE + b"TEST"*2048
    image = wire.native_image([(TEXT, data, len(data))], TEXT+1, abi=2)
    packet = wire.make(None, image, 0, 2)
    board = Player(symbols, segment, current)
    sectors = len(packet)//512
    for i in range(sectors):
        board.store[STAGE+i] = packet[i*512:(i+1)*512]
    board.check_state(2)
    reads = []

    def trace(lba):
        reads.append(lba)
        return board.read(lba)

    board.mmc.scan_read = trace
    raw = bytes([BEGIN]) + identity(packet)
    board.reply = None
    board.cpu.mem_write(BUFFER, raw)
    board.call("api_command", BUFFER, len(raw), 0, len(raw))
    assert board.reply is None and 0 < len(reads) <= 16 < sectors
    board.call("api_cancel")
    while len(reads) < sectors:
        before = len(reads)
        board.call("stage_step", 2)
        assert 0 < len(reads)-before <= 2
    assert reads == list(range(STAGE, STAGE+sectors)) and board.reply is None
    board.begin(packet, len(packet))
    assert len(reads) == sectors and not board.writes
    damaged = Player(symbols, segment, current)
    damaged.store.update(board.store)
    tail = STAGE+sectors-1
    damaged.store[tail] = bytes(b ^ 1 for b in damaged.store[tail])
    damaged.check_state(2)
    for _ in range((sectors+1)//2):
        damaged.call("stage_step", 2)
    damaged.command(STATUS, status=ERROR)
    damaged.command(BEGIN, identity(packet), ERROR)
    damaged.cancel()
    return sectors


def check(symbols, segment):
    current, full, delta, minimum = packages()
    board = Player(symbols, segment, current)
    board.store[board.active] = slot_header(current, TRIAL, 1, 1)
    assert unpack_from("<I", board.command(STATUS), 8)[0] == TRIAL
    board.command(BEGIN, identity(full), ERROR)
    damaged = bytearray(slot_header(current))
    damaged[48] ^= 1
    board.store[board.active] = bytes(damaged)
    board.command(STATUS, status=ERROR)
    board.command(BEGIN, identity(full), ERROR)
    board.store[board.active] = slot_header(current)
    board.check_state(0)
    board.cancel()
    board.command(DATA, block(0, b"x"), ERROR)
    for size in (0, 5119, 5121, wire.SIZE+5632, 0xffffffff):
        board.command(BEGIN, pack("<II", size, 1), INVALID)
    assert board.command(BEGIN, pack("<II", wire.SIZE+5120, 1)) == bytes(8)
    board.cancel()
    assert not board.writes

    board.begin(full)
    board.check_state(1)
    board.command(BEGIN, identity(delta), ERROR)
    for args in (b"", block(0, b""), block(1, b"x"), block(0, full+b"x"), block(0, b"x")[:-1]):
        board.command(DATA, args, INVALID)
    for op in (REBOOT, POWER_OFF):
        board.command(op, status=ERROR)
    board.begin(full)
    # Header, map and body cuts, with header and sector boundaries on either side.
    offset = 0
    cuts = [1, 51, 52, 63, 64, 300, 511, 512, 513, 805, 1110, 2048, 5119, 5120, len(full)-1, len(full)]
    for end in cuts:
        board.send(full, offset, end)
        offset = end
        if offset < len(full):
            assert board.read(STAGE) == bytes(512)
            board.check_state(1)
        board.begin(full, offset)
    board.staged(full)
    board.command(BEGIN, identity(delta), ERROR)
    board.command(DATA, block(0, b"x"), ERROR)
    board.skip = STAGE
    board.command(CANCEL, status=ERROR)
    board.staged(full)
    board.cancel()

    # Abort in the middle of a multi-window block after writing body sectors.
    board.begin(delta)
    board.send(delta, 0, 517)
    raw = bytes([DATA]) + block(517, delta[517:])
    before = len(board.writes)
    for i, size in ((0, 301), (301, 304), (605, 304)):
        board.cpu.mem_write(BUFFER, raw[i:i+size])
        board.call("api_command", BUFFER, size, i, len(raw))
    assert len(board.writes) > before and not any(board.read(STAGE))
    board.call("api_cancel")
    board.begin(delta, 517)
    board.send(delta, 517, len(delta))
    board.staged(delta)
    board.cancel()

    # Test the smallest exact-base packet and both slots. A failed
    # staged TRIAL is the only inactive receipt the writer may re-arm.
    assert len(minimum) == 5120
    board = Player(symbols, segment, current, slot=1)
    board.store[board.other] = slot_header(minimum, TRIAL, 2, 1)
    board.begin(minimum)
    board.send(minimum, 0, len(minimum))
    board.staged(minimum)
    assert board.store[board.other] == slot_header(minimum, TRIAL, 2, 0)
    board.cancel()
    board.store[board.other] = slot_header(full, TRIAL, 1, 1)
    board.begin(full)
    board.send(full, 0, len(full))
    board.staged(full)
    assert board.store[board.other] == slot_header(full, TRIAL, 1, 1)
    board.cancel()
    assert board.store[board.active] == slot_header(current)

    malformed = corruptions(board, full, delta)
    interrupted(symbols, segment, current, full, delta)
    return dict(full_bytes=len(full), delta_bytes=len(delta), minimum_bytes=len(minimum),
                inherited_sectors=inherited(symbols, segment, current),
                cuts=len(cuts), malformed=malformed, interrupted_block="resumed", staged_cancel="verified")
