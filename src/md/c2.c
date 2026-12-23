/* Copyright (c) David Haywood, Aaron Giles
 * Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: BSD-3-Clause AND GPL-2.0-or-later
 *
 * After MAME's sega/segac2.cpp and sega/315_5296.cpp (BSD-3-Clause; see LICENSES/BSD-3-Clause-MAME.txt). */
#include "md.h"

#include "c2.h"
#include "crc32.h"
#include "inplace.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct C2 c2;
struct C2Inputs c2Inputs;
bool mdC2, c2Hz60;
const struct C2Set* c2Set;
void (*mdC2Sample)(double sample);
u16 c2Pens[128];
bool c2PensStale;

static u8* speechRom;
static u32 speechBanks;  // of 128 KiB
static struct Upd7759Rom speech;  // the bank in use
static u8 answers[256];           // the protection chip's
static u16 rgb[2048];             // the colours as dots of the picture

// The protection chip: a table, by the nibble before the last and what it said to that.

// Each chip's four equations, from the lowest bit: x1 XOR (x2 OR x3 OR x4), where an x is some of the eight bits of the table's
// address ANDed. A term is the bits it wants set, and in the upper byte those it wants clear. The first line of each is x1.
// MAME has them from what the games want to read.
#define T(set, clear) ((set) | (clear) << 8)
#define B(n) (1 << (n))
enum { NEVER = 0x0101, ALWAYS = 0 };  // (a bit both set and clear; nothing asked)
struct Protection {
	const char* init;
	uint16_t bits[4][5];  // the XOR's one side in 0 and 1 (ORed), the other's in 2 to 4
};
static const struct Protection protections[] = {
	{ "columns", {
		{ T(B(2), 0), NEVER, T(B(7), B(0)), T(B(4) | B(6), 0), NEVER },
		{ T(0, B(0)), NEVER, T(B(2), 0), T(B(5) | B(7), B(6)), NEVER },
		{ T(B(3), 0), NEVER, T(B(0) | B(1), 0), T(B(4) | B(6), 0), NEVER },
		{ T(B(1), 0), NEVER, T(B(0) | B(1), 0), T(B(4) | B(5), 0), T(B(7), B(6)) } } },
	{ "columns2", {
		{ T(B(2), 0), NEVER, T(B(1), 0), T(B(4) | B(5), 0), NEVER },
		{ T(B(0) | B(3) | B(4), 0), NEVER, T(B(6), 0), T(B(5) | B(7), 0), NEVER },
		{ T(B(3) | B(4), B(2)), NEVER, T(B(5), 0), T(B(0) | B(1), 0), T(B(4) | B(6), 0) },
		{ T(B(0) | B(1) | B(2), 0), NEVER, T(B(4), B(6)), T(B(6) | B(7), 0), NEVER } } },
	{ "tfrceac", {  // (its second bit's other side is an AND of two ORs: neither of the first nor of the second pair set, turned round)
		{ T(0, B(2)), NEVER, T(B(0), B(7)), T(B(3) | B(4), 0), NEVER },
		{ T(B(4) | B(7), B(5)), ALWAYS, T(B(0) | B(3), 0), T(B(6) | B(7), 0), NEVER },
		{ T(B(2), 0), NEVER, T(B(4) | B(7), B(5)), T(B(6), B(1)), NEVER },
		{ T(B(0), 0), NEVER, T(B(1) | B(4) | B(6), 0), T(B(1) | B(4) | B(7), 0), NEVER } } },
	{ "borench", {
		{ T(B(1) | B(2) | B(3) | B(7), 0), NEVER, T(B(5), 0), T(0, B(0) | B(4)), NEVER },
		{ T(B(3) | B(5), B(2)), NEVER, T(B(1), 0), T(B(0), B(4)), NEVER },
		{ T(B(1), B(4) | B(6)), NEVER, T(B(2), 0), T(B(3), 0), T(B(5) | B(7), 0) },
		{ T(B(5) | B(6), B(0)), T(B(5) | B(7), B(0)), T(B(1), 0), T(B(3) | B(4), 0), NEVER } } },
	{ "ribbit", {
		{ T(B(0) | B(4), 0), NEVER, T(B(1) | B(2), 0), T(B(3), 0), T(0, B(5)) },
		{ T(B(1) | B(5), 0), NEVER, T(B(2) | B(3), 0), T(B(0), 0), T(0, B(6)) },
		{ T(B(2) | B(7), 0), NEVER, T(B(0) | B(3), 0), T(0, B(1)), T(B(7), 0) },
		{ T(B(3) | B(6), 0), NEVER, T(B(0) | B(1), 0), T(0, B(2)), T(B(4), 0) } } },
	{ "twinsqua", {
		{ T(B(2), B(5)), NEVER, T(B(3), 0), T(0, B(4)), NEVER },
		{ T(B(0) | B(4), B(2)), NEVER, T(0, B(0)), T(0, B(4)), T(0, B(6)) },
		{ T(B(3), B(5)), NEVER, T(B(4) | B(7), 0), NEVER, NEVER },
		{ T(B(1), 0), NEVER, T(0, B(3) | B(6)), T(B(4), B(6)), T(B(3), B(1) | B(4)) } } },
	{ "puyo", {
		{ T(B(7), B(3)), NEVER, T(0, B(0) | B(1)), T(0, B(1) | B(4)), NEVER },
		{ T(B(3) | B(5), 0), NEVER, T(0, B(2)), T(B(4), 0), T(B(6), 0) },
		{ T(0, B(2) | B(5)), NEVER, T(B(1), 0), T(0, B(3)), T(0, B(6)) },
		{ T(B(1), 0), NEVER, T(B(0) | B(3) | B(7), 0), T(B(4), 0), NEVER } } },
	{ "tantr", {
		{ T(B(0) | B(4), 0), NEVER, T(B(5), 0), T(0, B(6)), T(B(7), B(3)) },
		{ T(B(2) | B(6), 0), NEVER, T(B(1) | B(5), 0), T(B(3) | B(4), 0), NEVER },
		{ T(B(2), B(0)), NEVER, T(B(4), 0), T(B(7), 0), T(B(1), B(5)) },
		{ T(B(7), B(2)), NEVER, T(0, B(0)), T(B(1), 0), T(B(3) | B(6), 0) } } },
	{ "tantrkor", {
		{ T(0, B(1) | B(7)), NEVER, T(0, B(2) | B(4)), NEVER, NEVER },
		{ T(B(2) | B(6), 0), NEVER, T(B(0) | B(1), 0), NEVER, NEVER },
		{ T(0, B(3) | B(6)), NEVER, T(B(1), 0), T(0, B(4)), NEVER },
		{ T(0, B(0) | B(2)), NEVER, T(B(5), B(6)), NEVER, NEVER } } },
	{ "potopoto", {
		{ T(0, B(2) | B(4)), NEVER, T(B(3), B(1)), NEVER, NEVER },
		{ T(B(0) | B(5), 0), NEVER, T(B(2), 0), T(0, B(7)), NEVER },
		{ T(B(0) | B(6), 0), NEVER, T(B(7), B(1)), NEVER, NEVER },
		{ T(B(0), B(7)), NEVER, T(0, B(1) | B(6)), NEVER, NEVER } } },
	{ "stkclmnj", {
		{ T(B(1) | B(4), 0), NEVER, T(B(5) | B(2), 0), NEVER, NEVER },
		{ T(B(6), B(2)), NEVER, T(B(7), B(5)), NEVER, NEVER },
		{ T(B(6), B(3)), NEVER, T(0, B(5) | B(1)), NEVER, NEVER },
		{ T(B(5), B(3)), NEVER, T(0, B(6)), T(0, B(7)), NEVER } } },
	{ "stkclmns", {
		{ T(B(2) | B(4), 0), NEVER, T(B(1), 0), T(0, B(3)), NEVER },
		{ T(B(0) | B(5), 0), NEVER, T(B(2) | B(7), 0), NEVER, NEVER },
		{ T(B(0), B(6)), NEVER, T(B(1), B(7)), NEVER, NEVER },
		{ T(B(0), B(7)), NEVER, T(B(6), B(1)), NEVER, NEVER } } },
	{ "ichirj", {
		{ T(B(2) | B(4), 0), NEVER, T(0, B(5) | B(2)), NEVER, NEVER },
		{ T(B(2), B(6)), NEVER, T(B(5) | B(7), 0), NEVER, NEVER },
		{ T(B(6), B(3)), NEVER, T(0, B(5) | B(1)), NEVER, NEVER },
		{ T(B(5), B(1)), NEVER, T(B(7), B(5)), NEVER, NEVER } } },
	{ "ichir", {
		{ T(B(4), B(2)), NEVER, T(B(5), B(2)), NEVER, NEVER },
		{ T(B(1) | B(6), 0), NEVER, T(B(5), 0), T(B(7), 0), NEVER },
		{ T(B(6), B(3)), NEVER, T(0, B(5) | B(3)), NEVER, NEVER },
		{ T(B(0), B(5)), NEVER, T(B(5) | B(7), 0), NEVER, NEVER } } },
	{ "ichirk", {
		{ T(B(4), B(2)), NEVER, T(B(5), B(1)), NEVER, NEVER },
		{ T(B(0) | B(6), 0), NEVER, T(B(5) | B(4), 0), NEVER, NEVER },
		{ T(0, B(1) | B(6)), NEVER, T(B(3), B(5)), NEVER, NEVER },
		{ T(B(1) | B(5), 0), NEVER, T(B(6) | B(7), 0), NEVER, NEVER } } },
	{ "puyopuy2", {
		{ T(0, B(0) | B(7)), NEVER, T(B(1), 0), T(0, B(4)), T(0, B(6)) },
		{ T(B(0), B(6)), NEVER, T(B(3) | B(5), 0), NEVER, NEVER },
		{ T(0, B(4) | B(7)), NEVER, T(B(0), 0), T(0, B(6)), NEVER },
		{ T(B(4), B(1)), NEVER, T(B(2), B(3)), NEVER, NEVER } } },
	{ "zunkyou", {
		{ T(B(6), B(1)), NEVER, T(B(7), B(5)), NEVER, NEVER },
		{ T(B(0), B(5)), NEVER, T(0, B(3)), T(B(4), 0), NEVER },
		{ T(B(2), B(3)), NEVER, T(B(4), B(5)), NEVER, NEVER },
		{ T(B(0), B(4)), NEVER, T(0, B(2) | B(6)), NEVER, NEVER } } },
	{ "pclubj", {
		{ ALWAYS, NEVER, NEVER, NEVER, NEVER }, { ALWAYS, NEVER, NEVER, NEVER, NEVER },
		{ ALWAYS, NEVER, NEVER, NEVER, NEVER }, { ALWAYS, NEVER, NEVER, NEVER, NEVER } } },
	{ "pclubjv2", {
		{ T(B(3), B(4)), NEVER, T(0, B(1) | B(7)), T(B(6), 0), NEVER },
		{ T(B(0) | B(5), 0), NEVER, T(B(2), B(6)), NEVER, NEVER },
		{ T(B(6), B(1)), NEVER, T(B(3), 0), T(0, B(5)), T(0, B(1)) },
		{ T(0, B(2) | B(7)), NEVER, T(0, B(0)), T(0, B(4)), NEVER } } },
	{ "pclubjv3", {  // (not known: the one before it's)
		{ T(B(3), B(4)), NEVER, T(0, B(1) | B(7)), T(B(6), 0), NEVER },
		{ T(B(0) | B(5), 0), NEVER, T(B(2), B(6)), NEVER, NEVER },
		{ T(B(6), B(1)), NEVER, T(B(3), 0), T(0, B(5)), T(0, B(1)) },
		{ T(0, B(2) | B(7)), NEVER, T(0, B(0)), T(0, B(4)), NEVER } } },
	{ "pclubjv4", {
		{ T(B(4), B(2)), NEVER, T(B(1), B(6) | B(3)), NEVER, NEVER },
		{ T(0, B(3) | B(4)), NEVER, T(B(0) | B(5), B(6)), NEVER, NEVER },
		{ T(0, B(0)), NEVER, T(B(3) | B(4), 0), NEVER, NEVER },
		{ T(B(7), B(1)), NEVER, T(B(5), B(7)), NEVER, NEVER } } },
	{ "pclubjv5", {
		{ T(B(5), B(1)), NEVER, T(0, B(2) | B(6)), NEVER, NEVER },
		{ T(B(4), B(0)), NEVER, T(0, B(3) | B(7)), NEVER, NEVER },
		{ T(B(7), B(3)), NEVER, T(0, B(0)), T(0, B(4)), NEVER },
		{ T(B(6), B(2)), NEVER, T(0, B(1) | B(5)), NEVER, NEVER } } },
	{ "noprot", { { NEVER, NEVER, NEVER, NEVER, NEVER }, { NEVER, NEVER, NEVER, NEVER, NEVER }, { NEVER, NEVER, NEVER, NEVER, NEVER }, { NEVER, NEVER, NEVER, NEVER, NEVER } } },
};
#undef T
#undef B

