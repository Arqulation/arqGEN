/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
#include "ms.h"

#include "../memory.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

// Sega's System E arcade board (not in ares): a Master System's parts, twice over. A Z80 at half the VDPs'
// 10.74 MHz; 32 KiB of ROM at $0000 and sixteen 16 KiB banks at $8000 ($f7's low four bits), where a
// write goes into one of the VDPs' video RAM instead ($f7's top three bits say which VDP and bank); 16 KiB
// of RAM at $c000. Two 315-5124 VDPs, each with 32 KiB of video RAM in two banks ($f7 bit 7 the back
// one's, bit 6 the front one's) and its PSG: the front VDP's picture is over the back one's wherever its
// colour isn't a palette's colour 0, and only it interrupts the Z80. The ports: $7b the back PSG, $7e and
// $7f the front one (and $7e read, the back VDP's V counter); $ba and $bb the back VDP, $be and $bf the
// front; $e0 to $e2 the coins, starts and sticks; $f2 and $f3 the DIP switches; $f7 the banks; $f8 to
// $fb an 8255, its port A and C on some boards an ADC for a wheel and pedal or a counter for a dial.
//
// The VDPs are the Master System's (vdp.c), the front one in msConsoles[0] and the back in
// msConsoles[1], run as msNow; this file keeps the Z80, its memory, the sound and the ports.

struct SystemE se;
bool msSystemE;
u32 msTransparent;

static u8* rom;        // the board's ROMs, as MAME lays them out: the fixed 32 KiB, then the banks from $10000
static u32 romSize;
static u8* opcodes;    // where an encrypted CPU decrypts its opcodes differently (NULL: none)
static u32 opcodesSize;

enum { FRONT = 0, BACK = 1 };  // which console's VDP

// The VDP n run up to the Z80 (msNow left on it).
static struct Ms* vdp(int n) {
	struct Ms* c = &msConsoles[n];
	msNow = c;
	c->cpuThread.clock = se.cpuThread.clock;
	return c;
}

static void vdpsCatchUp(void) {
	for (int n = 0; n < 2; ++n) {
		struct Ms* c = &msConsoles[n];
		if (c->vdpThread.clock < se.cpuThread.clock) {
			vdp(n);
			msVdpRun();
		}
	}
	msNow = &msConsoles[FRONT];
}

static void psgRun(void) {
	do {
		double output = 0.0;
		for (int n = 0; n < 2; ++n) {
			u8 channels[4];
			sn76489Clock(&se.psg[n], channels);
			for (int k = 0; k < 4; ++k) {
				output += sn76489Level(&se.psg[n], se.volume, channels, k);
			}
		}
		output /= 8.0;
		if (msConsoles[FRONT].psgSample) {
			msConsoles[FRONT].psgSample(output, output);
		}
		se.psgThread.clock += se.psgThread.scalar;
	} while (!(se.cpuThread.clock < se.psgThread.clock));
}

static inline void cpuStep(u32 clocks) {
	se.cpuThread.clock += se.cpuThread.scalar * clocks;
	for (int n = 0; n < 2; ++n) {
		struct Ms* c = &msConsoles[n];
		if (c->vdpThread.clock < se.cpuThread.clock && se.cpuThread.clock > c->vdpHorizon) {
			vdp(n);
			msVdpRun();
			msNow = &msConsoles[FRONT];
		}
	}
	if (se.psgThread.clock < se.cpuThread.clock) {
		psgRun();
	}
}

// A VDP's bank of video RAM: the one it has in its own vram now, or the other kept here.
static u8* vramBank(int n, int bank) {
	return se.vramIn[n] == bank ? msConsoles[n].vdp.vram : se.vramOut[n];
}

static void vramSwap(int n) {
	u8* live = msConsoles[n].vdp.vram;
	u8* kept = se.vramOut[n];
	for (u32 i = 0; i < 0x4000; i += 8) {
		u64 a, b;
		memcpy(&a, live + i, 8);
		memcpy(&b, kept + i, 8);
		memcpy(live + i, &b, 8);
		memcpy(kept + i, &a, 8);
	}
	se.vramIn[n] ^= 1;
}

