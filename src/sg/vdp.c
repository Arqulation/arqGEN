/* Copyright (c) 2004-2025 ares team, Near et al
 * Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Ported from ares (ISC); see LICENSES/ISC-ares.txt. */
#include "sg.h"

#include <string.h>

// Texas Instruments TMS9918, ares's (component/video/tms9918), as the SG-1000 has it.

#define v sg.vdp

static inline u8 vramRead(u32 address) {
	return v.vram[address & 0x3fff];
}

static void poll(void) {
	bool const line = v.irqFrame.pending && v.irqFrame.enable;
	if (sg.model == SG_COLECO) {
		colecoVdpLine(line);
		return;
	}
	sg.irqLine = line;
}

// The background.

static void backgroundRun(u32 hoffset, u32 voffset) {
	v.background.color = 0;
	u32 nameAddress, patternAddress, pattern;
	switch (v.io.videoMode) {
	case 0: {  // graphics 1
		nameAddress = (hoffset >> 3) | (voffset >> 3) << 5 | (u32) v.background.io.nameTableAddress << 10;
		pattern = vramRead(nameAddress);
		patternAddress = (voffset & 7) | pattern << 3 | (u32) v.background.io.patternTableAddress << 11;
		u32 colorAddress = (pattern >> 3) | (u32) v.background.io.colorTableAddress << 6;
		u8 color = vramRead(colorAddress);
		u32 index = (hoffset ^ 7) & 7;
		v.background.color = !BIT(vramRead(patternAddress), index) ? color & 15 : color >> 4;
		return;
	}
	case 1: {  // text 1
		// Forty columns of six pixels, with eight of the backdrop either side (ares starts them at the
		// left edge, so the next row's first two show at the right)
		if (hoffset < 8 || hoffset >= 248) {
			return;
		}
		hoffset -= 8;
		nameAddress = (((voffset >> 3) * 40 + hoffset / 6) & 0x3ff) | (u32) v.background.io.nameTableAddress << 10;
		pattern = vramRead(nameAddress);
		patternAddress = (voffset & 7) | pattern << 3 | (u32) v.background.io.patternTableAddress << 11;
		u32 index = (7 - hoffset % 6) & 7;
		if (BIT(vramRead(patternAddress), index)) {
			v.background.color = v.dac.io.colorForeground;
		}
		return;
	}
	case 2: {  // multicolor
		nameAddress = (hoffset >> 3) | (voffset >> 3) << 5 | (u32) v.background.io.nameTableAddress << 10;
		pattern = vramRead(nameAddress);
		patternAddress = (voffset >> 2 & 7) | pattern << 3 | (u32) v.background.io.patternTableAddress << 11;
		u8 color = vramRead(patternAddress);
		v.background.color = BIT(hoffset, 2) ? color & 15 : color >> 4;
		return;
	}
	case 4: {  // graphics 2
		nameAddress = (hoffset >> 3) | (voffset >> 3) << 5 | (u32) v.background.io.nameTableAddress << 10;
		pattern = vramRead(nameAddress);
		patternAddress = (voffset & 7) | pattern << 3;
		if (voffset >= 64 && voffset <= 127) {
			patternAddress |= BIT(v.background.io.patternTableAddress, 0) << 11;
		}
		if (voffset >= 128 && voffset <= 191) {
			patternAddress |= BIT(v.background.io.patternTableAddress, 1) << 12;
		}
		u32 colorAddress = patternAddress;
		patternAddress |= BIT(v.background.io.patternTableAddress, 2) << 13;
		colorAddress |= BIT(v.background.io.colorTableAddress, 7) << 13;
		u8 color = vramRead(colorAddress);
		u32 index = (hoffset ^ 7) & 7;
		v.background.color = !BIT(vramRead(patternAddress), index) ? color & 15 : color >> 4;
		return;
	}
	}
}

// Sprites.

