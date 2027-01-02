"""PC-only v1 controller tests. tests/player_transport.py also runs it against Cortex-M3 code."""
from binascii import crc_hqx, crc32
from io import BytesIO
import json
from pathlib import Path
from struct import pack, unpack_from
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch
import zlib

ROOT = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(ROOT), str(ROOT / "local")]
from tools import full_ota
from tools.player import api, scenarios, windows
from tools.player.client import Client
from tools.player.transport import Transport, Faults, ProtocolError, encode, MAX, RX, SYNC, WINDOW, CHECK, COMMAND


def frame(seq, index, payload):
    raw = bytes([seq, index & 255]) + payload.ljust(54, b"\0")
    return RX + raw + pack("<H", crc_hqx(raw, 0xffff))


def message(data):
    return len(data).to_bytes(3, "little") + data


def text(value):
    return pack("<H", len(value)) + value


def track(i, folder):
    return (pack("<II", i, folder) + text(b"a.flac") + pack("<Q", 2**40) +
            text("Б".encode()) + bytes(8) + pack("<HHHIBBIBBI", 1999, 3, 5, 40000, 1, 1, 44100, 16, 2, 900000))


class WindowsSpp(unittest.TestCase):
    def test_address(self):
        self.assertEqual(windows.endpoint(0x123456789abc).hex(),
                         "2000bc9a7856341200000111000000000010800000805f9b34fb00000000")
        for invalid in (0, -1, 0xffffffffffff, 1 << 48):
            with self.assertRaises(ValueError):
                windows.endpoint(invalid)

    def test_single_pair_only(self):
        with patch.object(windows, "paired") as paired, patch.object(windows, "connect") as connect:
            with patch.object(sys, "platform", "linux"), self.assertRaises(ValueError):
                windows.open_link()
            paired.assert_not_called()
            with patch.object(sys, "platform", "win32"):
                for targets in (set(), {11, 12}):
                    paired.return_value = targets
                    with self.assertRaises(ValueError):
                        windows.open_link()
                connect.assert_not_called()
                paired.return_value = {11}
                self.assertIs(windows.open_link(), connect.return_value)
                connect.assert_called_once_with(11, 6)


class RadioLED(unittest.TestCase):
    read = bytes.fromhex("ff010000000a0287")
    off = bytes.fromhex("ff010001000a020700")
    on = bytes.fromhex("ff010001000a020701")
    yes = bytes.fromhex("ff010002000a82870001")
    no = bytes.fromhex("ff010002000a82870000")
    ack = bytes.fromhex("ff010001000a820700")

    def exercise(self, replies, choice="", interrupt=False):
        from tools.player import leds
        self.sent = []
        parts = iter(replies)
        link = SimpleNamespace(sendall=self.sent.append, recv=lambda timeout: next(parts))
        with patch("builtins.print"), patch("builtins.input",return_value=choice), \
                patch.object(leds.time,"sleep",side_effect=KeyboardInterrupt if interrupt else None):
            leds.radio_test(link)

    def test_round_trip(self):
        # A player event ahead of the ACK is not a radio response.
        self.exercise([bytes.fromhex("ff010001000af00000")+self.yes[:4],
                       self.yes[4:],self.ack,self.no,self.ack,self.yes])
        self.assertEqual(self.sent,[self.read,self.off,self.read,self.on,self.read])

    def test_read_only(self):
        for reply in (b"",self.yes[:-1]+b"\x02",bytes.fromhex("ff010001000a828701"),
                      bytes.fromhex("ff010102000a8287000100")):
            with self.assertRaises((ValueError,ConnectionError)):
                self.exercise([reply])
            self.assertEqual(self.sent,[self.read])
        self.exercise([self.no])
        self.assertEqual(self.sent,[self.read])
        self.exercise([self.yes],"0")
        self.assertEqual(self.sent,[self.read])

    def test_restore(self):
        with self.assertRaises(KeyboardInterrupt):
            self.exercise([self.yes,self.ack,self.no,self.ack,self.yes],interrupt=True)
        self.assertEqual(self.sent[-2:],[self.on,self.read])
        with self.assertRaises(ConnectionError):
            self.exercise([self.yes,b"",self.ack,self.yes])
        self.assertEqual(self.sent,[self.read,self.off,self.on,self.read])
        self.exercise([self.no,self.ack,self.yes],"1")
        self.assertEqual(self.sent,[self.read,self.on,self.read])


