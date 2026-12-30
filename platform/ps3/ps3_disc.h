// HarissaCube PS3 Port - The disc on a thread of its own
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#ifndef PS3_DISC_H
#define PS3_DISC_H

/*
 * Between start and stop a thread in the background reads and unpacks what the game wants from its disc, and the SPEs decrypt it. The
 * game goes on in the meantime and gets its answer when the data is there; a hard disk may well take 15 ms, which is a whole picture.
 */
int  ps3_disc_start(void);      /* 0 = ok, otherwise the main thread reads and the game stands still until it is done */
void ps3_disc_stop(void);       /* before the disc is closed */

#endif
