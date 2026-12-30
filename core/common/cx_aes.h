// HarissaCube - GameCube and Wii emulator for the Xbox 360
// Copyright (C) 2026 Mohamed Aymen
// Changed for the PS3 in December 2026 by TheErsysEnding (TEE IIW CUBE)
// SPDX-License-Identifier: GPL-2.0-only
#ifndef CX_AES_H
#define CX_AES_H

#include "cx_types.h"

struct CxAesKey
{
    u32 rk[44];
    u32 ek[44];
};

void cx_aes_set_key(CxAesKey *k, const u8 key[16]);
void cx_aes_cbc_decrypt(const CxAesKey *k, const u8 iv[16], const u8 *in, u8 *out, u32 len);
void cx_aes_cbc_encrypt(const CxAesKey *k, const u8 iv[16], const u8 *in, u8 *out, u32 len);

/* Somebody who decrypts several pieces at the same time while the caller goes on, for example the SPEs of a PS3. Key, input and output
   have to stay where they are until finish() */
struct CxAesHelper
{
    void (*start)(const CxAesKey *k, const u8 iv[16], const u8 *in, u8 *out, u32 len);
    int (*finish)(void);    /* waits for all pieces. 0 = ok */
};
extern const CxAesHelper *g_cxAesHelper;

#endif
