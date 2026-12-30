// HarissaCube PS3 Port - the graphics front end on an SPE: the queue of the main thread
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#ifndef PS3_SPU_GXS_FIFO_H
#define PS3_SPU_GXS_FIFO_H

#include "gxs.h"

extern u32 g_rd;          /* so much of the queue is read */
void fifo_begin(void);
/* Everything up to the next record that is no commands; wr: so much of the queue is filled */
void fifo_run(u32 wr);
/* That record: its two numbers. 0: there is none */
int fifo_special(u32 wr, u32 *kind, u32 *arg);
/* The main thread learns how much is read */
void fifo_told(void);
extern u32 g_seen;        /* the registers of the GX are here */
void registers_load(void);
/* The start of a command that is not complete yet goes to where the PPU finds it */
void fifo_leave(void);
void fifo_forget(void);

/* From the parser: the main thread wants to hear of these. end: of the command */
void fifo_finish(const u8 *end, u32 inList);
void fifo_token(const u8 *end, u32 inList, u32 token, u32 interrupt);
/* Also from the parser, after something that took its time */
void fifo_passed(void);

/* A picture may wait to be shown. This is a good moment for a look whether it can be: between two commands */
void later_look(void);

#endif
