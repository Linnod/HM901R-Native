# HiFiMAN HM901R Native

Native runs on the HM901R Cortex-M3. Native Preboot selects a confirmed A/B application or a trial,
handles card updates and can restore the factory Stock image. Native provides playback, controls,
USB storage and [Player API v1](src/player/api.h) over [binary Bluetooth SPP](src/bluetooth/transport.c).
See the [Windows controller](tools/player/README.md). Project code is [GPL-2.0-or-later](LICENSE). See [scope and third-party notices](LICENSES/decoders.md).

[Native Preboot 1.0 uses package 1 and Native 2.0 uses package 2](tools/build/versions.py). Loader ABI 2 and Player API v1 are independent.
Match the application number **and CRC** to the intended build. Verify the SHA-256 of each complete package.
A version alone cannot identify a release. Keep the last working full IMG, ELF and test report separately.

## Building on Windows

Run from the repository root on Windows x64 with Git. The [launcher](tools/python.cmd) looks for Python 3.11+ (`local/python/python.exe`, `py -3` or `python`).
`--player` uses [pinned Preboot and board responses](tests/native_reference.py) without factory images.
Other modes require `firmware/stock.img` and verify its size, SHA-256 and CRC against the [manifest](firmware/manifest.toml).
The build caches the pinned [compiler](tools/build/compiler.py), [emulator dependencies](tools/build/build.py) and [FatFs sources](tools/diagnostics/fatfs.py). Transient network errors get up to three retries. SHA-256 mismatches stop the build.

Installation and local [release](tools/build/release.py) builds test Preboot. Releases build a trusted Git revision in isolation.
The ZIP contains three images, instructions, a manifest, SHA-256 sums and Native sources under `source/`.
Keep the separate report and ELFs for diagnostics.

| Command | Result |
|---|---|
| `.\build.cmd --player` | ARM startup to GOOD, then full application at `out/player/HM901RFW.IMG` |
| `.\build.cmd --player --native-base PATH` | Also test a delta and rollback from the exact previous full Native IMG |
| `.\build.cmd --native-install` | Three separate files under `out/native-install/` |
| `.\build.cmd --native-preboot` | Check installation, recovery and Native under `out/native-preboot/` without publishing |
| `.\build.cmd --release REV` | ZIP in `out/releases/` and evidence under the commit ID. Optional `--native-base PATH` |

Require exit code zero and a fresh `checks.json`. Check Git revision, versions, sizes and SHA-256.
The player report links to the matching ELF and test evidence. A base run also saves `delta.bin`.
Use only a delta matching the exact source version and CRC. Keep the full IMG for recovery.

## Installing by card

Back up player and card data. Charge the player and keep power stable. Place **one** verified
`HM901RFW.IMG` in the root of a writable FAT32 card. Check its SHA-256. For USB transfers identify
**HM901R SD**, check both volumes for competing files and safely eject both before restarting.

### First installation from Stock

1. Start from verified Stock with `out/native-install/Preboot-1.0/HM901RFW.IMG`.
   If Stock powers down before Preboot runs, start again with that card. Allow validation
   and mirror writes to finish. First installation resets the [OTA control sectors](src/sys/provision.h).
   Treat both application slots and staging space as replaceable.
2. Wait for two seconds of green, lights off and power release. Check that the installer is gone.
   There is no Bluetooth service yet. With power off, put `out/native-install/Native-2.0/HM901RFW.IMG`
   on the card. Release POWER and press again. Let the trial start and confirm.
3. Check removal of the file, number 1, expected CRC, slot A and GOOD with the controller.
   Restart without an update, check again and rebuild the music catalog. Check volume before
   connecting headphones. Stored settings can select 64/64. A blank settings area starts at zero.

### Updating an installed Native

