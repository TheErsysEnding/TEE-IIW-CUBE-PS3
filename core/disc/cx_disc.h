// HarissaCube - GameCube and Wii emulator for the Xbox 360
// Copyright (C) 2026 Mohamed Aymen
// Changed for the PS3 in December 2026 by TheErsysEnding (TEE IIW CUBE)
// SPDX-License-Identifier: GPL-2.0-only
#ifndef CX_DISC_H
#define CX_DISC_H

#include "../common/cx_types.h"

enum CxDiscFormat
{
    CX_DISC_ISO = 0,
    CX_DISC_CISO,
    CX_DISC_GCZ,
    CX_DISC_RVZ,
    CX_DISC_WBFS,
    CX_DISC_WIA
};

struct CxDisc;

CxDisc *cx_disc_open(const char *path, char *err, size_t errSize);
int cx_disc_error_is_cut(const char *err);
void cx_disc_close(CxDisc *d);
int cx_disc_format(const CxDisc *d);
const char *cx_disc_format_name(int format);
u64 cx_disc_size(const CxDisc *d);
int cx_disc_read(CxDisc *d, u64 offset, void *out, u32 len);
extern u64 g_cxDiscHostTicks, g_cxDiscHostBytes, g_cxDiscHostCalls;

int cx_disc_is_wii(const CxDisc *d);
int cx_disc_needs_key(const CxDisc *d);     /* a Wii disc as it is, encrypted: see cx_wii_key_file() */
int cx_disc_read_wii(CxDisc *d, u64 partDataOffset, u64 offset, void *out, u32 len);

/*
 * Reads that a second thread does while the game goes on. The thread of the game hands them over with cx_disc_read_later(), the other
 * one calls cx_disc_later_run(). All other functions that read or close a disc wait until every read is done, so a disc is never used
 * by both threads. Without a second thread cx_disc_read_later() reads at once.
 */
enum { CX_DISC_LATERS = 32 };

struct CxDiscLater
{
    void (*kick)(void *user);       /* there is something to read */
    void (*yield)(void *user);      /* called again and again while the game waits for the second thread */
    void *user;
    struct
    {
        CxDisc *disc;
        u64 offset;
        void *out;
        u32 len;
        int failed;
    } job[CX_DISC_LATERS];
    volatile u32 wr;                /* handed over so far, written by the game's thread */
    volatile u32 rd;                /* done so far, written by the second one */
};

void cx_disc_later_begin(CxDiscLater *l);   /* with kick, yield and user filled in */
void cx_disc_later_end(void);
int cx_disc_later_on(void);
int cx_disc_later_run(CxDiscLater *l);      /* does the next read. 0 = there is none */

const u32 CX_DISC_THERE = 0xFFFFFFFFu;      /* the number of a read that was done at once */
u32 cx_disc_read_later(CxDisc *d, u64 offset, void *out, u32 len);  /* a number for the read; 0 = it cannot be done */
int cx_disc_later_state(u32 read);          /* 0 = on its way, 1 = the data is there, -1 = failed (known for the last 32 reads) */
int cx_disc_later_wait(u32 read);           /* 1 or -1 */
void cx_disc_later_sync(void);              /* waits for all of them */

#endif