static bool term(u16 t, unsigned at) {
	unsigned const set = t & 0xff, clear = t >> 8;
	return (at & set) == set && !(at & clear);
}

static bool makeAnswers(const char* chip) {
	const struct Protection* p = NULL;
	for (size_t n = 0; n < sizeof(protections) / sizeof(protections[0]); ++n) {
		p = !strcmp(chip, protections[n].init) ? &protections[n] : p;
	}
	if (!p) {
		return false;
	}
	for (unsigned at = 0; at < 256; ++at) {
		unsigned answer = 0;
		for (unsigned bit = 0; bit < 4; ++bit) {
			const u16* const b = p->bits[bit];
			bool const one = b[1] == ALWAYS ? !term(b[0], at) : term(b[0], at) || term(b[1], at);
			answer |= (unsigned) (one != (term(b[2], at) || term(b[3], at) || term(b[4], at))) << bit;
		}
		answers[at] = (u8) answer;
	}
	return true;
}

// The colours: bits 0-3, 4-7 and 8-11 are red, green and blue, and 12-14 the lowest bit of each.

static void colorMake(unsigned n) {
	unsigned const w = c2.color[n];
	unsigned const r = (w << 1 & 0x1e) | (w >> 12 & 1), g = (w >> 3 & 0x1e) | (w >> 13 & 1), b = (w >> 7 & 0x1e) | (w >> 14 & 1);
	rgb[n] = (u16) (0x8000 | b << 10 | g << 5 | r);
}