static void bankWrite(u8 data) {
	// (the VDPs drawn up to now with the banks they had)
	vdpsCatchUp();
	se.bank = data;
	if (se.vramIn[BACK] != (data >> 7 & 1)) {
		vramSwap(BACK);
	}
	if (se.vramIn[FRONT] != (data >> 6 & 1)) {
		vramSwap(FRONT);
	}
}

static u8 bankedRom(u16 address) {
	u32 const at = 0x10000 + (u32) (se.bank & 15) * 0x4000 + (address & 0x3fff);
	return at < romSize ? rom[at] : 0xff;
}

static u8 cpuRead(u16 address) {
	if (address < 0x8000) {
		return rom[address];
	}
	if (address < 0xc000) {
		return bankedRom(address);
	}
	return se.ram[address & 0x3fff];
}

static u8 cpuFetch(u16 address) {
	if (!opcodes) {
		return cpuRead(address);
	}
	if (address < 0x8000) {
		return opcodes[address];
	}
	if (address < 0xc000) {
		u32 const at = 0x10000 + (u32) (se.bank & 15) * 0x4000 + (address & 0x3fff);
		return at < opcodesSize ? opcodes[at] : bankedRom(address);
	}
	return se.ram[address & 0x3fff];
}

static void cpuWrite(u16 address, u8 data) {
	if (address >= 0xc000) {
		se.ram[address & 0x3fff] = data;
		return;
	}
	if (address >= 0x8000) {
		// into a VDP's video RAM: odd choices the back VDP's (bank 0 with bit 2), even the front's (bank 0
		// with bit 1)
		unsigned const which = se.bank >> 5;
		int const n = which & 1 ? BACK : FRONT;
		int const bank = which & 1 ? !(which & 4) : !(which & 2);
		vdpsCatchUp();
		vramBank(n, bank)[address & 0x3fff] = data;
	}
}

// The 8255: port A in (the ADC's reading, or the dial counter's), B out (coin counters, a lamp), C out
// (choosing what A reads) but for the ADC's interrupt in bit 4 on the wheel's board.

static void dialLines(u8 old, u8 now) {
	// the µPD4701: C bit 4 its chip select (low: the counts latched), 3 X or Y, 2 the upper bits or the
	// lower, 1 and 0 hold X's and Y's count at 0
	if ((old & 0x10) && !(now & 0x10)) {
		se.dial.latch[0] = (u16) ((se.dial.count[0] - se.dial.start[0]) & 0xfff);
		se.dial.latch[1] = (u16) ((se.dial.count[1] - se.dial.start[1]) & 0xfff);
		se.dial.latchSwitches = (u8) (se.dial.switches | (se.dial.switches ? 8 : 0));
	}
	if (!(old & 0x02) && (now & 0x02)) {
		se.dial.start[0] = se.dial.count[0];
	}
	if (!(old & 0x01) && (now & 0x01)) {
		se.dial.start[1] = se.dial.count[1];
	}
}

static u8 ppiPortA(void) {
	if (se.kind == SE_WHEEL) {
		return se.analog[se.ppiC & 1];
	}
	if (se.kind == SE_DIAL) {
		if (se.ppiC & 0x10) {
			return 0xff;
		}
		u16 const data = (u16) (se.dial.latch[se.ppiC >> 3 & 1] | se.dial.latchSwitches << 12);
		return se.ppiC & 0x04 ? (u8) (data >> 8) : (u8) data;
	}
	return 0xff;
}

static u8 ppiRead(unsigned port) {
	switch (port) {
	case 0:
		return ppiPortA();
	case 1:
		return se.ppiB;
	case 2:
		// (the wheel's ADC: its conversion always done, its interrupt low)
		return se.kind == SE_WHEEL ? (u8) (se.ppiC & ~0x10) : se.ppiC;
	}
	return 0xff;
}

static void ppiWrite(unsigned port, u8 data) {
	u8 const old = se.ppiC;
	switch (port) {
	case 0:
		return;
	case 1:
		se.ppiB = data;
		return;
	case 2:
		se.ppiC = data;
		break;
	default:
		if (data & 0x80) {
			se.ppiB = 0, se.ppiC = 0;
		} else {
			unsigned const bit = data >> 1 & 7;
			se.ppiC = (u8) ((se.ppiC & ~(1u << bit)) | (u32) (data & 1) << bit);
		}
		break;
	}
	if (se.kind == SE_DIAL) {
		dialLines(old, se.ppiC);
	}
}

