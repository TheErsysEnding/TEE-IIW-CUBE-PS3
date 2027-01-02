# What is left to do

State of 2 January 2027. V0.1.4.1 is the newest release. This page is for everybody who wants to go on working on it: what
players have reported, what is known about the causes, and what to try next. The most important things come first.

| Branch | What is in it |
|---|---|
| `main` | The released version, V0.1.4.1 |
| [`v0.1.5-dev`](https://github.com/TheErsysEnding/TEE-IIW-CUBE-PS3/tree/v0.1.5-dev) | V0.1.4.1 and what is ready for V0.1.5. It builds, but this exact state **has never run on a console** |

## 1. HEN: games freeze or crash soon after they start

Reports: [#2](https://github.com/TheErsysEnding/TEE-IIW-CUBE-PS3/issues/2), [#5](https://github.com/TheErsysEnding/TEE-IIW-CUBE-PS3/issues/5),
and comments under the video.

**Cause:** up to V0.1.4.1 the recompiler gets its memory from PS3MAPI call 0x0033 ("process page allocate"). PS3HEN gives these pages back to
the system right after it has handed them out, while the emulator still uses them. Sooner or later something else is written
over the code of the game. This can be seen in the source of PS3HEN. *liujiny* found the same on a console, changed PS3HEN, and
Luigi's Mansion then ran without a freeze (see the comment in #2).

**Ready in `v0.1.5-dev`:** the recompiler uses a part of the emulator's own program for its code instead (`text_open()` in
`platform/ps3/ps3_jit.cpp`, `.jit_text` in `lv2_jit.ld`). It does not need that call any more. On DEX 4.93 it is as fast as before.

**To do**

- [ ] Try `v0.1.5-dev` on a console with HEN, and on CFW Evilnat 4.91 to 4.93 (CEX).
- [ ] If a firmware does not let the program write to that part, the recompiler cannot work that way. The log says which way was taken.
- [ ] Do not use *Self-test* in the settings of V0.1.4.1 or older on HEN.

## 2. GameCube games that do not save

Reports: Phantasy Star Online ([#1](https://github.com/TheErsysEnding/TEE-IIW-CUBE-PS3/issues/1)), Luigi's Mansion, Pikmin and Pokémon XD
([#3](https://github.com/TheErsysEnding/TEE-IIW-CUBE-PS3/issues/3)), Sonic Heroes ([#4](https://github.com/TheErsysEnding/TEE-IIW-CUBE-PS3/issues/4)). With so many games there is probably
**one common cause. It is not known yet.**

**Already checked without finding it:** the memory card itself (`core/hw/cx_memcard.cpp`), the EXI bus with its interrupts, and the
start of a GameCube game. My own test discs write, read and erase a card correctly, on a PC and on a PS3, also under load.

**To do**

- [ ] Get `harissacube.log` and the exact words on the screen from somebody whose game does not save.
- [ ] Delete or rename `MemoryCardA.raw` and let the game format a new card. Does that change anything?
- [ ] Try `v0.1.5-dev`: its log has `[card]` lines that say what the game does with the card. Some real faults near this are
      repaired there, too (see 5). Nobody knows yet whether they are the cause.
- [ ] In `v0.1.5-dev`, *Settings > Processor* has a careful recompiler and the interpreter. If the game saves with one of
      these, the fault is in the recompiler.
- [ ] What my test discs do not do: a card thread of low priority that sleeps in a queue, 64-bit helper functions, lazy switching of the
      floating point registers, and nested interrupts.

Please do not post your `MemoryCardA.raw`. Phantasy Star Online may keep login data in it.

## 3. Eternal Darkness or F-Zero GX: about 20 FPS

A player wrote under the [video](https://www.youtube.com/watch?v=IMXV3NBWHqQ): "i've tested, it gets around 20 fps". The comment is
an answer to two others, which ask for F-Zero GX and for Eternal Darkness, so it may mean either. Probably it is Eternal Darkness.
It has not been measured here. Region, version and firmware are not known.

For comparison, [HarissaCube](https://github.com/kernel64/HarissaCube) 0.2.2 on the Xbox 360: F-Zero GX (USA) runs its races at about 81 %, Eternal
Darkness (Europe) can be played from a new game.

**To do**

- [ ] Ask which game it is, with region, version of the emulator, firmware and the place in the game.
- [ ] Was it the first start? Compare with the second one: the emulator learns a game while it runs.
- [ ] Look into the log: does it say "with the JIT, fast memory"? Without the recompiler every game is far too slow.
- [ ] Find out what takes the time: the processor of the game, its graphics, or its sound.
- [ ] **F-Zero GX, a good place to begin:** its settings have `fprf` on (`core/system/cx_profile.cpp`), because the game looks at the
      result flags of floating point instructions. With it `fp_ok()` in `core/jit/cx_jit_t2.cpp` says no, so the fast second stage of the
      recompiler leaves out everything with floating point. Teach it to keep these flags, or to work them out only when
      the game reads them. This comes from reading the code. How much it brings has not been measured. Eternal Darkness is not affected.
- [ ] The newer HarissaCube has work on F-Zero GX and on loops of single GameCube games. What of it helps on the PS3?

## 4. Sonic Heroes: wrong textures

Report: [#4](https://github.com/TheErsysEnding/TEE-IIW-CUBE-PS3/issues/4), with V0.1.4.1. In the picture, the two halves of the road do not fit
together: one is far too bright, the other nearly black.

**To do**

- [ ] Set *Settings > Drawing* to *Software*. If the picture is right then, the fault is in the part for the RSX
      (`platform/ps3/ps3_gx*`, `platform/ps3/spu/gxs_*`). If not, it is in `core/gx`.
- [ ] Look at the same place in Dolphin: which texture stages, which alpha and which second texture coordinates does the road use?

## 5. V0.1.5: what is ready, and what has to be tested

In `v0.1.5-dev`, on top of V0.1.4.1:

- Code memory in the program itself (see 1).
- The menu is drawn in the real resolution of the TV, with sharp letters, and has quiet sounds.
- *Game language* in the settings. The default is the language of the console.
- HOME menu of Super Mario Galaxy at full speed (1 or 2 pictures per second before). "Wii Menu" leads back to the library.
- GameCube games can restart themselves.
- GameCube: more sound memory for games that expect it, one more command of the sound chip, and a damaged memory card file is
  kept instead of overwritten.
- RVZ files that were made from NKit files, films with restart marks, settings for games of all regions, and a first version of
  Wii MotionPlus that has not been tried with a real game.

**Checked:** it builds. On a PC, the recompiler calculates the same with and without its second stage, bit for bit, in four
scenes of Mario Kart Wii, and the sound output passes its test. Earlier builds of V0.1.5 have run on DEX 4.93, six games in a row.

**To do before a release**

- [ ] Mario Kart Wii, New Super Mario Bros. Wii and Super Mario Galaxy: a first start (without `USRDIR/learned/`) and a second one.
- [ ] Several games in a row without leaving the emulator, Wii and GameCube mixed, and listen to the sound in the second one.
- [ ] START+SELECT in Mario Kart Wii after some minutes, going on, leaving.
- [ ] Install it over a used V0.1.4.1: saves, settings and what was learned have to stay.
- [ ] HEN and CEX (see 1), and the change of the game language.
- [ ] README and COMPATIBILITY: HEN, game language, HOME menu, menu sounds, MotionPlus, careful recompiler, `[card]` lines.

## 6. V0.1.4.1: not confirmed yet

The [notes on the hotfix](https://github.com/TheErsysEnding/TEE-IIW-CUBE-PS3/blob/42c7141/HOTFIX-V0.1.4.1.md) list tests that were open before the release. Whoever has done one of them, please tell:
ticking in the second game, START+SELECT in Mario Kart Wii after some minutes, Super Mario Galaxy, six games in a row.

## 7. What players ask for

| Wish | State |
|---|---|
| Language of the games | Ready in `v0.1.5-dev` |
| Playing without motion controls | Possible: *Controls*, choose *With Nunchuk* or *Classic Controller* if the game supports it. Shaking is on a button |
| Changing single buttons | Not there |
| A real Wii Remote | Not there |
| Changing the background of the menu | Not there |
| Games from a USB stick | Possible: `ROMS/WII` and `ROMS/GameCube` on the stick |

Asked for as tests: F-Zero GX, Eternal Darkness, Mario Party, Sonic Colors, Punch-Out!!, Wii Sports, Godzilla: Unleashed, Inazuma Eleven
Strikers. None of them has been tested here.

## Good to know when you go on

- [BUILDING.md](BUILDING.md) says how to build it. `make clean` after a change in a header.
- Always compare a first **and** a second start of a game. The files in `USRDIR/learned/` make a big difference.
- Always check the second game of a session too. Some faults only show there.
- `USRDIR/harissacube.log` is written anew at every start of the emulator. Copy it before the next one.
- Writing to the hard disk stops the whole program for 40 to 90 ms. Nothing should be written while a game is busy.
- Test on a console with its normal clock. RPCS3 is only good enough for the menu.
- No keys, no games and no code from Nintendo's or Sony's SDK in this repository.
