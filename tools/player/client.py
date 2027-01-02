"""Bluetooth control and conformance client for HM901R Player API v1.

From the firmware directory, prefix each command with tools/python.cmd on Windows.
  tools/player/client.py status
  tools/player/client.py status --build out/player/checks.json
  tools/player/client.py call GET_TRACK_INFO "[12,15,12]"
  tools/player/client.py call PLAY "[[15,10],[12,12]]" 1 false 0
  tools/player/client.py call SEEK 12 30000
  tools/player/client.py call SET_PLAYBACK_SETTINGS 3 10 10 true 10
  tools/player/client.py --drop tx1 --corrupt rx1 call GET_BATTERY
  tools/player/client.py --chunk 639 library
  tools/player/client.py --blocks 1 ota out/player/HM901RFW.IMG

Use a paired player with the new firmware. Close other SPP clients.
Rerun library or ota after a disconnect for verified resume. No automatic reboot.
"""
import argparse
from contextlib import closing
import json
from pathlib import Path
import struct
import sys
import time
import zlib

ROOT = Path(__file__).resolve().parents[2]
if __name__ == "__main__":
    sys.path[:0] = [str(ROOT), str(ROOT / "local")]
from tools.player import api
from tools.player.api import check
from tools.player.transport import Faults, MAX, Spp, Transport

OUT = ROOT / "out" / "player"


