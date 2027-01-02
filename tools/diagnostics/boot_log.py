"""Decode CRC-checked Preboot sectors returned by GET_DIAGNOSTICS."""
from struct import unpack_from
from zlib import crc32

EVENTS = """unknown start card fat image clock mmc root slot load loaded verify verified
install progress trial handoff confirm good stage unlink chain write busy readback unlinked
receipt mirror mirrored stop failure status ready session registers retry fault select cache
startup card_open stage_done trim trimmed io_restored result directory_write""".split()
STAGES = "unknown fsinfo backup directory fat2 fat1".split()
RESULTS = "normal restored rejected io_error unknown_slot fault need_native ready_for_card card_left".split()


def event(tick, code, a, b):
    name = EVENTS[code] if code < len(EVENTS) else "unknown"
    e = dict(event=name, tick=None if tick == 0xffffffff else tick, code=code, a=a, b=b)
    if name == "write":
        stage = b & 255
        e.update(lba=a, stage=STAGES[stage] if stage < len(STAGES) else stage, attempt=b >> 8)
    elif name == "busy":
        e.update(lba=a, busy_ms=b/24000)
    elif name == "registers":
        e.update(rintsts=hex(a), resp0=hex(b))
    elif name == "status":
        e.update(status=hex(a), detail=hex(b))
    elif name == "ready":
        e.update(status_probes=a, transfer_ok=bool(b & 1), ready=bool(b & 2), timeout=b >> 8)
    elif name == "readback":
        e.update(lba=a, verified=b == 1, changed=b == 2)
    elif name == "unlink":
        e.update(size=a, directory_entry=b, image="bootstrap/stock" if a == 0x900004 else "native")
    elif name == "chain":
        e.update(first_cluster=a, clusters=b)
    elif name == "card":
        e.update(sectors=a, sdsc=bool(b))
    elif name == "fat":
        e.update(fat=a, sectors_per_cluster=b)
    elif name in ("handoff", "good", "trial", "load", "confirm"):
        e.update(slot="AB"[a] if a < 2 else a)
    elif name == "stop" and a < len(RESULTS):
        e.update(result=RESULTS[a], card_error=bool(b))
    elif name == "failure" and a < len(EVENTS):
        e.update(operation=EVENTS[a])
        if EVENTS[a] == "unlink" and b < len(STAGES):
            e.update(stage=STAGES[b])
    elif name == "result" and a < len(RESULTS):
        e.update(result=RESULTS[a], restoring=bool(b))
    elif name == "session":
        e.update(present=a == 1, failed=a == 0xffffffff, reused=bool(b))
    elif name == "fault":
        e.update(cfsr=hex(a), hfsr=hex(b))
    return e


def decode(raw):
    if not 0 < len(raw) <= 32*512 or len(raw) % 512:
        raise ValueError("Invalid Preboot journal size")
    pages = []
    for pos in range(0, len(raw), 512):
        data = raw[pos:pos+512]
        magic, owner, seq, prev, boot, loader, error, count, flags, lost, first = unpack_from("<11I", data)
        if not (magic == 0x314a4250 and owner and prev < seq and 0 < boot <= seq and error <= seq
                and 0 < count <= 29 and crc32(data[:508]) == unpack_from("<I", data, 508)[0]):
            raise ValueError("Invalid Preboot journal sector")
        if pages and (pages[-1]["previous"] != seq or pages[-1]["owner"] != owner):
            raise ValueError("Broken Preboot journal chain")
        events = [dict(index=first+i, **event(*unpack_from("<4I", data, 44+i*16))) for i in range(count)]
        pages.append(dict(owner=owner, sequence=seq, previous=prev, boot=boot, loader=f"{loader:08X}",
                          last_error=error, failed=bool(flags & 1), recovered=bool(flags & 2),
                          lost=lost, events=events))
    return dict(pages=pages[::-1], next_sequence=pages[-1]["previous"])
