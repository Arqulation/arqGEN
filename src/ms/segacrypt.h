/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef ARQ_GEN_SEGACRYPT_H
#define ARQ_GEN_SEGACRYPT_H

#include "../common.h"

// The encrypted Z80s of System E's boards, from MAME: each decrypts a ROM laid out as MAME has it (32 KiB
// fixed, the banks from $10000) into the opcodes the CPU fetches and, in place, the data it reads.

// The MC-8123 with its 8 KiB key, over the ROM's first length bytes.
void mc8123Decode(const u8 key[0x2000], u8* rom, u8* opcodes, u32 length);
// Sega's 315-5177, over the first 32 KiB.
void sega5177Decode(u8* rom, u8* opcodes);

#endif
