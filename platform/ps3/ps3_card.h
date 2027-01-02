// HarissaCube PS3 Port - What a GameCube game does with its memory card, in short lines for the log
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#ifndef PS3_CARD_H
#define PS3_CARD_H

#include "../../core/hw/cx_hw.h"

void ps3_card_begin(CxSystem *sys);         /* the card is in: from now on it is looked at */
void ps3_card_tell(CxSystem *sys, int now); /* in every field: writes down what there was as soon as it is quiet for a second, and when the game no longer answers. now: at once */

#endif
