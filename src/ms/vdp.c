/* Copyright (c) 2004-2025 ares team, Near et al
 * Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Ported from ares (ISC); see LICENSES/ISC-ares.txt. */
#include "ms.h"

#include <string.h>

// Video Display Processor: 315-5124 (SMS1), 315-5246 (SMS2, Game Gear). ares/ms/vdp.

#define V ms.vdp

static bool deviceGameGear(void) {
	return ms.model == MS_GAME_GEAR;
}

// A Game Gear playing its own games, not a Master System's.
static bool modeGameGear(void) {
	return ms.model == MS_GAME_GEAR && !ms.gameGearMs;
}

static u8 readVram(u32 address) {
	return V.vram[address & 0x3fff];
}

static u32 lines(void) {
	return ms.region == MS_PAL ? 313 : 262;
}

static u32 vlines(void) {
	if (V.revision == 1) {
		return 192;
	}
	switch (V.io.videoMode) {
	default: return 192;
	case 0xb: return 224;
	case 0xe: return 240;
	}
}

// irq.cpp

static void irqPoll(void) {
	ms.state.irqLine = (V.irq.line.pending && V.irq.line.enable) || (V.irq.frame.pending && V.irq.frame.enable);
}

// background.cpp

static void backgroundGraphics1(u8 hoffset, u16 voffset) {
	u32 nameTableAddress = BITS(hoffset, 3, 7) | BITS(voffset, 3, 7) << 5 | (u32) V.background.io.nameTableAddress << 10;
	u8 pattern = readVram(nameTableAddress);
	u32 patternAddress = BITS(voffset, 0, 2) | (u32) pattern << 3 | (u32) V.background.io.patternTableAddress << 11;
	u32 colorAddress = BITS(pattern, 3, 7) | (u32) V.background.io.colorTableAddress << 6;  // d5 = 0
	u8 color = readVram(colorAddress);
	unsigned index = (hoffset ^ 7) & 7;
	V.background.output.color = !BIT(readVram(patternAddress), index) ? BITS(color, 0, 3) : BITS(color, 4, 7);
}

static void backgroundGraphics2(u8 hoffset, u16 voffset) {
	u32 nameTableAddress = BITS(hoffset, 3, 7) | BITS(voffset, 3, 7) << 5 | (u32) V.background.io.nameTableAddress << 10;
	u8 pattern = readVram(nameTableAddress);
	u32 patternAddress = BITS(voffset, 0, 2) | (u32) pattern << 3;
	if (voffset >= 64 && voffset <= 127) {
		patternAddress |= BIT(V.background.io.patternTableAddress, 0) << 11;
	}
	if (voffset >= 128 && voffset <= 191) {
		patternAddress |= BIT(V.background.io.patternTableAddress, 1) << 12;
	}
	u32 colorAddress = patternAddress;
	patternAddress |= BIT(V.background.io.patternTableAddress, 2) << 13;
	colorAddress |= BIT(V.background.io.colorTableAddress, 7) << 13;
	u8 color = readVram(colorAddress);
	unsigned index = (hoffset ^ 7) & 7;
	V.background.output.color = !BIT(readVram(patternAddress), index) ? BITS(color, 0, 3) : BITS(color, 4, 7);
}