static void spriteSetup(u32 voffset) {
	u32 valid = 0;
	i32 vlimit = ((8 << v.sprite.io.zoom << v.sprite.io.size) - 1) & 31;
	for (int n = 0; n < 4; ++n) {
		v.sprite.objects[n].y = 0xd0;
	}
	u32 attributeAddress = (u32) v.sprite.io.attributeTableAddress << 7;
	for (u32 index = 0; index < 32; ++index) {
		i32 y = vramRead(attributeAddress++);
		if (y == 0xd0) {
			break;
		}
		if (y >= 0xe0) {
			y -= 0x100;
		}
		i32 x = vramRead(attributeAddress++);
		u8 pattern = vramRead(attributeAddress++);
		u8 extra = vramRead(attributeAddress++);
		if (BIT(extra, 7)) {
			x -= 32;
		}
		y += 1;
		if ((i32) voffset < y) {
			continue;
		}
		if ((i32) voffset > y + vlimit) {
			continue;
		}
		if (vlimit == (v.sprite.io.zoom ? 31 : 15)) {
			pattern &= ~3;
		}
		if (valid == 4) {
			v.sprite.io.overflow = 1;
			v.sprite.io.overflowIndex = (u8) index;
			break;
		}
		v.sprite.objects[valid].x = x;
		v.sprite.objects[valid].y = y;
		v.sprite.objects[valid].pattern = pattern;
		v.sprite.objects[valid].color = extra & 15;
		valid++;
	}
}

static void spriteRun(u32 hoffset, u32 voffset) {
	// Text mode has no sprites (and leaves the last one's colour as it was).
	if (v.io.videoMode == 1) {
		return;
	}
	v.sprite.color = 0;
	u32 color = 0;
	i32 hlimit = ((8 << v.sprite.io.zoom << v.sprite.io.size) - 1) & 31, vlimit = hlimit;
	for (int n = 0; n < 4; ++n) {
		i32 ox = v.sprite.objects[n].x, oy = v.sprite.objects[n].y;
		if (oy == 0xd0) {
			continue;
		}
		if ((i32) hoffset < ox) {
			continue;
		}
		if ((i32) hoffset > ox + hlimit) {
			continue;
		}
		u32 x = (u32) (((i32) hoffset - ox) >> v.sprite.io.zoom);
		u32 y = (u32) (((i32) voffset - oy) >> v.sprite.io.zoom);
		u32 address = ((((u32) v.sprite.objects[n].pattern << 3) + (x >> 3 << 4) + (y & (u32) vlimit)) & 0x7ff) | (u32) v.sprite.io.patternTableAddress << 11;
		u32 index = (x ^ 7) & 7;
		if (BIT(vramRead(address), index)) {
			if (color) {
				v.sprite.io.collision = 1;
				break;
			}
			color = v.sprite.objects[n].color;
		}
	}
	if (color) {
		v.sprite.color = (u8) color;
	}
}

// The picture.

static void dacSetup(u32 y) {
	y = (y + 27) % 243;
	v.dac.output = (i32) (y * 284);
	sg.drawnFirst = y < sg.drawnFirst ? y : sg.drawnFirst;
	sg.drawnLast = y > sg.drawnLast ? y : sg.drawnLast;
	for (u32 x = 0; x < 284; ++x) {
		sg.canvas[v.dac.output + (i32) x] = v.dac.io.colorBackground;
	}
}

static inline void dacRun(u32 x) {
	u32 color = v.dac.io.colorBackground;
	if (v.dac.io.displayEnable) {
		if (v.background.color) {
			color = v.background.color;
		}
		if (v.sprite.color) {
			color = v.sprite.color;
		}
	}
	sg.canvas[v.dac.output + (i32) ((x + 13) % 284)] = color;
}