class Api(unittest.TestCase):
    def test_commands(self):
        args = {
            "CLEAR_BATTERY_HISTORY": (0x12345678,),
            "GET_TRACK_INFO": ([1, 2, 1],), "PLAY": ([(15, 10), (12, 12)], 1, False, 0),
            "PLAY_INDEX": (1,), "GET_QUEUE": (65536, 32), "SEEK": (1, 234), "SET_SHUFFLE": (True,), "SET_REPEAT": (2,),
            "SET_VOLUME": (0,), "SET_GAIN": (1,), "SET_OUTPUT": (0,), "SET_CHARGING": (False,),
            "SET_SLEEP": (86400,), "SET_AUTO_POWER_OFF": (10,), "SET_BUTTONS": tuple(range(9)),
            "SET_HOLD_SETTINGS": (True,)*6, "SET_PLAYBACK_SETTINGS": (3, 10, 10, True, 10),
            "SET_STARTUP_SETTINGS": (0, 15, 15, 255, 1, 2, False), "GET_LIBRARY": (0, 10),
            "GET_DIAGNOSTICS": (2,), "OTA_BEGIN": (1000, 3), "OTA_DATA": (5, b"abc"),
            "SET_LED_SETTINGS": (0,1,2,True,False,3), "SET_DAC_MODE": (2,), "GET_BATTERY_HISTORY": (1, 2**40), "SET_TIME": (1800000000,),
        }
        sizes = [1,1,17,27,5,9,1,1,1,1,1,9,2,2,2,2,2,1,2,1,5,1,2,1,10,1,7,1,8,1,8,1,1,9,1,1,1,1,2,1,9,12,1,1,1,1,7]
        sizes.extend([1, 2, 1, 10, 1, 5, 5])
        codes = [*range(1, 0x30), 0x35, 0x36, 0x37, 0x38, 0x39, 0x3a, 0x3b]
        for op, name, size in zip(codes, api.COMMANDS, sizes, strict=True):
            data = api.request(name, *args.get(name, ()))
            self.assertEqual((data[0], len(data)), (op, size))
            for status in (1, 2, 3):
                with self.assertRaises(api.Rejected) as rejected:
                    api.response(name, bytes([op, status]))
                self.assertEqual(rejected.exception.status, api.STATUS[status])
            if name.startswith("SET_"):
                record = api.response(name, data[:1] + b"\0" + data[1:])
                self.assertEqual(data, api.request(name, record))
                with self.assertRaises(api.Rejected) as rejected:
                    api.response(name, data[:1] + b"\3" + data[1:])
                self.assertEqual(rejected.exception.data, record)
        self.assertEqual(api.request("PLAY", *args["PLAY"]), b"\4"+pack("<6I2B", 2, 15, 10, 12, 12, 1, 0, 0))
        self.assertEqual(api.request("GET_QUEUE", *args["GET_QUEUE"]), b"\6"+pack("<II", 65536, 32))
        self.assertEqual(api.request("OTA_DATA", 5, b"abc"), b"\x2a"+pack("<II", 5, 3)+b"abc")
        self.assertEqual(api.request("SET_PLAYBACK_SETTINGS", *args["SET_PLAYBACK_SETTINGS"]), b"\x1d\3\n\0\n\1\n\0")

    def test_events(self):
        for i, size in enumerate((9, 6, 2, 2, 2, 2, 2, 3, 2, 2, 7, 14, 5, 9, 9), 128):
            payload = bytes([i, 1]) + bytes(size-2)
            name, _ = api.event(payload)
            self.assertEqual(tuple(api.EVENTS)[i-128], name)
            with self.assertRaises(ProtocolError):
                api.event(payload[:-1])
        self.assertEqual(api.event(b"\x8e"+pack("<II", 8, 3)), ("QUEUE_CHANGED", dict(total=8, cursor=3)))
        self.assertEqual(api.event(b"\x8a"+pack("<BIB", 2, 0, 5)),
                         ("CARD_CHANGED", dict(card=2, library_version=0, card_error=5)))
        for payload in (b"", b"\1", b"\x8f", b"\x82\2", b"\x84A", b"\x8e"+pack("<II", 1, 1),
                        b"\x8a"+pack("<BIB", 1, 0, 5)):
            with self.assertRaises(ProtocolError):
                api.event(payload)

    def test_replies(self):
        for name, length in (("GET_DEVICE_INFO", 14), ("GET_STATE", 25), ("GET_SYSTEM_INFO", 30),
                             ("GET_SYSTEM_STATS", 25), ("GET_BATTERY", 50)):
            raw = bytes([api.COMMANDS[name], 0]) + bytes(length)
            api.response(name, raw)
            with self.assertRaises(ProtocolError):
                api.response(name, raw+b"\0")
        stats = bytes([api.COMMANDS["GET_SYSTEM_STATS"], 0])+bytes(24)
        self.assertEqual(api.response("GET_SYSTEM_STATS", stats+b"\xff")["bb_load"], 255)
        with self.assertRaises(ProtocolError):
            api.response("GET_SYSTEM_STATS", stats+b"\x65")
        battery = api.response("GET_BATTERY", b"\x12\0"+pack("<25h", *([-1]*25)))
        self.assertEqual(battery["config"], 65535)
        self.assertEqual((battery["current"], battery["voltage"]), (-1, 65535))
        units = api.battery(battery)
        self.assertEqual(units["charge_term_current_mA"], -.15625)
        self.assertIsNone(units["time_to_empty_s"])
        queue = api.response("GET_QUEUE", b"\6\0"+pack("<6I", 20, 7, 3, 15, 12, 12))
        self.assertEqual(queue, dict(total=20, cursor=7, tracks=[15, 12, 12]))
        for data in (b"", pack("<III", 0, 1, 0), pack("<III", 1, 0, 1), pack("<4I", 1, 0, 1, 0),
                     pack("<III", 65, 0, 65)+pack("<I", 1)*65):
            with self.assertRaises(ProtocolError):
                api.response("GET_QUEUE", b"\6\0"+data)
        for raw in (b"", b"\1", b"\1\0", b"\x0f\4", b"\x0f\2\0", b"\x0f\0", b"\x0f\0A"):
            with self.assertRaises(ProtocolError):
                api.response("SET_VOLUME", raw)
        for data in (b"\1\0", pack("<I", 1), pack("<I", 0)+b"\1", pack("<I", 1)+track(0, 3)):
            with self.assertRaises(ProtocolError):
                api.response("GET_TRACK_INFO", b"\3\0"+data)

    def test_metadata(self):
        rec = track(12, 2)
        decoded = api.response("GET_TRACK_INFO", b"\3\0"+pack("<I", 1)+rec)["tracks"][0]
        self.assertEqual((decoded["title"], decoded["file_size"], decoded["year"]), ("Б", 2**40, 1999))

        def stream(parent=0, child=2):
            return zlib.compress(pack("<III", 1, child, parent) + text(b"name") + pack("<I", 1) + rec)

        info = dict(folder_count=1, track_count=1)
        self.assertEqual(api.library(BytesIO(stream()), info)[1], {12: decoded})
        for raw in (stream(2), stream(9), stream(0, 0), stream(0, 3), stream()[:-1], stream()+b"\0"):
            with self.assertRaises(ProtocolError):
                api.library(BytesIO(raw), info)
        data = pack("<I", 0) + pack("<I", 4096) + b"".join(track(i, 0) for i in range(1, 4097))
        _, tracks = api.library(BytesIO(zlib.compress(data)), dict(folder_count=0, track_count=4096))
        self.assertEqual(len(tracks), 4096)

    def test_metadata_boundaries(self):
        info = dict(folder_count=0, track_count=1)
        raw = pack("<II", 0, 1) + track(1, 0)
        stream = zlib.compress(raw)
        for bad in (stream+b"\xff\xd8\xff\xd9", stream+stream, zlib.compress(raw+bytes(6))):
            with self.assertRaises(ProtocolError):
                api.library(BytesIO(bad), info)
        for stage in (0, 5, 6):
            self.assertEqual(api.event(b"\x8b"+bytes([stage])+bytes(12))[1]["stage"], stage)
        with self.assertRaises(ProtocolError):
            api.event(b"\x8b\x07"+bytes(12))

    def test_diagnostics(self):
        from tools.diagnostics.journal import native_event, NATIVE_EVENTS
        timing = native_event(302, 1497323, NATIVE_EVENTS.index("catalog_time"), 41636)
        self.assertEqual(timing["duration_ms"], 41636)
        header = pack("<7I4s9I", 0x314c344e, 1, 1, 0, 0, 0x3159454b, 0, b"TRN1", *range(9))
        page = pack("<7I", 0x31474c4a, 33, 1, 0, 4, 1, 0x12345678).ljust(508, b"\0")
        raw = header.ljust(128, b"\0") + page + pack("<I", crc32(page))
        decoded = scenarios.report(0, raw)
        self.assertEqual(decoded["transport"]["uart_errors"], 2)
        row, = decoded["pages"]
        self.assertEqual((row["release"], row["crc"], row["installation_id"]), ("1", "12345678", 33))
        self.assertNotIn("native_name", row)
        for bad in (raw[:-1], raw[:-4]+b"test"):
            with self.assertRaises(ValueError):
                scenarios.report(0, bad)


