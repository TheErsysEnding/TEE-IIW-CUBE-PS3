// HarissaCube PS3 Port - The games on the drives, their names and covers, and what the owner has set
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#ifndef PS3_LIBRARY_H
#define PS3_LIBRARY_H
#include "ps3_menu.h"

void lib_load(Menu *m);         /* the settings, and what is known of the games from before */
void lib_save(Menu *m);
void lib_scan(Menu *m, void (*tell)(int done, int all)); /* looks for games; tell is called for each one whose disc has to be read */
void lib_choose(Menu *m, const std::string &path);  /* the shelf in order, last played first, and this game chosen */
int  lib_cover(Menu *m);        /* loads the next cover, the one of the chosen game first. 0 = all games have been looked at */
void lib_covers_free(Menu *m);  /* a game needs the memory */
int  lib_clock(Menu *m);        /* 1: the time to show is another one */
int  lib_language(const Menu *m, const char *id, int wii); /* which language the console this game thinks it runs on is set to */
void lib_read_disc(MenuGame *g); /* ps3_title.cpp */
#endif
