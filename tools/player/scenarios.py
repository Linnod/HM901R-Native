"""Repeatable on-device checks."""
from datetime import datetime
import json
from math import ceil
from statistics import median
import struct
from time import monotonic

from tools.player import api
from tools.player.api import check
from tools.player.transport import Faults, MAX

SESSION_MAGIC = 0x314c344e


def report(source, raw, *, build=None):
    from tools.diagnostics import journal
    if not raw:
        return {}
    if source in (4, 5, 6):
        from tools.diagnostics.boot_log import decode
        return decode(raw)
    if source in (2, 3):
        expected = "fault" if source == 2 else "checkpoint"
        check(len(raw) % 512 == 0 and len(raw) <= 32*512, "Invalid journal list size")
        pages = [journal.decode(raw[i:i+512], build=build) for i in range(0, len(raw), 512)]
        check(all(p["kind"] == expected for p in pages), f"Expected {expected} records")
        return {"pages": pages}
    check(len(raw) >= 128, "Short session report")
    magic, token, pages, end, lost, marker, count = struct.unpack_from("<7I", raw)
    check(magic == SESSION_MAGIC and token and 1 <= pages <= 9 and lost == max(0, end-192)
          and marker == 0x3159454b and count <= 544 and len(raw) == 128+pages*512+count*16,
          "Invalid session report")
    result = dict(end=end, lost=lost, pages=[], keys=[])
    if raw[28:32] == b"TRN1":
        fields = "rx_bytes tx_bytes uart_errors dropped invalid checks repairs duplicates events_lost"
        result["transport"] = dict(zip(fields.split(), struct.unpack_from("<9I", raw, 32)))
    pos = 128
    for i in range(pages):
        page = journal.decode(raw[pos:pos+512], build=build)
        check(page["sequence"] == i+1 and page["kind"] == "retained checkpoint", "Bad session page")
        result["pages"].append(page)
        pos += 512
    check(page["head"] == end, "Inconsistent session end")
    for tag, ms, code, detail in struct.iter_unpack("<4I", raw[pos:]):
        item = journal.native_event(tag & 0xffffff, ms, code, detail)
        item["codec_id"] = (tag >> 24) - 1
        result["keys"].append(item)
    result["keys"].sort(key=lambda e: e["seq"])
    return result


def diagnostics(c, directory, source=0, sequence=0):
    check(0 <= sequence <= 0xffffffff and (not sequence or source==6), "Invalid history cursor")
    args = (source, sequence) if source==6 else (source,)
    data = c.call("GET_DIAGNOSTICS", *args)["data"]
    directory.mkdir(parents=True, exist_ok=True)
    path = directory / datetime.now().strftime(f"%Y%m%d-%H%M%S-%f-diag{source}.bin")
    path.write_bytes(data)
    decoded = report(source, data)
    path.with_suffix(".json").write_text(json.dumps(decoded, indent=2), encoding="utf-8")
    events = [e for p in decoded.get("pages", []) for e in p["events"]] + decoded.get("keys", [])
    if source in (4, 5, 6):
        return dict(binary=str(path), json=str(path.with_suffix(".json")), size=len(data),
                    pages=len(decoded.get("pages", [])), events=len(events),
                    next_sequence=decoded.get("next_sequence", 0))
    pcm = [e for e in events if e["event"] in ("dma_starve", "dma_error", "play_error")
           or e.get("counter") in ("empty_restarts", "min_queue_bytes")]
    return dict(binary=str(path), size=len(data), pages=len(decoded.get("pages", [])),
                lost=decoded.get("lost"), transport=decoded.get("transport"), pcm=pcm)


def invalid(c, name, *args):
    try:
        c.call(name, *args)
    except api.Rejected as error:
        check(error.status == "INVALID_ARGUMENT", f"Unexpected rejection: {error}")
        return
    raise api.ProtocolError(f"{name} accepted an invalid argument")


def settings(c):
    """Exercise all setting families without changing saved preferences or restarting timers."""
    verified = []
    for name in api.SETTINGS:
        key = "charging_enabled" if name == "CHARGING" else name.lower()
        if key in c.state:
            args = c.state[key]
            if name == "VOLUME" and args:
                continue
        else:
            args = c.call("GET_" + name)
            if name == "SLEEP" and args["seconds"]:
                continue
        command = "SET_" + name
        value = c.call(command, args)
        check(api.request(command, args) == api.request(command, value), command + " echo mismatch")
        if key not in c.state:
            check(value == c.call("GET_" + name), command + " readback mismatch")
        verified.append(name)
    return dict(verified=verified)


