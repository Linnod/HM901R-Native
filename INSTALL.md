# Installing and using HM901R Native

[Native Preboot 1.0 uses package 1 and Native 2.0 uses package 2](tools/build/versions.py). Loader ABI 2 and Player API v1 are independent.
Match the application number **and CRC** to the intended build. Verify the SHA-256 of each complete package.
A version alone cannot identify a release. Keep the last working full IMG, ELF and test report separately.

## Installing by card

Back up player and card data. Charge the player and keep power stable. Place **one** verified
`HM901RFW.IMG` in the root of a writable FAT32 card. Check its SHA-256. For USB transfers identify
**HM901R SD**, check both volumes for competing files and safely eject both before restarting.

### First installation from Stock

**Use a writable 4–32 GB microSDHC card formatted as FAT32 for both steps.**
Preboot also supports microSDXC formatted as FAT32. It cannot read an installer from exFAT
or from a standard-capacity microSD card (SDSC, 2 GB or less), even if Stock can read it.
Formatting an SDSC card as FAT32 does not change its addressing mode.

If you do not want to build locally, generate `Preboot-1.0/HM901RFW.IMG` from your verified Stock image
in the browser with the [Preboot Web Patcher](https://linnod.github.io/HM901R-Native/).

1. **Install Preboot.** From verified Stock, copy `out/native-install/Preboot-1.0/HM901RFW.IMG`
   to the card root, insert the card and turn on the player.
   If Stock powers down before Preboot runs, start again with that card. Allow validation
   and mirror writes to finish. First installation resets the [OTA control sectors](src/sys/provision.h).
   Treat both application slots and staging space as replaceable.
   Wait for two seconds of green followed by lights off. Release POWER and check that the
   installer is gone. Preboot has no USB file transfer or Bluetooth service.
2. **Install Native.** With power off, copy `out/native-install/Native-2.0/HM901RFW.IMG`
   to the card root, reinsert the card and press POWER. Let the trial start and confirm.
3. Check removal of the file, number 1, expected CRC, slot A and GOOD with the controller.
   Restart without an update, check again and rebuild the music catalog. Check volume before
   connecting headphones. Stored settings can select 64/64. A blank settings area starts at zero.

**If you started with an SDSC card** and missed the green signal or found the installer
still on the card, Preboot may already be installed. Once the player is off, try step 2
with the full Native image on a FAT32 microSDHC card. Preboot can finish initial setup
if both copies are intact. If Stock still starts, repeat step 1 with the microSDHC card.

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
