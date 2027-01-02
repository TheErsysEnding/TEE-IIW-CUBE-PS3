# Changes

## V0.1.5 (not released yet, see [NEXT_STEPS.md](NEXT_STEPS.md))

- The recompiler keeps its code in the program itself and does not need memory from PS3MAPI. This should help on HEN, but
  nobody has tried it there yet.
- The menu is drawn in the resolution of the TV, with sharp letters, and has sounds.
- New settings: the language of the games, and a careful recompiler for finding faults.
- The HOME menu of Super Mario Galaxy runs at full speed. "Wii Menu" leads back to the library.
- GameCube games can restart themselves. Games that expect more sound memory have it.
- A memory card file that is damaged is kept under another name. The log says what a game does with its card.
- RVZ files that were made from NKit files, and films with restart marks.
- From HarissaCube 0.2.1, changed for the PS3: settings for games of all regions, and a first version of Wii MotionPlus.

## V0.1.4.1 (31 December 2026)

- Sound: no more ticking. It came three times a second from the second game on that was played without leaving the
  emulator in between.
- Sound: the pitch does not drop any more when a game cannot keep up for a moment, and pausing or leaving a game fades
  out cleanly without an echo.
- Games run smoother while the emulator still learns them, above all when they are started for the first time after an
  update. It learns in the time that is left at the end of a picture now, not in the middle of it.
- START+SELECT does not end a game any more when there is no memory for the pause menu, for example in Mario Kart Wii.
  Games also have 3 MB more free memory now.
- Some rare faults of the recompiler.

## V0.1.4 (30 December 2026)

- Super Mario Galaxy goes on after the first galaxy: Pull Stars work, and so does everything else for which the game
  looks at what lies under the pointer. Before, it was not possible to get any further than the first dome of the observatory.
- Games may read single pixels of the picture with their CPU, colours and depth.
- Long sessions: what the graphics programs of a game take of the memory has a limit now.

## V0.1.3 (30 December 2026)

The first version on GitHub.

- GameCube games can save: there is a memory card with 251 blocks in slot A now.
- GameCube games that write with the letters of the console have them (free replacements).
- Every game gets the same amount of memory, whatever has been played before.

## V0.1.2

- Motion controls: a new filter. No more steering to the wrong side after a quick turn, and no shake that nobody made.
- The picture follows the controller faster.
- Fixed: one game could stop with a black screen after a while.
- Games run faster when they are started for the first time.

## V0.1.1

- Makes the folders for the games by itself.

## V0.1

- The first version: Wii and GameCube games, motion controls, library, menu.