static void backgroundGraphics3(u8 hoffset, u16 voffset, u32 vlinesOfMode) {
	if (hoffset < BITS(V.background.latch.hscroll, 0, 2)) {
		return;
	}
	if (!V.background.io.hscrollLock || voffset >= 16) {
		hoffset = (u8) (hoffset - V.background.latch.hscroll);
	}
	if (!V.background.io.vscrollLock || hoffset <= 191) {
		voffset = (u16) ((voffset + V.background.latch.vscroll) & 0x1ff);
	}
	u32 nameTableAddress;
	if (vlinesOfMode == 192) {
		voffset %= 224;
		nameTableAddress = (u32) (V.background.io.nameTableAddress >> 1) << 11;
		nameTableAddress += (u32) (voffset >> 3) << 6;
		nameTableAddress += (u32) (hoffset >> 3) << 1;
		nameTableAddress &= 0x3fff;
		if (V.revision == 1) {
			// The SMS1's quirk: bit 0 of the name table base address is a mask.
			nameTableAddress &= ~(1u << 10) | BIT(V.background.io.nameTableAddress, 0) << 10;
		}
	} else {
		voffset %= 256;
		nameTableAddress = (u32) (V.background.io.nameTableAddress >> 2) << 12 | 0x0700;
		nameTableAddress += (u32) (voffset >> 3) << 6;
		nameTableAddress += (u32) (hoffset >> 3) << 1;
		nameTableAddress &= 0x3fff;
	}
	u16 pattern = (u16) (readVram(nameTableAddress | 0) | readVram(nameTableAddress | 1) << 8);
	if (BIT(pattern, 9)) {
		hoffset ^= 7;  // hflip
	}
	if (BIT(pattern, 10)) {
		voffset ^= 7;  // vflip
	}
	V.background.output.palette = BIT(pattern, 11);
	V.background.output.priority = BIT(pattern, 12);
	u32 patternAddress = BITS(voffset, 0, 2) << 2 | BITS(pattern, 0, 8) << 5;
	unsigned index = (hoffset ^ 7) & 7;
	u8 color = (u8) (BIT(readVram(patternAddress | 0), index) | BIT(readVram(patternAddress | 1), index) << 1 |
	                 BIT(readVram(patternAddress | 2), index) << 2 | BIT(readVram(patternAddress | 3), index) << 3);
	V.background.output.color = color;
	if (color == 0) {
		V.background.output.priority = 0;
	}
}

static void backgroundRun(u8 hoffset, u16 voffset) {
	V.background.output.color = V.background.output.palette = V.background.output.priority = 0;
	switch (V.io.videoMode) {
	case 0x0: backgroundGraphics1(hoffset, voffset); return;
	case 0x2: backgroundGraphics2(hoffset, voffset); return;
	case 0x8: case 0xa: case 0xc: case 0xf: backgroundGraphics3(hoffset, voffset, 192); return;
	case 0xb: backgroundGraphics3(hoffset, voffset, 224); return;
	case 0xe: backgroundGraphics3(hoffset, voffset, 240); return;
	}
}

// sprite.cpp

static void spriteSetup(u16 voffset) {
	unsigned valid = 0;
	int vlimit = (8 << V.sprite.io.zoom << V.sprite.io.size) - 1;
	for (int n = 0; n < 8; ++n) {
		V.sprite.objects[n].y = 0xd0;
	}
	if (!BIT(V.io.videoMode, 3)) {
		u32 attributeAddress = (u32) V.sprite.io.attributeTableAddress << 7;
		for (unsigned index = 0; index < 32; ++index) {
			int y = readVram(attributeAddress++);
			if (y == 0xd0) {
				break;
			}
			if (y >= 0xe0) {
				y -= 0x100;
			}
			int x = readVram(attributeAddress++);
			u8 pattern = readVram(attributeAddress++);
			u8 extra = readVram(attributeAddress++);
			if (BIT(extra, 7)) {
				x -= 32;
			}
			y += 1;
			if (voffset < y) {
				continue;
			}
			if (voffset > y + vlimit) {
				continue;
			}
			if (vlimit == (V.sprite.io.zoom ? 31 : 15)) {
				pattern &= (u8) ~3;
			}
			if (valid == 4) {
				V.sprite.io.overflow = 1;
				V.sprite.io.overflowIndex = (u8) index;
				break;
			}
			V.sprite.objects[valid].x = (i16) x;
			V.sprite.objects[valid].y = (i16) y;
			V.sprite.objects[valid].pattern = pattern;
			V.sprite.objects[valid].color = BITS(extra, 0, 3);
			++valid;
		}
	} else {
		u32 attributeAddress = BITS(V.sprite.io.attributeTableAddress, 1, 6) << 8;
		for (unsigned index = 0; index < 64; ++index) {
			int y = readVram(attributeAddress + index);
			if (vlines() == 192 && y == 0xd0) {
				break;
			}
			if (y >= 0xf0) {
				y -= 0x100;
			}
			int x = readVram(attributeAddress + 0x80 + (index << 1));
			u8 pattern = readVram(attributeAddress + 0x81 + (index << 1));
			if (V.sprite.io.shift) {
				x -= 8;
			}
			y += 1;
			if (voffset < y) {
				continue;
			}
			if (voffset > y + vlimit) {
				continue;
			}
			if (vlimit == (V.sprite.io.zoom ? 31 : 15)) {
				pattern &= (u8) ~1;
			}
			if (valid == 8) {
				V.sprite.io.overflow = 1;
				V.sprite.io.overflowIndex = (u8) (index & 31);
				break;
			}
			V.sprite.objects[valid].x = (i16) x;
			V.sprite.objects[valid].y = (i16) y;
			V.sprite.objects[valid].pattern = pattern;
			V.sprite.objects[valid].color = 0;
			++valid;
		}
	}
}

