/* Copyright (c) 2004-2025 ares team, Near et al
 * Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Ported from ares (ISC); see LICENSES/ISC-ares.txt. */
#include "ym2612.h"

#include <math.h>
#include <string.h>

enum { Attack, Decay, Sustain, Release };

static const u8 lfoDividers[8] = {108, 77, 71, 67, 62, 44, 8, 5};

static const u8 vibratos[8][16] = {
	{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
	{0, 0, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0},
	{0, 0, 0, 1, 1, 1, 2, 2, 2, 2, 1, 1, 1, 0, 0, 0},
	{0, 0, 1, 1, 2, 2, 3, 3, 3, 3, 2, 2, 1, 1, 0, 0},
	{0, 0, 1, 2, 2, 2, 3, 4, 4, 3, 2, 2, 2, 1, 0, 0},
	{0, 0, 2, 3, 4, 4, 5, 6, 6, 5, 4, 4, 3, 2, 0, 0},
	{0, 0, 4, 6, 8, 8, 10, 12, 12, 10, 8, 8, 6, 4, 0, 0},
	{0, 0, 8, 12, 16, 16, 20, 24, 24, 20, 16, 16, 12, 8, 0, 0},
};

static const u8 tremolos[4] = {7, 3, 1, 0};

static const u8 detunes[3][8] = {
	{5, 6, 6, 7, 8, 8, 9, 10},
	{11, 12, 13, 14, 16, 17, 18, 20},
	{16, 17, 19, 20, 22, 24, 26, 28},
};

static const struct {
	u32 divider;
	u32 steps[4];
} envelopeRates[16] = {
	{11, {0x00000000, 0x00000000, 0x01010101, 0x01010101}},
	{10, {0x01010101, 0x01010101, 0x01110111, 0x01110111}},
	{9, {0x01010101, 0x01011101, 0x01110111, 0x01111111}},
	{8, {0x01010101, 0x01011101, 0x01110111, 0x01111111}},
	{7, {0x01010101, 0x01011101, 0x01110111, 0x01111111}},
	{6, {0x01010101, 0x01011101, 0x01110111, 0x01111111}},
	{5, {0x01010101, 0x01011101, 0x01110111, 0x01111111}},
	{4, {0x01010101, 0x01011101, 0x01110111, 0x01111111}},
	{3, {0x01010101, 0x01011101, 0x01110111, 0x01111111}},
	{2, {0x01010101, 0x01011101, 0x01110111, 0x01111111}},
	{1, {0x01010101, 0x01011101, 0x01110111, 0x01111111}},
	{0, {0x01010101, 0x01011101, 0x01110111, 0x01111111}},
	{0, {0x11111111, 0x11121112, 0x12121212, 0x12221222}},
	{0, {0x22222222, 0x22242224, 0x24242424, 0x24442444}},
	{0, {0x44444444, 0x44484448, 0x48484848, 0x48884888}},
	{0, {0x88888888, 0x88888888, 0x88888888, 0x88888888}},
};

static u16 sine[0x400];
static i16 pow2[0x200];

#define Y struct Ym2612* y
#define C struct Ym2612Channel* channel
#define O struct Ym2612Operator* op

void ym2612Loaded(struct Ym2612* y) {
	y->io.address &= 0x1ff;
	y->lfo.rate &= 7;
	y->envelope.divider %= 3;
	for (int c = 0; c < 6; ++c) {
		struct Ym2612Channel* channel = &y->channels[c];
		channel->algorithm &= 7;
		channel->feedback &= 7;
		channel->vibrato &= 7;
		channel->tremolo &= 3;
		for (int n = 0; n < 4; ++n) {
			struct Ym2612Operator* op = &channel->operators[n];
			op->tremoloEnable &= 1;
			op->keyScale &= 0x1f;
			op->octave.value &= 7;
			op->octave.reload &= 7;
			op->octave.latch &= 7;
			op->envelope.state &= 3;
			op->envelope.rateScaling &= 3;
			// (the shift each step of the envelope waits for: 0 to 11, from envelopeRates)
			if (op->envelope.divider < 0 || op->envelope.divider > 11) {
				op->envelope.divider = 11;
			}
		}
	}
}

static void updateEnvelope(O) {
	u32 rate = 0;
	if (op->envelope.state == Attack) {
		rate += op->envelope.attackRate << 1;
	}
	if (op->envelope.state == Decay) {
		rate += op->envelope.decayRate << 1;
	}
	if (op->envelope.state == Sustain) {
		rate += op->envelope.sustainRate << 1;
	}
	if (op->envelope.state == Release) {
		rate += op->envelope.releaseRate << 1;
	}
	rate += (u32) (op->keyScale >> (3 - op->envelope.rateScaling)) * (rate > 0);
	if (rate > 63) {
		rate = 63;
	}
	op->envelope.rate = (i32) rate;
	op->envelope.divider = (i32) envelopeRates[rate >> 2].divider;
	op->envelope.steps = envelopeRates[rate >> 2].steps[rate & 3];
}

static void updatePhase(Y, C, O) {
	u32 tuning = op->detune & 3 ? detunes[(op->detune & 3) - 1][op->keyScale & 7] >> (3 - (op->keyScale >> 3)) : 0;
	u32 lfo = y->lfo.clock >> 2 & 0x1f;
	i32 pm = (op->pitch.value * vibratos[channel->vibrato][lfo & 15] >> 9) * (lfo > 15 ? -1 : 1);
	u32 delta = (u32) ((op->pitch.value + pm) << 6 >> (7 - op->octave.value)) & 0xfffff;
	delta = (!(op->detune & 4) ? delta + tuning : delta - tuning) & 0x1ffff;
	op->phase.delta = (op->multiple ? delta * op->multiple : delta >> 1) & 0xfffff;
}

static void updateLevel(Y, C, O) {
	u32 lfo = y->lfo.clock & 0x40 ? y->lfo.clock & 0x3f : ~y->lfo.clock & 0x3f;
	u32 depth = tremolos[op->tremoloEnable * channel->tremolo];
	bool invert = op->ssg.attack != op->ssg.invert && op->envelope.state != Release;
	u32 value = (op->ssg.enable && invert ? 0x200u - op->envelope.value : op->envelope.value) & 0x3ff;
	op->outputLevel = (u16) ((((u32) op->totalLevel << 3) + value + (lfo << 1 >> depth)) << 3);
}

static void updatePitch(Y, C, O) {
	// Only the third channel has a frequency per operator; the others use the fourth operator's.
	op->pitch.value = channel->mode ? op->pitch.reload : channel->operators[3].pitch.reload;
	op->octave.value = channel->mode ? op->octave.reload : channel->operators[3].octave.reload;
	u32 key = op->pitch.value;
	key = key < 0x300 ? 0x300 : key > 0x4ff ? 0x4ff : key;
	op->keyScale = (u8) (((op->octave.value << 2) + ((key - 0x300) >> 7)) & 0x1f);
	updatePhase(y, channel, op);
	updateEnvelope(op);
}

// (These parts, which few samples need, are kept out of the way of what each one does.)
static __attribute__((noinline)) void updateKeyState(Y, C, O) {
	op->keyOn = op->keyLine;
	if (op->keyOn) {
		op->phase.value = 0;
		op->ssg.invert = 0;
		op->envelope.state = Attack;
		updateEnvelope(op);
		if (op->envelope.rate >= 62) {
			op->envelope.value = 0;
		}
	} else {
		op->envelope.state = Release;
		updateEnvelope(op);
		if (op->ssg.enable && op->ssg.attack != op->ssg.invert) {
			op->envelope.value = (0x200 - op->envelope.value) & 0x3ff;
		}
	}
	updateLevel(y, channel, op);
}

static __attribute__((noinline)) void runEnvelope(Y, C, O) {
	if (op->envelope.state == Attack && op->envelope.value == 0) {
		op->envelope.state = Decay;
		updateEnvelope(op);
	}
	u32 sustain = op->envelope.sustainLevel < 15 ? (u32) op->envelope.sustainLevel << 5 : 0x1f << 5;
	if (op->envelope.state == Decay && op->envelope.value >= sustain) {
		op->envelope.state = Sustain;
		updateEnvelope(op);
	}
	u32 value = (u32) y->envelope.clock >> op->envelope.divider;
	u32 step = op->envelope.steps >> ((~value & 7) << 2) & 0xf;
	if (op->envelope.state == Attack) {
		// It stops if the attack rate is raised to the top during the attack.
		if (op->envelope.rate < 62) {
			op->envelope.value = (u16) ((op->envelope.value + (~(u32) op->envelope.value * step >> 4)) & 0x3ff);
		}
	}
	if (op->envelope.state != Attack) {
		if (op->ssg.enable) {
			step = op->envelope.value < 0x200 ? step << 2 : 0;
		}
		u32 next = op->envelope.value + step;
		op->envelope.value = (u16) (next < 0x3ff ? next : 0x3ff);
	}
	updateLevel(y, channel, op);
}

static __attribute__((noinline)) void runSsg(Y, C, O) {
	if (!op->ssg.hold && !op->ssg.alternate) {
		op->phase.value = 0;
	}
	if (!(op->ssg.hold && op->ssg.invert)) {
		op->ssg.invert ^= op->ssg.alternate;
	}
	if (op->envelope.state == Attack) {
		// SSG skips the attack.
	} else if (op->envelope.state != Release && !op->ssg.hold) {
		op->envelope.state = Attack;
		updateEnvelope(op);
		if (op->envelope.rate >= 62) {
			op->envelope.value = 0;
		}
	} else if (op->envelope.state == Release || (op->ssg.hold && op->ssg.attack == op->ssg.invert)) {
		op->envelope.value = 0x3ff;
	}
	updateLevel(y, channel, op);
}

u8 ym2612ReadStatus(const struct Ym2612* y) {
	return (u8) (y->timerA.line << 0 | y->timerB.line << 1);
}

void ym2612WriteAddress(Y, u16 data) {
	y->io.address = data & 0x1ff;
}

void ym2612WriteData(Y, u8 data) {
	u32 address = y->io.address;
	if (soundWrite) {
		soundWrite(address >> 8 ? SOUND_YM2612_1 : SOUND_YM2612_0, (u8) address, data);
	}
	switch (address) {
	case 0x022:
		y->lfo.rate = data & 7;
		y->lfo.enable = BIT(data, 3);
		if (!y->lfo.enable) {
			y->lfo.clock = 0;
			y->lfo.divider = 0;
		}
		break;
	case 0x024:
		y->timerA.period = (u16) ((y->timerA.period & 3) | data << 2);
		break;
	case 0x025:
		y->timerA.period = (u16) ((y->timerA.period & ~3) | (data & 3));
		break;
	case 0x026:
		y->timerB.period = data;
		if (!y->timerB.enable) {
			y->timerB.divider = 0;
		}
		break;
	case 0x027:
		y->timerA.enable = BIT(data, 0);
		y->timerB.enable = BIT(data, 1);
		y->timerA.irq = BIT(data, 2);
		y->timerB.irq = BIT(data, 3);
		if (BIT(data, 4)) {
			y->timerA.line = 0;
		}
		if (BIT(data, 5)) {
			y->timerB.line = 0;
		}
		y->channels[2].mode = data >> 6;
		for (int n = 0; n < 4; ++n) {
			updatePitch(y, &y->channels[2], &y->channels[2].operators[n]);
		}
		break;
	case 0x28: {
		u32 index = data & 7;
		if (index == 3 || index == 7) {
			break;
		}
		if (index >= 4) {
			index--;
		}
		y->channels[index].operators[0].keyLine = BIT(data, 4);
		y->channels[index].operators[1].keyLine = BIT(data, 5);
		y->channels[index].operators[2].keyLine = BIT(data, 6);
		y->channels[index].operators[3].keyLine = BIT(data, 7);
		break;
	}
	case 0x2a:
		y->dac.sample = data;
		break;
	case 0x2b:
		y->dac.enable = BIT(data, 7);
		break;
	}

	if ((address & 3) == 3) {
		return;
	}
	u32 voice = (address >> 8) * 3 + (address & 3);
	u32 index = ((address >> 2 & 3) >> 1 | (address >> 2 & 3) << 1) & 3;  // 0,1,2,3 are 0,2,1,3
	C = &y->channels[voice];
	O = &channel->operators[index];

	switch (address & 0x0f0) {
	case 0x030:
		op->multiple = data & 15;
		op->detune = data >> 4 & 7;
		updatePhase(y, channel, op);
		break;
	case 0x040:
		op->totalLevel = data & 0x7f;
		updateLevel(y, channel, op);
		break;
	case 0x050:
		op->envelope.attackRate = data & 0x1f;
		op->envelope.rateScaling = data >> 6;
		updateEnvelope(op);
		updatePhase(y, channel, op);
		break;
	case 0x060:
		op->envelope.decayRate = data & 0x1f;
		op->tremoloEnable = BIT(data, 7);
		updateEnvelope(op);
		updateLevel(y, channel, op);
		break;
	case 0x070:
		op->envelope.sustainRate = data & 0x1f;
		updateEnvelope(op);
		break;
	case 0x080:
		op->envelope.releaseRate = (u8) ((data & 15) << 1 | 1);
		op->envelope.sustainLevel = data >> 4;
		updateEnvelope(op);
		break;
	case 0x090:
		op->ssg.enable = BIT(data, 3);
		op->ssg.hold = op->ssg.enable ? BIT(data, 0) : 0;
		op->ssg.alternate = op->ssg.enable ? BIT(data, 1) : 0;
		op->ssg.attack = op->ssg.enable ? BIT(data, 2) : 0;
		updateLevel(y, channel, op);
		break;
	}

	switch (address & 0x0fc) {
	case 0x0a0:
		channel->operators[3].pitch.reload = channel->operators[3].pitch.latch | data;
		channel->operators[3].octave.reload = channel->operators[3].octave.latch;
		for (int n = 0; n < 4; ++n) {
			updatePitch(y, channel, &channel->operators[n]);
		}
		break;
	case 0x0a4:
		channel->operators[3].pitch.latch = (u16) (data << 8 & 0x7ff);
		channel->operators[3].octave.latch = data >> 3 & 7;
		break;
	case 0x0a8:
		if (address == 0x0a9) {
			index = 0;
		}
		if (address == 0x0aa) {
			index = 1;
		}
		if (address == 0x0a8) {
			index = 2;
		}
		op = &y->channels[2].operators[index];
		op->pitch.reload = op->pitch.latch | data;
		op->octave.reload = op->octave.latch;
		updatePitch(y, &y->channels[2], op);
		break;
	case 0x0ac:
		if (address == 0x0ad) {
			index = 0;
		}
		if (address == 0x0ae) {
			index = 1;
		}
		if (address == 0x0ac) {
			index = 2;
		}
		op = &y->channels[2].operators[index];
		op->pitch.latch = (u16) (data << 8 & 0x7ff);
		op->octave.latch = data >> 3 & 7;
		break;
	case 0x0b0:
		channel->algorithm = data & 7;
		channel->feedback = data >> 3 & 7;
		break;
	case 0x0b4:
		channel->vibrato = data & 7;
		channel->tremolo = data >> 4 & 3;
		channel->rightEnable = BIT(data, 6);
		channel->leftEnable = BIT(data, 7);
		for (int n = 0; n < 4; ++n) {
			updateLevel(y, channel, &channel->operators[n]);
			updatePhase(y, channel, &channel->operators[n]);
		}
		break;
	}
}

enum { SILENCE = 0x1a00 };  // the level from which on an operator gives 0, a floor of -78 dB

static inline i32 wave(const struct Ym2612Operator* op, u32 modulation) {
	i32 x = (i32) ((modulation >> 1) + (op->phase.value >> 10));
	i32 y = sine[x & 0x3ff] + op->outputLevel;
	return y < SILENCE ? pow2[y & 0x1ff] * 4 >> (y >> 9) : 0;
}

static inline i32 clampBits(i32 x, i32 limit) {
	return x > limit - 1 ? limit - 1 : x < -limit ? -limit : x;
}

// A channel whose operators are all released to silence, keyed off, without SSG-EG, and whose last
// outputs were all 0: each sample it is clocked it would only move its phases on (which a key-on resets)
// and give 0 again.
static inline bool quiet(const struct Ym2612Operator* op) {
	for (int n = 0; n < 4; ++n) {
		if (op[n].keyOn | op[n].keyLine | op[n].ssg.enable | op[n].output | op[n].prior || op[n].envelope.state != Release ||
		    op[n].envelope.value != 0x3ff) {
			return false;
		}
	}
	return !op[0].priorBuffer;
}

static inline void timers(Y) {
	y->timerA.counter = (y->timerA.counter + 1) & 0x3ff;
	if (!y->timerA.counter) {
		y->timerA.line |= y->timerA.irq & y->timerA.enableLatch;
	}
	if (y->timerA.enableLatch < y->timerA.enable || !y->timerA.counter) {
		y->timerA.counter = y->timerA.period;
	}
	y->timerA.enableLatch = y->timerA.enable;

	y->timerB.divider = (y->timerB.divider + 1) & 15;
	if (!y->timerB.divider && !++y->timerB.counter) {
		y->timerB.line |= y->timerB.irq & y->timerB.enableLatch;
	}
	if (y->timerB.enableLatch < y->timerB.enable || (!y->timerB.counter && !y->timerB.divider)) {
		y->timerB.counter = y->timerB.period;  // the divider isn't reset
	}
	y->timerB.enableLatch = y->timerB.enable;
}

void ym2612Timers(Y) {
	timers(y);
}

u8 ym2612Chip = YM2612_DISCRETE;

void ym2612Clock(Y, i16 out[2]) {
	i32 left = 0, right = 0;
	timers(y);
	const bool ladder = ym2612Chip == YM2612_DISCRETE;
	const i32 sumMask = ym2612Chip == YM2612_FULL ? -1 : -(1 << 5), outMask = sumMask;

	if (++y->envelope.divider == 3) {
		y->envelope.divider = 0;
		// A 12-bit counter that skips zero.
		y->envelope.clock = (y->envelope.clock + 1) & 0xfff;
		if (!y->envelope.clock) {
			y->envelope.clock = 1;
		}
	}

	if (y->lfo.enable && ++y->lfo.divider >= lfoDividers[y->lfo.rate]) {
		y->lfo.divider = 0;
		y->lfo.clock++;
		for (int c = 0; c < 6; ++c) {
			for (int n = 0; n < 4; ++n) {
				updatePhase(y, &y->channels[c], &y->channels[c].operators[n]);
				updateLevel(y, &y->channels[c], &y->channels[c].operators[n]);
			}
		}
	}

	for (int c = 0; c < 6; ++c) {
		C = &y->channels[c];
		struct Ym2612Operator* op = channel->operators;
		const i32 modMask = -(1 << 1);
#define old(n) (op[n].prior & modMask)
#define mod(n) (op[n].output & modMask)
#define out(n) (op[n].output & sumMask)

		i32 accumulator = 0;
		if (quiet(op)) {
			goto voice;  // (nothing it does can be heard, or matters once it is keyed on)
		}
		op[0].priorBuffer = op[0].prior;
		for (int n = 0; n < 4; ++n) {
			op[n].prior = op[n].output;
		}
		for (int n = 0; n < 4; ++n) {
			if (__builtin_expect(op[n].keyOn != op[n].keyLine, 0)) {
				updateKeyState(y, channel, &op[n]);
			}
			op[n].phase.value = (op[n].phase.value + op[n].phase.delta) & 0xfffff;
			if (__builtin_expect(op[n].ssg.enable && op[n].envelope.value >= 0x200, 0)) {
				runSsg(y, channel, &op[n]);
			}
			if (!y->envelope.divider && !(y->envelope.clock & ((1 << op[n].envelope.divider) - 1))) {
				runEnvelope(y, channel, &op[n]);
			}
		}

		if (op[0].outputLevel >= SILENCE && op[1].outputLevel >= SILENCE && op[2].outputLevel >= SILENCE && op[3].outputLevel >= SILENCE) {
			op[0].output = op[1].output = op[2].output = op[3].output = 0;  // whatever modulates them
			goto voice;
		}
		i32 feedback = modMask & ((op[0].prior + op[0].priorBuffer) >> (9 - channel->feedback));
		op[0].output = (i16) wave(&op[0], (u32) (feedback * (channel->feedback > 0)));

		// The operators run in the order 0-2-1-3, so one's new output isn't there for the next.
		switch (channel->algorithm) {
		case 0:
			op[1].output = (i16) wave(&op[1], (u32) mod(0));
			op[2].output = (i16) wave(&op[2], (u32) old(1));
			op[3].output = (i16) wave(&op[3], (u32) mod(2));
			accumulator += out(3);
			break;
		case 1:
			op[1].output = (i16) wave(&op[1], 0);
			op[2].output = (i16) wave(&op[2], (u32) (old(0) + old(1)));
			op[3].output = (i16) wave(&op[3], (u32) mod(2));
			accumulator += out(3);
			break;
		case 2:
			op[1].output = (i16) wave(&op[1], 0);
			op[2].output = (i16) wave(&op[2], (u32) old(1));
			op[3].output = (i16) wave(&op[3], (u32) (mod(0) + mod(2)));
			accumulator += out(3);
			break;
		case 3:
			op[1].output = (i16) wave(&op[1], (u32) mod(0));
			op[2].output = (i16) wave(&op[2], 0);
			op[3].output = (i16) wave(&op[3], (u32) (old(1) + mod(2)));
			accumulator += out(3);
			break;
		case 4:
			op[1].output = (i16) wave(&op[1], (u32) mod(0));
			op[2].output = (i16) wave(&op[2], 0);
			op[3].output = (i16) wave(&op[3], (u32) mod(2));
			accumulator += out(1) + out(3);
			break;
		case 5:
			op[1].output = (i16) wave(&op[1], (u32) mod(0));
			op[2].output = (i16) wave(&op[2], (u32) old(0));
			op[3].output = (i16) wave(&op[3], (u32) mod(0));
			accumulator += out(1) + out(2) + out(3);
			break;
		case 6:
			op[1].output = (i16) wave(&op[1], (u32) mod(0));
			op[2].output = (i16) wave(&op[2], 0);
			op[3].output = (i16) wave(&op[3], 0);
			accumulator += out(1) + out(2) + out(3);
			break;
		case 7:
			op[1].output = (i16) wave(&op[1], 0);
			op[2].output = (i16) wave(&op[2], 0);
			op[3].output = (i16) wave(&op[3], 0);
			accumulator += out(0) + out(1) + out(2) + out(3);
			break;
		}
#undef old
#undef mod
#undef out

	voice:;
		i32 voiceData = clampBits(accumulator, 1 << 13) & outMask;
		if (y->dac.enable && c == 5) {
			voiceData = ((i32) y->dac.sample - 0x80) * 64;
		}
		// The DAC's output with its voltage offset (crossover distortion).
		i32 voiceLeft, voiceRight;
		if (!ladder) {
			voiceLeft = channel->leftEnable * voiceData;
			voiceRight = channel->rightEnable * voiceData;
		} else if (voiceData < 0) {
			voiceLeft = channel->leftEnable * (voiceData + (1 << 5)) - (4 << 5);
			voiceRight = channel->rightEnable * (voiceData + (1 << 5)) - (4 << 5);
		} else {
			voiceLeft = channel->leftEnable * (voiceData + (0 << 5)) + (4 << 5);
			voiceRight = channel->rightEnable * (voiceData + (0 << 5)) + (4 << 5);
		}
		if (y->gain[c] != 100) {
			voiceLeft = voiceLeft * y->gain[c] / 100;
			voiceRight = voiceRight * y->gain[c] / 100;
		}
		left += voiceLeft;
		right += voiceRight;
	}

	out[0] = (i16) clampBits(left, 1 << 15);
	out[1] = (i16) clampBits(right, 1 << 15);
}

void ym2612Power(Y) {
	memset(y->gain, 100, sizeof(y->gain));
	memset(&y->io, 0, sizeof(y->io));
	memset(&y->lfo, 0, sizeof(y->lfo));
	memset(&y->envelope, 0, sizeof(y->envelope));
	memset(&y->timerA, 0, sizeof(y->timerA));
	memset(&y->timerB, 0, sizeof(y->timerB));
	y->dac.enable = 0;
	y->dac.sample = 0x80;
	for (int c = 0; c < 6; ++c) {
		C = &y->channels[c];
		channel->leftEnable = 1;
		channel->rightEnable = 1;
		channel->algorithm = 0;
		channel->feedback = 0;
		channel->vibrato = 0;
		channel->tremolo = 0;
		channel->mode = 0;
		// One operator at a time, as ares does: on a restart the first three take the fourth's old pitch.
		for (int n = 0; n < 4; ++n) {
			O = &channel->operators[n];
			memset(op, 0, sizeof(*op));
			op->outputLevel = 0x1fff;
			op->envelope.state = Release;
			op->envelope.divider = 11;
			op->envelope.value = 0x3ff;
			op->envelope.releaseRate = 1;
			updatePitch(y, channel, op);
			updateLevel(y, channel, op);
		}
	}

	// ares's own sums, long double where it uses one.
	static const long double pi = 3.14159265358979323846;
	const u32 positive = 0, negative = 1;
	for (i32 x = 0; x <= 0xff; x++) {
		i32 v = (i32) (-256 * logl(sinl((2 * x + 1) * pi / 1024)) / log(2) + 0.5);
		sine[0x000 + x] = (u16) (positive + (u32) (v << 1));
		sine[0x1ff - x] = (u16) (positive + (u32) (v << 1));
		sine[0x200 + x] = (u16) (negative + (u32) (v << 1));
		sine[0x3ff - x] = (u16) (negative + (u32) (v << 1));
	}
	for (i32 v = 0; v <= 0xff; v++) {
		i32 z = (i32) (1024 * pow(2, (0xff - v) / 256.0) + 0.5);
		pow2[positive + (u32) (v << 1)] = (i16) +z;
		pow2[negative + (u32) (v << 1)] = (i16) ~z;  // not -z
	}
}
