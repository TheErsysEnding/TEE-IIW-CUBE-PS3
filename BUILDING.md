# Building TEE IIW CUBE

## What you need

- Linux. WSL2 on Windows works.
- [ps3toolchain](https://github.com/ps3dev/ps3toolchain) with the PPU and the SPU compiler
- [PSL1GHT](https://github.com/ps3dev/PSL1GHT), which comes with it

The releases are made with ps3toolchain f8e8abc (GCC 7.2.0) and PSL1GHT eca3f99. Nothing of Sony's SDK is used.

## Build

```sh
export PS3DEV=/usr/local/ps3dev
cd platform/ps3
make -j$(nproc)
```

| Result | What it is |
|---|---|
| `harissacube_ps3.pkg` | The package in the releases |
| `harissacube_ps3.gnpdrm.pkg` | The same, finalized. It is not used |
| `harissacube_ps3.self` | The program alone |

The Makefile does not know which files use which header. After a change in a header: `make clean`.

## In RPCS3

RPCS3 cannot give a program memory for code the way a console does. `make RPCS3_JIT=1` makes a version that runs there, and
only there. It is good enough to look at the menu. Speed can only be judged on a console.

## Where is what

| Folder | What is in it |
|---|---|
| `core/` | The emulator, shared with the Xbox 360 version. `core/jit` is the recompiler; `cx_jit_t2.*` is its second stage, which is only used on the PS3 |
| `platform/ps3/` | The PS3 side: start, menu, controller, sound, and drawing on the RSX |
| `platform/ps3/spu/` | Programs for the SPEs: graphics commands, textures, vertices, sound, films |
| `third_party/` | zlib and Zstandard, both unchanged |
| `data/sys/` | Replacement fonts for GameCube games |
| `tools/` | Programs that wrote some of the source files |

`platform/ps3/ps3_font.cpp` holds the letters of the menu as outlines. `tools/font.html` finds them in a browser and
`tools/mkfont.py` packs them. `tools/clicks.py` makes the sounds of the menu, `platform/ps3/ps3_clicks.cpp`, out of numbers.