class Client:
    def __init__(self, transport, event=None):
        self.transport, self.event = transport, event
        self.device, self.state = {}, {}
        self.library_epoch = 0
        self.queue_epoch = 0
        self.transport.event = self._event

    def open(self):
        self.device, self.state = {}, {}
        self.transport.sync()
        device = self.call("GET_DEVICE_INFO")
        check(device["api_version"] == 1, f"Unsupported API {device['api_version']}")
        self.device = device
        self.call("GET_STATE")
        return self

    def _event(self, raw):
        if not self.device:
            return
        name, data = api.event(raw)
        state = self.state
        if name in ("LIBRARY_CHANGED", "CARD_CHANGED"):
            self.library_epoch += 1
            state.update(track_id=0, playback=0, position_ms=0, library_stage=0, **data)
        elif name == "LIBRARY_PROGRESS":
            state["library_stage"] = data["stage"]
        elif name == "QUEUE_CHANGED":
            self.queue_epoch += 1
        elif name == "TRACK_CHANGED":
            state.update(track_id=data["track_id"], position_ms=0)
            if state.get("playback") == 1:
                state["playback"] = 2
        elif name == "PLAYBACK_CHANGED":
            state.update(data)
        elif name.endswith("_CHANGED"):
            if name == "BATTERY_CHANGED":
                state.update(data)
            else:
                state[name[:-8].lower()] = next(iter(data.values()))
        if "position_ms" in data or name == "TRACK_CHANGED":
            self.since = self.transport.clock()
        if self.event:
            self.event(name, data)

    def position_ms(self):
        elapsed = self.transport.clock() - self.since if self.state["playback"] == 1 else 0
        return self.state["position_ms"] + int(elapsed * 1000)

    @property
    def _order_uncertain(self):
        return getattr(self.transport, "order_uncertain", False)

    def _setting(self, name, data):
        key = "charging_enabled" if name == "SET_CHARGING" else name[4:].lower()
        if key in api.REPLY["GET_STATE"][1].split():
            if self._order_uncertain:
                self.call("GET_STATE")
            else:
                self.state[key] = next(iter(data.values()))

    def call(self, name, *args):
        if not self.device and name != "GET_DEVICE_INFO":
            raise RuntimeError("Run open() before API calls")
        request = api.request(name, *args)
        raw = self.transport.exchange(request)
        try:
            result = api.response(name, raw)
        except api.Rejected as error:
            if error.data:
                self._setting(name, error.data)
            raise
        if name == "GET_STATE":
            # A replay can predate an event we just applied. Resolve the order
            # with one new snapshot, never by repeating a mutating command.
            if self._order_uncertain:
                result = api.response(name, self.transport.exchange(request))
                check(not self._order_uncertain, "Ambiguous state after response repair")
            self.state = result.copy()
            self.since = self.transport.clock()
        elif name == "GET_TRACK_INFO":
            check([t["track_id"] for t in result["tracks"]] == list(args[0]), "Wrong track order")
        elif name == "GET_QUEUE":
            offset, limit = struct.unpack_from("<II", request, 1)
            check(len(result["tracks"]) == min(limit, max(0, result["total"] - offset)), "Wrong queue page length")
        elif name == "GET_LIBRARY":
            limit = args[0]["length"] if isinstance(args[0], dict) else args[1]
            check(0 < len(result["data"]) <= limit, "Invalid slice size")
        elif name == "GET_OTA_STATUS":
            check(result["firmware_version"] == self.device["firmware_version"], "Firmware version mismatch")
            check(result["firmware_crc"] == self.device["firmware_crc"], "Firmware CRC mismatch")
        elif name.startswith("SET_"):
            self._setting(name, result)
        elif name == "PLAY":
            if self._order_uncertain:
                self.call("GET_STATE")
            else:
                self.state.update(shuffle=bool(args[2]), repeat=args[3])
        return result

    def library(self, directory=OUT, chunk=4096, between=None, refresh=False, progress=None, info=None):
        """Resume a matching stream and verify it against the caller's snapshot or a fresh one."""
        check(1 <= chunk <= MAX - 6, "Invalid library slice size")
        epoch = self.library_epoch
        if info is None:
            info = self.call("GET_LIBRARY_INFO")
        check(self.library_epoch == epoch, "Library changed during download")
        check(info["library_version"] == self.state["library_version"], "Different active library")
        key = (self.device["device_id"], self.device["api_version"], info["library_version"],
               info["track_count"], info["folder_count"], info["size"])
        header = struct.pack("<6I", *key)
        directory.mkdir(parents=True, exist_ok=True)
        cache, part = directory / "library.bin", directory / "library.part"

        def offset(path):
            if path.exists():
                with path.open("rb") as f:
                    if f.read(len(header)) == header:
                        return path.stat().st_size - len(header)
            return -1

        def verify(path):
            with path.open("rb") as f:
                check(f.read(len(header)) == header, "Mismatched library cache")
                return api.library(f, info)

        size = info["size"]
        if not refresh and offset(cache) == size:
            return verify(cache)
        pos = offset(part)
        if not 0 <= pos <= size:
            part.write_bytes(header)
            pos = 0
        if progress:
            progress(pos, size)
        try:
            with part.open("ab") as f:
                while pos < size:
                    check(self.library_epoch == epoch, "Library changed during download")
                    data = self.call("GET_LIBRARY", pos, chunk)["data"]
                    check(len(data) == min(chunk, size - pos), "Incomplete library slice")
                    f.write(data)
                    pos += len(data)
                    if progress:
                        progress(pos, size)
                    if between and pos < size:
                        between(pos, size)
            check(offset(part) == size, "Incomplete library")
            check(info == self.call("GET_LIBRARY_INFO") and self.library_epoch == epoch,
                  "Library changed during download")
            result = verify(part)
        except (ValueError, zlib.error):
            part.unlink(missing_ok=True)
            raise
        finally:
            if self.library_epoch != epoch:
                part.unlink(missing_ok=True)
        part.replace(cache)
        return result

    def ota(self, packet, chunk=4096, blocks=None, progress=None):
        """Upload an existing Native full or exact-base delta package. Leave restart explicit."""
        from tools import full_ota
        check(1 <= chunk <= MAX - 9 and (blocks is None or blocks > 0), "Invalid upload block limit")
        previous, version, crc = full_ota.validate(packet)
        check(struct.unpack_from("<I", packet, 44)[0] == full_ota.NATIVE, "Not a Native package")
        status = self.call("GET_OTA_STATUS")
        check(status["state"] == api.GOOD and self.state["playback"] == 0, "Need GOOD and stopped playback")
        if previous:
            check(previous == status["firmware_version"] and
                  struct.unpack_from("<I", packet, 36)[0] == status["firmware_crc"], "Wrong delta base")
        else:
            full_ota.reconstruct(None, packet)
        start = time.monotonic()
        size = len(packet)
        received = self.call("OTA_BEGIN", size, zlib.crc32(packet))
        offset = initial = received["offset"]
        digest = zlib.crc32(memoryview(packet)[:offset])
        check(offset <= size and received["crc"] == digest, "Bad OTA resume position or prefix CRC")
        sent = 0
        while offset < size and (blocks is None or sent < blocks):
            data = packet[offset:offset+chunk]
            received = self.call("OTA_DATA", offset, data)
            digest = zlib.crc32(data, digest)
            offset += len(data)
            sent += 1
            check(received == {"offset": offset, "crc": digest}, "OTA position or running CRC mismatch")
            if progress:
                progress(offset, size)
        elapsed = time.monotonic() - start
        staged = offset == size
        check(self.call("GET_OTA_STATUS")["upload_state"] == (2 if staged else 1), "Unexpected upload state")
        return dict(version=version, crc=f"{crc:08X}", initial=initial, offset=offset, size=size,
                    seconds=elapsed, bytes_s=(offset-initial)/elapsed, staged=staged)


