/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef ARQ_GEN_C2_H
#define ARQ_GEN_C2_H

#include "../common.h"
#include "../upd7759.h"

// Sega's System C and C2 arcade boards: a Mega Drive's 68000 (at 8.95 MHz), VDP and YM3438 with no Z80, a RAM
// of 2048 colours in place of the VDP's own 64, an I/O chip (315-5296), a protection chip that also picks which
// of the colours are used and, on the C2, a uPD7759 with a ROM of its own. (c2.c)

enum { C2_SPEECH = 1, C2_CAMERA = 2, C2_WAYS = 4, C2_NO_BANKS = 8, C2_CONSTANT = 16, C2_TURNED = 32 };
enum { C2_JOY, C2_DIAL, C2_CAR, C2_WHEEL, C2_OOPARTS, C2_CLUB, C2_POPCORN, C2_LEVER };  // the controls

struct C2Rom {
	u32 crc, offset, size;
	u8 speech;  // the speech chip's (or the program's, every other byte from offset)
};

struct C2Set {
	const char* name;
	const char* parent;
	const char* chip;  // the protection chip's (c2.c)
	u8 flags, kind;
	u8 dsw, coinage;   // the switches as they leave the factory
	u32 speechSize;
	struct C2Rom roms[8];
};

struct C2 {
	struct Thread thread;       // the speech chip's clock (640 kHz)
	struct Upd7759 speech;
	i32 sum;                    // of the sample being made, and the clocks in it
	u8 summed;
	u8 asked, answer;           // the protection chip's last nibble in, and what it says
	u8 shown, shuffled;         // the picture is on; the colours' address lines are crossed
	u8 bank, back, sprites;     // which 512 colours; of those, which 64 the layers and the sprites have
	u8 odd;                     // every other frame
	u8 ioOut[8], ioWay, ioCount;  // the I/O chip: its ports as written, a bit for each that is an output, CNT0-2
	u16 camera;
	u16 color[2048];
};

// The controls and switches as the board reads them (0: pressed or on), set by the frontend.
struct C2Inputs {
	u8 player[2], service, coinage, dsw;
	u8 wheel;  // the two bits of the sets with a wheel that taps again and again
};

extern struct C2 c2;
extern struct C2Inputs c2Inputs;
extern bool mdC2;                             // the game is one of the board's
extern bool c2Hz60;                           // its lines made as long as a console's: 59.92 frames a second, not 60.99
extern const struct C2Set* c2Set;             // and which
extern void (*mdC2Sample)(double sample);     // the speech chip's, at 40 kHz
extern u16 c2Pens[128];                       // c2PensNow's

// The set a zip is, or NULL.
const struct C2Set* c2Identify(const char* path);
// Loads it, taking what its zip hasn't from its parent's beside it. False with why in problem.
bool c2Load(const char* path, const struct C2Set* set, char* problem, size_t size);

void c2Unload(void);
void c2Power(void);
void c2RunTo(u64 clock);
void c2Frame(void);
void c2Loaded(void);  // after a state
u16 c2Read(unsigned upper, unsigned lower, u32 address, u16 data);
void c2Write(unsigned upper, unsigned lower, u32 address, u16 data);
void c2Irq(void);     // the YM3438's timers are the 68000's level 2 interrupt, for as long as one is due
u64 c2TimerClock(void);
// The 64 colours of the layers and then the 64 of the sprites, as a dot of the picture has them (mdColor).
void c2PensMake(void);
extern bool c2PensStale;
static inline const u16* c2PensNow(void) {
	if (c2PensStale) {
		c2PensMake();
	}
	return c2Pens;
}

#endif