class Link:
    """A stream with fragmented reads, unrelated traffic and explicit fixture replies."""

    def __init__(self):
        self.now, self.sent, self.data = 0, [], b""
        self.t = Transport(self, clock=lambda: self.now)

    def sendall(self, packet):
        self.sent.append(packet)
        if packet[10] == SYNC:
            self.data += b"notice" + frame(0, 0, bytes(54)) + frame(0, 0, b"\0\0\0\3" + packet[12:20])

    def recv(self, timeout):
        if not self.data:
            self.now += timeout
            raise TimeoutError
        data, self.data = self.data[:37], self.data[37:]
        return data


def replayed_state(twice=False):
    """Lose a zero-volume snapshot. Deliver the wheel event ahead of its repair."""
    link = Link()
    link.t.sync()
    client = Client(link.t)
    client.device = dict(api_version=1)
    link.t.fault = Faults(["rx1", "rx4"] if twice else ["rx1"])
    send = link.sendall

    def reply(packet):
        send(packet)
        kind, seq = packet[10:12]
        volume = 0 if seq == 1 or twice else 21
        data = pack("<BIIBBB??BB??BIBB", 0, 0, 0, volume, 0, 1, False, False, 1, 50, False, True, 1, 1, 0, 0)
        link.data += frame(seq, 0, message(b"\2\0"+data))
        if kind == COMMAND and not volume:
            link.data += frame(0, 0, message(bytes([0x84, 20+seq])))
    link.sendall = reply
    return client


