"""Exercise the actual host overlays and resident decoder with a silent BB."""
from contextlib import nullcontext
from struct import pack
from unittest.mock import patch

from tests.native_flac import SHARED, word
from tools.diagnostics.journal import decode


# The commands are the SYS/BB wire values. Zero means no startup magic.
# FLAC runs asynchronously. Its only synchronous command is cancellation.
DEADLINES = {
    1: {0: 500, 1: 500, 2: 200, 3: 200, 4: 300, 5: 300},  # WMA init, flush, superframe, frame, drain
    2: {0: 500, 1: 500, 2: 500, 3: 200},          # AAC open, decode, flush
    4: {0: 500, 1: 5000, 2: 5000, 3: 5000},       # OGG open, decode, seek
    6: {0: 100, 1: 500},                          # FLAC cancel
    7: {0: 50, 1: 50, 2: 50},                     # ALAC init, decode
}


def check_worker(worker, timer, invoke, root, codec, data, magic, shared, install, run, transfers, ms_addr, complete):
    from tests.native_pcm import dual_worker, wave
    cpu = worker.cpu

    def trial(command, deadline, bad_reply=False):
        install(data, exact=True)
        transfers.clear()
        assert invoke('native_prepare', root, 2) == codec
        launched = []
        def silent():
            # The first wait crosses TIMER0's low-word wrap while the
            # foreground millisecond clock is deliberately stationary.
            timer.ticks = (1 << 32) // 24000 - 10
            launched.append(timer.ticks)

        def intercept(cmd):
            if cmd != command:
                return False
            if not launched:
                launched.append(timer.ticks)
            if bad_reply:
                # Acknowledge the right sequence, with ST_ERR and a
                # distinctive error that must survive journal decoding.
                cpu.mem_write(shared+12, pack('<III', word(cpu, shared+8), 3, 0x1234))
            return True

        if not command:
            model = patch.object(worker, 'start', silent)
        elif codec == 6:
            model = nullcontext()
        else:
            model = dual_worker(worker, codec, magic, shared, intercept)
        with model:
            now = word(cpu, ms_addr)
            drain = codec == 1 and command == 5
            opened = invoke('decoder_begin', codec, 0)
            if codec == 6 and command:
                assert opened
                with patch.object(worker, 'fault', 'stalled'):
                    assert invoke('decoder_step', 0, 0) == 0
                    assert word(cpu, SHARED+4) != word(cpu, SHARED+8)
                    launched.append(timer.ticks)
                    assert not invoke('decoder_seek', 1, 0)
                    invoke('native_close', 0, 0)
            elif command <= 1:
                assert not opened
            elif drain:
                # Exercise the actual final overlap wait after normal decoding.
                assert opened
                for _ in range(96):
                    count = len(transfers)
                    rc = invoke('decoder_step', 0, 0)
                    if rc == 0xffffffff:
                        break
                    assert rc in (0, 1)
                    complete()
                assert rc == 0xffffffff and len(transfers) == count
            else:
                assert opened
                # The first step seeks and primes, then the second decodes.
                rc = invoke('decoder_step', 0, 0)
                if rc == 0:
                    rc = invoke('decoder_step', 0, 0)
                assert rc == 0xffffffff, (codec, command, rc)
            assert word(cpu, ms_addr) == now
            assert len(launched) == 1 and (drain or not transfers), (codec, command)
            elapsed = timer.ticks - launched[0]
            if bad_reply:
                assert elapsed < deadline
            else:
                assert deadline <= elapsed <= deadline + 32, (codec, command, elapsed)
            events = decode(bytes(cpu.mem_read(0x0301dc00, 512)))['events']
            detail = 0x1234 if bad_reply else 0xee00 | command
            assert any(e['event'] == 'resource' and e['arg'] == codec and e['detail'] == detail
                       for e in events), (codec, command, events[-4:])
            invoke('native_close', 0, 0)
            assert word(cpu, 0x401800cc) == 0x40004 and worker.bb is None
        # Reopen through the resident file and decoder entry points. Check
        # exact samples and normal DMA completion after every failure.
        run(3, *wave(16, 512))

    start = timer.ticks
    for cmd, ms in DEADLINES[codec].items():
        trial(cmd, ms)
    if codec in (2, 4):
        trial(1, DEADLINES[codec][1], bad_reply=True)
    timer.ticks = start
