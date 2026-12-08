/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef MD_PICO_H
#define MD_PICO_H

#include "../common.h"

// Sega Pico: a Mega Drive's 68000 and VDP (no Z80, no YM2612) with a tablet: its buttons, a pen over a
// drawing pad and a storyware book whose six pages it senses, and a speech chip (a uPD7759 behind a FIFO,
// the 315-5641) fed by the 68000. Its registers are at $800000-$80001f. As MAME's segapico and 315-5641
// and PicoDrive describe the hardware.

enum {
	PICO_UP = 0x01, PICO_DOWN = 0x02, PICO_LEFT = 0x04, PICO_RIGHT = 0x08, PICO_RED = 0x10, PICO_PEN = 0x80,
};

// The pen's range on its virtual plane: X across both; Y on the drawing pad, then on the storyware below it.
enum { PICO_PEN_LEFT = 0x03c, PICO_PEN_RIGHT = 0x17c, PICO_PAD_TOP = 0x1fc, PICO_PAGE_TOP = 0x2f8, PICO_PAGE_BOTTOM = 0x3f3 };
enum { PICO_PEN_LIFTED = 0x8000 };  // in both of the pen's coordinates while it is off the tablet

struct PicoPcm {
	u8 fifo[64];
	u8 fifoRead, fifoWrite;
	u8 state;    // what the chip does next
	i32 clocks;  // (and when)
	u8 rate, data;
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

// The Keyboard Pico, which plugs into the cartridges of the three games made for it: a PS/2 keyboard
// whose cartridge port at $200000 is read as a Sega peripheral, by a handshake on its byte at $200001.
// Bit 6 written high holds it idle; low, each change of bit 5 asks for the report's next nibble, which
// comes in bits 0-3 with bit 7 following bit 5 to say it's there. A report is 12 nibbles after its first:
// the ID (3) and size (4), three of a pad's (0), the keyboard's type (0), its lock keys (4: Caps Lock),
// the event (6, with 8 for a key pressed, 1 for one let go) and the key's PS/2 set 2 code, high nibble
// first, then two of 0. A report holds the next of the key events waiting, taken as it starts, or none;
// a key held repeats as a PS/2 keyboard's does, but for the Shift and Caps Lock keys.
struct PicoKeyboard {
	u8 th, tr, index;
	u8 caps;               // Caps Lock on
	u8 event, code;        // the report's (event: 8 pressed, 1 let go, 0 none)
	u8 down[32];           // the keys down, a bit for each code
	u8 queue[16][2];       // events waiting: code and event
	u8 head, count;
	u8 held;               // the key that repeats (0: none) and the frames to its next
	u8 repeatIn;
};

extern struct Pico pico;
extern struct PicoKeyboard picoKeyboard;
extern bool mdPicoKeyboard;                        // the Keyboard Pico is plugged in
extern bool mdPico;                                // the game is a Pico one
extern void (*mdPicoSample)(double sample);        // the speech chip's, at 40 kHz

bool picoIdentify(const u8* rom, size_t size);
void picoPower(void);
void picoRunTo(u64 clock);
u16 picoRead(unsigned upper, unsigned lower, u32 address, u16 data);
void picoWrite(unsigned upper, unsigned lower, u32 address, u16 data);
// Whether a Pico game is one of the keyboard's (it reads the keyboard's port as they do).
bool picoKeyboardIdentify(const u8* rom, size_t size);
void picoKeyboardPower(void);
// The frontend's keys, each frame: which are down (a bit for each PS/2 code), as a keyboard sees them.
void picoKeyboardKeys(const u8 down[32]);
u8 picoKeyboardRead(void);
void picoKeyboardWrite(u8 data);

#endif
