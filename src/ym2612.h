/* Copyright (c) 2004-2025 ares team, Near et al
 * Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Ported from ares (ISC); see LICENSES/ISC-ares.txt. */
#ifndef ARQ_GEN_YM2612_H
#define ARQ_GEN_YM2612_H

#include "common.h"

// Yamaha YM2612 (OPN2), ares's, by Talarubi.

struct Ym2612Operator {
	u8 keyOn, keyLine, tremoloEnable, keyScale, detune, multiple, totalLevel;
	u16 outputLevel;
	i16 output, prior, priorBuffer;
	struct {
		u16 value, reload, latch;
	} pitch;
	struct {
		u8 value, reload, latch;
	} octave;
	struct {
		u32 value, delta;
	} phase;
	struct {
		u32 state;
		i32 rate, divider;
		u32 steps;
		u16 value;
		u8 rateScaling, attackRate, decayRate, sustainRate, sustainLevel, releaseRate;
	} envelope;
	struct {
		u8 enable, attack, alternate, hold, invert;
	} ssg;
};

struct Ym2612Channel {
	u8 leftEnable, rightEnable, algorithm, feedback, vibrato, tremolo, mode;
	struct Ym2612Operator operators[4];
};

struct Ym2612 {
	u8 gain[6];  // each channel's volume in percent (100 at power-on, as the chip is)
	struct {
		u16 address;
	} io;
	struct {
		u8 enable, rate;
		u32 clock, divider;
	} lfo;
	struct {
		u8 enable, sample;
	} dac;
	struct {
		u16 clock;
		u32 divider;
	} envelope;
	struct {
		u8 enable, enableLatch, irq, line;
		u16 period, counter;
	} timerA;
	struct {
		u8 enable, enableLatch, irq, line, period, counter, divider;
	} timerB;
	struct Ym2612Channel channels[6];
};

// Which chip makes the sound (a setting, not in a state): the discrete YM2612 of the first consoles, its
// DAC's crossover distortion (the "ladder effect") and all; the YM3438 of later ones, without it; or the
// YM3438 with every bit its operators make kept, past the 9 its DAC takes.
enum { YM2612_DISCRETE, YM2612_YM3438, YM2612_FULL };
extern u8 ym2612Chip;

void ym2612Power(struct Ym2612* y);
// After a save state is put back into y: what picks from a table, sets a shift or counts up to a value it
// waits for brought into the range the chip's registers give it (a no-op for a state it saved itself).
void ym2612Loaded(struct Ym2612* y);
u8 ym2612ReadStatus(const struct Ym2612* y);
void ym2612WriteAddress(struct Ym2612* y, u16 data);
void ym2612WriteData(struct Ym2612* y, u8 data);
// A sample's worth of the timers alone (all the status needs).
void ym2612Timers(struct Ym2612* y);
// One sample, left and right.
void ym2612Clock(struct Ym2612* y, i16 out[2]);

#endif
