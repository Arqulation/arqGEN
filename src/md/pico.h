/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef MD_PICO_H
#define MD_PICO_H

#include "../common.h"

// Sega Pico: a Mega Drive's 68000 and VDP (no Z80, no YM2612) with a tablet: its buttons, a pen over a
// drawing pad and a storyware book whose six pages it senses, and a speech chip (a uPD7759 behind a FIFO,
// the 315-5641) fed by the 68000. Its registers are at $800000-$80001f. As MAME's segapico and 315-5641
// describe the hardware.

enum {
	PICO_UP = 0x01, PICO_DOWN = 0x02, PICO_LEFT = 0x04, PICO_RIGHT = 0x08, PICO_RED = 0x10, PICO_PEN = 0x80,
};

// The pen's range on its virtual plane: X across both; Y on the drawing pad, then on the storyware below it.
enum { PICO_PEN_LEFT = 0x03c, PICO_PEN_RIGHT = 0x17c, PICO_PAD_TOP = 0x1fc, PICO_PAGE_TOP = 0x2f8, PICO_PAGE_BOTTOM = 0x3f3 };

struct PicoPcm {
	u8 fifo[64];
	u8 fifoRead, fifoWrite, fifoEmpty, fifoReset;
	u8 state, after;  // what the chip does next (and after it drops its request for a byte)
	i32 clocks, afterClocks;
	u8 in;            // the byte last taken from the FIFO
	u8 resetLine, mdLine, startLine;
	u8 requested, last, firstHeader, repeats, rate, data;
	u16 nibbles;
	i16 sample;
	i8 step;
	u8 audioClock;
	u16 control;
};

struct Pico {
	struct Thread thread;  // the speech chip's clock (1.28 MHz)
	u8 buttons;            // PICO_ bits, held
	u8 page;               // 0 (the book shut) to 6
	u16 penX, penY;
	struct PicoPcm pcm;
};

extern struct Pico pico;
extern bool mdPico;                                // the game is a Pico one
extern void (*mdPicoSample)(double sample);        // the speech chip's, at 40 kHz

bool picoIdentify(const u8* rom, size_t size);
void picoPower(void);
void picoRunTo(u64 clock);
u16 picoRead(unsigned upper, unsigned lower, u32 address, u16 data);
void picoWrite(unsigned upper, unsigned lower, u32 address, u16 data);

#endif
