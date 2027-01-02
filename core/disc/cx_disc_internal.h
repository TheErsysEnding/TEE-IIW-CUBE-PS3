// HarissaCube - GameCube and Wii emulator for the Xbox 360
// Copyright (C) 2026 Mohamed Aymen
// Changed for the PS3 in December 2026 by TheErsysEnding (TEE IIW CUBE)
// SPDX-License-Identifier: GPL-2.0-only
#ifndef CX_DISC_INTERNAL_H
#define CX_DISC_INTERNAL_H

#include "cx_disc.h"
#include "cx_file.h"

struct CxWiiCrypt;

struct CxDisc
{
    int format;
    u64 size;
    CxFile *file;
    int wii;
    int noHashes, noCrypt; /* the partitions hold plain data without hash blocks (NKit); hash blocks, but nothing is encrypted. Both 0 on a real disc */
    CxWiiCrypt *crypt;
    CxDisc() : format(0), size(0), file(NULL), wii(0), noHashes(0), noCrypt(0), crypt(NULL) {}
    virtual ~CxDisc();
    virtual int Read(u64 offset, u8 *out, u32 len) = 0;
    virtual int ReadWii(u64 partDataOffset, u64 offset, u8 *out, u32 len);
};

CxDisc *cx_gcz_open(CxFile *file, const u8 *head, u32 headLen, char *err, size_t errSize);
CxDisc *cx_rvz_open(CxFile *file, const u8 *head, u32 headLen, char *err, size_t errSize);

CxDisc *cx_wia_open(CxFile *file, const u8 *head, u32 headLen, char *err, size_t errSize);
CxDisc *cx_wbfs_open(CxFile *file, const u8 *head, u32 headLen, char *err, size_t errSize);

/* For the readers themselves, no matter on which thread they are: without waiting for the other one, see cx_disc_later_begin() */
int cx_disc_inner_read(CxDisc *d, u64 offset, void *out, u32 len);
int cx_disc_inner_read_wii(CxDisc *d, u64 partDataOffset, u64 offset, void *out, u32 len);
struct CxWiiPart;
int cx_disc_inner_partitions(CxDisc *d, CxWiiPart *out, int max);

int cx_wii_crypt_read(CxDisc *d, u64 partDataOffset, u64 offset, u8 *out, u32 len);
void cx_wii_crypt_free(CxWiiCrypt *c);

int cx_rvz_unpack(const u8 *in, u32 inSize, u8 *out, u32 outSize, u64 dataOffset);

void cx_disc_set_error(char *err, size_t errSize, const char *msg);

struct CxBlockCache
{
    enum { SLOTS = 4 };
    u8 *data[SLOTS];
    u64 key[SLOTS];
    u32 used[SLOTS];
    u32 clock;
    u32 blockSize;
    CxBlockCache();
    ~CxBlockCache();
    int Init(u32 blockSize);
    u8 *Find(u64 key);
    u8 *Claim(u64 key);
    void Drop(u64 key);
};

#endif
