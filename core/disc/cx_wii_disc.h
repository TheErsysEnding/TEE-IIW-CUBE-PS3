// HarissaCube - GameCube and Wii emulator for the Xbox 360
// Copyright (C) 2026 Mohamed Aymen
// Changed for the PS3 in December 2026 by TheErsysEnding (TEE IIW CUBE)
// SPDX-License-Identifier: GPL-2.0-only
#ifndef CX_WII_DISC_H
#define CX_WII_DISC_H

#include "../common/cx_types.h"
#include "cx_disc.h"
#include "cx_gc_disc.h"

enum { CX_WII_PART_GAME = 0, CX_WII_PART_UPDATE = 1, CX_WII_PART_CHANNEL = 2 };

struct CxWiiPart
{
    u64 offset;
    u32 type;
    u8 titleId[8];
    u32 tmdSize;
    u64 tmdOffset;
    u64 dataOffset;
    u64 dataSize;
};

int cx_wii_partitions(CxDisc *d, CxWiiPart *out, int max);
CxDisc *cx_wii_open_partition(CxDisc *d, const CxWiiPart *p);

/* The key all Wiis share, from the keys.bin of BootMii (or 16 bytes that are nothing but the key). 0 = read, -1 = no such file, -2 = another kind of file */
int cx_wii_key_file(const char *path);
int cx_wii_key_known(void);
/* Can the game on this disc be read? 0 = no: it is encrypted, and the key is not known or not the right one */
int cx_wii_readable(CxDisc *d);

struct CxWiiHeader
{
    char id[7];
    u8 discNumber, version;
    char title[64];
    u64 dolOffset, fstOffset, fstSize, fstMaxSize;
};
int cx_wii_parse_header(const u8 *boot, u32 len, CxWiiHeader *h);
int cx_wii_read_header(CxDisc *part, CxWiiHeader *h);
int cx_wii_fst_load(CxDisc *part, const CxWiiHeader *h, CxGcFst *fst);
int cx_wii_fst_entry(const CxGcFst *fst, u32 i, const char **name, u64 *offset, u32 *size, int *isDir);
int cx_wii_fst_find(const CxGcFst *fst, const char *path, u64 *offset, u32 *size);

#endif
