// HarissaCube PS3 Port - Accesses of the generated code to addresses without memory
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#ifndef PS3_FAULT_H
#define PS3_FAULT_H

#include "../../core/common/cx_types.h"

/*
 * In its fast mode the recompiler takes every address of the game for memory. An access to a register of the hardware then hits a
 * hole in the address range set aside for the console's memory, and LV2 reports it: the thread that made it stands still until
 * another one has changed that place of the code to the slow way.
 */
int  ps3_fault_open(const u8 *window); /* 0 when LV2 reports such accesses */
void ps3_fault_close(void);            /* after the address range has been given back */
u32  ps3_fault_count(void);

#endif