def show(**data):
    print(json.dumps(data, default=bytes.hex), flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--interval-ms", type=float, default=3.0, help="Minimum TX interval (default 3.0 ms)")
    parser.add_argument("--drop", default="", help="Comma-separated frame numbers after open, e.g. tx1,rx2")
    parser.add_argument("--corrupt", default="", help="Flip a CRC bit, e.g. rx1,tx16")
    parser.add_argument("--chunk", type=int, help="Slice bytes (default 639 interactive, 8192 OTA)")
    parser.add_argument("--blocks", type=int, help="Stop after this many OTA blocks to test resume")
    parser.add_argument("--count", type=int, default=5, help="Benchmark iterations")
    parser.add_argument("--seconds", type=float, help="Listen or per-track time (10), rebuild deadline (600)")
    subs = parser.add_subparsers(dest="action", required=True)
    for name in ("status", "inspect", "settings", "rebuild", "repair", "bench", "listen", "playback"):
        sub = subs.add_parser(name)
        if name in ("status", "inspect"):
            sub.add_argument("--build", type=Path, help="Verify a local checks.json before naming a release")
    subs.add_parser("library").add_argument("--verify-tracks", action="store_true",
                                           help="Cross-check all metadata with GET_TRACK_INFO")
    call = subs.add_parser("call")
    call.add_argument("command", type=str.upper, choices=api.COMMANDS)
    call.add_argument("arguments", nargs="*", type=json.loads, help="Each positional argument is JSON")
    upload = subs.add_parser("ota")
    upload.add_argument("file", type=Path)
    upload.add_argument("--build", type=Path, help="Verify a local checks.json before naming a release")
    diag = subs.add_parser("diagnostics")
    diag.add_argument("source", type=int, choices=range(7), default=0, nargs="?")
    diag.add_argument("--sequence", type=int, default=0, help="Preboot history cursor for source 6")
    args = parser.parse_args()
    if args.chunk is None:
        args.chunk = 8192 if args.action == "ota" else 639
    if args.seconds is None:
        args.seconds = 600 if args.action == "rebuild" else 10
    if args.interval_ms < 0 or args.seconds <= 0 or args.chunk <= 0 or args.count <= 0:
        parser.error("Use positive durations, chunk sizes and counts, and a nonnegative TX interval")
    from tools.player.windows import open_link
    from tools.player import scenarios

    publication = None
    if getattr(args, "build", None):
        from tools.player.identity import Publication
        publication = Publication(args.build)
    sock = open_link()
    with closing(sock):
        transport = Transport(Spp(sock), interval=args.interval_ms / 1000)
        try:
            c = Client(transport, lambda name, data: show(event=name, data=data)).open()
            show(device=c.device, state=c.state)
            transport.fault = Faults(args.drop.split(","), args.corrupt.split(","))
            if args.action == "call":
                result = c.call(args.command, *args.arguments)
            elif args.action == "listen":
                transport.listen(args.seconds)
                result = dict(state=c.state, estimated_position_ms=c.position_ms())
            elif args.action == "ota":
                result = c.ota(args.file.read_bytes(), args.chunk, args.blocks,
                               lambda pos, size: show(offset=pos, size=size))
            else:
                result = scenarios.run(c, args, OUT, show)
            if publication and args.action == "ota":
                publication.label(result, result["version"], int(result["crc"], 16))
            elif publication:
                status = result["ota"]
                publication.label(result, status["firmware_version"], status["firmware_crc"])
            show(result=result)
        finally:
            show(transport=transport.stats)


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, struct.error, api.Rejected, zlib.error) as error:
        sys.exit(str(error))