static void spriteGraphics2(u8 hoffset, u16 voffset) {
	int hlimit = (8 << V.sprite.io.zoom << V.sprite.io.size) - 1, vlimit = hlimit;
	for (int n = 0; n < 8; ++n) {
		int ox = V.sprite.objects[n].x, oy = V.sprite.objects[n].y;
		if (oy == 0xd0) {
			continue;
		}
		if (hoffset < ox) {
			continue;
		}
		if (hoffset > ox + hlimit) {
			continue;
		}
		u32 x = (u32) ((hoffset - ox) >> V.sprite.io.zoom);
		u32 y = (u32) ((voffset - oy) >> V.sprite.io.zoom);
		u32 address = (((u32) V.sprite.objects[n].pattern << 3) + (x >> 3 << 4) + (y & (u32) vlimit)) & 0x7ff;
		address |= (u32) V.sprite.io.patternTableAddress << 11;
		unsigned index = (x ^ 7) & 7;
		if (BIT(readVram(address), index)) {
			if (V.sprite.output.color && V.io.displayEnable) {
				V.sprite.io.collision = 1;
				break;
			}
			V.sprite.output.color = V.sprite.objects[n].color;
		}
	}
}

static void spriteGraphics3(u8 hoffset, u16 voffset) {
	int hlimit = (8 << V.sprite.io.zoom) - 1;
	int vlimit = (8 << V.sprite.io.zoom << V.sprite.io.size) - 1;
	for (int n = 0; n < 8; ++n) {
		int ox = V.sprite.objects[n].x, oy = V.sprite.objects[n].y;
		if (oy == 0xd0) {
			continue;
		}
		if (hoffset < ox) {
			continue;
		}
		if (hoffset > ox + hlimit) {
			continue;
		}
		u32 x = (u32) ((hoffset - ox) >> V.sprite.io.zoom);
		u32 y = (u32) ((voffset - oy) >> V.sprite.io.zoom);
		u32 address = ((((u32) V.sprite.objects[n].pattern << 3) + (y & (u32) vlimit)) & 0x7ff) << 2;
		address |= BIT(V.sprite.io.patternTableAddress, 2) << 13;
		unsigned index = (x ^ 7) & 7;
		u8 color = (u8) (BIT(readVram(address | 0), index) | BIT(readVram(address | 1), index) << 1 |
		                 BIT(readVram(address | 2), index) << 2 | BIT(readVram(address | 3), index) << 3);
		if (color == 0) {
			continue;
		}
		if (V.sprite.output.color && V.io.displayEnable) {
			V.sprite.io.collision = 1;
			break;
		}
		V.sprite.output.color = color;
	}
}

static void spriteRun(u8 hoffset, u16 voffset) {
	V.sprite.output.color = 0;
	switch (V.io.videoMode) {
	// todo (ares's): are sprites different in graphics mode 1?
	case 0x0: case 0x2: spriteGraphics2(hoffset, voffset); return;
	case 0x8: case 0xa: case 0xb: case 0xc: case 0xe: case 0xf: spriteGraphics3(hoffset, voffset); return;
	}
}

// dac.cpp

static u32 dacColor(unsigned index);

// (with msTransparent where it is a palette's colour 0: System E's front VDP shows the back one there)
static u32 dacPalette(unsigned index) {
	return dacColor(index) | ((index & 15) ? 0 : msTransparent);
}

