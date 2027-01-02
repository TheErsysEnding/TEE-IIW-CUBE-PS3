# TEE IIW CUBE

A Wii and GameCube emulator for the PlayStation 3, with motion controls on the DualShock 3 and SIXAXIS.

It is based on [HarissaCube](https://github.com/kernel64/HarissaCube), Mohamed Aymen's emulator for the Xbox 360.
The PS3 version is made by TheErsysEnding, 100% vibecoded with Claude Code.

> **This is an early version. So far it has only been tested on DEX firmware. It may not work on HEN.**
> If you try it on another firmware, please open an issue and say what happened, good or bad.

**[Download](https://github.com/TheErsysEnding/TEE-IIW-CUBE-PS3/releases/latest)** ·
[Compatibility](COMPATIBILITY.md) · [Changes](CHANGELOG.md) · [More from TEE](https://linktr.ee/theersysending)

## What it does

- Wii games at up to 60 FPS on a PS3 with its original clock speeds. No overclocking needed.
- Tilt the controller to steer. Move it quickly, or press a button, to shake the Wii Remote.
- The Wii Remote sideways, pointing at the screen, with a Nunchuk, or as a Classic Controller: chosen for each game,
  and you can change it.
- GameCube games start, too, with a memory card. This part has only been tested with small test programs so far.
- A library that finds your games on the hard disk and on USB, with your own covers.
- Up to four controllers. So far more than one has only been simulated in tests.

## What you need

- A PS3 that runs homebrew, with **Cobra** (or something else that offers PS3MAPI). The emulator turns the code of a game
  into code for the PS3 and needs memory in which that can run. Without it games start, but they are far too slow.
  HEN offers PS3MAPI as well, but there games freeze soon after they start. See [NEXT_STEPS.md](NEXT_STEPS.md).
- Your own games, dumped from your own discs. There are none here, and no links to any. Please do not ask for them.

## Installing

1. Get the `.pkg` from the [latest release](https://github.com/TheErsysEnding/TEE-IIW-CUBE-PS3/releases/latest).
2. Copy it to a USB stick and install it with *Install Package Files*, or use your file manager.
3. Start TEE IIW CUBE once. It makes the folders for your games:

| Folder | What goes in |
|---|---|
| `/dev_hdd0/ROMS/WII` | Wii games |
| `/dev_hdd0/ROMS/GameCube` | GameCube games |
| `/dev_hdd0/ROMS/covers` | Covers, if you want some: a PNG or JPG with the ID of the game as its name (six characters, such as `ABCD01.png`). A picture next to the game with the same name as its file works, too |

The same folders work on a USB stick (`ROMS/WII`, `ROMS/GameCube`), and so do games in its main folder.

### Game formats

| Format | Wii games | GameCube games |
|---|---|---|
| **`.rvz`** | **Recommended.** Small files, and no keys needed | Yes |
| `.wia`, NKit `.iso` | No keys needed | Yes |
| `.iso`, `.wbfs`, `.ciso`, `.gcz` | Need `keys.bin`, see below | Yes |

The easiest way is RVZ: [Dolphin](https://dolphin-emu.org) converts your dumps on a PC (right click on a game,
*Convert File*).

The other formats hold a Wii disc as it is, and that is encrypted. The emulator comes **without any keys**. If you want to
use these formats, copy the `keys.bin` that BootMii has made from your own Wii to `/dev_hdd0/ROMS/keys.bin`. One file is
enough for all games. This way has hardly been tested yet, so please say if yours does not work.

The first start of a game is slower than the next ones: the emulator learns how the game runs and remembers it.

## Controls

**START + SELECT** opens the menu in a game: continue, controls, settings, quit.

The games decide how the Wii Remote is held, and the emulator chooses it for you. You can change it on the *Controls* page.

| Wii Remote | Sideways | With Nunchuk | Pointing at the screen |
|---|---|---|---|
| A | Triangle | Cross | Cross |
| B | L1, R1 | R2 | R2 |
| 1 | Square, Circle | Square | Square |
| 2 | Cross | Triangle | Triangle |
| + / − | START / SELECT | START / SELECT | START / SELECT |
| HOME | L2 | R3 | R3 |
| D-pad | D-pad, left stick | D-pad | D-pad, left stick |
| Pointer | Right stick | Right stick | Right stick |
| Shake | R2, or move the controller | R1, or move the controller | R1, or move the controller |
| Tilt | Tilt the controller | | |
| Nunchuk | | Left stick, C = L1, Z = L2, shake = Circle | |

| Classic Controller | |
|---|---|
| a / b / x / y | Circle / Cross / Triangle / Square |
| L / R / ZL / ZR | L2 / R2 / L1 / R1 |
| + / − / HOME | START / SELECT / R3 |
| D-pad, sticks | D-pad, sticks |

| GameCube controller | |
|---|---|
| A / B / X / Y | Cross / Circle / Square / Triangle |
| L / R / Z | L2 / R2 / R1 |
| Control stick / C stick | Left stick / right stick |

*Settings* has the shape of the picture, a counter for the frame rate, the volume, and how far you have to tilt the
controller for full steering.

## What does not work yet

What is known about it, and what to do next, is in [NEXT_STEPS.md](NEXT_STEPS.md).

- On HEN games freeze soon after they start.
- Many GameCube games cannot save.
- I have only played three Wii games on it so far, see [COMPATIBILITY.md](COMPATIBILITY.md). Others may start or not.
- No save states. The games save as they do on a Wii and on a GameCube.
- Games run in English if they have it, whatever the language of your PS3.
- Games that need Wii MotionPlus, and GameCube games on two discs.
- The first start of a game is slower in busy scenes, until the emulator knows it.

## Reporting a problem

Open an [issue](https://github.com/TheErsysEnding/TEE-IIW-CUBE-PS3/issues) and tell me:

- your console and its firmware (for example: Slim, CEX or DEX or HEN, which version),
- the game with its region and format, and what you saw,
- and attach `/dev_hdd0/game/HCUBE0001/USRDIR/harissacube.log`. It is written anew at each start, so get it right after the
  problem. The names of your game files are in it.

## What it keeps on the console

Everything except your games is in `/dev_hdd0/game/HCUBE0001/USRDIR/`:

| File or folder | What it holds |
|---|---|
| `nand/` | The saves of your Wii games |
| `MemoryCardA.raw` | The memory card for GameCube games, 251 blocks |
| `settings.txt`, `games.txt` | Your settings and the library |
| `learned/` | What the emulator knows about your games. It may be deleted at any time |
| `harissacube.log` | The log of the last start |
| `moves_game.bin`, `moves_test.bin` | The last eight minutes of controller movement, and what the movement test has recorded, for finding faults in the motion controls. They stay on your console |

Removing the app removes all of that, your saves as well. Copy `nand/` and `MemoryCardA.raw` first if you want to keep them.
A new version is installed over the old one, and the saves stay.

## Building

See [BUILDING.md](BUILDING.md).

## Licence and credits

GPL-2.0-only, like HarissaCube: see [LICENSE](LICENSE). [CREDITS.md](CREDITS.md) says whose work is in here, and
[THIRD_PARTY_NOTICES.txt](THIRD_PARTY_NOTICES.txt) has the licences of the libraries and fonts.

Based on HarissaCube by Mohamed Aymen. PS3 version by TheErsysEnding.

Not affiliated with, endorsed by or connected to Nintendo or Sony. Wii and GameCube are trademarks of Nintendo,
PlayStation is a trademark of Sony Interactive Entertainment.
