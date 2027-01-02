"""Player API v1 command IDs and binary field layouts."""
import struct
import zlib

from tools.player.transport import MAX, ProtocolError

COMMANDS = {name: n for n, name in enumerate("""
GET_DEVICE_INFO GET_STATE GET_TRACK_INFO PLAY PLAY_INDEX GET_QUEUE PAUSE RESUME STOP
NEXT PREV SEEK SET_SHUFFLE SET_REPEAT SET_VOLUME SET_GAIN SET_OUTPUT GET_BATTERY
SET_CHARGING GET_SLEEP SET_SLEEP GET_AUTO_POWER_OFF SET_AUTO_POWER_OFF GET_BUTTONS
SET_BUTTONS GET_HOLD_SETTINGS SET_HOLD_SETTINGS GET_PLAYBACK_SETTINGS SET_PLAYBACK_SETTINGS
GET_STARTUP_SETTINGS SET_STARTUP_SETTINGS GET_CARD_INFO GET_LIBRARY_INFO GET_LIBRARY
REBUILD_LIBRARY CANCEL_LIBRARY_REBUILD GET_SYSTEM_INFO GET_SYSTEM_STATS GET_DIAGNOSTICS
GET_OTA_STATUS OTA_BEGIN OTA_DATA OTA_CANCEL REBOOT POWER_OFF GET_LED_SETTINGS SET_LED_SETTINGS
""".split(), 1)}
COMMANDS.update(GET_DAC_MODE=0x35, SET_DAC_MODE=0x36)
STATUS = ["OK", "UNKNOWN_COMMAND", "INVALID_ARGUMENT", "ERROR"]
GOOD = 0x474f4f44
QUEUE_LIMIT = 64

# '?' denotes a checked one-byte boolean, not struct's permissive nonzero test.
SETTINGS = {
    "DAC_MODE": ("B", "mode"),
    "SHUFFLE": ("?", "enabled"),
    "REPEAT": ("B", "mode"),
    "VOLUME": ("B", "volume"),
    "GAIN": ("B", "gain"),
    "OUTPUT": ("B", "output"),
    "CHARGING": ("?", "enabled"),
    "SLEEP": ("I", "seconds"),
    "AUTO_POWER_OFF": ("B", "minutes"),
    "BUTTONS": ("BBBBBBBBB", "input_short input_long output_short output_long gain_short "
                "gain_long charge_short charge_long power_short"),
    "HOLD_SETTINGS": ("??????", "input output gain charge power volume"),
    "PLAYBACK_SETTINGS": ("BHB?H", "prev_restart_threshold seek_step_seconds seek_speed reshuffle_on_repeat idle_delay_seconds"),
    "LED_SETTINGS": ("BBB??B", "gain_mode output_mode usb_mode charge_led library_led duration_s"),
    "STARTUP_SETTINGS": ("BBBBBB?", "volume_mode volume volume_limit gain output restore_mode auto_resume"),
}
COMMANDS.update(GET_BATTERY_HISTORY_INFO=0x37, GET_BATTERY_HISTORY=0x38, GET_TIME=0x39, SET_TIME=0x3A, CLEAR_BATTERY_HISTORY=0x3B)
REQUEST = {
    "CLEAR_BATTERY_HISTORY": ("I", "installation_id"),
    "SET_TIME": ("I", "utc"),
    "GET_BATTERY_HISTORY": ("BQ", "ring position"),
    "PLAY_INDEX": ("I", "index"),
    "GET_QUEUE": ("II", "offset limit"),
    "SEEK": ("II", "track_id position_ms"),
    "GET_LIBRARY": ("II", "offset length"),
    "GET_DIAGNOSTICS": ("B", "source"),
    "OTA_BEGIN": ("II", "size crc"),
    **{"SET_" + name: layout for name, layout in SETTINGS.items()},
}
REPLY = {
    "GET_TIME": ("IIB", "utc boot_utc source"),
    "SET_TIME": ("I", "utc"),
    "GET_BATTERY_HISTORY_INFO": ("IIIIQQIII", "phase error installation_id failed_sweeps curve health pending commits max_write_us"),
    "GET_DEVICE_INFO": ("IIHI", "device_id firmware_version api_version firmware_crc"),
    "GET_STATE": ("BIIBBB??BB??BIBB", "playback track_id position_ms volume gain output hold shuffle "
                  "repeat battery charging charging_enabled card library_version library_stage card_error"),
    "GET_BATTERY": ("HHHHhhHHHHHhHHHHHHHHHhHHH", "rep_soc vf_soc voltage avg_voltage current avg_current "
                    "remaining_capacity full_capacity design_capacity nominal_capacity cycles temperature "
                    "time_to_empty time_to_full fstat status qh full_soc_threshold charge_term_current "
                    "empty_voltage age die_temperature vf_ocv device_name config"),
    "GET_CARD_INFO": ("BQQ", "filesystem capacity free_space"),
    "GET_LIBRARY_INFO": ("IIII", "library_version track_count folder_count size"),
    "GET_SYSTEM_INFO": ("HIIIQQ", "initial_cpu_mhz app_ram_total app_ram_used stack_total storage_capacity storage_free"),
    "GET_SYSTEM_STATS": ("IBHHBBBBBBBIIB", "uptime_ms cpu_load cpu_mhz apll_mhz bb_source bb_divider "
                         "bb_bus_divider system_divider peripheral_divider clock_profile pll_result stack_used stack_peak bb_load"),
    "GET_OTA_STATUS": ("IIIBIB", "firmware_version firmware_crc state slot installation_id upload_state"),
    "OTA_BEGIN": ("II", "offset crc"),
    "OTA_DATA": ("II", "offset crc"),
    **{op: SETTINGS[op[4:]] for op in COMMANDS if op[4:] in SETTINGS},
}
EVENTS = {
    "TRACK_CHANGED": ("II", "track_id queue_index"),
    "PLAYBACK_CHANGED": ("BI", "playback position_ms"),
    "SHUFFLE_CHANGED": SETTINGS["SHUFFLE"],
    "REPEAT_CHANGED": SETTINGS["REPEAT"],
    "VOLUME_CHANGED": SETTINGS["VOLUME"],
    "GAIN_CHANGED": SETTINGS["GAIN"],
    "OUTPUT_CHANGED": SETTINGS["OUTPUT"],
    "BATTERY_CHANGED": ("B?", "battery charging"),
    "CHARGING_ENABLED_CHANGED": SETTINGS["CHARGING"],
    "HOLD_CHANGED": ("?", "enabled"),
    "CARD_CHANGED": ("BIB", "card library_version card_error"),
    "LIBRARY_PROGRESS": ("BIII", "stage folder_count track_count processed"),
    "LIBRARY_CHANGED": ("I", "library_version"),
    "PLAYBACK_ERROR": ("II", "track_id queue_index"),
    "QUEUE_CHANGED": ("II", "total cursor"),
}


