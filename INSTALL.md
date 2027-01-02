# Installing and using HM901R Native

[Native Preboot 1.1 and Native 2.0 each use package 2](tools/build/versions.py). Loader ABI 2 and Player API v1 are independent.
Match the application number **and CRC** to the intended build. Verify the SHA-256 of each complete package.
A version alone cannot identify a release. Keep the last working full IMG, ELF and test report separately.

## Installing by card

Back up player and card data. Charge the player and keep power stable. Place **one** verified
`HM901RFW.IMG` in the root of a writable FAT32 card. Check its SHA-256. For USB transfers identify
**HM901R SD**, check both volumes for competing files and safely eject both before restarting.

### First installation from Stock

> **Important:** Installer is only for switching from Stock to Native. It cannot update an existing Native installation. Use `Native-<Native>.zip` for updates.

Use a writable FAT32 card. A 4–32 GB microSDHC card is recommended. The combined Installer also works with a 2 GB SDSC card formatted as FAT32. Check the format first. Small cards often use FAT16. Formatting erases the card.

1. Extract the single `HM901RFW.IMG` from `Installer-<Preboot>-<Native>.zip` in the [latest pre-release](https://github.com/Linnod/HM901R-Native/releases/tag/latest). The extracted file must be exactly 1,048,580 bytes. Keep your original Stock image separately for recovery.
2. With the player off, insert the card with that IMG in its root and power on. Leave the card in place. If Stock powers down before Preboot runs, turn it on again with the same card. The installer includes the full application even if Stock has removed the card file.
3. Preboot flashes green during validation and alternates red and green while writing. Two green holds of about two seconds can appear continuous. Wait for Native to start and finish card cleanup. Rapid red flashes indicate an error.
4. Use the [controller](tools/player/README.md#native-ota) to check the release CRC, slot A and GOOD. Confirm the file is gone and restart without an update. Rebuild the library and check volume before connecting headphones. Stored settings can select 64/64.

### Two-step installation

For a local two-step installation, use a FAT32 microSDHC card and [build the installation files](BUILDING.md#building-on-windows) with `build.cmd --native-install` and your verified Stock image.

1. Install the full Stock-compatible Preboot image from `out/native-install/Preboot-1.1/`. The compact Preboot ZIP cannot start from Stock. If Stock powers down first, turn it on again with the same card.
2. After two seconds of green and power-off, check that the installer is gone. Copy the full Native IMG from the matching Native ZIP or `out/native-install/Native-2.0/`. Power on, let Native start and verify GOOD as above.

### Updating an installed Native

Extract one IMG from the matching ZIP. Choose `Native-<Native>.zip` for the application. Use `Preboot-<Preboot>.zip` only for a loader with compact update support, such as the one installed by the combined Installer. The two-step loader `380A1F30` rejects the short IMG. Check the latest `loader` field with [diagnostics 4](#diagnostics). The installation ID and version name alone cannot identify the running loader.

When replacing Preboot by card, leave the card in place through restart. The running Preboot
removes the installer after verifying both copies and before resetting. If the IMG remains,
the installed Preboot can validate and remove it on startup. A long red light followed by
three red flashes signals failed cleanup. Check the card with the player powered off.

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

**Stock recovery removes Native and its application slots.** Back up first. Battery history lives outside the trimmed area and can persist across reinstallations. See [battery history](tools/player/README.md#battery-history).
Use the same card precautions and your original Stock IMG verified against the [manifest](firmware/manifest.toml), or `out/native-install/Stock/HM901RFW.IMG`. Preboot trims physical sectors `[D000,71000)`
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
Preboot saves successful stages and failures to eMMC independently of Native. Over Bluetooth, use
`diagnostics 4` for the latest boot, `diagnostics 5` for the latest error and `diagnostics 6` for history.
Routine Native session events stay in RAM. Native exception capture requires RAM to survive reset. The next boot saves the retained fault
in the [journal](src/core/journal.c) at the end of eMMC.
Decode a capture offline with `.\journal.cmd --file PATH`. For source lines add `--build out/player/checks.json` and keep the matching IMG and ELF in the reported locations.

[Export battery history](tools/player/README.md#battery-history) over Bluetooth. `.\battery.cmd [CSV]` opens a local CSV or the latest log in `out/l1/`.