static u32 dacColor(unsigned index) {
	// The TMS9918A's colours, approximated as RGB6 palette colours.
	static const u8 palette[16] = {
		0x00, 0x00, 0x08, 0x0c, 0x10, 0x30, 0x01, 0x3c,
		0x02, 0x03, 0x05, 0x0f, 0x04, 0x33, 0x15, 0x3f,
	};
	index &= 31;
	if (!deviceGameGear()) {
		if (!BIT(V.io.videoMode, 3)) {
			return palette[index & 15];
		}
		return V.cram[index] & 0x3f;
	}
	if (!modeGameGear() || !BIT(V.io.videoMode, 3)) {
		u8 color = !BIT(V.io.videoMode, 3) ? palette[index & 15] : V.cram[index] & 0x3f;
		u32 r = BITS(color, 0, 1) | BITS(color, 0, 1) << 2;
		u32 g = BITS(color, 2, 3) | BITS(color, 2, 3) << 2;
		u32 b = BITS(color, 4, 5) | BITS(color, 4, 5) << 2;
		return r | g << 4 | b << 8;
	}
	return V.cram[index];
}

static void dacSetup(u16 y) {
	u32 offset = ms.region == MS_PAL ? 48 : 27;
	y = (u16) ((y + offset) % (u32) msScreenHeight());
	V.dac.output = ms.canvas + y * MS_SCREEN_WIDTH;
	ms.drawnFirst = y < ms.drawnFirst ? y : ms.drawnFirst;
	ms.drawnLast = y > ms.drawnLast ? y : ms.drawnLast;
	u32 backdrop = dacPalette(16 | V.dac.io.backdropColor);
	for (int x = 0; x < MS_SCREEN_WIDTH; ++x) {
		V.dac.output[x] = backdrop;
	}
}

static void dacRun(u8 x) {
	u32 color = dacPalette(16 | V.dac.io.backdropColor);
	if (V.io.displayEnable && (!V.dac.io.leftClip || x >= 8)) {
		if (V.background.output.priority || !V.sprite.output.color) {
			color = dacPalette((unsigned) (V.background.output.palette << 4 | V.background.output.color));
		} else if (V.sprite.output.color) {
			color = dacPalette(16 | V.sprite.output.color);
		}
	}
	V.dac.output[(x + 13) % MS_SCREEN_WIDTH] = color;
}

// io.cpp

static void msVdpSync(void);

u8 msVdpVcounterQuery(void) {
	msVdpSync();
	u32 v = V.io.vcounter;
	if (ms.region != MS_PAL) {
		switch (V.io.videoMode) {
		default: return (u8) (v <= 218 ? v : v - 6);   // 256x192
		case 0xb: return (u8) (v <= 234 ? v : v - 6);  // 256x224
		case 0xe: return (u8) v;                       // 256x240
		}
	}
	switch (V.io.videoMode) {
	default: return (u8) (v <= 242 ? v : v - 57);   // 256x192
	case 0xb: return (u8) (v <= 258 ? v : v - 57);  // 256x224
	case 0xe: return (u8) (v <= 266 ? v : v - 56);  // 256x240
	}
}

u8 msVdpHcounterQuery(void) {
	msVdpSync();
	int hcounter = (int) V.latch.hcounter;
	if (hcounter >= 592) {
		hcounter += 340;
	}
	return (u8) (hcounter >> 2);
}

void msVdpHcounterLatch(void) {
	msVdpSync();
	V.latch.hcounter = V.io.hcounter;
}

void msVdpBeam(int* line, int* dot) {
	msVdpSync();
	*line = (int) V.io.vcounter;
	*dot = (int) V.io.hcounter >> 1;
}

void msVdpLatchDot(int dot) {
	V.latch.hcounter = (u16) (dot << 1);
}

u8 msVdpDataRead(void) {
	msVdpSync();
	V.latch.control = 0;
	u8 data = V.latch.vram;
	V.latch.vram = readVram(V.io.address);
	V.io.address = (V.io.address + 1) & 0x3fff;
	return data;
}