def repair(c):
    transport = c.transport
    previous = transport.fault
    before = transport.stats.copy()

    def arm(*drop, corrupt=()):
        faults = Faults(drop, corrupt)
        transport.fault = lambda d, f: f if d == "rx" and f[10] == 0 else faults(d, f)

    try:
        for lost in ("tx1", "rx1"):
            arm(lost)
            check(c.call("GET_DEVICE_INFO") == c.device, "Inconsistent device info")
        ids = [0] * 100  # 405 bytes, 22 fragments. Invalid ID, no state changes.
        for lost in ("tx1", "tx16", "tx22", "rx1"):
            arm(lost)
            invalid(c, "GET_TRACK_INFO", ids)
        arm(corrupt=["tx8"])
        invalid(c, "GET_TRACK_INFO", ids)
        if c.state["library_version"]:
            arm()
            data = c.call("GET_LIBRARY", 0, 1700)
            count = (len(data["data"]) + 9 + 53) // 54
            for n in (1, min(15, count), count):
                arm(corrupt=[f"rx{n}"])
                check(c.call("GET_LIBRARY", 0, 1700) == data, "Library changed after repair")
        delta = transport.stats - before
        check(delta["checks"] and delta["resent"] and delta["crc_errors"], "Repairs did not run")
        return delta
    finally:
        transport.fault = previous


def latency(samples):
    return dict(n=len(samples), median_ms=median(samples), p95_ms=sorted(samples)[ceil(len(samples)*.95)-1])


def traffic(c, count, chunk, seconds=0, guard=None):
    """Time GET_SLEEP requested during a slice. Serialize it behind the pending response."""
    info = c.call("GET_LIBRARY_INFO")
    position = n = received = 0
    elapsed = 0
    service, queued = [], []
    start = monotonic()
    previous = c.transport.fault

    def mark(direction, frame):
        nonlocal fragments, requested
        if direction == "rx" and frame[10]:
            fragments += 1
            if fragments == (1, 4, 8, 12)[n % 4]:
                requested = monotonic()
        return previous(direction, frame) if previous else frame

    while n < count or monotonic() - start < seconds:
        if guard:
            guard()
        fragments, requested = 0, None
        begin = monotonic()
        c.transport.fault = mark
        try:
            data = c.call("GET_LIBRARY", position, chunk)["data"]
        finally:
            c.transport.fault = previous
        if guard:
            guard()
        elapsed += monotonic() - begin
        check(len(data) == min(chunk, info["size"] - position), "Invalid download size")
        received += len(data)
        position = (position + len(data)) % info["size"]
        now = monotonic()
        c.call("GET_SLEEP")
        end = monotonic()
        service.append((end-now)*1000)
        if requested is not None:
            queued.append((end-requested)*1000)
        n += 1
    return dict(bytes=received, seconds=elapsed, rx_bytes_s=received/elapsed,
                rx_including_commands_bytes_s=received/(monotonic()-start),
                command=latency(service), including_queue=latency(queued) if queued else None)


