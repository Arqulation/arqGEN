/* Copyright (c) 2004-2025 ares team, Near et al
 * Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Ported from ares (ISC); see LICENSES/ISC-ares.txt. */
#ifndef ARQ_GEN_MS_OLDOPLL_H
#define ARQ_GEN_MS_OLDOPLL_H

// The FM unit as states up to arqGEN 1.2 hold it: the state of arqGEN's own YM2413, a port of ares's,
// before the chip was Arqulators' (snd/opll). ms.c's stateOlder makes the new one from it.

struct OldYm2413Operator {
	u8 slot;  // 1-18
	u8 keyOn, sustainOn, multiple, scaleRate, sustainable, vibrato, tremolo, scaleLevel, waveform;
	u8 attack, decay, sustain, release, totalLevel, audible;
	u8 state, rate, divider;
	u64 sequence;
	u8 envelope, level;
	u16 fnumber;
	u8 block;
	u32 pitch[8], phase;
	i16 output, prior;
};

struct OldYm2413 {
	u8 gain[9];
	u8 customTone[8];
	struct {
		u8 tone;
		u16 fnumber;
		u8 block, level, feedback;
		struct OldYm2413Operator modulator, carrier;
	} voices[9];
	struct {
		u32 clock;
		u8 address, rhythmMode;
		u32 noise;
	} io;
};

// The unit's part of struct Ms then
struct OldOpll {
	struct OldYm2413 chip;
	u8 mute;
};

#endif
