// HarissaCube - GameCube and Wii emulator for the Xbox 360
// Copyright (C) 2026 Mohamed Aymen
// Changed for the PS3 in December 2026 by TheErsysEnding (TEE IIW CUBE)
// SPDX-License-Identifier: GPL-2.0-only
#include "cx_disc_internal.h"
#include "cx_wii_disc.h"

#include <stdlib.h>
#include <string.h>

#include "../common/cx_aes.h"
#include "../common/cx_log.h"

/*
 * Every Wii disc is encrypted with a key of its own, and that one with a key all Wiis share. The shared one is not part of this program. Whoever has a Wii finds
 * it in the keys.bin that BootMii writes when it backs up that Wii. An image that has been decrypted already (RVZ, WIA, NKit) does without
 */
static u8 s_commonKey[16];
static int s_keyKnown;

int cx_wii_key_known(void) { return s_keyKnown; }

int cx_wii_key_file(const char *path)
{
    enum { BOOTMII = 0x400, BOOTMII_KEY = 0x114 };
    CxFile *f = cx_file_open(path);
    u8 key[16];
    int bad = 1;
    if (!f) return -1;
    if (cx_file_size(f) == BOOTMII) bad = cx_file_read(f, BOOTMII_KEY, key, sizeof(key));  /* the rest of the file is no business of ours */
    else if (cx_file_size(f) == sizeof(key)) bad = cx_file_read(f, 0, key, sizeof(key));
    cx_file_close(f);
    if (bad) return -2;
    memcpy(s_commonKey, key, sizeof(key));
    memset(key, 0, sizeof(key));
    s_keyKnown = 1;
    return 0;
}

enum
{
    SECTOR = 0x8000,
    DATA = 0x7C00,
    HASHES = 0x400,
    KEYS = 8,
    SLOTS = 8,
    RUN = 8
};

struct CxWiiCryptKey
{
    u64 partData;
    CxAesKey key;
};

struct CxWiiCrypt
{
    CxWiiCryptKey keys[KEYS];
    int numKeys;
    u64 slotSector[SLOTS];
    u32 slotUsed[SLOTS];
    u32 clock;
    u8 *slot;
    u8 *raw;
};

void cx_wii_crypt_free(CxWiiCrypt *c)
{
    if (!c) return;
    free(c->slot);
    free(c->raw);
    free(c);
}

static CxWiiCrypt *crypt_get(CxDisc *d)
{
    CxWiiCrypt *c = d->crypt;
    int i;
    if (c) return c;
    c = (CxWiiCrypt *)calloc(1, sizeof(CxWiiCrypt));
    if (!c) return NULL;
    c->slot = (u8 *)malloc((size_t)SLOTS * DATA);
    c->raw = (u8 *)malloc((size_t)RUN * SECTOR);
    if (!c->slot || !c->raw)
    {
        cx_wii_crypt_free(c);
        return NULL;
    }
    for (i = 0; i < SLOTS; i++) c->slotSector[i] = ~(u64)0;
    d->crypt = c;
    return c;
}

static const CxAesKey *crypt_key(CxDisc *d, CxWiiCrypt *c, u64 partData)
{
    CxWiiPart parts[16];
    u8 tik[0x2A4], iv[16], titleKey[16];
    CxAesKey common;
    int n, i;
    for (i = 0; i < c->numKeys; i++)
        if (c->keys[i].partData == partData) return &c->keys[i].key;
    n = cx_disc_inner_partitions(d, parts, 16);
    for (i = 0; i < n; i++)
        if (parts[i].dataOffset == partData) break;
    if (i >= n || cx_disc_inner_read(d, parts[i].offset, tik, sizeof(tik))) return NULL;
    {
        if (!s_keyKnown) return NULL;
        if (tik[0x1F1]) CX_WARN("[disc] this disc asks for the shared key number %u, only number 0 is known", tik[0x1F1]);
        memset(iv, 0, sizeof(iv));
        memcpy(iv, tik + 0x1DC, 8);
        cx_aes_set_key(&common, s_commonKey);
        cx_aes_cbc_decrypt(&common, iv, tik + 0x1BF, titleKey, 16);
    }
    if (c->numKeys >= KEYS) c->numKeys = 0;
    c->keys[c->numKeys].partData = partData;
    cx_aes_set_key(&c->keys[c->numKeys].key, titleKey);
    return &c->keys[c->numKeys++].key;
}

static u8 *slot_find(CxWiiCrypt *c, u64 sector)
{
    int i;
    for (i = 0; i < SLOTS; i++)
        if (c->slotSector[i] == sector)
        {
            c->slotUsed[i] = ++c->clock;
            return c->slot + (size_t)i * DATA;
        }
    return NULL;
}

static u8 *slot_claim(CxWiiCrypt *c, u64 sector)
{
    int i, best = 0;
    for (i = 1; i < SLOTS; i++)
        if (c->slotUsed[i] < c->slotUsed[best]) best = i;
    c->slotSector[best] = sector;
    c->slotUsed[best] = ++c->clock;
    return c->slot + (size_t)best * DATA;
}

int cx_wii_crypt_read(CxDisc *d, u64 partDataOffset, u64 offset, u8 *out, u32 len)
{
    CxWiiCrypt *c = crypt_get(d);
    const CxAesKey *key = NULL;
    if (!c || (partDataOffset & (SECTOR - 1))) return -1;
    if (!d->noCrypt && (key = crypt_key(d, c, partDataOffset)) == NULL) return -1;
    while (len)
    {
        u64 s = offset / DATA;
        u32 in = (u32)(offset % DATA);
        u32 n = DATA - in < len ? DATA - in : len;
        u64 abs = partDataOffset / SECTOR + s;
        u8 *b = slot_find(c, abs);
        struct { u8 *to; const u8 *from; u32 n; } part[2];  /* the first and the last sector may be needed only in part */
        u32 run, k, parts = 0;
        if (b)
        {
            memcpy(out, b + in, n);
            offset += n;
            out += n;
            len -= n;
            continue;
        }
        run = 1;
        while (run < RUN && (u64)run * DATA < (u64)in + len && !slot_find(c, abs + run)) run++;
        if (cx_disc_inner_read(d, abs * SECTOR, c->raw, run * SECTOR)) return -1;
        for (k = 0; k < run && len; k++)
        {
            const u8 *src = c->raw + (size_t)k * SECTOR;
            in = (u32)(offset % DATA);
            n = DATA - in < len ? DATA - in : len;
            b = out;
            if (n != DATA)
            {
                b = slot_claim(c, abs + k);
                part[parts].to = out;
                part[parts].from = b + in;
                part[parts++].n = n;
            }
            if (!key) memcpy(b, src + HASHES, DATA);
            else if (g_cxAesHelper) g_cxAesHelper->start(key, src + 0x3D0, src + HASHES, b, DATA);
            else cx_aes_cbc_decrypt(key, src + 0x3D0, src + HASHES, b, DATA);
            offset += n;
            out += n;
            len -= n;
        }
        if (key && g_cxAesHelper && g_cxAesHelper->finish())
        {
            for (k = 0; k < SLOTS; k++) c->slotSector[k] = ~(u64)0;
            return -1;
        }
        for (k = 0; k < parts; k++) memcpy(part[k].to, part[k].from, part[k].n);
    }
    return 0;
}