static void frame(void) {
	u32* swapped = sg.canvas;
	sg.canvas = sg.picture;
	sg.picture = swapped;
	sg.frame = true;
	// ares's screen clears a picture once it has been shown, so a frame is drawn on a blank one.
	memset(sg.canvas, 0, sizeof(u32) * SG_SCREEN_WIDTH * SG_SCREEN_HEIGHT);
	sg.drawnFirst = ~0u, sg.drawnLast = 0;
	// As ares's scheduler does when it leaves for a frame: every clock back by the one furthest behind.
	u64 reduce = (u64) -1;
	for (u32 n = 0; n < 4; ++n) {
		if (sg.threads[n] && sg.threads[n]->clock - n < reduce) {
			reduce = sg.threads[n]->clock - n;
		}
	}
	for (u32 n = 0; n < 4; ++n) {
		if (sg.threads[n]) {
			sg.threads[n]->clock -= reduce;
		}
	}
}

// Where the VDP stopped, the clock before which it does nothing anything else could see: the frame and
// its interrupt come when the line counter reaches 192, and up to then it only draws (stage 1: two
// clocks a pixel, stage 2: 172 more; a line not drawn is 684).
static u64 quietUntil(void) {
	u32 clocks = v.stage == 1 ? 2 * (256 - v.x) + 172 : v.stage == 2 ? 172 : 0;
	clocks += 684 * ((191 + 262 - v.io.vcounter) % 262);
	return sg.vdpThread.clock + sg.vdpThread.scalar * clocks;
}

// Until the VDP is ahead of the Z80: it can stop after each pixel. The Z80 may leave it behind until
// quietUntil, unless it reads or writes it (sgVdpSync).
void sgVdpRun(void) {
	while (true) {
		switch (v.stage) {
		case 0:
			dacSetup(v.io.vcounter);
			if (v.io.vcounter < 192) {
				spriteSetup(v.io.vcounter);
				v.x = 0;
				v.stage = 1;
				break;
			}
			sg.vdpThread.clock += sg.vdpThread.scalar * 684;
			v.stage = 3;
			if (sg.cpuThread.clock < sg.vdpThread.clock) {
				sg.vdpHorizon = quietUntil();
				return;
			}
			break;
		case 1:
			backgroundRun(v.x, v.io.vcounter);
			spriteRun(v.x, v.io.vcounter);
			dacRun(v.x);
			sg.vdpThread.clock += sg.vdpThread.scalar * 2;
			if (++v.x == 256) {
				v.stage = 2;
			}
			if (sg.cpuThread.clock < sg.vdpThread.clock) {
				sg.vdpHorizon = quietUntil();
				return;
			}
			break;
		case 2:
			sg.vdpThread.clock += sg.vdpThread.scalar * 172;
			v.stage = 3;
			if (sg.cpuThread.clock < sg.vdpThread.clock) {
				sg.vdpHorizon = quietUntil();
				return;
			}
			break;
		case 3:
			v.stage = 0;
			v.io.vcounter++;
			if (v.io.vcounter == 262) {
				v.io.vcounter = 0;
			}
			if (v.io.vcounter == 192) {
				v.irqFrame.pending = 1;
				poll();
				frame();
			}
			break;
		}
	}
}

// The ports.

// The VDP brought to where ares would have it, before the Z80 reads or writes it, and kept in step until
// it runs again.
static void sgVdpSync(void) {
	if (sg.vdpThread.clock < sg.cpuThread.clock) {
		sgVdpRun();
	}
	sg.vdpHorizon = 0;
}

u8 sgVdpStatus(void) {
	sgVdpSync();
	v.io.controlLatch = 0;
	u8 data = (u8) (v.sprite.io.overflowIndex | v.sprite.io.collision << 5 | v.sprite.io.overflow << 6 | v.irqFrame.pending << 7);
	v.sprite.io.overflowIndex = 31;
	v.sprite.io.collision = 0;
	v.sprite.io.overflow = 0;
	v.irqFrame.pending = 0;
	poll();
	return data;
}

static inline u32 nextAddress(void) {
	u32 address = v.io.controlValue & 0x3fff;
	v.io.controlValue = (u16) ((v.io.controlValue & 0xc000) | ((address + 1) & 0x3fff));
	return address;
}

u8 sgVdpDataRead(void) {
	sgVdpSync();
	v.io.controlLatch = 0;
	u32 address = nextAddress();
	u8 data = v.io.vramLatch;
	v.io.vramLatch = vramRead(address);
	return data;
}