class TransportTests(unittest.TestCase):
    def test_vectors(self):
        self.assertEqual(encode(0, 15, b"\0\1\0\0\7")[-2:], b"\xc2\xef")
        self.assertEqual(encode(3, 0, bytes(range(1, 9)))[-2:], b"\x4b\x76")
        self.assertEqual(frame(15, 0, message(b"\7\0"))[-2:], b"\x36\x87")

    def test_open(self):
        link = Link()
        client = Client(link.t)
        send = link.sendall
        version = 1
        def respond(packet):
            send(packet)
            if packet[11] == 1:
                data = pack("<IIHI", 1, 42, version, 0x89abcdef)
                link.data += frame(0, 0, message(b"\xff")) + frame(1, 0, message(b"\1\0"+data))
            if packet[11] == 2:
                link.data += frame(2, 0, message(b"\2\0"+bytes(25))) + frame(0, 0, message(b"\x84\5"))
        link.sendall = respond
        client.open()
        link.t.listen(.25)
        self.assertEqual(client.state["volume"], 5)
        self.assertEqual(client.device["firmware_version"], 42)
        self.assertEqual(client.device["firmware_crc"], 0x89abcdef)
        version = 2
        with self.assertRaises(ProtocolError):
            client.open()
        self.assertEqual(link.sent[-1][11], 1)

    def test_ota_identity_same_version_different_crc(self):
        client = Client(Link().t)
        client.device = api.response("GET_DEVICE_INFO", bytes.fromhex("0100 01000000 2a000000 0100 efcdab89"))
        raw = b"\x28\0" + pack("<IIIBIB", 42, 0x89abcdee, api.GOOD, 0, 1, 0)
        with patch.object(client.transport, "exchange", return_value=raw):
            with self.assertRaisesRegex(ProtocolError, "Firmware CRC mismatch"):
                client.call("GET_OTA_STATUS")

    def test_window_repair(self):
        link = Link()
        link.t.sync()
        result = bytes(1800)
        data = message(result)

        def reply(i):
            return frame(1, i, data[i*54:(i+1)*54])

        send = link.sendall
        def respond(packet):
            send(packet)
            if packet[10] == WINDOW:
                win, mask = unpack_from("<HH", packet, 12)
                link.data += b"".join(reply(win*16+b) for b in range(16) if mask & 1 << b)
        link.sendall = respond
        link.data += b"".join(reply(i) for i in range(15)) + reply(1) + frame(2, 0, message(b"old"))
        self.assertEqual(link.t.exchange(b"\4"), result)
        self.assertEqual([unpack_from("<HH", p, 12) for p in link.sent[2:]], [(1, 65535), (0, 32768), (2, 3)])
        self.assertEqual(link.now, .5)

    def test_timers(self):
        link = Link()
        link.t.sync()
        with self.assertRaises(TimeoutError):
            link.t.exchange(b"\7")
        self.assertEqual([p[10] for p in link.sent], [SYNC, 0, CHECK, CHECK, CHECK])
        self.assertEqual(link.now, 2.5)
        with self.assertRaises(RuntimeError):
            link.t.exchange(b"\7")
        link.t.sync()
        link.data += frame(1, 1, b"x")
        with self.assertRaises(TimeoutError):
            link.t.exchange(b"\7")
        self.assertEqual(link.now, 4.5)
        self.assertEqual([p[10] for p in link.sent[-3:]], [WINDOW]*3)
        self.assertEqual([unpack_from("<HH", p, 12) for p in link.sent[-3:]], [(0, 1)]*3)

    def test_command_gap_budget(self):
        link = Link()
        link.t.sync()
        gap = frame(1, 0, bytes(3) + pack("<HH", 0, 2))
        link.data = gap*4
        send = link.sendall
        def reply(packet):
            send(packet)
            if packet[10] == CHECK:
                link.data += gap
        link.sendall = reply
        with self.assertRaises(TimeoutError):
            link.t.exchange(bytes(17))
        self.assertEqual([p[12] for p in link.sent if p[10] == COMMAND], [0, 1, 1, 1, 1])
        self.assertEqual(link.t.stats["checks"], 2)
        self.assertEqual(link.now, 3)

    def test_fifo_ack_after_three_checks(self):
        for complete in (True, False):
            link = Link()
            link.t.sync()
            link.t.fault = Faults(["tx2"])
            gap = frame(1, 0, bytes(3) + pack("<HH", 0, 2))
            held = []
            send, recv = link.sendall, link.recv
            def reply(packet):
                send(packet)
                if packet[10] == CHECK or packet[12] == 2:
                    held.append(gap)
                    if len(held) == 4:
                        link.data += b"".join(held)
                elif packet[12] == 1 and complete:
                    link.data += frame(1, 0, message(b"ok"))
            def delayed(timeout):
                if link.data and link.t.stats["resent"]:
                    link.now += .125
                    data, link.data = link.data[:68], link.data[68:]
                    return data
                return recv(timeout)
            link.sendall, link.recv = reply, delayed
            if complete:
                self.assertEqual(link.t.exchange(bytes(45)), b"ok")
            else:
                with self.assertRaises(TimeoutError):
                    link.t.exchange(bytes(45))
                self.assertEqual(link.now, 3)
            self.assertEqual(link.t.stats["checks"], 3)
            self.assertEqual([p[12] for p in link.sent if p[10] == COMMAND], [0, 2, 1])

    def test_replayed_snapshot(self):
        client = replayed_state()
        self.assertEqual(client.call("GET_STATE")["volume"], 21)
        self.assertEqual(client.state["volume"], 21)
        self.assertEqual([p[10] for p in client.transport.link.sent], [SYNC, COMMAND, CHECK, COMMAND])
        client = replayed_state(twice=True)
        with self.assertRaisesRegex(ProtocolError, "Ambiguous"):
            client.call("GET_STATE")
        self.assertEqual(client.state["volume"], 22)
        self.assertEqual(client.transport.seq, 3)

    def test_confirmed_setting_on_error(self):
        link = Link()
        link.t.sync()
        client = Client(link.t)
        client.device = dict(api_version=1)
        client.state = dict(volume=7, charging_enabled=True, repeat=1)
        for command, data, key, expected in (("SET_VOLUME", b"", "volume", 7),
                                             ("SET_VOLUME", b"\0", "volume", 0),
                                             ("SET_CHARGING", b"\0", "charging_enabled", False),
                                             ("SET_REPEAT", b"\2", "repeat", 2)):
            link.data += frame(link.t.seq, 0, message(bytes([api.COMMANDS[command], 3]) + data))
            with self.assertRaises(api.Rejected) as rejected:
                client.call(command, 1)
            self.assertEqual(rejected.exception.status, "ERROR")
            self.assertEqual(client.state[key], expected)

    def test_state_events(self):
        link = Link()
        client = Client(link.t)
        client.device = dict(api_version=1)
        client._event(b"\x8e"+pack("<II", 9, 0))
        self.assertEqual(client.queue_epoch, 1)
        self.assertNotIn("queue", client.state)
        client._event(b"\x80"+pack("<II", 12, 0))
        client._event(b"\x81\1"+pack("<I", 1200))
        link.now += 2
        self.assertEqual(client.position_ms(), 3200)
        client._event(b"\x80"+pack("<II", 12, 1))
        link.now += 3
        self.assertEqual(client.position_ms(), 0)
        client._event(b"\x81\1"+pack("<I", 30))
        link.now += 1
        self.assertEqual(client.position_ms(), 1030)
        for raw in (b"\x82\1", b"\x83\2", b"\x88\1", b"\x89\1"):
            client._event(raw)
        self.assertEqual([client.state[k] for k in ("shuffle", "repeat", "charging_enabled", "hold")],
                         [True, 2, True, True])
        client._event(b"\x8a"+bytes(6))
        self.assertEqual((client.position_ms(), client.state["track_id"], client.library_epoch), (0, 0, 1))

    def test_u24(self):
        link = Link()
        link.t.sync()
        with self.assertRaises(ValueError):
            link.t.exchange(bytes(MAX+1))
        with self.assertRaises(TimeoutError):
            link.t.exchange(bytes(MAX))
        self.assertEqual(link.sent[1][13:16], b"\xff\xff\xff")
        self.assertEqual(link.now, 2)


