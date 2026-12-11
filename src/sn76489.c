/* Copyright (c) 2004-2025 ares team, Near et al
 * Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Ported from ares (ISC); see LICENSES/ISC-ares.txt. */
#include "sn76489.h"

#include <string.h>

void sn76489Clock(struct Sn76489* s, u8 output[4]) {
	for (int n = 0; n < 3; ++n) {
		struct Sn76489Tone* t = &s->tone[n];
		if (!t->counter || !--t->counter) {
			t->counter = t->pitch;
			t->output ^= 1;
		}
		output[n] = t->output ? t->volume : 15;
	}
	struct Sn76489Noise* noise = &s->noise;
	if (!noise->counter || !--noise->counter) {
		static const u16 rates[3] = { 0x10, 0x20, 0x40 };
		noise->counter = noise->rate < 3 ? rates[noise->rate] : noise->pitch;
		// On the 0 to 1 transition.
		if (noise->flip ^= 1) {
			noise->output = BIT(noise->lfsr, 0);
			noise->lfsr = (u16) ((BIT(noise->lfsr, 0) ^ (BIT(noise->lfsr, 3) & noise->enable)) << 15 | noise->lfsr >> 1);
		}
	}
	output[3] = noise->output ? noise->volume : 15;
}

// The steps before the next in which a counter of a channel that can be heard runs out: nothing the
// chip gives changes in them. (A silent channel's are moved on as they would go: sn76489Skip.)
u32 sn76489Quiet(const struct Sn76489* chip) {
	u32 quiet = ~0u;
	if (chip->noise.volume != 15) {
		quiet = chip->noise.counter ? chip->noise.counter - 1u : 0u;
	}
	for (int n = 0; n < 3; ++n) {
		if (chip->tone[n].volume != 15) {
			u32 left = chip->tone[n].counter ? chip->tone[n].counter - 1u : 0u;
			quiet = left < quiet ? left : quiet;
		}
	}
	return quiet;
}

// A counter run steps on, as sn76489Clock would take it: how many times it runs out (and reloads).
static u32 psgCount(u16* counter, u16 reload, u32 run) {
	u32 first = *counter ? *counter : 1;  // (at 0 it runs out at once)
	if (run < first) {
		*counter = (u16) (*counter - run);
		return 0;
	}
	run -= first;
	u32 period = reload ? reload : 1;
	u32 more = run / period;
	*counter = reload ? (u16) (reload - run % period) : 0;
	return 1 + more;
}

void sn76489Skip(struct Sn76489* chip, u32 run) {
	for (int n = 0; n < 3; ++n) {
		struct Sn76489Tone* t = &chip->tone[n];
		u32 outs = psgCount(&t->counter, t->pitch, run);
		t->output ^= outs & 1;
	}
	struct Sn76489Noise* noise = &chip->noise;
	static const u16 rates[3] = { 0x10, 0x20, 0x40 };
	u32 outs = psgCount(&noise->counter, noise->rate < 3 ? rates[noise->rate] : noise->pitch, run);
	for (u32 n = 0; n < outs; ++n) {
		if (noise->flip ^= 1) {
			noise->output = BIT(noise->lfsr, 0);
			noise->lfsr = (u16) ((BIT(noise->lfsr, 0) ^ (BIT(noise->lfsr, 3) & noise->enable)) << 15 | noise->lfsr >> 1);
		}
	}
}

void sn76489Write(struct Sn76489* s, u8 data) {
	if (soundWrite) {
		soundWrite(SOUND_SN76489, 0, data);
	}
	if (BIT(data, 7)) {
		s->latch.type = BIT(data, 4);
		s->latch.channel = BITS(data, 5, 6);
		if (s->latch.type) {
			if (s->latch.channel < 3) {
				s->tone[s->latch.channel].volume = BITS(data, 0, 3);
			} else {
				s->noise.volume = BITS(data, 0, 3);
			}
			return;
		}
		if (s->latch.channel < 3) {
			struct Sn76489Tone* t = &s->tone[s->latch.channel];
			t->pitch = (u16) ((t->pitch & ~0xf) | BITS(data, 0, 3));
		}
	} else if (!s->latch.type) {
		if (s->latch.channel < 3) {
			struct Sn76489Tone* t = &s->tone[s->latch.channel];
			t->pitch = (u16) ((t->pitch & 0xf) | BITS(data, 0, 5) << 4);
		}
	} else {
		return;
	}
	if (s->latch.channel == 2) {
		s->noise.pitch = s->tone[2].pitch;
	}
	if (s->latch.channel == 3) {
		s->noise.rate = BITS(data, 0, 1);
		s->noise.enable = BIT(data, 2);
		s->noise.lfsr = 0x8000;
	}
}

void sn76489Power(struct Sn76489* s) {
	memset(s, 0, sizeof(*s));
	memset(s->gain, 100, sizeof(s->gain));
	s->tone[0].volume = s->tone[1].volume = s->tone[2].volume = s->noise.volume = 15;
	s->noise.lfsr = 0x8000;
}

// The volumes to 0 to 15 (an index into a mixer's table of levels), the latch and the noise's fields to
// their bits, and the outputs and the noise's flip to 0 or 1.
void sn76489Loaded(struct Sn76489* s) {
	for (int n = 0; n < 3; ++n) {
		s->tone[n].volume &= 15;
		s->tone[n].output &= 1;
	}
	s->noise.volume &= 15;
	s->noise.rate &= 3;
	s->noise.enable &= 1;
	s->noise.flip &= 1;
	s->noise.output &= 1;
	s->latch.type &= 1;
	s->latch.channel &= 3;
}