// Which one the 68000 reaches.
static unsigned colorAt(unsigned n) {
	n &= 0x1ff;
	return c2.bank * 0x200u + (!c2.shuffled ? n : (n << 1 & 0x100) | (n << 2 & 0x80) | (~n >> 2 & 0x40) | (n >> 1 & 0x20) | (n & 0x1f));
}

void c2PensMake(void) {
	c2PensStale = false;
	for (unsigned i = 0; i < 4; ++i) {
		unsigned b = c2.back * 0x40u + i * 0x10, s = 0x100 + c2.sprites * 0x40u + i * 0x10;
		if (c2.shuffled) {
			// (the protection chip crosses the VDP's lines as it does the 68000's, the sprites' otherwise)
			b = (b << 1 & 0x180) + (~b >> 2 & 0x40) + (b & 0x30);
			s = (~s << 2 & 0x100) + (s << 2 & 0x80) + (~s >> 2 & 0x40) + (s >> 2 & 0x20) + (s & 0x10);
		}
		for (unsigned n = 0; n < 16; ++n) {
			c2Pens[i * 16 + n] = c2.shown ? rgb[c2.bank * 0x200u + b + n] : 0x8000;
			c2Pens[64 + i * 16 + n] = c2.shown ? rgb[c2.bank * 0x200u + s + n] : 0x8000;
		}
	}
}