u8 msVdpStatus(void) {
	msVdpSync();
	V.latch.control = 0;
	u8 data = (u8) (V.sprite.io.overflowIndex | V.sprite.io.collision << 5 | V.sprite.io.overflow << 6 | V.irq.frame.pending << 7);
	V.sprite.io.overflowIndex = 0x1f;
	V.sprite.io.collision = 0;
	V.sprite.io.overflow = 0;
	V.irq.frame.pending = 0;
	V.irq.line.pending = 0;
	irqPoll();
	return data;
}

void msVdpDataWrite(u8 data) {
	msVdpSync();
	V.latch.control = 0;
	// Writes to the data port set the VDP's read buffer.
	V.latch.vram = data;
	if (V.io.code <= 2) {
		V.vram[V.io.address] = data;
	} else if (!modeGameGear()) {
		// Writes store 6 bits into CRAM at once.
		V.cram[V.io.address & 31] = BITS(data, 0, 5);
	} else if (BIT(V.io.address, 0) == 0) {
		// Even writes store 8 bits into a latch; odd writes store 12 bits into CRAM.
		V.latch.cram = data;
	} else {
		V.cram[V.io.address >> 1 & 31] = (u16) (BITS(data, 0, 3) << 8 | V.latch.cram);
	}
	V.io.address = (V.io.address + 1) & 0x3fff;
}

static void registerWrite(unsigned address, u8 data) {
	switch (address) {
	case 0x0:  // mode control 1
		V.dac.io.externalSync = BIT(data, 0);
		V.io.videoMode = (u8) ((V.io.videoMode & ~0xa) | BIT(data, 1) << 1 | BIT(data, 2) << 3);
		V.sprite.io.shift = BIT(data, 3);
		V.irq.line.enable = BIT(data, 4);
		V.dac.io.leftClip = BIT(data, 5);
		V.background.io.hscrollLock = BIT(data, 6);
		V.background.io.vscrollLock = BIT(data, 7);
		V.irq.line.pending &= V.irq.line.enable;
		irqPoll();
		return;
	case 0x1:  // mode control 2
		V.sprite.io.zoom = BIT(data, 0);
		V.sprite.io.size = BIT(data, 1);
		V.io.videoMode = (u8) ((V.io.videoMode & ~0x5) | BIT(data, 3) << 2 | BIT(data, 4));
		V.irq.frame.enable = BIT(data, 5);
		V.io.displayEnable = BIT(data, 6);
		V.irq.frame.pending &= V.irq.frame.enable;
		irqPoll();
		return;
	case 0x2: V.background.io.nameTableAddress = BITS(data, 0, 3); return;
	case 0x3: V.background.io.colorTableAddress = data; return;
	case 0x4: V.background.io.patternTableAddress = BITS(data, 0, 2); return;
	case 0x5: V.sprite.io.attributeTableAddress = BITS(data, 0, 6); return;
	case 0x6: V.sprite.io.patternTableAddress = BITS(data, 0, 2); return;
	case 0x7: V.dac.io.backdropColor = BITS(data, 0, 3); return;
	case 0x8: V.background.io.hscroll = data; return;
	case 0x9: V.background.io.vscroll = data; return;
	case 0xa: V.irq.line.coincidence = data; return;
	}
}

void msVdpControl(u8 data) {
	msVdpSync();
	if (V.latch.control == 0) {
		V.latch.control = 1;
		V.io.address = (u16) ((V.io.address & 0x3f00) | data);
		return;
	}
	V.latch.control = 0;
	V.io.address = (u16) ((V.io.address & 0x00ff) | BITS(data, 0, 5) << 8);
	V.io.code = BITS(data, 6, 7);
	if (V.io.code == 0) {
		V.latch.vram = readVram(V.io.address);
		V.io.address = (V.io.address + 1) & 0x3fff;
	}
	if (V.io.code == 2) {
		registerWrite(BITS(V.io.address, 8, 11), (u8) V.io.address);
	}
}

// vdp.cpp

