// HarissaCube PS3 Port - The drawing on a thread of its own
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#ifndef PS3_DRAW_H
#define PS3_DRAW_H

#include "../../core/common/cx_types.h"

struct CxSystem;

/*
 * The PPU runs two threads at the same time. Between start and stop the processor of the game has the main thread for itself; all
 * that the game sends to its graphics chip is read and drawn by a second thread, and only that one may use the RSX.
 */
int  ps3_draw_start(CxSystem *s);   /* after ps3_gx_start. 0 = ok, otherwise the main thread goes on drawing */
void ps3_draw_stop(CxSystem *s);    /* waits until everything is drawn; then the RSX belongs to the main thread again */

/*
 * Calls f with a copy of what arg points to as soon as everything is drawn that the game has sent up to now. The system f gets is
 * the one the thread draws with: its video registers and its CPU are not those of the game. Without the thread f is called at once.
 */
enum { PS3_DRAW_ARG_MAX = 512 };
void ps3_draw_then(CxSystem *s, void (*f)(CxSystem *s, const void *arg), const void *arg, u32 bytes);

#endif
