"""Cross the ARM Preboot / eMMC / Native diagnostics boundary on virtual media."""
from struct import pack, unpack_from
from zlib import crc32

from tests.catalog_ota import Disk, boot
from tests.native_ota import TEXT, CODE
from tests.player_controls import Player
from tools import full_ota as wire
from tools.diagnostics.boot_log import decode


def check(image, loader, symbols, segment):
    from tests.native_preboot import card_change
    disk = Disk(image)
    player = Player(symbols, segment)
    base = 0xe7e000

    def read(source, *args):
        player.store.update(disk.boot_log)
        data = player.request('GET_DIAGNOSTICS', source, *args)['data']
        if not data:
            return []
        return decode(data)['pages']

    assert not read(4)
    disk.boot_log[base+16] = b'?'*512
    card_change(image, loader, disk, b'', ready=True)
    owner = unpack_from('<I', disk.io(wire.START), 12)[0]
    player.cpu.mem_write(0x0301de10, pack('<I',owner))
    pages = read(4)
    assert disk.boot_log[base+16] == b'?'*512
    assert pages[-1]['events'][-1]['result'] == 'ready_for_card'
    assert not read(5)
    # A reset with a valid PMU tail must publish it before the new boot.
    seq = pages[-1]['sequence']
    tail = pack('<15I',0x314a4250,owner,0,seq,pages[0]['boot'],owner,0,1,0,0,100,1,36,2,3).ljust(508,b'\0')
    tail += pack('<I',crc32(tail))
    packet = wire.make(None, wire.native_image([(TEXT,CODE,len(CODE))],TEXT+1),0,1)
    boot(image, loader, disk, packet, sdsc='legacy', native_stop=TEXT+12,
         handoff=lambda cpu,timer: None, pending_log=tail)
    pages = read(4)
    events = [e['event'] for page in pages for e in page['events']]
    assert all(x in events for x in ('start','trial','handoff','good','busy','unlinked','receipt')),events
    assert read(5)[-1]['recovered']
    assert read(6,seq)[-1]['sequence']==seq
    assert len(read(6))>len(pages)
    newest = pages[-1]['sequence']
    disk.boot_log[base+newest%16] = b'x'*512
    assert read(4)[-1]['sequence'] == pages[-1]['previous']
    player.cpu.mem_write(0x0301de10, pack('<I',owner ^ 1))
    assert not read(6)
    return events