// What ares's main() does before a line's first clock.
static void lineStart(void) {
	if (V.io.vcounter <= vlines()) {
		if (V.irq.line.counter-- == 0) {
			V.irq.line.counter = V.irq.line.coincidence;
			V.irq.line.pending = 1;
			irqPoll();
		}
	} else {
		V.irq.line.counter = V.irq.line.coincidence;
	}
	if (V.io.vcounter == vlines() + 1) {
		V.irq.frame.pending = 1;
		irqPoll();
	}
	dacSetup((u16) V.io.vcounter);
	V.drawing = V.io.vcounter < vlines();
	if (V.drawing) {
		V.y = (u8) V.io.vcounter;
		// background.setup
		V.background.latch.hscroll = V.background.io.hscroll;
		V.background.latch.vscroll = V.background.io.vscroll;
		spriteSetup(V.y);
	}
}

// And after its last: the frame is done once line 239 is.
static void lineEnd(void) {
	if (V.io.vcounter == 240) {
		msFrameEvent();
	}
	if (V.io.vcounter < (ms.region == MS_PAL ? 311u : 260u)) {
		V.io.ccounter = (V.io.ccounter + 1) & 0xfff;
	}
}

// A byte's bits spread one to a byte, the first (bit 7) in the lowest.
static const u64 spread[256] = {
#define S1(b) ((u64) ((b) >> 7 & 1) | (u64) ((b) >> 6 & 1) << 8 | (u64) ((b) >> 5 & 1) << 16 | (u64) ((b) >> 4 & 1) << 24 | \
               (u64) ((b) >> 3 & 1) << 32 | (u64) ((b) >> 2 & 1) << 40 | (u64) ((b) >> 1 & 1) << 48 | (u64) ((b) & 1) << 56)
#define S4(b) S1(b), S1(b + 1), S1(b + 2), S1(b + 3)
#define S16(b) S4(b), S4(b + 4), S4(b + 8), S4(b + 12)
#define S64(b) S16(b), S16(b + 16), S16(b + 32), S16(b + 48)
	S64(0), S64(64), S64(128), S64(192)
#undef S64
#undef S16
#undef S4
#undef S1
};

// What a Mode 4 line's background is drawn from, and its pixels from..to-1 a tile at a time: each
// one's palette index, with bit 5 for its priority (only where its colour isn't 0), as
// backgroundGraphics3 has them.
struct Tiles {
	u32 rowBase[2], rowLine[2], quirk;
	bool hscrolled, vscrollLock;
	u8 hscroll;
	const u8* vram;
};

static void backgroundSpan(const struct Tiles* r, u32 from, u32 to, u8* background) {
	const u8* const vram = r->vram;
	u32 x = from;
	for (u32 const fine = r->hscroll & 7; x < to && x < fine; ++x) {
		background[x] = 0;
	}
	while (x < to) {
		u8 const hoffset = r->hscrolled ? (u8) (x - r->hscroll) : (u8) x;
		int const scrolled = !r->vscrollLock || hoffset <= 191;
		u32 const nameTableAddress = ((r->rowBase[scrolled] + ((u32) (hoffset >> 3) << 1)) & 0x3fff) & r->quirk;
		u32 const line = r->rowLine[scrolled];
		u16 const pattern = (u16) (vram[nameTableAddress] | vram[(nameTableAddress | 1) & 0x3fff] << 8);
		u32 const row = BIT(pattern, 10) ? line ^ 7 : line;
		u32 const patternAddress = row << 2 | BITS(pattern, 0, 8) << 5;
		u64 row8 = spread[vram[patternAddress | 0]] | spread[vram[patternAddress | 1]] << 1 | spread[vram[patternAddress | 2]] << 2 |
		           spread[vram[patternAddress | 3]] << 3;
		if (BIT(pattern, 9)) {
			row8 = __builtin_bswap64(row8);
		}
		u8 colors[8];
		memcpy(colors, &row8, 8);
		u8 const palette = (u8) (BIT(pattern, 11) << 4), priority = (u8) (BIT(pattern, 12) << 5);
		for (u32 k = hoffset & 7; k < 8 && x < to; ++k, ++x) {
			u8 const color = colors[k];
			background[x] = (u8) (palette | color | (color ? priority : 0));
		}
	}
}

