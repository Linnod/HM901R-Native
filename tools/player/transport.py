"""Player transport over an ordered SPP stream. One request at a time."""
from binascii import crc_hqx
from collections import Counter
import secrets
from struct import pack, unpack_from
import time

TX = bytes.fromhex("ff01001a000a70000030")
RX = bytes.fromhex("ff01003c000af000005a")
COMMAND, WINDOW, CHECK, SYNC = range(4)
MAX = 0xffffff
TIMEOUT = .5


class ProtocolError(ValueError):
    """The peer sent a valid frame with invalid contents."""


class Spp:
    def __init__(self, sock):
        self.sock = sock

    def sendall(self, packet):
        self.sock.settimeout(TIMEOUT)
        self.sock.sendall(packet)

    def recv(self, timeout):
        self.sock.settimeout(timeout)
        return self.sock.recv(4096)


class Faults:
    """Drop or corrupt one-based frame numbers in each direction, e.g. tx1, rx17."""

    def __init__(self, drop=(), corrupt=()):
        self.drop, self.corrupt = set(drop), set(corrupt)
        self.count = Counter()

    def __call__(self, direction, frame):
        self.count[direction] += 1
        key = direction + str(self.count[direction])
        if key in self.drop:
            return None
        if key in self.corrupt:
            return frame[:-1] + bytes([frame[-1] ^ 1])
        return frame


def encode(kind, seq, body):
    if len(body) > 20:
        raise ValueError("Frame body exceeds 20 bytes")
    data = bytes([kind, seq]) + body.ljust(20, b"\0")
    return TX + data + pack("<H", crc_hqx(data, 0xffff))


def length(data):
    return int.from_bytes(data[:3], "little")


def check_padding(data, used):
    if any(data[used:]):
        raise ProtocolError("Nonzero final padding")


