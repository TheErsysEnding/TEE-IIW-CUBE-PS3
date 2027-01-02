// HarissaCube PS3 Port - JIT Memory & Icache Management
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#ifndef PS3_JIT_H
#define PS3_JIT_H

#include <stddef.h>

#include "../../core/common/cx_types.h"

#define PS3_JIT_BYTES        (32u * 1024u * 1024u) /* for the code of the game: a race in Mario Kart Wii with the menus before it needs 26 */
#define PS3_JIT_LOADER_BYTES (1024u * 1024u)       /* for the code that reads the vertices */

/*
 * The console only runs code from the text of a program, and a program cannot write there or make other memory of that kind: running code from the
 * heap, or from an ELF segment that is also writable, ends the program. (RPCS3 does not check this.) Cobra, Mamba and HEN make it possible.
 */
int   ps3_jit_open(void);   /* 0 when there is memory for code; without it only the interpreter works. For the thread that starts the games */
void  ps3_jit_close(void);
void *ps3_jit_code_mem(void);
void *ps3_jit_loader_mem(void);

void  ps3_jit_flush_icache(void *addr, u32 size);
int   ps3_jit_selftest(char *report, size_t size);

#endif