// Sound.

void c2Irq(void) {
	if (ym2612ReadStatus(&md.opn2.chip) & 3) {
		mdCpuRaise(MD_IRQ_FM);
	} else {
		mdCpuLower(MD_IRQ_FM);
	}
}

// The clock at which one of the YM3438's timers may next ask for an interrupt (or an earlier one).
u64 c2TimerClock(void) {
	const struct Ym2612* y = &md.opn2.chip;
	u32 samples = ~0u;
	if (y->timerA.enable && y->timerA.irq && !y->timerA.line) {
		samples = y->timerA.enableLatch ? 0x400u - y->timerA.counter : 1;
	}
	if (y->timerB.enable && y->timerB.irq && !y->timerB.line) {
		u32 const b = y->timerB.enableLatch ? (0x100u - y->timerB.counter) * 16 - y->timerB.divider : 1;
		samples = b < samples ? b : samples;
	}
	if (samples == ~0u) {
		return ~(u64) 0;
	}
	return md.opn2Thread.clock + (u64) (samples - md.opn2.stepped) * 144 * md.opn2Thread.scalar;
}

enum { SAMPLE_CLOCKS = 16 };

void c2RunTo(u64 clock) {
	if (!(c2.thread.clock < clock)) {
		return;
	}
	u64 const steps = (clock - c2.thread.clock) / c2.thread.scalar + 1;
	c2.thread.clock += steps * c2.thread.scalar;
	if (!speechBanks) {
		return;
	}
	struct Upd7759* const u = &c2.speech;
	for (i32 left = (i32) steps; left > 0;) {
		bool const busy = upd7759Busy(u);
		i32 step = SAMPLE_CLOCKS - c2.summed;
		step = step < left ? step : left;
		step = busy && u->left < step ? u->left : step;
		c2.sum += busy ? u->sample * step : 0;
		c2.summed = (u8) (c2.summed + step);
		left -= step;
		if (c2.summed == SAMPLE_CLOCKS) {
			if (mdC2Sample) {
				mdC2Sample(c2.sum / (256.0 * SAMPLE_CLOCKS));
			}
			c2.sum = 0, c2.summed = 0;
		}
		if (busy && (u->left -= step) <= 0) {
			upd7759Step(u, &speech);
		}
	}
}

