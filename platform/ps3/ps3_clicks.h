// HarissaCube PS3 Port - What is heard in the menu
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#ifndef PS3_CLICKS_H
#define PS3_CLICKS_H
#include "../../core/common/cx_types.h"

enum { CLICK_MOVE, CLICK_CHOOSE, CLICK_BACK, CLICK_NO, CLICKS };
struct Click { const s16 *at; u32 n; };      /* 24000 of them are a second */
extern const Click g_clicks[CLICKS];
#endif
