# HiFiMAN HM901R Native

Native is open-source custom firmware written from scratch in C for the HiFiMAN HM901R Cortex-M3.

The factory firmware is closed-source. Native replaces it completely so you can read how the hardware works,
change how the player behaves, and add or remove features on your own terms. The features built into Native exist
to explore and unlock everything the player's hardware can do.

## What Native brings to the player

- **Open, modular C codebase** — full control over playback, hardware, power, storage, Bluetooth and controls, with PC emulation and automated tests for safe experimentation.
- **Audio pipeline and DAC modes** — local file decoding and playback with silent I2S preroll, seamless same-rate transitions, seeking, and selectable PCM modes (OS, 1× SRC, direct NOS).
- **Safe A/B updates and recovery** — Native Preboot manages confirmed A/B application slots, trial boots with automatic rollback, FAT32 card updates, and a Stock recovery path.
- **Remote control and library API** — [Player API v1](src/player/api.h) over binary Bluetooth SPP with a metadata-only music catalog, queue management, startup settings and a [Windows controller](tools/player/README.md).
- **Bluetooth audio and USB** — switch between phone media audio and card playback, toggle USB DAC mode, and expose SD/eMMC over USB mass storage.
- **Hardware controls and power** — configurable button mappings, HOLD behavior, gain and charging control, and persistent battery history export.
- **Diagnostics and crash journal** — RAM event traces and exception capture retained across reset and saved to eMMC for offline source-line decoding.

## Getting started

To move from verified Stock to Native without installing a compiler or build tools:

1. Open the **[Preboot Web Patcher](https://linnod.github.io/HM901R-Native/)**.
2. Drop your own verified Stock `HM901RFW.IMG` to build `Preboot 1.0` locally in the browser (nothing is uploaded).
3. Download the latest tested Native `HM901RFW.IMG` from the **[latest pre-release](https://github.com/Linnod/HM901R-Native/releases/tag/latest)**.
4. Follow the card installation steps in [INSTALL.md](INSTALL.md#first-installation-from-stock) to flash Preboot and then Native.

## Documentation

| Guide | Contents |
|---|---|
| [INSTALL.md](INSTALL.md) | Card installation, Bluetooth OTA, Stock recovery, playback, controls and diagnostics |
| [BUILDING.md](BUILDING.md) | Building on Windows, Preboot patch recipe, testing and source layout |
| [tools/player/README.md](tools/player/README.md) | Windows Bluetooth controller, library, OTA and battery history |

## License

Project code is [GPL-2.0-or-later](LICENSE). See [LICENSES/decoders.md](LICENSES/decoders.md) for scope and third-party decoder notices.
Factory Stock images are not included or distributed in this repository.