static void speechBank(void) {
	unsigned const n = speechBanks > 1 ? (unsigned) (c2.ioWay & 0x80 ? c2.ioOut[7] : 0) >> 2 & (speechBanks - 1) : 0;
	speech = (struct Upd7759Rom) {speechRom + n * 0x20000, speechBanks ? 0x20000 : 0};
}

// The I/O chip: eight ports of eight pins. A and B are the players', C has the speech chip's /BUSY in bit 6, D
// the coin counters, E the coins, the start buttons, the service button and the test switch, F and G the
// switches, and H (out) the banks of the colours and of the speech.

static void ioPort(unsigned n, u8 data) {
	if (n == 7) {
		c2PensStale |= c2.bank != (data & 3);
		c2.bank = data & 3;
		speechBank();
	}
}

static u8 ioIn(unsigned n) {
	switch (n) {
	case 0:
		if (c2Set->kind == C2_WHEEL) {
			return (u8) ((c2Inputs.player[0] & 0x3f) | ((c2Inputs.wheel & 3) | (c2.odd ? 3 : 0)) << 6);
		}
		return c2Inputs.player[0];
	case 1:
		return c2Inputs.player[1];
	case 2:
		return 0xbf | (upd7759Busy(&c2.speech) ? 0 : 0x40);
	case 4:
		return c2Inputs.service;
	case 5:
		return c2Inputs.coinage;
	case 6:
		return c2Inputs.dsw;
	}
	return 0xff;
}

static u8 ioRead(unsigned n) {
	if (n < 8) {
		return c2.ioWay >> n & 1 ? c2.ioOut[n] : ioIn(n);
	}
	return n < 12 ? (u8) "SEGA"[n - 8] : n & 1 ? c2.ioWay : c2.ioCount;
}

static void ioWrite(unsigned n, u8 data) {
	if (n < 8) {
		c2.ioOut[n] = data;
		if (c2.ioWay >> n & 1) {
			ioPort(n, data);
		}
	} else if (n == 14) {
		c2.ioCount = data;
		upd7759Reset(&c2.speech, BIT(data, 1));
	} else if (n == 15) {
		// (one prototype writes nonsense here, and its board has the ways wired)
		data = c2Set->flags & C2_WAYS ? 0x0f : data;
		u8 const change = c2.ioWay ^ data;
		c2.ioWay = data;
		for (unsigned port = 0; port < 8; ++port) {
			if (change >> port & 1) {
				ioPort(port, data >> port & 1 ? c2.ioOut[port] : 0);
			}
		}
	}
}

// The 68000's side: $200000-$bfffff. Only the low half of the bus reaches the chips, but for the colours'.