void sgVdpDataWrite(u8 data) {
	sgVdpSync();
	v.io.controlLatch = 0;
	v.vram[nextAddress()] = data;
}

void sgVdpControl(u8 data) {
	sgVdpSync();
	if (!v.io.controlLatch) {
		v.io.controlValue = (u16) ((v.io.controlValue & 0xff00) | data);
		v.io.controlLatch = 1;
		return;
	}
	v.io.controlValue = (u16) ((v.io.controlValue & 0x00ff) | data << 8);
	v.io.controlLatch = 0;
	if (BIT(v.io.controlValue, 15)) {
		data = (u8) v.io.controlValue;
		switch (BITS(v.io.controlValue, 8, 10)) {
		case 0:
			v.dac.io.externalSync = BIT(data, 0);
			v.io.videoMode = (u8) ((v.io.videoMode & ~4) | BIT(data, 1) << 2);
			break;
		case 1:
			v.sprite.io.zoom = BIT(data, 0);
			v.sprite.io.size = BIT(data, 1);
			v.io.videoMode = (u8) ((v.io.videoMode & ~3) | BIT(data, 3) << 1 | BIT(data, 4));
			v.irqFrame.enable = BIT(data, 5);
			v.dac.io.displayEnable = BIT(data, 6);
			v.io.vramMode = BIT(data, 7);
			poll();
			break;
		case 2:
			v.background.io.nameTableAddress = data & 15;
			break;
		case 3:
			v.background.io.colorTableAddress = data;
			break;
		case 4:
			v.background.io.patternTableAddress = data & 7;
			break;
		case 5:
			v.sprite.io.attributeTableAddress = data & 0x7f;
			break;
		case 6:
			v.sprite.io.patternTableAddress = data & 7;
			break;
		case 7:
			v.dac.io.colorBackground = data & 15;
			v.dac.io.colorForeground = data >> 4;
			break;
		}
		return;
	}
	if (!BIT(v.io.controlValue, 14)) {
		sgVdpDataRead();  // read ahead
	}
}

// After a save state is put back into sg: the line, the stage and the dot to where the VDP can be, the
// sprites' size bits (shifts) to one bit, the colours to 0 to 15, and the row being drawn worked out
// again from the line (an offset into the picture), as dacSetup has it. A no-op for a state it saved.
void sgVdpLoaded(void) {
	v.io.vcounter %= 262;
	v.io.videoMode &= 7;
	v.sprite.io.zoom &= 1;
	v.sprite.io.size &= 1;
	v.stage &= 3;
	if (v.x > 256) {
		v.x = 256;
	}
	if (v.stage == 1 && v.x == 256) {
		v.stage = 2;
	}
	v.background.color &= 15;
	v.sprite.color &= 15;
	for (int n = 0; n < 4; ++n) {
		v.sprite.objects[n].color &= 15;
	}
	v.dac.io.colorBackground &= 15;
	v.dac.io.colorForeground &= 15;
	// (Before a line's start the row isn't used, as dacSetup sets it then: kept if it is one, so that a
	// state saved again comes out the same.)
	if (v.stage) {
		v.dac.output = (i32) ((v.io.vcounter + 27) % 243 * 284);
	} else if (v.dac.output < -1 || v.dac.output > 242 * 284) {
		v.dac.output = -1;
	}
}

void sgVdpPower(void) {
	// (The video RAM is kept: ares clears it only when the system is loaded.)
	v.stage = 0;
	memset(&v.background, 0, sizeof(v.background));
	memset(&v.sprite, 0, sizeof(v.sprite));
	for (int n = 0; n < 4; ++n) {
		v.sprite.objects[n].y = 0xd0;
	}
	v.sprite.io.overflowIndex = 31;
	v.dac.output = -1;
	memset(&v.irqFrame, 0, sizeof(v.irqFrame));
	memset(&v.io, 0, sizeof(v.io));
	v.io.vramMode = 1;
}
