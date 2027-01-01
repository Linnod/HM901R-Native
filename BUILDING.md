# Building and testing HM901R Native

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

## Preboot patch recipe

The [Preboot Web Patcher](https://linnod.github.io/HM901R-Native/) applies `docs/preboot-patch.json` to a user-provided Stock image in the browser.
After changing `src/sys/recovery.c`, `src/sys/native_preboot.ld`, `tools/build/ota.py`, `tools/build/versions.py` or `firmware/manifest.toml`, regenerate the recipe locally:

```powershell
.\tools\python.cmd -B -I -u -X utf8 tools\build\preboot_patch.py --stock firmware\stock.img
```

Run `.\tools\python.cmd -B -I -u -X utf8 tools\build\preboot_patch.py --check` to verify the committed recipe matches the current sources without `stock.img`.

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
