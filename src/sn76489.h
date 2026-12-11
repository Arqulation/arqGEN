/* Copyright (c) 2004-2025 ares team, Near et al
 * Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Ported from ares (ISC); see LICENSES/ISC-ares.txt. */
#ifndef ARQ_GEN_SN76489_H
#define ARQ_GEN_SN76489_H

#include "common.h"

// Texas Instruments SN76489: three tones and a noise channel.

struct Sn76489 {
	u8 gain[4];  // each channel's volume in percent (100 at power-on), for the mixing of whoever has the chip
	struct Sn76489Tone {
		u8 volume;
		u16 counter, pitch;
		u8 output;
	} tone[3];
	struct Sn76489Noise {
		u8 volume;
		u16 counter, pitch;
		u8 enable, rate;
		u16 lfsr;
		u8 flip, output;
	} noise;
	struct {
		u8 type, channel;
	} latch;
};

void sn76489Power(struct Sn76489* s);
// After a save state is put back into s: what it says brought into range, as the chip's writes leave it
// (a no-op for a state the chip saved itself).
void sn76489Loaded(struct Sn76489* s);
void sn76489Write(struct Sn76489* s, u8 data);
// One step of the chip: each channel's volume (0 loudest, 15 silent) as it sounds now.
void sn76489Clock(struct Sn76489* s, u8 output[4]);
// The steps to come in which no channel that can be heard changes (each the same sample), and those
// steps run at once.
u32 sn76489Quiet(const struct Sn76489* s);
void sn76489Skip(struct Sn76489* s, u32 steps);
// Channel n's level, from a mixer's table of levels by attenuation, at the channel's gain.
static inline double sn76489Level(const struct Sn76489* s, const double* volume, const u8 output[4], int n) {
	return s->gain[n] == 100 ? volume[output[n]] : volume[output[n]] * s->gain[n] / 100.0;
}

#endif
