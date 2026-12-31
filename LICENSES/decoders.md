# Native licensing and third-party notices

## Project code

Copyright (C) 2026 HM901R contributors.

You may redistribute and modify the project code under the [GNU General Public License](../LICENSE)
as published by the Free Software Foundation, either version 2 or, at your option, any later version
(`GPL-2.0-or-later`). This includes the Native firmware, original decoders, adapters, tools and tests
written for this project. The software is provided without any warranty, including the implied
warranties of merchantability and fitness for a particular purpose.

Third-party code retains its own terms and notices. No rights to factory firmware are granted.
Decoder paths below start at [src/decoders](../src/decoders/).

The comparison sources are [Rockbox at 7bb5714431be](https://github.com/Rockbox/rockbox/tree/7bb5714431be1baa3e4b7311fdd1620bef99cda1/lib/rbcodec/codecs)
and [AOSP Tremor at 43db9a826782](https://github.com/aosp-mirror/platform_external_tremor/tree/43db9a8267823d7a8c46d7b8aafb43c0ad41173c/Tremor).
Changed vendor files carry dated HM901R notices. The version numbers below are
minimum versions wherever the original grant permits later versions.

## MP3

[libmad 0.15.1b](../src/decoders/mp3/libmad/README.rockbox) is the Layer III subset from Rockbox.
Copyright (C) 2000–2004 Underbit Technologies, Inc. It is distributed under
[GPL 2](../src/decoders/mp3/libmad/COPYING) or later. Keep the
[copyright notice](../src/decoders/mp3/libmad/COPYRIGHT) and
[credits](../src/decoders/mp3/libmad/CREDITS) with the sources.

## AAC

[Rockbox libfaad](../src/decoders/aac/libfaad/README.rockbox) supplies the fixed-point FAAD2 AAC-LC
decoder. Copyright (C) 2003–2004 M. Bakker, Ahead Software AG. The imported source headers grant
[GPL 2](../src/decoders/aac/libfaad/COPYING) or later. The generated Rockbox `faad_config.h`
is included with this port. Keep the original file notices. The transform routines shared
with [WMA](#wma) retain the licenses listed below.

## APE

[libdemac](../src/decoders/ape/libdemac/) comes from Rockbox `demac/libdemac`.
Copyright (c) 2007 Dave Chapman. The range decoder in `entropy.c` also includes work
by Michael Schindler, copyright (c) 1997–2000. Both are under
[GNU GPL version 2](../LICENSE) or later.

## WMA

The Rockbox WMA decoder uses code from several projects. Preserve the individual
licenses, including the LGPL terms for the FFmpeg-derived portions.

| Files under [wma](../src/decoders/wma/) | Terms |
| --- | --- |
| `libwma/wmafixed.c`, `libwma/wmafixed.h`, `lib/mdct_lookup.c` | [GPL 2](../LICENSE) or later |
| `libwma/wmadec.h`, `libwma/wmadeci.c`, `lib/fft.h`, `lib/mdct.c`, `lib/mdct.h` | [GNU Library GPL 2](LGPL-2.0.txt) or later |
| `libwma/wmadata.h`, `lib/ffmpeg_bitstream.c`, `lib/ffmpeg_get_bits.h`, `lib/fft-ffmpeg.c` | [GNU Lesser GPL 2.1](LGPL-2.1.txt) or later |
| `lib/codeclib_misc.h`, `lib/mdct_lookup.h` | [Xiph Tremor BSD terms](../src/decoders/ogg/tremor/COPYING) |

The original notices credit Michael Giacomelli, the FFmpeg Project, Fabrice Bellard,
Michael Niedermayer, Loren Merritt, Dave Hooper, Mohamed Tarek and the Xiph.Org Foundation.
The Rockbox reference directories are `libwma` and `lib`.
The port uses the fixed-point types in [fft.h](../src/decoders/wma/lib/fft.h) and a
[Native parameter block](../src/decoders/wma/shim/codecs/libasf/asf.h) shared by the two cores.

## ALAC

The Rockbox [libalac port](https://github.com/Rockbox/rockbox/blob/7bb5714431be1baa3e4b7311fdd1620bef99cda1/lib/rbcodec/codecs/libalac/README.rockbox)
includes `alac/libalac/alac.c` and `alac/libalac/decomp.h`. Copyright (c) 2005
David Hammerton. The complete [MIT permission notice and disclaimer](../src/decoders/alac/libalac/alac.c)
are at the beginning of the decoder source. Include them with copies of the software.

## Ogg Vorbis

[Ogg Tremor](../src/decoders/ogg/tremor/) uses the AOSP low-memory implementation.
Copyright (c) 2002 Xiph.org Foundation. Individual source headers also credit
1994–2002 and 1994–2003. Reproduce the full [BSD notice, conditions and disclaimer](../src/decoders/ogg/tremor/COPYING)
in materials accompanying binaries. The same notice covers the two Tremor headers in WMA.

## Build dependencies

The [FatFs build](../tools/diagnostics/fatfs.py) uses R0.16 and two patches by ChaN.
Keep the FatFs copyright, distribution condition and disclaimer in the source files.
The companion archive includes the five upstream files and both patches in `FatFs/`.

The pinned [Zig toolchain](../tools/build/compiler.py) links compiler runtime routines.
Retain the [Zig MIT notice](Zig-MIT.txt) with the distribution.

## Scope of redistribution

For the Native application, provide the corresponding sources, interface files
and build scripts alongside the binary. The LGPL components can be rebuilt and
linked into the WMA and AAC workers using [the Native builder](../tools/build/native_core.py).
See [build instructions](../README.md#building-on-windows).