u16 c2Read(unsigned upper, unsigned lower, u32 address, u16 data) {
	(void) upper, (void) lower;
	u16 const high = data & 0xff00;
	switch (address & 0xec0000) {
	case 0x800000:
		return address & 0x200 ? data : (u16) (high | 0xf0 | c2.answer);
	case 0x840000:
		if (c2Set->flags & C2_CONSTANT && (address & 0xfffffe) == 0x840108) {
			return 0x00f5;  // (a copy's own check)
		}
		return (u16) (high | (address & 0x100 ? ym2612ReadStatus(&md.opn2.chip) : ioRead(address >> 1 & 15)));
	case 0x880000:
		return c2Set->flags & C2_CAMERA && ((address & 0x1fe) == 0x120 || (address & 0x1fe) == 0x124) ? c2.camera : data;
	case 0x8c0000:
		return c2.color[colorAt(address >> 1)];
	}
	return data;
}

void c2Write(unsigned upper, unsigned lower, u32 address, u16 data) {
	u8 const byte = (u8) data;
	switch (address & 0xec0000) {
	case 0x800000:
		if (!lower) {
			return;
		}
		if (address & 0x200) {
			c2.shown = !(data & 1);
			if (!(data & 2)) {
				c2.asked = c2.answer = 0;
			}
			c2.shuffled = !(data & 4);
			c2PensStale = true;
			return;
		}
		if (c2Set->flags & C2_NO_BANKS) {
			return;
		}
		c2.answer = answers[c2.asked << 4 | c2.answer];
		c2.asked = data & 15;
		c2PensStale |= c2.sprites != (data >> 2 & 3) || c2.back != (data & 3);
		c2.sprites = data >> 2 & 3, c2.back = data & 3;
		return;
	case 0x840000:
		if (!lower) {
			return;
		}
		if (address & 0x100) {
			mdOpn2Write(address >> 1 & 3, byte);
			c2Irq();
		} else {
			ioWrite(address >> 1 & 15, byte);
		}
		return;
	case 0x880000:
		if (speechBanks && lower && !(address & 0x100)) {
			c2.speech.fifo = byte;
			upd7759Start(&c2.speech, false);
			upd7759Start(&c2.speech, true);
		} else if (c2Set->flags & C2_CAMERA && (address & 0x1fe) == 0x124) {
			c2.camera = data;
		}
		return;
	case 0x8c0000: {
		unsigned const n = colorAt(address >> 1);
		u16 const mask = (u16) ((upper ? 0xff00 : 0) | (lower ? 0x00ff : 0));
		c2.color[n] = (u16) ((c2.color[n] & ~mask) | (data & mask));
		colorMake(n);
		c2PensStale = true;
		return;
	}
	}
}

void c2Frame(void) {
	c2.odd ^= 1;
}

void c2Power(void) {
	memset(&c2, 0, sizeof(c2));
	threadFrequency(&c2.thread, UPD7759_CLOCK);
	c2.thread.clock = md.cpuThread.clock;
	upd7759Power(&c2.speech);
	upd7759Reset(&c2.speech, false);
	c2Loaded();
}

void c2Loaded(void) {
	upd7759Loaded(&c2.speech);
	c2.bank &= 3, c2.back &= 3, c2.sprites &= 3, c2.asked &= 15, c2.answer &= 15, c2.summed &= SAMPLE_CLOCKS - 1;
	for (unsigned n = 0; n < 2048; ++n) {
		colorMake(n);
	}
	c2PensStale = true;
	speechBank();
}

void c2Unload(void) {
	free(speechRom);
	speechRom = NULL, speechBanks = 0, c2Set = NULL;
	speech = (struct Upd7759Rom) {NULL, 0};
	mdC2 = false;
}

// The sets, as MAME has them: a zip with a set's own ROMs, its parent's in the parent's zip (or with them all).

static const struct C2Set c2Sets[] = {
#include "c2sets.inc"
};
enum { SETS = sizeof(c2Sets) / sizeof(c2Sets[0]), ROMS = 8, PROGRAM = 0x200000 };

// Each file of a zip that could be one of the board's, with its CRC-32.
static void eachFile(const char* path, void (*take)(void* to, u32 crc, const u8* data, u32 size), void* to) {
	struct InPlace* zip = inPlaceOpen(path);
	if (!zip) {
		return;
	}
	for (int n = 0; n < inPlaceCount(zip); ++n) {
		struct InPlaceFile* f = inPlaceMember(zip, n);
		int64_t const size = f ? inPlaceFileSize(f) : 0;
		if (size != 0x20000 && size != 0x40000 && size != 0x80000) {
			continue;
		}
		u8* data = malloc((size_t) size);
		if (data && inPlaceFileRead(f, 0, data, (size_t) size)) {
			take(to, arqCrc32(data, (size_t) size), data, (u32) size);
		}
		free(data);
	}
	inPlaceClose(zip);
}

