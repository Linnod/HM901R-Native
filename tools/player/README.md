# HM901R Player API client

Use [client.py](client.py) with firmware implementing [Player API v1](api.py)
and the [binary SPP transport](transport.py). See the [installation guide](../../INSTALL.md) for card installation.

## Start in PowerShell

Run from the firmware directory. The following commands run entirely on the PC.

```powershell
$player = '.\tools\player\client.py'
.\tools\python.cmd $player --help
.\tools\python.cmd .\tests\player_client.py
```

For live commands pair one HM901R in Windows and close other SPP clients. Use local playback mode.
If Windows mounted the player, finish writes and safely eject both volumes before switching modes.
Each run opens SPP, performs SYNC, checks the API version and retrieves the current state.
The initial `device` record includes both `firmware_version` and `firmware_crc` for the running image.
Output is newline-delimited JSON with events, results and transport counters. An interrupted action
can have an unknown outcome. Reconnect and check state before deciding how to continue.
Duplicate gap reports never restart the repair timer. If a repaired snapshot may predate an event,
the client requests one fresh snapshot and stops if ordering remains unclear. A failed setting
command still updates the cached state when the player confirms its current value, including zero.

```powershell
.\tools\python.cmd $player status
.\tools\python.cmd $player inspect
.\tools\python.cmd $player --seconds 30 listen
.\tools\python.cmd $player call GET_QUEUE 0 0
.\tools\python.cmd $player call GET_QUEUE 0 32
.\tools\python.cmd $player call GET_TRACK_INFO '[12,15,12]'
```

The first `GET_QUEUE` reads the size and cursor.
The second also lists up to 32 track IDs in playback order, including duplicates.
Use `call PLAY_INDEX 3` to play the fourth entry and preserve the order.
Use `call COMMAND` with one JSON argument per [API parameter](api.py).
Supply record fields in wire order and ranges as pairs. The sample IDs above must exist in the active
library. For example, `call PLAY '[[15,10],[12,12]]' 1 false 0` replaces the queue and starts playback.
Manual calls act directly. Check the output and set `call SET_VOLUME 0` first.

## LED settings and Bluetooth test

Disconnect all audio equipment, stop playback on the player and paired
hosts, close other SPP clients and run `.\tools\python.cmd .\tools\player\leds.py`.

- Press B for the [Bluetooth LED](leds.py).
  This queries the radio directly and requires no application update.
  Keep the PC connected through restoration. If interrupted, select B
  again and choose 1 when the radio reports disabled.
- Press Enter to read the player LED settings.
  Use Player LEDs in either remote to edit them. To restore the defaults
  from the CLI, run `call SET_LED_SETTINGS 1 1 1 true true 2`.

## Library, controls and measurements

Use `call GET_PLAYBACK_SETTINGS` to read the five playback settings.
`call SET_PLAYBACK_SETTINGS 3 10 10 true 10` restores all five defaults.
The last field delays standby
on pause and stop by 0–3600 seconds. Use 65535 to disable standby.
Use `call GET_DAC_MODE` to read the local PCM mode. Set it with `call SET_DAC_MODE 0` (OS),
`1` (1× SRC) or `2` (direct NOS). The mode persists across restarts.
After a play request wait for actual `PLAYING` before advancing a timeline.

Rebuild scans folders and track metadata at
200/150 MHz. Rebuild once after switching to this format.
Playback stops until explicitly restarted. Check `call GET_STATE` for the stage
or stop with `call CANCEL_LIBRARY_REBUILD`. Use `library` to download and validate the
metadata stream. No artwork is transferred.

```powershell
.\tools\python.cmd $player --seconds 600 rebuild
.\tools\python.cmd $player --chunk 855 library
.\tools\python.cmd $player settings
.\tools\python.cmd $player repair
.\tools\python.cmd $player --count 12 --chunk 855 bench
.\tools\python.cmd $player --seconds 10 --chunk 855 playback
.\tools\python.cmd $player diagnostics 0
```

- `rebuild` starts or follows a rebuild. Success replaces the library and clears the queue. A timeout
  leaves the player working. Check `status` or send `call CANCEL_LIBRARY_REBUILD`.
- `library` resumes a matching download and checks zlib, counts, folder references and track records.
  Use `library --verify-tracks` to also compare every track with `GET_TRACK_INFO`. A card or library
  change during export leaves the previous JSON in place. Keep the verified cache and `library.json`
  in `out/player/` private.