// Pixels from..to-1 of a Mode 4 line, the same as backgroundRun, spriteRun and dacRun one at a time: each
// tile row read once, and the sprites laid out over the span one at a time (nothing they are drawn from
// changes inside a span). What the pixels leave behind in the VDP is written once at the end: a store into
// the console would otherwise have every field read again through ms.
static void drawSpan(u32 from, u32 to, u32 vlinesOfMode) {
	struct MsVdp* const v = &V;
	const u8* const vram = v->vram;
	u8 const lineY = v->y;
	bool const shown = v->io.displayEnable;
	u8 sprites[256];
	memset(sprites + from, 0, to - from);
	unsigned const zoom = v->sprite.io.zoom;
	int const hlimit = (8 << zoom) - 1;
	int const vlimit = (8 << zoom << v->sprite.io.size) - 1;
	u32 const spritePatterns = BIT(v->sprite.io.patternTableAddress, 2) << 13;
	bool collision = false;
	for (int n = 0; n < 8; ++n) {
		int ox = v->sprite.objects[n].x, oy = v->sprite.objects[n].y;
		if (oy == 0xd0) {
			continue;
		}
		int first = ox > (int) from ? ox : (int) from, last = ox + hlimit < (int) to - 1 ? ox + hlimit : (int) to - 1;
		if (first > last) {
			continue;
		}
		u32 y = (u32) (((int) lineY - oy) >> zoom);
		u32 address = ((((u32) v->sprite.objects[n].pattern << 3) + (y & (u32) vlimit)) & 0x7ff) << 2 | spritePatterns;
		u64 const row8 = spread[vram[(address | 0) & 0x3fff]] | spread[vram[(address | 1) & 0x3fff]] << 1 | spread[vram[(address | 2) & 0x3fff]] << 2 |
		                 spread[vram[(address | 3) & 0x3fff]] << 3;
		u8 colors[8];
		memcpy(colors, &row8, 8);
		for (int x = first; x <= last; ++x) {
			u8 color = colors[((u32) (x - ox) >> zoom) & 7];
			if (!color) {
				continue;
			}
			if (sprites[x] && shown) {
				collision = true;
				continue;
			}
			sprites[x] = color;
		}
	}
	if (collision) {
		v->sprite.io.collision = 1;
	}
	// A Game Gear game's pixels outside the Game Gear's screen aren't drawn when nothing more is shown
	u32 drawFrom = from, drawTo = to;
	if (msScreenOnly && modeGameGear()) {
		bool const onScreen = lineY >= 24 && lineY < 168;
		drawFrom = onScreen && from < 48 ? 48 : from;
		drawTo = onScreen && to > 208 ? 208 : onScreen ? to : from;
		drawFrom = drawFrom < drawTo ? drawFrom : drawTo;
	}
	struct Tiles r;
	for (int scrolled = 0; scrolled < 2; ++scrolled) {
		u16 voffset = scrolled ? (u16) ((lineY + v->background.latch.vscroll) & 0x1ff) : lineY;
		if (vlinesOfMode == 192) {
			voffset %= 224;
			r.rowBase[scrolled] = ((u32) (v->background.io.nameTableAddress >> 1) << 11) + ((u32) (voffset >> 3) << 6);
		} else {
			voffset %= 256;
			r.rowBase[scrolled] = ((u32) (v->background.io.nameTableAddress >> 2) << 12 | 0x0700) + ((u32) (voffset >> 3) << 6);
		}
		r.rowLine[scrolled] = voffset & 7;
	}
	r.quirk = vlinesOfMode == 192 && v->revision == 1 ? ~(1u << 10) | BIT(v->background.io.nameTableAddress, 0) << 10 : ~0u;
	r.hscrolled = !v->background.io.hscrollLock || lineY >= 16;
	r.hscroll = v->background.latch.hscroll;
	r.vscrollLock = v->background.io.vscrollLock;
	r.vram = vram;
	u8 background[256];
	if (drawFrom < drawTo) {
		u32 palette[32];
		for (unsigned index = 0; index < 32; ++index) {
			palette[index] = dacPalette(index);
		}
		u32 const backdrop = palette[16 | (v->dac.io.backdropColor & 15)];
		backgroundSpan(&r, drawFrom, drawTo, background);
		u32 const clipped = v->dac.io.leftClip ? 8 : 0;
		u32* const out = v->dac.output + 13;  // (x + 13 is under 284 for every x of a line)
		for (u32 x = drawFrom; x < drawTo; ++x) {
			u8 const b = background[x], sprite = sprites[x];
			u32 color = (b & 0x20) || !sprite ? palette[b & 31] : palette[16 | sprite];
			out[x] = shown && x >= clipped ? color : backdrop;
		}
	}
	// What the last pixel leaves in the VDP, as drawing it one at a time does
	if (to > from) {
		if (drawTo != to) {
			backgroundSpan(&r, to - 1, to, background);
		}
		u8 const b = background[to - 1];
		v->background.output.color = b & 15, v->background.output.palette = BIT(b, 4), v->background.output.priority = BIT(b, 5);
		v->sprite.output.color = sprites[to - 1];
	}
}