Use the full application from `out/player/` on an installed Native system.
The FAT32 path works independently of the installed receiver.
Leave the card in place through startup and cleanup.
Check version, CRC, GOOD, slot and unchanged installation ID, then verify restart without the IMG.
After a write interruption, retry the same delivery. A failed trial falls back to the last GOOD. A previous compatible full application can also be
installed by card. Keep recovery Stock separate. For a first-install failure or a remaining file,
stop and verify the [installation stage](#first-installation-from-stock), card contents and power before retrying.
Rapid red flashes indicate an error. Check FAT after an interrupted deletion.

## Updating over Bluetooth

Charge the player, stop playback and check for competing card updates. Close other SPP clients.
USB power is optional. If the player is sharing storage, safely eject **both** volumes to resume the API.
For Player v1, run the following in the firmware directory. Read the [controller guide](tools/player/README.md#native-ota) before restarting.

```powershell
$player = '.\tools\player\client.py'
.\tools\python.cmd $player status
.\tools\python.cmd $player ota .\out\player\HM901RFW.IMG
# Only after the expected target reports staged
.\tools\python.cmd $player call REBOOT
```

Repeat the upload with the same package to resume. Use `call OTA_CANCEL` to discard the pending package.
If USB volumes reappear, safely eject them before running `status` again. Check GOOD, installation ID,
slot and CRC. On an uncertain restart inspect the player first. Never send another reset blindly.
If the player powered off, use POWER. For application recovery, boot from a FAT32 card with a known good compatible full IMG.

## Stock recovery

**Stock recovery destroys Native state.** Back up first. Use the same card precautions and only
the verified `out/native-install/Stock/HM901RFW.IMG`. Preboot trims physical sectors `[D000,71000)`
before rewriting the mirrors. Wait for Stock to start. If cleanup fails
or the IMG remains, remove it with power off before the next start. Verify a clean Stock restart.

The emulator does not cover the factory bootloader or mirror selection.
The [recovery tests](tests/native_preboot.py) cover interrupted writes on virtual storage. Physical recovery requires a hardware check.

## Playback and controls

Run `rebuild` once when switching to the metadata-only [library](tools/player/README.md#library-controls-and-measurements) and after changing music. Success clears the queue and saved position.
Run `library --verify-tracks` to cache the compressed stream and verify track records against the player.
`PLAY` takes inclusive ID ranges and retains repeated entries.
`GET_QUEUE` pages through the current playback order. Select an entry with `PLAY_INDEX` without reshuffling.
A committed queue continues after disconnect. [Startup settings](tools/player/api.py) control position, volume and automatic playback.
Cold starts and rate changes use silent I2S preroll. Same-rate transitions can keep I2S running. Long VBR MP3 seeks may land before or after the displayed position.
Use `call GET_DAC_MODE` to read the PCM mode. Use `call SET_DAC_MODE 0` for OS, `1` for 1× SRC or `2` for direct NOS.

For Bluetooth audio, select HM901R as the phone's media output. Pause or stop card playback to hear the phone. Resume card playback to switch back.

| Default control | Action |
|---|---|
| Volume wheel | One step per accepted movement, from 0 to 64 |
| Short INPUT / OUTPUT | Previous / next |
| Long INPUT / OUTPUT | Toggle USB DAC mode / cycle outputs |
| Short GAIN / CHARGE | Toggle gain / charging permission |
| Short POWER | Play or pause |

See [button mappings and HOLD settings](src/player/controls.inc).
Avoid service key combinations with POWER. Check the selected output before playback.

## Diagnostics

Use `diagnostics 0` for current RAM, `diagnostics 1` for the preceding warm boot and `diagnostics 2` for up to 32 saved faults.
Keep the raw files and JSON under `out/player/` private. They may contain registers and track identifiers.
Routine events stay in RAM. Exception capture requires RAM to survive reset. The next boot saves the retained fault
in the [journal](src/core/journal.c) at the end of eMMC.
Decode a capture offline with `.\journal.cmd --file PATH`. For source lines add `--build out/player/checks.json` and keep the matching IMG and ELF in the reported locations.

[Export battery history](tools/player/README.md#battery-history) over Bluetooth. `.\battery.cmd [CSV]` opens a local CSV or the latest log in `out/l1/`.

## Testing

[GitHub Actions](.github/workflows/native.yml) builds Release on pushes, pull requests and manual runs. `HM901RFW.IMG` requires installed Preboot ABI 2. Keep `native-source-<commit>.zip`, checks and ELF with it.
`.\build.cmd --player --tests basic` compiles, links and checks the package. Every [group](tests/native_preboot.py) includes this step once.
Choose topics together, e.g. `--tests history client`. See `build.cmd --help` for all names. Local checks write `out/check-player/checks.json` with seconds per group and leave the published IMG unchanged.
Add `boot` (default without `--tests`) to publish after GOOD. `integration` includes startup, playback, USB and A/B rollback. `full` and release builds always include all topics and integration.
`--tests seek` checks MP3 and AAC seek accuracy and PCM output on Windows x64. On branch pushes and pull requests, `--tests ci` skips only this group when Git confirms no [relevant files](tests/groups.py) changed. Tags and manual runs use full coverage.
Use `.\build.cmd --native-preboot` with `firmware/stock.img` for full tests including loader, installation, recovery and shared storage layout. Validate power, sound, charging, radio and physical recovery on hardware separately.
Optional boot profiling and migration tests require matching local images and ELF files from the builds being compared.

## Source layout

| Directory | Responsibility |
|---|---|
| [core](src/core/) | Vectors, scheduling, exceptions, crash journal and [RAM limits](src/core/core.ld) |
| [player](src/player/) | Foreground, [Player API](src/player/api.h), settings, queue, OTA staging and reports |
| [hardware](src/hardware/) | Input, HOLD, power, I2C1, gauge and volume hardware |
| [audio](src/audio/) and [decoders](src/decoders/) | File probing, playback, PCM output, format support and worker code |
| [storage](src/storage/), [media](src/media/) and [library](src/library/) | SD/eMMC, FatFs helpers, metadata and persisted catalog |
| [bluetooth](src/bluetooth/) and [usb](src/usb/) | Radio, binary SPP and exclusive mass storage |
| [sys](src/sys/) | Native preboot, [slot selection and recovery](src/sys/full_boot.h) |
| [build](tools/build/), [emulator](emulator/) and [tests](tests/) | PC tools and verification |

Implementation fragments (`.inc`) share private state with their owning C file. Keep upstream codec sources separate from their local adapters.
