// HarissaCube PS3 Port - libaudio 48kHz Stereo Output
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#ifndef PS3_AUDIO_H
#define PS3_AUDIO_H

#include "../../core/common/cx_types.h"

int  ps3_audio_init(void);
void ps3_audio_shutdown(void);
void ps3_audio_volume(int percent);
void ps3_audio_fresh(void);
void ps3_audio_tell(void);
void ps3_audio_hush(void); /* before the game stands still */
void ps3_audio_click(int which, int percent); /* one of ps3_clicks.h, over what else there is. percent: how high, 100 as it is */
void ps3_audio_sink(void *user, const u8 *samples, u32 len, u32 rate);

#endif
