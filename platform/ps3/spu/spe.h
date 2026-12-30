// HarissaCube PS3 Port - what all jobs on an SPE use
// Copyright (C) 2026 TheErsysEnding. Part of TEE IIW CUBE, based on HarissaCube, Copyright (C) 2026 Mohamed Aymen
// SPDX-License-Identifier: GPL-2.0-only
#ifndef PS3_SPU_SPE_H
#define PS3_SPU_SPE_H

#include <spu_intrinsics.h>
#include <spu_mfcio.h>
#include <stdint.h>
#include <string.h>

#include "spe_shared.h"

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int16_t s16;
typedef int32_t s32;
typedef int64_t s64;

#define ALIGNED(n) __attribute__((aligned(n)))

enum { TAG_POOL, TAG_IN, TAG_OUT, TAG_AHEAD, TAG_OUT_AHEAD };

/* For the big buffers of whatever job is running; nothing in it lasts until the next one */
extern u8 g_speRoom[96 * 1024] ALIGNED(128);

static inline void spe_wait(u32 tag)
{
    mfc_write_tag_mask(1u << tag);
    mfc_read_tag_status_all();
}

/* Any address, any length up to 16000 bytes: reads the quadwords around it into buf (on a quadword, with room for 30 bytes more).
   Returns where the first byte is */
u8 *spe_get(void *buf, u64 ea, u32 bytes, u32 tag);

/* Writes exactly these bytes, wherever they go and wherever they are. Waits */
void spe_put(const void *from, u64 ea, u32 bytes);

/* Sleeps until the u32 at this address has the value */
void spe_wait_value(u64 ea, u32 value);

void spe_ax(const SpeJob *job);
void spe_aes(const SpeJob *job);
void spe_tex(const SpeJob *job);
void spe_vtx(const SpeJob *job);
void spe_thp(const SpeJob *job);
void spe_copy(const SpeJob *job);

#endif