def bench(c, count, chunk):
    check(count > 0 and 9 <= chunk <= MAX-6, "Invalid benchmark parameters")
    idle = []
    for _ in range(count):
        start = monotonic()
        c.call("GET_SLEEP")
        idle.append((monotonic()-start)*1000)
    # Force a two-byte response to measure useful uplink bytes separately.
    ids = [0] * ((chunk-5)//4)
    start = monotonic()
    for _ in range(count):
        invalid(c, "GET_TRACK_INFO", ids)
    elapsed = monotonic() - start
    result = dict(idle=latency(idle), tx_bytes_s=count*(5+4*len(ids))/elapsed, tx_seconds=elapsed)
    if c.state["library_version"]:
        result.update(traffic(c, count, chunk))
    return result


def rebuild(c, seconds):
    previous = c.state["library_version"]
    start = monotonic()
    if not 1 <= c.state["library_stage"] <= 5:
        c.call("REBUILD_LIBRARY")
    while c.state["library_version"] == previous and monotonic()-start < seconds:
        c.transport.listen(.25)
        check(c.state["library_stage"] != 6, "Rebuild failed")
    check(c.state["library_version"] and c.state["library_version"] != previous,
          "No completion event. Check GET_STATE before starting another rebuild")
    return dict(seconds=monotonic()-start, info=c.call("GET_LIBRARY_INFO"))


def download(c, directory, chunk, verify_tracks=False):
    epoch = c.library_epoch
    info = c.call("GET_LIBRARY_INFO")
    check(c.library_epoch == epoch and info["library_version"] == c.state["library_version"],
          "Library changed before export")
    start = monotonic()
    initial = None

    def progress(pos, size):
        nonlocal initial
        if initial is None:
            initial = pos

    folders, tracks = c.library(directory, chunk, refresh=True, progress=progress, info=info)
    elapsed = monotonic()-start
    if verify_tracks:
        ids = list(tracks)
        for i in range(0, len(ids), 24):
            batch = ids[i:i+24]
            check(c.call("GET_TRACK_INFO", batch)["tracks"] == [tracks[k] for k in batch], "Metadata mismatch")
            check(c.library_epoch == epoch, "Library changed during metadata verification")
        if ids:
            c.call("GET_TRACK_INFO", [ids[0], ids[-1], ids[0]])
        check(c.call("GET_TRACK_INFO", [])["tracks"] == [], "Nonempty track list")
        invalid(c, "GET_TRACK_INFO", [0])
    check(info == c.call("GET_LIBRARY_INFO") and c.library_epoch == epoch
          and info["library_version"] == c.state["library_version"],
          "Library changed during export")
    path = directory / "library.json"
    with path.open("w", encoding="utf-8") as file:
        json.dump(dict(device=c.device, info=info, folders=folders, tracks=tracks), file, ensure_ascii=False)
    return dict(info=info, initial=initial, seconds=elapsed, bytes_s=(info["size"]-initial)/elapsed, metadata=str(path))


def save_queue(c, call):
    """Recreate PLAY ranges from the original order before a playback trial."""
    if c.state["shuffle"]:
        call("SET_SHUFFLE", False)
    epoch = c.queue_epoch
    ranges = []
    offset = 0
    while True:
        page = call("GET_QUEUE", offset, api.QUEUE_LIMIT)
        check(c.queue_epoch == epoch and not c.state["shuffle"], "Queue changed while saving it")
        for track in page["tracks"]:
            if ranges:
                first, last = ranges[-1]
                if abs(track - last) == 1 and (track - last) * (last - first) >= 0:
                    ranges[-1] = first, track
                    continue
            ranges.append((track, track))
        offset += len(page["tracks"])
        if offset == page["total"]:
            return ranges, page["cursor"]


def playback(c, directory, chunk, seconds, show):
    epoch = c.library_epoch
    version = c.state["library_version"]
    _, tracks = c.library(directory, chunk)
    selected = []
    for suffix in (".flac", ".mp3", ".dsf", ".dff"):
        found = [t for t in tracks.values() if t["filename"].lower().endswith(suffix)]
        if found:
            selected.append(max(found, key=lambda t: (t["sample_rate"], t["duration_ms"])))
    check(selected, "No test tracks")
    prior = c.call("GET_STATE")
    check(prior["output"] != 3, "Playback test refused on line out")
    check(c.library_epoch == epoch and prior["library_version"] == version, "Library changed before playback test")
    startup = c.call("GET_STARTUP_SETTINGS")
    ranges = [(t["track_id"], t["track_id"]) for t in selected]
    check(c.call("SET_VOLUME", 0)["volume"] == 0, "Failed to set volume zero")

    def safe():
        return (c.state["volume"] == 0 and c.state["output"] == prior["output"]
                and c.library_epoch == epoch and c.state["library_version"] == prior["library_version"])

    def guard():
        check(safe(), "Volume, output or library changed during playback test")

    def call(name, *args):
        guard()
        data = c.call(name, *args)
        guard()
        return data

    if startup["auto_resume"]:
        show(saved_startup=startup)
        disabled = dict(startup, auto_resume=False)
        check(c.call("SET_STARTUP_SETTINGS", disabled) == disabled, "Cannot disable automatic playback")
    started = False
    try:
        c.call("GET_STATE")
        old, cursor = save_queue(c, call)
        call("PLAY", ranges, 0, False, 0)
        started = True
        for i, track in enumerate(selected):
            if i:
                call("PLAY_INDEX", i)
            # The ACK can precede both board wake and silent preroll.
            # Measure traffic only after the selected entry has started.
            call("GET_STATE")
            for _ in range(80):
                if c.state["playback"] == 1:
                    break
                c.transport.listen(.1)
                guard()
            check(c.state["playback"] == 1 and c.state["track_id"] == track["track_id"],
                  "Selected track did not start")
            check(call("GET_QUEUE", 0, len(ranges)) ==
                  dict(total=len(ranges), cursor=i, tracks=[a for a, _ in ranges]), "Unexpected queue")
            trial = dict(track=track["filename"], sample_rate=track["sample_rate"], id=track["track_id"])
            trial.update(traffic(c, 1, chunk, seconds, guard))
            trial.update(stats=call("GET_SYSTEM_STATS"), diagnostics=diagnostics(c, directory))
            check(c.state["playback"] == 1 and c.state["track_id"] == track["track_id"], "Playback changed")
            call("PAUSE")
            try:
                call("SEEK", track["track_id"], 1000)
                trial["seek"] = "OK"
            except api.Rejected as error:
                if error.status != "ERROR":
                    raise
                trial["seek"] = error.status
            call("RESUME")
            show(trial=trial)
        call("SET_REPEAT", 2)
        call("NEXT")
        check(call("GET_QUEUE", 0, 0)["cursor"] == 0, "NEXT did not wrap")
        call("PREV")
        check(call("GET_QUEUE", 0, 0)["cursor"] == len(ranges)-1, "PREV did not wrap")
        call("SET_SHUFFLE", True)
        call("SET_REPEAT", 1)
        call("NEXT")
        if len(ranges) > 1:
            check(call("GET_QUEUE", 0, 0)["cursor"] == 1, "Shuffle did not advance")
        return dict(tested=len(selected))
    finally:
        if c.transport.seq:
            c.call("STOP")
            c.call("GET_STATE")
            if started and old and c.state["playback"] == 0 and safe():
                c.call("PLAY", old, cursor, prior["shuffle"], prior["repeat"])
                c.call("STOP")
            if c.state["volume"]:
                c.call("SET_VOLUME", 0)
            c.call("SET_SHUFFLE", prior["shuffle"])
            c.call("SET_REPEAT", prior["repeat"])
            check(c.call("GET_STATE")["playback"] == 0, "Stop not confirmed")
            if startup["auto_resume"]:
                check(c.call("SET_STARTUP_SETTINGS", startup) == startup, "Cannot restore startup settings")


def run(c, args, directory, show):
    action = args.action
    if action in ("status", "inspect"):
        status = c.call("GET_OTA_STATUS")
        result = dict(ota=status, crc=f"{status['firmware_crc']:08X}", slot="AB"[status["slot"]],
                      image="GOOD" if status["state"] == api.GOOD else "TRIAL")
        if action == "inspect":
            result["QUEUE"] = c.call("GET_QUEUE", 0, 0)
            for key in ("CARD_INFO", "LIBRARY_INFO", "SLEEP", "AUTO_POWER_OFF", "BUTTONS",
                        "HOLD_SETTINGS", "PLAYBACK_SETTINGS", "STARTUP_SETTINGS", "LED_SETTINGS", "DAC_MODE", "BATTERY",
                        "SYSTEM_INFO", "SYSTEM_STATS"):
                try:
                    result[key] = c.call("GET_" + key)
                except api.Rejected as error:
                    if key not in ("CARD_INFO", "LIBRARY_INFO", "BATTERY") or error.status != "ERROR":
                        raise
                    result[key] = error.status
            check(result["SYSTEM_STATS"]["stack_peak"] <= result["SYSTEM_INFO"]["stack_total"], "Stack overflow")
            if isinstance(result["BATTERY"], dict):
                result["battery_units"] = api.battery(result["BATTERY"])
        return result
    if action == "settings":
        return settings(c)
    if action == "repair":
        return repair(c)
    if action == "bench":
        return bench(c, args.count, args.chunk)
    if action == "diagnostics":
        return diagnostics(c, directory, args.source, args.sequence)
    if action == "rebuild":
        return rebuild(c, args.seconds)
    if action == "library":
        return download(c, directory, args.chunk, args.verify_tracks)
    if action == "playback":
        return playback(c, directory, args.chunk, args.seconds, show)
    raise ValueError(f"Unknown action {action}")