class Rejected(Exception):
    def __init__(self, command, status, data):
        self.command, self.status, self.data = command, status, data
        super().__init__(f"{command}: {status} {data}")


def check(valid, reason):
    if not valid:
        raise ProtocolError(reason)


def fixed(layout, args):
    fmt, fields = layout
    if len(args) == 1 and isinstance(args[0], dict):
        obj = args[0]
        if obj.keys() != set(fields.split()):
            raise ValueError(f"Expected fields {fields}")
        args = [obj[name] for name in fields.split()]
    if len(fmt) != len(args):
        raise ValueError(f"Expected arguments {fields}")
    return struct.pack("<" + fmt.replace("?", "B"), *args)


def request(name, *args):
    code = bytes([COMMANDS[name]])
    if name == "GET_DIAGNOSTICS" and args and args[0] == 6:
        return code + fixed(("BI", "source sequence"), (6, 0) if len(args)==1 else args)
    if name == "GET_TRACK_INFO":
        ids, = args
        check(len(ids) <= (MAX - 5) // 4, "Too many IDs")
        return code + struct.pack(f"<I{len(ids)}I", len(ids), *ids)
    if name == "PLAY":
        ranges, start, shuffle, repeat = args
        check(len(ranges) <= (MAX - 11) // 8, "Too many ranges")
        pairs = b"".join(struct.pack("<II", *pair) for pair in ranges)
        return code + struct.pack("<I", len(ranges)) + pairs + struct.pack("<IBB", start, shuffle, repeat)
    if name == "OTA_DATA":
        offset, data = args
        if isinstance(data, str):
            data = bytes.fromhex(data)
        check(len(data) <= MAX - 9, "OTA_DATA exceeds transport limit")
        return code + struct.pack("<II", offset, len(data)) + bytes(data)
    return code + fixed(REQUEST.get(name, ("", "")), args)


def unpack(name, layout, data):
    fmt, fields = layout
    fmt_bytes = "<" + fmt.replace("?", "B")
    check(len(data) == struct.calcsize(fmt_bytes), f"{name}: wrong data size {len(data)}")
    record = dict(zip(fields.split(), struct.unpack(fmt_bytes, data), strict=True))
    for key, kind in zip(record, fmt):
        if kind == "?":
            check(record[key] < 2, f"{name}: invalid boolean {key}")
            record[key] = bool(record[key])
    validate(name, record)
    return record


def validate(name, data):
    for key, maximum in (("volume", 64), ("volume_limit", 64), ("volume_mode", 1), ("restore_mode", 2),
                         ("playback", 2), ("mode", 2), ("repeat", 2), ("card", 2), ("library_stage", 6),
                         ("stage", 6), ("cpu_load", 100), ("bb_source", 1), ("slot", 1), ("upload_state", 2)):
        check(data.get(key, 0) <= maximum, f"{name}: invalid {key}")
    for key, maximum in (("battery", 100), ("gain", 1), ("output", 3)):
        if key in data:
            sentinel = key == "battery" or name.endswith("STARTUP_SETTINGS")
            check(data[key] <= maximum or sentinel and data[key] == 255, f"{name}: invalid {key}")
    if name.endswith("_LED_SETTINGS"):
        check(max(data[k] for k in ("gain_mode", "output_mode", "usb_mode")) <= 2 and
              data["duration_s"] in (1, 2, 3, 5, 10), "Invalid LED settings")
    if name.endswith("_BUTTONS"):
        check(max(data.values()) <= 14, "Unknown button action")
    if name.endswith("_PLAYBACK_SETTINGS"):
        check(data["seek_step_seconds"] and data["seek_speed"], "Invalid seek settings")
        delay = data["idle_delay_seconds"]
        check(delay <= 3600 or delay == 65535, "Invalid idle delay")
    if name.endswith("_SLEEP"):
        check(data["seconds"] <= 86400 or data["seconds"] == 0xffffffff, "Invalid sleep timer")
    if name in ("TRACK_CHANGED", "PLAYBACK_ERROR"):
        check(data["track_id"], "Missing track ID")
    if "cursor" in data:
        check(data["cursor"] < max(1, data["total"]), "Invalid queue cursor")
    if name == "GET_OTA_STATUS":
        check(data["state"] in (GOOD, 0x54524941), "Unknown slot state")
    if name == "GET_CARD_INFO":
        check(data["filesystem"] in (1, 2) and data["free_space"] <= data["capacity"], "Invalid card information")
    if name in ("GET_LIBRARY_INFO", "LIBRARY_CHANGED"):
        check(data["library_version"] and data.get("size", 1), "Empty library version or stream")
    if name in ("GET_STATE", "CARD_CHANGED"):
        check(data["card"] == 1 or not data["library_version"], "Library without a mounted card")
        check(data["card"] == 2 or not data["card_error"], "Card error without an unreadable card")
    if name == "GET_SYSTEM_STATS":
        check(data["bb_load"] <= 100 or data["bb_load"] == 255, "Invalid BB load")
        check(data["stack_used"] <= data["stack_peak"], "Invalid stack statistics")
    if name == "GET_SYSTEM_INFO":
        check(data["app_ram_used"] <= data["app_ram_total"] and
              data["storage_free"] <= data["storage_capacity"], "Invalid resource usage")


def event(raw):
    check(raw and 0x80 <= raw[0] < 0x80 + len(EVENTS), "Unknown event")
    name = tuple(EVENTS)[raw[0] - 0x80]
    return name, unpack(name, EVENTS[name], raw[1:])


def battery(data):
    """Keep the original register values available beside these engineering units."""
    charge = data["charge_term_current"]
    empty = data["empty_voltage"]
    converted = {"cycles": data["cycles"]/100, "age_pct": data["age"]/256,
                 "full_soc_threshold_pct": (data["full_soc_threshold"] & 0xfff8)/256,
                 "charge_term_current_mA": (charge - (65536 if charge & 0x8000 else 0)) * .15625,
                 "empty_mV": (empty >> 7)*10, "recovery_mV": (empty & 127)*40}
    for fields, unit, scale in (("rep_soc vf_soc", "pct", 1/256),
                                ("voltage avg_voltage vf_ocv", "mV", .078125),
                                ("current avg_current", "mA", .15625),
                                ("remaining_capacity full_capacity design_capacity nominal_capacity", "mAh", .5),
                                ("temperature die_temperature", "C", 1/256),
                                ("time_to_empty time_to_full", "s", 5.625)):
        for key in fields.split():
            converted[key + "_" + unit] = None if unit == "s" and data[key] == 65535 else data[key]*scale
    return converted


def response(name, raw):
    check(len(raw) >= 2 and raw[0] == COMMANDS[name] and raw[1] < len(STATUS), f"Invalid {name} response")
    status, data = STATUS[raw[1]], raw[2:]
    if status != "OK":
        check(not data or status == "ERROR" and name.startswith("SET_"), f"Unexpected {status} data")
        raise Rejected(name, status, unpack(name, REPLY[name], data) if data else {})
    if name == "GET_TRACK_INFO":
        reader = Reader([data])
        tracks = [reader.track() for _ in range(reader.number())]
        reader.finish()
        return {"tracks": tracks}
    if name == "GET_QUEUE":
        check(len(data) >= 12, "Missing queue header")
        page = unpack(name, EVENTS["QUEUE_CHANGED"], data[:8])
        n, = struct.unpack_from("<I", data, 8)
        check(n <= min(QUEUE_LIMIT, page["total"]) and len(data) == 12 + n * 4, "Invalid queue page size")
        page["tracks"] = list(struct.unpack_from(f"<{n}I", data, 12))
        check(all(page["tracks"]), "Zero queue track ID")
        return page
    if name == "GET_BATTERY_HISTORY":
        check(len(data) == 512 and zlib.crc32(data[:508]) == struct.unpack_from("<I", data, 508)[0],
              "Invalid history sector")
        return {"data": data}
    if name in ("GET_LIBRARY", "GET_DIAGNOSTICS"):
        check(len(data) >= 4, "Missing list count")
        n, = struct.unpack_from("<I", data)
        check(len(data) == 4 + n, "Invalid byte list size")
        return {"data": data[4:]}
    return unpack(name, REPLY.get(name, ("", "")), data)


class Reader:
    """Read variable-size records from either one response or an inflated library."""

    def __init__(self, chunks):
        self.chunks, self.buf, self.pos = iter(chunks), b"", 0

    def take(self, n):
        if self.pos + n > len(self.buf):
            self.buf = self.buf[self.pos:]
            self.pos = 0
            while len(self.buf) < n:
                part = next(self.chunks, None)
                check(part is not None, "Truncated list or record")
                self.buf += part
        self.pos += n
        return self.buf[self.pos-n:self.pos]

    def number(self):
        return struct.unpack("<I", self.take(4))[0]

    def string(self):
        data = self.take(struct.unpack("<H", self.take(2))[0])
        check(not data.endswith(b"\0"), "Null-terminated string")
        return data.decode("utf-8")

    def track(self):
        result = dict(track_id=self.number(), folder_id=self.number(), filename=self.string(),
                      file_size=struct.unpack("<Q", self.take(8))[0])
        for key in ("title", "artist", "album", "album_artist", "genre"):
            result[key] = self.string()
        fields = "year disc_number track_number duration_ms format codec sample_rate bit_depth channels bitrate"
        result.update(zip(fields.split(), struct.unpack("<HHHIBBIBBI", self.take(22)), strict=True))
        check(result["track_id"] and result["format"] <= 11 and result["codec"] <= 13, "Invalid track metadata")
        return result

    def finish(self):
        check(self.pos == len(self.buf) and not any(self.chunks), "Trailing data in record stream")


def inflate(stream, decoder):
    while not decoder.eof:
        data = decoder.unconsumed_tail or stream.read(65536)
        check(data, "Incomplete zlib stream")
        yield decoder.decompress(data, 65536)


def library(stream, info):
    """Validate a single zlib stream of folders and tracks."""
    decoder = zlib.decompressobj()
    reader = Reader(inflate(stream, decoder))
    folders, tracks = {}, {}
    check(reader.number() == info["folder_count"], "Folder count mismatch")
    for _ in range(info["folder_count"]):
        i = reader.number()
        check(i and i not in folders, "Invalid or duplicate folder")
        folders[i] = dict(folder_id=i, parent_id=reader.number(), name=reader.string())
    rooted = {0}
    for i in folders:
        path = set()
        while i not in rooted:
            check(i in folders and i not in path, "Orphan folder or cycle")
            path.add(i)
            i = folders[i]["parent_id"]
        rooted.update(path)
    check(reader.number() == info["track_count"], "Track count mismatch")
    for _ in range(info["track_count"]):
        track = reader.track()
        i = track["track_id"]
        check(i not in tracks and track["folder_id"] in rooted, "Duplicate track or missing folder")
        tracks[i] = track
    reader.finish()
    check(not decoder.unused_data and not stream.read(1), "Trailing data after zlib stream")
    return folders, tracks