// The VDP until it is ahead of the CPU: 684 clocks a line, a pixel drawn every two of the first 512
// on a line of the picture.
void msVdpRun(void) {
	do {
		if (V.position == 0) {
			if (V.ended) {
				lineEnd();
			}
			lineStart();
		}
		// The clocks up to the first past the CPU, or to the line's end: nothing in them changes anything
		// the pixels are drawn from, nor the interrupts (the counters go with the position).
		u64 behind = ms.cpuThread.clock >= ms.vdpThread.clock ? ms.cpuThread.clock - ms.vdpThread.clock : 0;
		u64 clocks = behind / ms.vdpThread.scalar + 1;
		if (clocks > 684u - V.position) {
			clocks = 684u - V.position;
		}
		u32 n = (u32) clocks;
		if (V.drawing && V.position < 512) {
			u32 from = (V.position + 1) >> 1, to = (V.position + n + 1) >> 1;
			to = to < 256 ? to : 256;
			u32 mode = V.io.videoMode;
			if (from < to && (mode == 0x8 || mode == 0xa || mode == 0xc || mode == 0xf || mode == 0xb || mode == 0xe)) {
				drawSpan(from, to, mode == 0xb ? 224 : mode == 0xe ? 240 : 192);
			} else {
				for (u32 x = from; x < to; ++x) {
					backgroundRun((u8) x, V.y);
					spriteRun((u8) x, V.y);
					dacRun((u8) x);
				}
			}
		}
		V.io.hcounter += n;
		if (V.io.hcounter == 684) {
			V.io.hcounter = 0;
			if (++V.io.vcounter == lines()) {
				V.io.vcounter = 0;
			}
		}
		irqPoll();
		ms.vdpThread.clock += ms.vdpThread.scalar * n;
		V.position += n;
		if (V.position == 684) {
			V.position = 0;
			V.ended = 1;
		}
	} while (!(ms.cpuThread.clock < ms.vdpThread.clock));
	// Nothing anything else sees happens before the next line begins (its interrupts, the frame's end):
	// the CPU may leave the VDP behind until then, unless it reads or writes it (msVdpSync).
	ms.vdpHorizon = V.position ? ms.vdpThread.clock + ms.vdpThread.scalar * (684u - V.position) : 0;
}

// The VDP brought to where ares would have it, before the CPU reads or writes it, and kept in step until
// it runs again.
static void msVdpSync(void) {
	if (ms.vdpThread.clock < ms.cpuThread.clock) {
		msVdpRun();
	}
	ms.vdpHorizon = 0;
}

// A damaged state's counters could miss the values that end a line or a frame, and the frame never end.
void msVdpLoaded(void) {
	V.position %= 684;
	V.io.hcounter = V.position;  // (they go together)
	V.io.vcounter %= lines();
	V.y = V.drawing && V.y >= 240 ? 0 : V.y;
}

void msVdpPower(void) {
	u8 revision = V.revision;
	memset(&V, 0, sizeof(V));
	V.revision = revision;
	for (int n = 0; n < 8; ++n) {
		V.sprite.objects[n].y = 0xd0;
	}
	V.sprite.io.overflowIndex = 0x1f;
	V.irq.line.coincidence = 0xff;
}