class Playback(unittest.TestCase):
    """Exercise the host scenario without starting an audio device."""

    def setUp(self):
        self.transport = SimpleNamespace(seq=1, fault=None, listen=lambda t: None)
        self.library_epoch = 0
        self.queue_epoch = 0
        self.state = dict(playback=0, volume=9, output=1, shuffle=False, repeat=1, library_version=1)
        self.startup = dict(auto_resume=True)
        self.calls = []
        self.change = {}
        self.ranges = [(7, 7)]

    def library(self, directory, chunk):
        return {}, {3: dict(track_id=3, filename="file.flac", sample_rate=44100, duration_ms=50000)}

    def call(self, name, *args):
        self.calls.append((name, args))
        if name == "GET_STATE":
            return self.state.copy()
        if name == "SET_VOLUME":
            self.assertEqual(args, (0,))
            self.state["volume"] = 0
            return dict(volume=0)
        if name == "SET_STARTUP_SETTINGS":
            self.startup = args[0]
        if name.endswith("_STARTUP_SETTINGS"):
            return self.startup
        if name == "GET_QUEUE":
            offset, limit = args
            ids = [first for first, last in self.ranges]
            return dict(total=len(ids), cursor=0, tracks=ids[offset:offset+limit])
        if name == "SET_SHUFFLE":
            self.state["shuffle"] = args[0]
            self.queue_epoch += 1
        if name == "PLAY":
            self.assertFalse(self.startup["auto_resume"])
            self.assertEqual(self.state["volume"], 0)
            self.assertNotEqual(self.state["output"], 3)
            self.ranges = args[0]
            self.state.update(track_id=self.ranges[0][0], playback=1)
        if name == "STOP":
            self.state["playback"] = 0
        if name == "GET_LIBRARY_INFO":
            return dict(size=50)
        if name == "GET_LIBRARY":
            self.state.update(self.change)
            return dict(data=bytes(50))
        if name == "GET_DIAGNOSTICS":
            return dict(data=b"")
        return {}

    def scenario(self):
        (ROOT / "out").mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(dir=ROOT/"out") as folder:
            return scenarios.playback(self, Path(folder), 50, 0, lambda **kwargs: None)

    def test_line_out(self):
        self.state["output"] = 3
        with self.assertRaisesRegex(ProtocolError, "line out"):
            self.scenario()
        self.assertEqual(self.calls, [("GET_STATE", ())])

    def test_stop_without_raising_volume(self):
        self.assertEqual(self.scenario(), dict(tested=1))
        self.assertEqual(self.ranges, [(7, 7)])
        self.assertTrue(self.startup["auto_resume"])
        self.assertEqual((self.state["volume"], self.state["playback"]), (0, 0))

    def test_wait_for_music(self):
        call = self.call
        waits = []
        def delayed(name, *args):
            result = call(name, *args)
            if name == "PLAY":
                self.state["playback"] = 2
            if name == "GET_LIBRARY":
                self.assertEqual(self.state["playback"], 1)
            return result
        def listen(seconds):
            waits.append(seconds)
            if sum(waits) >= 3:
                self.state["playback"] = 1
        self.call = delayed
        self.transport.listen = listen
        self.assertEqual(self.scenario(), dict(tested=1))
        self.assertGreaterEqual(sum(waits), 3)

    def test_save_queue_across_pages(self):
        self.state["shuffle"] = True
        self.ranges = [(i, i) for i in [*range(1, 71), 70, 69, 68]]
        self.assertEqual(scenarios.save_queue(self, self.call), ([(1, 70), (70, 68)], 0))
        self.assertEqual(self.calls, [("SET_SHUFFLE", (False,)), ("GET_QUEUE", (0, 64)),
                                      ("GET_QUEUE", (64, 64))])

    def test_repaired_snapshot_before_play(self):
        client = replayed_state()
        call = self.call
        def guarded(name, *args):
            if name == "GET_STATE" and not self.startup["auto_resume"] and client.transport.seq == 1:
                self.state = client.call(name)
                return self.state.copy()
            return call(name, *args)
        self.call = guarded
        with self.assertRaisesRegex(ProtocolError, "Volume, output or library"):
            self.scenario()
        self.assertNotIn("PLAY", [name for name, args in self.calls])
        self.assertEqual(self.state["volume"], 0)

    def test_output_changed_during_download(self):
        self.change = dict(output=3)
        with self.assertRaisesRegex(ProtocolError, "Volume, output or library"):
            self.scenario()
        self.assertEqual((self.state["playback"], self.ranges), (0, [(3, 3)]))
        self.assertTrue(self.startup["auto_resume"])

    def test_volume_changed_during_download(self):
        self.change = dict(volume=2)
        with self.assertRaisesRegex(ProtocolError, "Volume, output or library"):
            self.scenario()
        self.assertEqual((self.state["playback"], self.state["volume"]), (0, 0))
        self.assertEqual(self.ranges, [(3, 3)])


