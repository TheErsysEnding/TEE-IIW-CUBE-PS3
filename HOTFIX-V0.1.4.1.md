# Hotfix V0.1.4.1: work in progress

**Not released, and not finished.** This branch is V0.1.4 plus the changes below. The code in this exact state builds, but it
has never run on a console. An earlier build of the same hotfix has, and the measurements below come from that one.
This page says what was wrong, what was changed, and what is left to do, so that anybody can go on from here.

## What was wrong in V0.1.4

| What the player notices | Cause | Where |
|---|---|---|
| A ticking noise, about three times a second | See 1 | `platform/ps3/ps3_audio.cpp` |
| The pitch drops when a game slows down | See 2 | `platform/ps3/ps3_audio.cpp` |
| Mario Kart Wii drops frames in a race, most of all at the first start after an update | See 3 | `core/jit/cx_jit_t2.cpp`, `core/jit/cx_jit.cpp`, `platform/ps3/main.cpp` |
| START+SELECT can end the game instead of opening the pause menu | See 4 | `pause_game()` in `platform/ps3/main.cpp` |

1. **Ticking.** The sound ring has 16384 frames and is read in blocks of 256. From the second game of a program start on, reading
   began at a place that is no multiple of 256, so once per turn of the ring (every 0.341 s) a block was read past its end.
   V0.1.2 and V0.1.3 have the same fault. The first game after the start of the emulator is not affected, so **leaving the
   emulator completely between two games avoids it**.
2. **Pitch.** When little sound was in store, the old output stretched it by up to 12 %.
3. **Dropped frames.** The second stage of the recompiler watches the game, and makes long pieces of code (traces) while it runs.
   V0.1.4 did much of that in the middle of a field, also in fields that had no time for it.
4. **Pause menu.** The menu needs 4 MB. Mario Kart Wii can leave less than that, and `pause_game()` then took "leave the game" as the
   answer. Progress that was not saved was lost. This was found by reading the code and the free memory in the logs.
   It has not been provoked on a console yet.

## What was changed

**Sound** (`ps3_audio.cpp`)

- Every game begins at a multiple of 256 frames.
- Up to six blocks are written in advance. A block without enough data is only a stopgap and is made anew until it is fetched.
- When little is in store, a fitting piece is heard twice. The pitch only moves by -0.8 % to +0.4 %.
- `ps3_audio_hush()` lets the sound end without an echo when the game is paused or left.

**Learning at the end of a field** (`main.cpp`, `cx_jit.cpp`, `cx_jit_t2.cpp`)

- `limit_speed()` calls `learn_more()` in the time that a field leaves over, before it sleeps.
- `cx_jit_t2_time()` says how much time there is, and `cx_jit_t2_left_us()` how much of it is left.
- What is to become a trace waits in a ring of 32 places. `cx_jit_t2_spend()` makes traces from it as long as there is time. When the
  game hardly has any to spare, one or two are made in every field all the same, because it only gets faster with them.
- `CxJit::t2Later` switches this on. It is off by default, so the other platforms do not change.

**Small ones**

- Recompiler: `may_alias()` compares addresses modulo 0x40000000, a rule about the loader of the floating point registers was too
  generous, and blocks that are treated specially do not become part of a trace.
- Without memory for the pause menu the game goes on. The PS button still leaves it.
- 3 MB of tables that only the tests of the developers use are taken when they are needed (`cx_dsp_ax.cpp`, `cx_recomp.cpp`).
  Every game has that much more memory now.

## Measured on a console

With the **earlier build**, on a PS3 with its normal clock (RSX 500/650 MHz). Mario Kart Wii, Grand Prix, the part with
the races (fields 2300 to 9000). A field is too slow when it takes more than 16.7 ms.

| Version | First start: average | Too slow | Second start: average | Too slow |
|---|---|---|---|---|
| V0.1.1 | 10.76 ms | 28 | 10.10 ms | 13 |
| V0.1.4 | 10.77 ms | 112 | 9.66 ms | 75 |
| Hotfix, earlier build | 9.13 ms | 15 | 7.83 ms | 1 |

- Ticking: in recordings of the second game, V0.1.4 has 5361 jumps in the sound, the hotfix 0. Also checked with New Super
  Mario Bros. Wii.
- New Super Mario Bros. Wii (two starts) and four players in Mario Kart Wii (three starts) ran to the end without an error.
  The speed with four players has not been compared with V0.1.4.

## Changed after that, and not yet run on a console

A review of the earlier build found these. They are repaired in this branch:

- `cx_jit_t2_spend()`: one long stop, for example by the hard disk, was taken for the usual time of a trace. Learning could then
  stand still for a long time.
- `cx_jit_t2.cpp`: a round of watching could get a quota of 0 and never end. Old trace numbers could be written behind the end
  of a table while sorting. The time base is read again when its lower half is 0.
- `ps3_audio.cpp`: a read of four floats behind the end of the ring, an echo in the pause menu, a thread that is late by a
  whole turn of the blocks, and the order of two reads when a game begins.
- The pause menu and the 3 MB.

On a PC, the sound output passes its test, also with the address sanitizer, and the recompiler calculates the same as its
first stage alone, bit for bit, in the scenes that were compared.

The review was stopped before its end: nobody has checked its findings about the learning a second time, and there was no last look at
the whole.

## What is left to do

1. Build it ([BUILDING.md](BUILDING.md)) and run it on a console.
2. Mario Kart Wii: a first start (delete `USRDIR/learned/` of the emulator before) and a second one. Compare with the table.
3. Two games one after the other without leaving the emulator, and listen for the ticking in the second one.
4. Mario Kart Wii: play for some minutes, then START+SELECT. The menu has to come. If the game just goes on, there is still not
   enough memory for it.
5. Pause and go on, leave a game, start the next one: no echo, no noise.
6. Super Mario Galaxy: a first and a second start. No build of the hotfix has run it yet.
7. Six games in a row, Wii and GameCube mixed.
8. When all of that is good: put the date into [CHANGELOG.md](CHANGELOG.md), and make the release.

## Good to know when you go on

- The Makefile does not know which files use which header: `make clean` after a change in a header.
- Always compare a **first** start as well as a second one. The files in `USRDIR/learned/` make a big difference.
- Always check the sound in the second game too. In the first one the ticking cannot be heard.
- `USRDIR/harissacube.log` is written anew at every start of the emulator. Copy it before the next one.
- Writing to the hard disk stops the whole program for 40 to 90 ms. Nothing should be written during a race.
- The system empties a block of sound after it has been played. Whoever records what was played has to keep a copy.

## Not part of this hotfix

- GameCube games that do not save: Luigi's Mansion, Pikmin, Pokémon XD and Phantasy Star Online have been reported. The
  cause is not known.
- HEN: not tested by us. One report says that games freeze or do not start.
