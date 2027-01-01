"""Protocol checks run against the booted Native ARM application, never hardware."""
from tools.player import api


def check(client, events, slot):
    call = client.call
    raw = client.transport.exchange
    assert client.device['api_version'] == 1
    state = call('GET_STATE')
    assert state['playback'] == 0
    ota = call('GET_OTA_STATUS')
    assert ota['slot'] == slot and ota['state'] == api.GOOD and ota['upload_state'] == 0
    assert raw(b'\x7e') == b'\x7e\x01'
    assert raw(b'\x00') == b'\x00\x01'
    for name, code in api.COMMANDS.items():
        # Missing fields or an unexpected trailing byte must never execute,
        # including both power commands.
        malformed = bytes([code]) if name in api.REQUEST or name in ('PLAY', 'GET_TRACK_INFO', 'OTA_DATA') else bytes([code, 1])
        assert raw(malformed) == bytes([code, 2]), name

    def invalid(name, *args):
        data = api.request(name, *args)
        assert raw(data) == data[:1] + b'\x02', name

    for name, args in (
        ('SET_DAC_MODE', (3,)), ('SET_VOLUME', (65,)), ('SET_REPEAT', (3,)), ('SET_OUTPUT', (4,)),
        ('SET_GAIN', (2,)), ('SET_SLEEP', (86401,)), ('GET_DIAGNOSTICS', (3,)),
        ('SET_LED_SETTINGS', (3,1,1,True,True,2)), ('SET_LED_SETTINGS', (1,3,1,True,True,2)),
        ('SET_LED_SETTINGS', (1,1,3,True,True,2)), ('SET_LED_SETTINGS', (1,1,1,True,True,4)),
        ('SET_BUTTONS', (1, 2, 3, 4, 5, 6, 7, 8, 15)),
        ('SET_PLAYBACK_SETTINGS', (0, 0, 2, True, 10)),
        ('SET_PLAYBACK_SETTINGS', (3, 10, 10, True, 3601)),
        ('SET_PLAYBACK_SETTINGS', (3, 10, 10, True, 65534)),
        ('SET_STARTUP_SETTINGS', (0, 12, 65, 1, 1, 2, False)),
        ('OTA_BEGIN', (5119, 0)), ('OTA_BEGIN', (5121, 0)),
        ('PLAY', ([], 0, False, 0)), ('PLAY_INDEX', (0,)), ('GET_QUEUE', (0, 65)),
    ):
        invalid(name, *args)
    assert raw(bytes([0x1b, 1, 1, 1, 1, 1, 2])) == b'\x1b\x02'
    assert call('GET_TRACK_INFO', []) == {'tracks': []}
    for op in (*range(0x30,0x35), *range(0x3b,0x3d)):
        assert raw(bytes([op]))==bytes([op,1])
    for op, size in zip(range(0x30, 0x35), (57, 9, 1, 9, 5), strict=True):
        assert raw(bytes([op]) + bytes(size-1)) == bytes([op, 1])
    assert call('GET_QUEUE', 0, 64) == dict(total=0, cursor=0, tracks=[])
    for command in ('PAUSE', 'RESUME', 'NEXT', 'PREV', 'STOP', 'CANCEL_LIBRARY_REBUILD', 'OTA_CANCEL'):
        assert call(command) == {}
    assert call('SEEK', 1, 0xffffffff) == {}
    assert call('GET_STATE')['track_id'] == 0
    for name, values in (
        ('AUTO_POWER_OFF', (255,)), ('BUTTONS', tuple(range(9))),
        ('HOLD_SETTINGS', (False, True, False, True, False, False)),
        ('PLAYBACK_SETTINGS', (0, 65535, 255, False, 65535)),
        ('DAC_MODE', (2,)), ('LED_SETTINGS', (2, 1, 0, False, True, 10)),
        ('STARTUP_SETTINGS', (1, 0, 0, 255, 255, 0, False))
    ):
        old = call('GET_' + name)
        new = call('SET_' + name, *values)
        assert tuple(new.values()) == values and call('GET_' + name) == new
        assert call('SET_' + name, *old.values()) == old
    assert call('SET_SLEEP', 86400)['seconds'] == 86400
    assert call('GET_SLEEP')['seconds'] in (86399, 86400)
    assert call('SET_SLEEP', 0)['seconds'] == 0
    for key in ('shuffle', 'repeat', 'charging_enabled', 'volume', 'gain', 'output'):
        command = 'SET_' + ('CHARGING' if key == 'charging_enabled' else key.upper())
        assert next(iter(call(command, state[key]).values())) == state[key]
    invalid('SET_TIME',0)
    invalid('SET_TIME',4102444800)
    assert call('SET_TIME',2200000000)==dict(utc=2200000000)
    clock=call('GET_TIME')
    assert clock['source']==2 and 2200000000<=clock['utc']<=2200000010
    assert 0<clock['boot_utc']<=clock['utc']
    journal=call('GET_BATTERY_HISTORY_INFO')
    assert journal['installation_id']==ota['installation_id'] and journal['phase']==4, journal
    assert journal['health'] and 'session' not in journal, journal
    page=call('GET_BATTERY_HISTORY',1,journal['health'])['data']
    assert page[:4]==b'BHT1' and int.from_bytes(page[8:16],'little')==journal['health']
    info = call('GET_SYSTEM_INFO')
    stats = call('GET_SYSTEM_STATS')
    assert 0 < info['app_ram_used'] <= info['app_ram_total'] == 448*1024
    assert stats['bb_load'] == 0
    assert 0 < stats['stack_used'] <= stats['stack_peak'] <= info['stack_total'] == 6400
    assert info['storage_free'] <= info['storage_capacity'] == 4293885952
    assert stats['stack_peak'] <= call('GET_SYSTEM_STATS')['stack_peak']
    assert call('GET_DIAGNOSTICS', 0)['data'][28:32] == b'TRN1'
    assert len(call('GET_DIAGNOSTICS', 2)['data']) % 512 == 0
    return dict(invalid_lengths=len(api.COMMANDS), stack=stats['stack_peak'], ram=info['app_ram_used'])