static void countRoms(void* to, u32 crc, const u8* data, u32 size) {
	u8* const found = to;
	(void) data;
	for (unsigned s = 0; s < SETS; ++s) {
		for (unsigned r = 0; r < ROMS; ++r) {
			found[s] |= c2Sets[s].roms[r].crc == crc && c2Sets[s].roms[r].size == size ? 1u << r : 0;
		}
	}
}

static u32 wanted(const struct C2Set* s) {
	u32 bits = 0;
	for (unsigned r = 0; r < ROMS; ++r) {
		bits |= s->roms[r].size ? 1u << r : 0;
	}
	return bits;
}

const struct C2Set* c2Identify(const char* path) {
	u8 found[SETS] = {0};
	eachFile(path, countRoms, found);
	const char* slash = strrchr(path, '/');
	const char* name = slash ? slash + 1 : path;
	const struct C2Set* best = NULL;
	int bestScore = 0;
	for (unsigned n = 0; n < SETS; ++n) {
		// The set the zip is named after, if any of its ROMs are there; else one that's whole, a parent before
		// its clones; else the one with the most of its ROMs. The first ROM, a program's, has to be there.
		size_t const length = strlen(c2Sets[n].name);
		bool const named = !strncmp(name, c2Sets[n].name, length) && !strcmp(name + length, ".zip");
		if (!found[n] || (!named && !(found[n] & 3))) {
			continue;
		}
		int const score = named * 1000 + (found[n] == wanted(&c2Sets[n])) * 100 + __builtin_popcount(found[n]) * 2 + !c2Sets[n].parent;
		if (score > bestScore) {
			best = &c2Sets[n], bestScore = score;
		}
	}
	return best;
}

struct Fill {
	const struct C2Set* set;
	u8* program;
	u8* speech;
	u32 found;
};

static void fill(void* to, u32 crc, const u8* data, u32 size) {
	struct Fill* const f = to;
	for (unsigned r = 0; r < ROMS; ++r) {
		const struct C2Rom* rom = &f->set->roms[r];
		if (rom->crc != crc || rom->size != size || f->found >> r & 1) {
			continue;
		}
		if (rom->speech) {
			memcpy(f->speech + rom->offset, data, size);
		} else {
			for (u32 n = 0; n < size; ++n) {
				f->program[rom->offset + n * 2] = data[n];
			}
		}
		f->found |= 1u << r;
	}
}

bool c2Load(const char* path, const struct C2Set* set, char* problem, size_t size) {
	struct Fill f = {set, malloc(PROGRAM), set->speechSize ? malloc(set->speechSize) : NULL, 0};
	bool ok = f.program && (f.speech || !set->speechSize);
	if (ok) {
		memset(f.program, 0, PROGRAM);
		if (f.speech) {
			memset(f.speech, 0, set->speechSize);
		}
		eachFile(path, fill, &f);
		if (f.found != wanted(set) && set->parent) {
			char parent[4096];
			const char* slash = strrchr(path, '/');
			snprintf(parent, sizeof(parent), "%.*s%s.zip", slash ? (int) (slash - path + 1) : 0, path, set->parent);
			eachFile(parent, fill, &f);
		}
		ok = f.found == wanted(set);
		if (!ok) {
			snprintf(problem, size, "Some of %s's ROMs aren't in its zip%s.", set->name, set->parent ? " or its parent's" : "");
		}
	}
	ok = ok && mdLoadC2(f.program, PROGRAM, set->flags & C2_CAMERA ? 52867000.0 : 0) && makeAnswers(set->chip);
	free(f.program);
	if (!ok) {
		free(f.speech);
		return false;
	}
	speechRom = f.speech, speechBanks = set->speechSize / 0x20000;
	c2Set = set;
	memset(&c2Inputs, 0xff, sizeof(c2Inputs));
	c2Inputs.dsw = set->dsw, c2Inputs.coinage = set->coinage;
	mdPower(false);
	return true;
}