static u8 cpuIn(u16 address) {
	switch (address & 0xff) {
	case 0x7e:
		vdp(BACK);
		{
			u8 const v = msVdpVcounterQuery();
			msNow = &msConsoles[FRONT];
			return v;
		}
	case 0xba: case 0xbb: case 0xbe: case 0xbf: {
		vdp((address & 4) ? FRONT : BACK);
		u8 const data = address & 1 ? msVdpStatus() : msVdpDataRead();
		msNow = &msConsoles[FRONT];
		return data;
	}
	case 0xe0: return se.inputs[0];
	case 0xe1: return se.inputs[1];
	case 0xe2: return se.inputs[2];
	case 0xf2: return se.dsw[0];
	case 0xf3: return se.dsw[1];
	case 0xf8: case 0xf9: case 0xfa: case 0xfb:
		return ppiRead(address & 3);
	}
	return 0xff;
}

static void cpuOut(u16 address, u8 data) {
	switch (address & 0xff) {
	case 0x7b:
	case 0x7e: case 0x7f:
		if (se.psgThread.clock < se.cpuThread.clock) {
			psgRun();
		}
		sn76489Write(&se.psg[(address & 0xff) == 0x7b ? BACK : FRONT], data);
		return;
	case 0xba: case 0xbb: case 0xbe: case 0xbf:
		vdp((address & 4) ? FRONT : BACK);
		if (address & 1) {
			msVdpControl(data);
		} else {
			msVdpDataWrite(data);
		}
		msNow = &msConsoles[FRONT];
		return;
	case 0xf7:
		bankWrite(data);
		return;
	case 0xf8: case 0xf9: case 0xfa: case 0xfb:
		ppiWrite(address & 3, data);
		return;
	}
}

#define z80 se.z80
#define Z80_STEP(clocks) cpuStep(clocks)
#define Z80_READ(address) cpuRead(address)
#define Z80_FETCH(address) cpuFetch(address)
#define Z80_WRITE(address, data) cpuWrite((address), (data))
#define Z80_IN(address) cpuIn(address)
#define Z80_OUT(address, data) cpuOut((address), (data))
#include "../z80.inc"
#undef z80

// After a state is loaded: the VDPs' banks, the board's Z80 and its two SN76489s checked (each a no-op for a state it saved).
void systemELoaded(void) {
	// (which of its two banks each VDP has in its own video RAM)
	se.vramIn[0] &= 1, se.vramIn[1] &= 1;
	threadFrequency(&se.cpuThread, 315.0 / 88.0 * 1000000.0 * 1.5);
	threadFrequency(&se.psgThread, 315.0 / 88.0 * 1000000.0 / 16.0);
	z80Loaded();
	sn76489Loaded(&se.psg[0]);
	sn76489Loaded(&se.psg[1]);
}

// The front picture over the back one where its colour isn't 0, into the front console's picture.
static void compose(void) {
	u32* front = msConsoles[FRONT].picture;
	const u32* back = msConsoles[BACK].picture;
	u32 const mask = ~msTransparent;
	for (size_t n = 0; n < (size_t) MS_SCREEN_WIDTH * MS_SCREEN_HEIGHT_NTSC; ++n) {
		front[n] = front[n] & msTransparent ? back[n] & mask : front[n];
	}
}

void systemERunFrame(void) {
	struct Ms* const front = &msConsoles[FRONT];
	front->frame = false;
	do {
		if (front->state.irqLine) {
			z80Irq(0xff);
		}
		z80Instruction();
	} while (!front->frame);
	// the back VDP to the same place, its frame done too
	vdpsCatchUp();
	if (se.psgThread.clock < se.cpuThread.clock) {
		psgRun();
	}
	compose();
	// Every clock from the frame's start, so they never run out.
	u64 base = se.cpuThread.clock;
	base = se.psgThread.clock < base ? se.psgThread.clock : base;
	for (int n = 0; n < 2; ++n) {
		base = msConsoles[n].vdpThread.clock < base ? msConsoles[n].vdpThread.clock : base;
	}
	se.cpuThread.clock -= base, se.psgThread.clock -= base;
	for (int n = 0; n < 2; ++n) {
		struct Ms* c = &msConsoles[n];
		c->vdpThread.clock -= base;
		c->cpuThread.clock = se.cpuThread.clock;
		c->vdpHorizon = c->vdpHorizon > base ? c->vdpHorizon - base : 0;
	}
	msNow = front;
}

