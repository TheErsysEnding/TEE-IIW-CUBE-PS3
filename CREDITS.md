# Credits

## HarissaCube

TEE IIW CUBE is a port of **HarissaCube**, the GameCube and Wii emulator for the Xbox 360 by **Mohamed Aymen**
(https://github.com/kernel64/HarissaCube, GPL-2.0-only). Nearly everything in `core/` comes from there: the processor and its
recompiler, the hardware of both consoles, the graphics commands, the sound programs, the disc formats and the Wii's
system functions. Files in `core/` that were changed for the PS3 say so at the top.

## The PS3 version

The settings for games of all regions (`core/system/cx_region*`, `cx_profile*`) and parts of the Wii MotionPlus code come from
HarissaCube 0.2.1 by Mohamed Aymen and were changed for the PS3.

By **TheErsysEnding**, 100% vibecoded with Claude Code: `platform/ps3/`, the second stage of the recompiler
(`core/jit/cx_jit_t2.*`), the sound effects of the Wii as native code (`core/system/cx_hle_axfx.*`), and the changes in
`core/`.

It is built with **ps3toolchain** and **PSL1GHT** by the ps3dev community (https://github.com/ps3dev).

## What HarissaCube says about its sources

HarissaCube was written for the Xbox 360 after studying this emulator:

- **Dolphin** — the Dolphin Emulator Project, GPL-2.0-or-later (https://github.com/dolphin-emu/dolphin).
  Much of HarissaCube's knowledge of the GameCube and the Wii comes from it, ported and rewritten
  for the Xbox 360:
  - the Gekko CPU's behaviour: floating point (25-bit rounding, fused multiply-add, NaN rules,
    reciprocal estimate tables, conversions), paired singles and quantized loads and stores,
    special registers, exceptions;
  - the hardware: the boot without IPL (registers and low memory as the IPL leaves them, the
    apploader), the processor, video, serial, expansion, DVD, audio and DSP interfaces, the command
    processor, pixel engine, gather pipe, command stream and vertex formats, the DSP microcode
    protocols (AX, Zelda, card, init) and the microcode list;
  - the graphics rules used by the renderer (TEV, lighting, fog, copies, z freeze, logic
    operations as blending, depth handling), checked against Dolphin's software renderer;
  - the Wii: disc partitions, the boot, IPC and the IOS devices (DI, FS, ES, STM), the Bluetooth
    adapter and the Wii Remotes (HID reports, Nunchuk, Classic Controller, MotionPlus, IR camera,
    speaker), the AX Wii microcode; the extensions' encryption tables, the MotionPlus challenge
    answers and the WiiConnect24 default files are Dolphin's data;
  - the disc image formats (RVZ, GCZ, CISO) and the disc padding generator (CC0), written from
    Dolphin's descriptions;
  - the replacement IPL fonts (`data/sys`, generated from Droid Sans, Apache 2.0) are Dolphin's
    data files;
  - the "Force 30 FPS" codes of the 30 FPS mode come from Dolphin's game settings.
- **Harissa64** — Mohamed Aymen (https://github.com/kernel64/Harissa64), same author: PNG decoding, the
  PowerPC instruction encoder of the recompiler and the portable helpers (`core/common/`).

## Libraries and fonts

- **zlib 1.3.1** (inflate, CRC-32, adler32) — Jean-loup Gailly and Mark Adler, zlib license
  (`third_party/zlib/LICENSE`, unmodified).
- **Zstandard 1.5.6** (decompression only) — Meta Platforms, BSD license
  (`third_party/zstd/LICENSE`, unmodified).
- **Rubik** (letters of the menu) — The Rubik Project Authors, SIL Open Font License 1.1
  (https://github.com/googlefonts/rubik).
- **font8x8** (8x8 bitmap font) — Daniel Hepper, public domain (https://github.com/dhepper/font8x8).

The licences are in [THIRD_PARTY_NOTICES.txt](THIRD_PARTY_NOTICES.txt).