class Downloads(unittest.TestCase):
    def test_export(self):
        stream = zlib.compress(pack("<II", 0, 1) + track(1, 0))
        info = dict(track_count=1, folder_count=0, library_version=1, size=len(stream))
        client = Client(Link().t)
        client.device = dict(device_id=123, api_version=1)
        client.state = dict(library_version=1)
        queried = []

        def call(name, *args):
            if name == "GET_LIBRARY_INFO":
                return info
            if name == "GET_LIBRARY":
                pos, length = args
                return dict(data=stream[pos:pos+length])
            self.assertEqual(name, "GET_TRACK_INFO")
            ids, = args
            queried.append(ids)
            if ids == [0]:
                raise api.Rejected(name, "INVALID_ARGUMENT", {})
            return api.response(name, b"\3\0"+pack("<I", len(ids))+track(1, 0)*len(ids))

        client.call = call
        (ROOT / "tmp").mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(dir=ROOT/"tmp") as name:
            path = Path(name)
            scenarios.download(client, path, 12)
            exported = json.loads((path/"library.json").read_text(encoding="utf-8"))
            self.assertEqual(exported["info"], info)
            self.assertEqual(exported["tracks"]["1"]["title"], "Б")
            self.assertEqual(queried, [])
            scenarios.download(client, path, 12, verify_tracks=True)
            self.assertEqual(queried, [[1], [1, 1, 1], [], [0]])

    def test_export_uses_one_library(self):
        old = dict(track_count=1, folder_count=0, library_version=1, size=47)
        client = Client(Link().t)
        client.device = dict(device_id=123, api_version=1)
        client.state = dict(library_version=1)

        def downloaded(directory, chunk, refresh, progress, info):
            self.assertEqual(info, old)
            progress(0, 47)
            if change == "epoch":
                client.library_epoch += 1
            return {}, {1: dict(track_id=1)}

        client.library = downloaded
        (ROOT / "tmp").mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(dir=ROOT/"tmp") as name:
            path = Path(name)
            output = path/"library.json"
            output.write_bytes(b"previous")
            for change in ("library_version", "size", "epoch"):
                new = old if change == "epoch" else {**old, change: 2}
                reports = iter([old, new])
                client.call = lambda command: next(reports)
                with self.assertRaisesRegex(ProtocolError, "Library changed"):
                    scenarios.download(client, path, 12)
                self.assertEqual(output.read_bytes(), b"previous")

    def test_resume_library(self):
        stream = zlib.compress(pack("<II", 0, 1) + track(1, 0))
        info = dict(track_count=1, folder_count=0, library_version=1, size=len(stream))
        client = Client(Link().t)
        client.device = dict(device_id=123, api_version=1)
        client.state = dict(library_version=1)
        offsets = []

        def call(name, *args):
            if name == "GET_LIBRARY_INFO":
                return info
            offset, length = args
            offsets.append(offset)
            return {"data": stream[offset:offset+length]}

        def disconnect(pos, size):
            if pos >= len(stream)//2:
                raise ConnectionError

        client.call = call
        (ROOT / "tmp").mkdir(exist_ok=True)
        with tempfile.TemporaryDirectory(dir=ROOT/"tmp") as name:
            path = Path(name)
            with self.assertRaises(ConnectionError):
                client.library(path, 8, disconnect)
            self.assertEqual(client.library(path, 8)[1][1]["title"], "Б")
            self.assertEqual(offsets, list(range(0, len(stream), 8)))
            with self.assertRaises(ConnectionError):
                client.library(path, 8, disconnect, refresh=True)
            client.device["device_id"] += 1
            offsets.clear()
            client.library(path)
            self.assertEqual(offsets, list(range(0, len(stream), 4096)))

    def test_delta_base(self):
        entry = 0x03038000
        image = full_ota.native_image([(entry, b"\0"*4, 4)], entry+1)
        crc, = unpack_from("<I", image, len(image)-4)
        delta = full_ota.make(image, image, 9999, 1)
        c = Client(Link().t)
        c.state["playback"] = 0
        for version, actual in ((1, crc), (9999, crc ^ 1)):
            status = dict(state=api.GOOD, firmware_version=version, firmware_crc=actual)
            with patch.object(c, "call", return_value=status) as call:
                with self.assertRaisesRegex(ProtocolError, "Wrong delta base"):
                    c.ota(delta)
                call.assert_called_once_with("GET_OTA_STATUS")

        status = dict(state=api.GOOD, firmware_version=9999, firmware_crc=crc, upload_state=0)
        replies = (status, dict(offset=0, crc=0), dict(offset=len(delta), crc=crc32(delta)),
                   dict(status, upload_state=2))
        with patch.object(c, "call", side_effect=replies) as call:
            self.assertTrue(c.ota(delta, 8192)["staged"])
            self.assertEqual(call.call_args_list[2].args, ("OTA_DATA", 0, delta))

    def test_verified_ota(self):
        entry = 0x03038000
        image = full_ota.native_image([(entry, b"\0"*4, 4)], entry+1)
        packet = full_ota.make(None, image, 0, 1)
        c = Client(Link().t)
        c.state["playback"] = 0
        received = bytearray()

        def call(name, *args):
            if name == "GET_OTA_STATUS":
                return dict(state=api.GOOD, upload_state=2 if len(received) == len(packet) else 1)
            if name == "OTA_BEGIN":
                self.assertEqual(args, (len(packet), crc32(packet)))
            else:
                self.assertEqual(args[0], len(received))
                received.extend(args[1])
            return dict(offset=len(received), crc=crc32(received))

        c.call = call
        self.assertFalse(c.ota(packet, 400, blocks=1)["staged"])
        self.assertTrue(c.ota(packet, 400)["staged"])
        self.assertEqual(received, packet)
        received[5] ^= 1
        with self.assertRaises(ProtocolError):
            c.ota(packet)


if __name__ == "__main__":
    unittest.main()
