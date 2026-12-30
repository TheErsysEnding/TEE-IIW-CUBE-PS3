// HarissaCube PS3 Port - AES-128 in CBC mode on an SPE: the sectors of an encrypted Wii disc
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#include "spe.h"

/*
 * SPE_JOB_AES: ea[0] encrypted data -> ea[1], ea[2] the 44 words of the round keys as cx_aes_set_key() leaves them in rk (the first
 * and the last one as they are, the others already through InvMixColumns), ea[3] 16 bytes before the data; arg[0] bytes, a multiple of 16
 */
typedef vec_uchar16 V;

enum { CHUNK = 8192 };

static V s_inv[16];  /* the inverse S-box */
static int s_ready;

static void make_table(void)
{
    static u8 power[256], sbox[256];
    u8 *inv = (u8 *)s_inv;
    u32 i, v = 1;
    for (i = 0; i < 255; i++)
    {
        power[i] = (u8)v; /* of 3 */
        v ^= v << 1;
        if (v & 0x100) v ^= 0x11B;
    }
    sbox[0] = 0x63;
    for (i = 0; i < 255; i++)
    {
        u32 x = power[(255 - i) % 255]; /* 1 / power[i] */
        x ^= x << 1 ^ x << 2 ^ x << 3 ^ x << 4;
        sbox[power[i]] = (u8)(x ^ x >> 8 ^ 0x63);
    }
    for (i = 0; i < 256; i++) inv[sbox[i]] = (u8)i;
    s_ready = 1;
}

static inline V rol(V x, int bits) { return (V)spu_rl((vec_uint4)x, bits); }

/* Every byte times 2 */
static inline V twice(V x)
{
    return spu_xor(spu_and((V)spu_sl((vec_ushort8)x, 1), 0xFE), spu_and((V)spu_cmpgt(x, 0x7F), 0x1B));
}

/* InvShiftRows and InvSubBytes */
static inline V inv_sub(V x)
{
    static const V rows = { 0, 13, 10, 7, 4, 1, 14, 11, 8, 5, 2, 15, 12, 9, 6, 3 };
    V at, b5, b6, b7, a0, a1, a2, a3;
    x = spu_shuffle(x, x, rows);
    at = spu_and(x, 0x1F);
    b5 = (V)spu_cmpgt(spu_and(x, 0x20), 0);
    b6 = (V)spu_cmpgt(spu_and(x, 0x40), 0);
    b7 = (V)spu_cmpgt(x, 0x7F);
    a0 = spu_sel(spu_shuffle(s_inv[0], s_inv[1], at), spu_shuffle(s_inv[2], s_inv[3], at), b5);
    a1 = spu_sel(spu_shuffle(s_inv[4], s_inv[5], at), spu_shuffle(s_inv[6], s_inv[7], at), b5);
    a2 = spu_sel(spu_shuffle(s_inv[8], s_inv[9], at), spu_shuffle(s_inv[10], s_inv[11], at), b5);
    a3 = spu_sel(spu_shuffle(s_inv[12], s_inv[13], at), spu_shuffle(s_inv[14], s_inv[15], at), b5);
    return spu_sel(spu_sel(a0, a1, b6), spu_sel(a2, a3, b6), b7);
}

/* InvMixColumns: (5 0 4 0) and then MixColumns */
static inline V inv_mix(V x)
{
    V a, b;
    x = spu_xor(x, twice(twice(spu_xor(x, rol(x, 16)))));
    a = rol(x, 8);
    b = spu_xor(x, a);
    return spu_xor(spu_xor(twice(b), a), rol(b, 16));
}

/* Four blocks at the same time, because each step has to wait for the one before. blocks: a multiple of 4 */
static V decrypt(const V *in, V *out, u32 blocks, const V *key, V before)
{
    u32 i, r;
    for (i = 0; i < blocks; i += 4)
    {
        V c0 = in[i], c1 = in[i + 1], c2 = in[i + 2], c3 = in[i + 3];
        V x0 = spu_xor(c0, key[0]), x1 = spu_xor(c1, key[0]), x2 = spu_xor(c2, key[0]), x3 = spu_xor(c3, key[0]);
        for (r = 1; r < 10; r++)
        {
            x0 = spu_xor(inv_mix(inv_sub(x0)), key[r]);
            x1 = spu_xor(inv_mix(inv_sub(x1)), key[r]);
            x2 = spu_xor(inv_mix(inv_sub(x2)), key[r]);
            x3 = spu_xor(inv_mix(inv_sub(x3)), key[r]);
        }
        out[i] = spu_xor(spu_xor(inv_sub(x0), key[10]), before);
        out[i + 1] = spu_xor(spu_xor(inv_sub(x1), key[10]), c0);
        out[i + 2] = spu_xor(spu_xor(inv_sub(x2), key[10]), c1);
        out[i + 3] = spu_xor(spu_xor(inv_sub(x3), key[10]), c2);
        before = c3;
    }
    return before;
}

void spe_aes(const SpeJob *job)
{
    enum { PART = CHUNK / 16 + 8 };
    V *in[2] = { (V *)g_speRoom, (V *)g_speRoom + PART }, *out = (V *)g_speRoom + 2 * PART;
    static V few[14];
    V key[11], before;
    const u32 bytes = job->arg[0] & ~15u, off = (u32)job->ea[0] & 15;
    u32 at, b = 0;
    if (!s_ready) make_table();
    memcpy(key, spe_get(few, job->ea[2], sizeof(key), TAG_IN), sizeof(key));
    memcpy(&before, spe_get(few, job->ea[3], 16, TAG_IN), 16);
    for (at = 0; at < bytes; at += CHUNK, b ^= 1)
    {
        u32 n = bytes - at < CHUNK ? bytes - at : CHUNK, left = bytes - at - n, blocks = n / 16, k;
        if (!at) mfc_get(in[0], job->ea[0] - off, (off + n + 15) & ~15u, TAG_IN, 0, 0);
        mfc_write_tag_mask(1u << (b ? TAG_AHEAD : TAG_IN));
        mfc_read_tag_status_all();
        if (left)
        {
            u32 m = left < CHUNK ? left : CHUNK;
            mfc_get(in[b ^ 1], job->ea[0] - off + at + CHUNK, (off + m + 15) & ~15u, b ? TAG_IN : TAG_AHEAD, 0, 0);
        }
        if (off)
            for (k = 0; k < blocks; k++)
            {
                vec_uint4 w = (vec_uint4)spu_rlmaskqwbyte(in[b][k + 1], (int)off - 16);
                in[b][k] = (V)spu_or((vec_uint4)spu_slqwbyte(in[b][k], off), w);
            }
        before = decrypt(in[b], out, (blocks + 3) & ~3u, key, before); /* the blocks after the last one do no harm */
        spe_put(out, job->ea[1] + at, n);
    }
}