class Transport:
    """link.sendall(packet), link.recv(timeout_seconds) -> bytes or raises TimeoutError."""

    def __init__(self, link, *, clock=time.monotonic, delay=time.sleep, interval=0.0):
        self.link, self.clock, self.delay, self.interval = link, clock, delay, interval
        self.buffer = bytearray()
        self.stats = Counter()
        self.fault = self.event = self.seq = None
        self.last = float("-inf")
        self.busy = False
        self.order_uncertain = False

    def _frame(self, direction, data):
        self.stats[direction] += 1
        if self.fault:
            result = self.fault(direction, data)
            if result != data:
                self.stats["dropped" if result is None else "corrupted"] += 1
            return result
        return data

    def _send(self, kind, body):
        frame = self._frame("tx", encode(kind, self.seq, body))
        if frame is None:
            return
        wait = self.interval - (self.clock() - self.last)
        if wait > 0:
            self.delay(wait)
        self.last = self.clock()
        self.link.sendall(frame)

    def _receive(self, deadline):
        """Keep partial frames across deadlines. Never use payload bytes as delimiters."""
        buf = self.buffer
        while True:
            remaining = deadline - self.clock()
            if remaining <= 0:
                raise TimeoutError("SPP receive deadline")
            if not buf.startswith(RX):
                start = buf.find(RX)
                # Retain a possible prefix at a read boundary.
                del buf[:start if start >= 0 else max(0, len(buf) - len(RX) + 1)]
            if len(buf) < 68:
                part = self.link.recv(remaining)
                if not part:
                    raise ConnectionError("SPP disconnected")
                buf.extend(part)
                continue
            frame = self._frame("rx", bytes(buf[:68]))
            del buf[:68]
            if frame is None:
                continue
            if crc_hqx(frame[10:66], 0xffff) != unpack_from("<H", frame, 66)[0]:
                self.stats["crc_errors"] += 1
                continue
            seq, index, data = frame[10], frame[11], frame[12:66]
            if seq == self.seq:
                return index, data
            if self.seq and seq == 0 and index == 0 and length(data):
                n = length(data)
                if n > 51:
                    raise ProtocolError("Event exceeds one fragment")
                check_padding(data, n + 3)
                if self.event:
                    self.event(data[3:3+n])
                self.stats["events"] += 1

    def sync(self):
        if self.busy:
            raise RuntimeError("Request pending")
        self.seq = 0
        self.buffer.clear()
        token = secrets.token_bytes(8)
        self._send(SYNC, token)
        deadline = self.clock() + TIMEOUT
        echo = b"\0\0\0\3" + token + bytes(42)
        while self._receive(deadline) != (0, echo):
            pass
        self.seq = 1

    def listen(self, seconds):
        """Process unsolicited events without polling player state."""
        if self.busy or not self.seq:
            raise RuntimeError("No idle synchronized connection")
        deadline = self.clock() + seconds
        try:
            while True:
                self._receive(deadline)
        except TimeoutError:
            pass

    def exchange(self, request):
        if self.busy or not self.seq:
            raise RuntimeError("No idle synchronized connection")
        if not 0 < len(request) <= MAX:
            raise ValueError("Invalid request length")
        self.busy = True
        try:
            checks, events = self.stats["checks"], self.stats["events"]
            first = self._command(request)
            # A CHECK may replay a saved reply after a more recent event.
            self.order_uncertain = self.stats["checks"] != checks and self.stats["events"] != events
            result = self._response(*first)
            self.seq = self.seq % 255 + 1
            self.stats["sent_bytes"] += len(request)
            self.stats["received_bytes"] += len(result)
            return result
        except BaseException:
            # Unknown outcome. Only a fresh SYNC may start another exchange.
            self.seq = None
            raise
        finally:
            self.busy = False

    def _command(self, request):
        count = (len(request) + 3 + 18) // 19
        prefix = len(request).to_bytes(3, "little")
        for base in range(0, count, 16):
            final = base + 16 >= count
            mask = (1 << min(16, count - base)) - 1
            window, tries, checked = base // 16, 0, False
            repaired, last_mask = set(), None
            send = mask
            while True:
                for bit in range(16):
                    if send & (1 << bit):
                        i = base + bit
                        offset = i * 19 - 3
                        chunk = request[offset:offset+19] if i else prefix + request[:16]
                        self._send(COMMAND, bytes([i & 255]) + chunk)
                deadline = self.clock() + (1.0 if final and not checked else TIMEOUT)
                try:
                    while True:
                        index, data = self._receive(deadline)
                        if index >= 16:
                            continue
                        if index or length(data):
                            if final:
                                return index, data
                            continue
                        w, missing = unpack_from("<HH", data, 3)
                        if window == w:
                            check_padding(data, 7)
                            if missing & ~mask or (not missing and final):
                                raise ProtocolError("Invalid ACK mask")
                            # Queued ACKs can all describe the same gap. Only a
                            # new CHECK can confirm that our last repair was lost.
                            if missing in repaired and (not checked or missing != last_mask):
                                continue
                            break
                except TimeoutError:
                    if tries == 3:
                        raise TimeoutError(f"Command window {window}, outcome unknown") from None
                    tries += 1
                    self._send(CHECK, pack("<H", window))
                    self.stats["checks"] += 1
                    send, checked = 0, True
                    continue
                if not missing:
                    break
                if not checked:
                    if tries == 3:
                        raise TimeoutError(f"Command window {window}, outcome unknown")
                    tries += 1
                self.stats["resent"] += missing.bit_count()
                repaired.add(missing)
                last_mask = missing
                send, checked = missing, False

    def _response(self, index, data):
        # Only the two active windows hold fragments. Index wraps within the message.
        result = bytearray()
        ready = {}
        attempts = Counter()
        base = highest = 0
        count = size = None
        deadline = self.clock() + TIMEOUT
        while True:
            i = base + ((index - base) & 255)
            if (i or length(data)) and i < highest + 16 and (not count or i < count) and i not in ready:
                ready[i] = data
                deadline = self.clock() + TIMEOUT
                if i == 0:
                    size = length(data)
                    count = (size + 3 + 53) // 54
                while count:
                    end = min(base + 16, count)
                    if base == highest and end < count and all(n in ready for n in range(base, base+13)):
                        if all(n in ready for n in range(base+13, max(ready))):
                            highest += 16
                            mask = (1 << min(16, count - highest)) - 1
                            self._send(WINDOW, pack("<HH", highest // 16, mask))
                            deadline = self.clock() + TIMEOUT
                    if any(n not in ready for n in range(base, end)):
                        break
                    for n in range(base, end):
                        chunk = ready.pop(n)
                        used = min(54, size + 3 - n * 54)
                        check_padding(chunk, used)
                        result.extend(chunk[0 if n else 3:used])
                    attempts.pop(base, None)
                    base += 16
                    if base >= count:
                        return bytes(result)
            while True:
                try:
                    index, data = self._receive(deadline)
                    break
                except TimeoutError:
                    if attempts[base] == 3:
                        raise TimeoutError(f"Response window {base // 16}, outcome unknown") from None
                    attempts[base] += 1
                    missing = sum(1 << (i - base) for i in range(base, min(base+16, count or 1))
                                  if i not in ready)
                    self._send(WINDOW, pack("<HH", base // 16, missing))
                    self.stats["requested"] += missing.bit_count()
                    deadline = self.clock() + TIMEOUT