static void consolePower(struct Ms* c) {
	msNow = c;
	void (*psgSample)(double, double) = ms.psgSample;
	void (*psgRepeat)(double, double, u32) = ms.psgRepeat;
	void (*opllSample)(double) = ms.opllSample;
	memset(&ms, 0, sizeof(ms));
	ms.psgSample = psgSample, ms.psgRepeat = psgRepeat, ms.opllSample = opllSample;
	ms.model = MS_MASTER_SYSTEM_I;
	ms.region = MS_NTSC_J;
	ms.colorburst = 315.0 / 88.0 * 1000000.0;
	ms.vdp.revision = 1;
	msVdpPower();
	threadFrequency(&ms.vdpThread, ms.colorburst * 3.0);
	ms.canvas = ms.screens[0], ms.picture = ms.screens[1];
	ms.drawnFirst = ~0u, ms.drawnLast = 0;
	// (its own CPU and PSG not run: this file's are; its threads left out of its frame's rebasing)
	ms.psgThread.clock = THREAD_SECOND;
	memset(ms.threads, 0, sizeof(ms.threads));
}

void systemEPower(void) {
	for (int n = 0; n < 2; ++n) {
		consolePower(&msConsoles[n]);
		msConsoles[n].vdpThread.clock = (u64) n + 1;
	}
	msNow = &msConsoles[FRONT];
	z80Power(MOSFET_NMOS);
	threadFrequency(&se.cpuThread, 315.0 / 88.0 * 1000000.0 * 1.5);
	threadFrequency(&se.psgThread, 315.0 / 88.0 * 1000000.0 / 16.0);
	se.cpuThread.clock = 0, se.psgThread.clock = 3;
	se.z80.pc = 0;
	memset(se.ram, 0, sizeof(se.ram));
	memset(se.vramOut, 0, sizeof(se.vramOut));
	se.vramIn[0] = se.vramIn[1] = 0;
	se.bank = 0;
	se.ppiB = se.ppiC = 0;
	memset(&se.dial, 0, sizeof(se.dial));
	for (int n = 0; n < 2; ++n) {
		sn76489Power(&se.psg[n]);
	}
	for (int level = 0; level < 15; ++level) {
		se.volume[level] = pow(2, level * -2.0 / 6.0);
	}
	se.volume[15] = 0;
}

bool systemELoad(const u8* data, size_t size, const u8* decrypted, size_t decryptedSize, int kind, u8 dsw1, u8 dsw2) {
	systemEUnload();
	if (size < 0x8000 || size > 0x50000) {
		return false;
	}
	rom = malloc(size);
	if (!rom) {
		return false;
	}
	memcpy(rom, data, size);
	romSize = (u32) size;
	if (decrypted) {
		opcodes = malloc(decryptedSize);
		if (!opcodes) {
			return false;
		}
		memcpy(opcodes, decrypted, decryptedSize);
		opcodesSize = (u32) decryptedSize;
	}
	msSystemE = true;
	msTransparent = 0x80000000u;
	se.kind = (u8) kind;
	se.dsw[0] = dsw1, se.dsw[1] = dsw2;
	se.inputs[0] = se.inputs[1] = se.inputs[2] = 0xff;
	se.analog[0] = 0x80, se.analog[1] = 0;
	systemEPower();
	return true;
}

void systemEUnload(void) {
	if (msSystemE) {
		for (int n = 1; n >= 0; --n) {
			msNow = &msConsoles[n];
			msUnload();
		}
	}
	free(rom);
	free(opcodes);
	rom = opcodes = NULL;
	romSize = opcodesSize = 0;
	msSystemE = false;
	msTransparent = 0;
	memset(&se, 0, sizeof(se));
	msNow = &msConsoles[0];
}

// A dial turned (the µPD4701 counts while its count isn't held at 0).
void systemEDial(int axis, int delta) {
	if (!(se.ppiC & (axis ? 0x01 : 0x02))) {
		se.dial.count[axis] = (u16) (se.dial.count[axis] + delta);
	}
}
