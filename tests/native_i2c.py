"""Inject I2C1 completion flags under the ARM Player API dispatcher."""
from unittest.mock import patch

from tests.native_radio import power_fixture


STOP, NACK = 0x20, 0x40
CASES = {
    'normal': (None, [STOP]),
    'data_nack': (NACK, [STOP]),
    'stop_nack': (None, [STOP | NACK]),
    'late_stop': (None, [0, 0, STOP]),
    'late_stop_nack': (None, [NACK, NACK, STOP | NACK]),
    'missing_stop': (None, [0]),
    'missing_stop_nack': (None, [NACK]),
}


def transaction(player, gauge, read, case):
    """Distinguish a failed transfer from a bus that cannot be reused."""
    data_flags, samples = CASES[case]
    original_write, original_read = gauge.write, gauge.read
    phase = None

    def write(addr, value, size):
        nonlocal phase
        original_write(addr, value, size)
        if addr in (0x40050010, 0x40050014) and data_flags is not None:
            gauge.reg[28] = data_flags
        if addr == 0x40050000 and value == 0x11:
            phase = 0
        if addr == 0x40050000 and not value:
            phase = None

    def sample(addr, size):
        nonlocal phase
        if addr == 0x4005001c and phase is not None:
            gauge.reg[28] = samples[min(phase, len(samples)-1)]
            phase += 1
        return original_read(addr, size)

    battery, volume = ('GET_BATTERY',), ('SET_VOLUME', 11)
    first, second = (battery, volume) if read else (volume, battery)
    failed = data_flags == NACK or samples[-1] != STOP
    with patch.object(gauge, 'write', write), patch.object(gauge, 'read', sample):
        player.request(*first, status=3 if failed else 0)
    before = gauge.ops.copy()
    if samples[-1] & STOP:
        result = player.request(*second)
        assert result['volume' if read else 'rep_soc'] == (11 if read else 0x106)
        assert gauge.ops['W88' if read else 'R6C'] > before['W88' if read else 'R6C']
    else:
        player.request(*second, status=3)
        assert gauge.ops == before


def temperature(make_player):
    config = 0x1d6c
    for old, expected, device in ((0x1426, 0x1616, 0x4039), (0x1422, 0x1612, 0x4039),
                                  (0x1426, 0x1426, 0x4038), (0x2210, 0x2210, 0x4039),
                                  (0x1616, 0x1616, 0x4039), (0xffff, 0xffff, 0x4039),
                                  (0x9426, 0x9426, 0x4039)):
        player = make_player()
        gauge, writes = power_fixture(player.cpu)
        gauge.data.update({0x216c: device, config: old, 0x3d6c: 1})
        player.call('gauge_poll', 1)
        assert not writes
        gauge.data[0x3d6c] = 0
        assert player.request('GET_BATTERY')['config'] == old and not writes
        before = gauge.data.copy()
        for tick in range(1100, 6600, 1100):
            player.call('gauge_poll', tick)
        assert writes == ([expected << 16 | config] if old != expected else [])
        assert gauge.data == {**before, config: expected}
        assert player.request('GET_BATTERY')['config'] == expected

    # A device can ACK the transfer but retain its old word. Verify
    # readback, limit retries and always report the actual register.
    player = make_player()
    gauge, writes = power_fixture(player.cpu)
    gauge.data.update({0x216c: 0x4039, config: 0x1426})
    original = gauge.write

    def ignore(addr, value, size):
        original(addr, value, size)
        if addr == 0x40050010:
            gauge.data[config] = 0x1426

    with patch.object(gauge, 'write', ignore):
        for tick in range(1100, 6600, 1100):
            player.call('gauge_poll', tick)
    assert writes == [0x16161d6c]*3
    assert player.request('GET_BATTERY')['config'] == 0x1426


def check(make_player):
    temperature(make_player)
    for read in (True, False):
        for case in CASES:
            player = make_player()
            player.cpu.mem_map(0x50030000, 4096)
            gauge, _ = power_fixture(player.cpu)
            player.call('audio_power_start')
            transaction(player, gauge, read, case)
    return dict(first=['MAX17262', 'volume'], cases=list(CASES),
                temperature=['1426->1616', '1422->1612', 'DNR', 'identity', 'preserve', 'readback'])
