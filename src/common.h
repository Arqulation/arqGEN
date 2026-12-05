/* Copyright (c) 2004-2025 ares team, Near et al
 * Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Ported from ares (ISC); see LICENSES/ISC-ares.txt. */
#ifndef ARQ_GEN_COMMON_H
#define ARQ_GEN_COMMON_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int8_t i8;
typedef int16_t i16;
typedef int32_t i32;
typedef int64_t i64;

// One bit, or bits lo to hi, of a value.
#define BIT(x, n) ((unsigned) ((x) >> (n)) & 1u)
#define BITS(x, lo, hi) ((unsigned) ((x) >> (lo)) & ((1u << ((hi) - (lo) + 1)) - 1))

// A part of the machine that keeps its own time, as ares's threads do: clock counts in units of
// 1/(2^63 - 1) second times its frequency's scalar. A part behind another is run until it is strictly
// ahead of it, which is the order ares's cooperative threads run in.
struct Thread {
	u64 clock, scalar;
};

#define THREAD_SECOND ((u64) -1 >> 1)

// A part that is left partway through by a jump out (the Z80, the Mega CD's 68000, the 32X's SH-2s), with
// the compilers' own jump where they have one: it keeps no signal mask and unwinds nothing. GCC has it
// everywhere, Clang on x86 alone (not on Android's 64-bit ARM), so elsewhere it's POSIX's _setjmp, which
// keeps no signal mask either. Its jump must come from a function other than the one that set it.
#if (defined(__GNUC__) && !defined(__clang__)) || (defined(__clang__) && (defined(__x86_64__) || defined(__i386__)))
typedef void* Yield[5];
#define YIELD_SET(point) __builtin_setjmp(point)
#define YIELD_JUMP(point) __builtin_longjmp(point, 1)
#else
#include <setjmp.h>
typedef jmp_buf Yield;
#if defined(__unix__) || defined(__APPLE__)
#define YIELD_SET(point) _setjmp(point)
#define YIELD_JUMP(point) _longjmp(point, 1)
#else
#define YIELD_SET(point) setjmp(point)
#define YIELD_JUMP(point) longjmp(point, 1)
#endif
#endif
#if defined(__GNUC__) || defined(__clang__)
#define NOINLINE __attribute__((noinline))
#else
#define NOINLINE
#endif

// Each write to a sound chip as it is made, for a VGM log; NULL when nothing is logging.
enum { SOUND_SN76489, SOUND_GG_STEREO, SOUND_YM2612_0, SOUND_YM2612_1, SOUND_YM2413 };
extern void (*soundWrite)(int chip, u8 address, u8 data);

// How the machine is run: as ares runs it (Exact); with the parts that only the 68000 or the Z80 can see
// brought up to date when they look (Balanced); or with the shortcuts a player can't notice (Fast). Not in
// a state: a state from one loads in the others.
enum { MODE_EXACT, MODE_BALANCED, MODE_FAST };
extern u8 arq_genMode;

static inline void threadFrequency(struct Thread* t, double frequency) {
	t->scalar = THREAD_SECOND / (u64) (frequency + 0.5);
}

// A CPU's thread at a clock of quarters of its own (4 or 0: its own).
static inline void threadCpuClock(struct Thread* t, double frequency, u8 quarters) {
	threadFrequency(t, quarters == 0 || quarters == 4 ? frequency : frequency * quarters / 4.0);
}

#endif