- `settings` writes current preferences back and checks the replies. It skips an active sleep timer
  and skips volume when the current level is positive.
- `repair` injects lost and corrupt frames. For a single call, try `--drop tx1 --corrupt rx1 call GET_BATTERY`.
  Each direction counts frames from one after the initial state snapshot.
- `bench` measures uplink using an invalid track list with a short rejection. With a library it also
  measures download rate and GET_SLEEP latency, including time queued behind a slice.
  The default spacing is 3.0 ms. Use `--interval-ms` and `--chunk` to tune it and the slice size.
  Interactive slices default to 639 bytes (12 fragments). Use 855 for a whole response window.
  OTA blocks default to 8192 bytes.
- `playback` picks the highest sample rate available per FLAC, MP3, DSF and DFF extension. It downloads
  library slices during playback, then tests pause, seek and resume. Disconnect headphones and amplifiers
  for initial checks.
  Volume zero is the minimum code and cannot establish analog silence. The scenario rejects line out,
  sets volume to zero and temporarily disables automatic resume. It stops on an observed volume,
  output or library change. On completion it leaves playback stopped at volume zero, restores modes
  and startup settings, and reselects an existing queue when safe. To save that queue it temporarily
  disables shuffle and reads all pages. Restoring shuffle starts a new order. An initially empty queue retains
  the test entries. After a disconnect, verify STOP, volume and the logged startup settings.
- `diagnostics` saves raw reports and decoded JSON under `out/player/`. Select current session (0),
  previous session (1), saved crashes (2), checkpoints (3), latest Preboot (4), latest Preboot error (5)
  or Preboot history (6). Preboot returns up to 32 sectors. For older events use
  `diagnostics 6 --sequence N` with the nonzero `next_sequence` from the last response.

## Battery history

Battery curves and gauge health on eMMC can survive Stock recovery and reinstallation. Export before clearing.
`CLEAR_BATTERY_HISTORY` requires the current installation ID and idle storage. It clears both logs and resumes after restart. Wait for `ready` after `clearing`. Windows and Android set UTC on connection. The CLI leaves it unchanged unless requested.
Use `call GET_TIME` to read Unix seconds, boot UTC and source (0 unknown, 1 gauge, 2 controller).
To set UTC from PowerShell, use `call SET_TIME ([DateTimeOffset]::UtcNow.ToUnixTimeSeconds())`.
Each record has its own Unix time (`utc`, null if unknown) and MAX17262 count (`ticks`, null if unavailable).
Bluetooth export retries busy pages during local playback. Wait for scans, USB sharing and OTA to finish.
Run from the firmware directory. Omit `--pages` to check the recorder status only.

```powershell
.\tools\python.cmd tools/player/history.py --pages 12 --save out/battery-history.json
```

[history.py](history.py) checks installation ID, position and CRC. It follows up to the requested
number of committed pages per ring, newest first. Records inside each page run oldest first.
Keep commit order. Break the line at `first`, gaps and resets. Samples are taken every minute or
every ten seconds below 10%. Each is queued immediately for the next safe eMMC write. Reset can
lose uncommitted samples. Capacity and cycle counts are gauge estimates.

## Native OTA

Use stable power and stopped playback. Verify GOOD, active slot, version and CRC with `status`.
Check that the card has no competing update. Use a trusted Native application package for the
[installed loader](../../INSTALL.md#updating-an-installed-native). A delta requires the exact base.
After a successful `.\build.cmd --player`, compare the full IMG SHA-256 with `out/player/checks.json`.
Keep the previous full package. Two builds of one version may have different CRCs. Use status with the optional `--build out/player/checks.json` to match a verified local build by version and CRC. To stage the tested file run

```powershell
.\tools\python.cmd $player ota .\out\player\HM901RFW.IMG
.\tools\python.cmd $player status
```

The client verifies the offset and CRC after each block. To test interruption, use `--blocks 1` before
`ota`. Rerun the same upload to resume during the same boot. Use `call OTA_CANCEL` to discard an
incomplete or staged upload. A completed upload leaves the image staged until restart.
Check the [battery requirements](../../src/hardware/power.c) with `call GET_BATTERY`
and send `call REBOOT` once. The player can restart on battery power.
If the volumes mount, safely eject them before opening SPP. Inspect an uncertain result before taking further action.
After reconnection, run `status` and verify the target version, CRC, new slot and GOOD state.
