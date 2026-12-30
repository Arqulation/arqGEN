/* Copyright (c) 2004-2025 ares team, Near et al
 * Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Ported from ares (ISC); see LICENSES/ISC-ares.txt. */
#include "sg.h"

#include "../memory.h"
#include "sha256.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

// Sega SG-1000: the system, its Z80, the cartridge and the pads (ares/sg).

struct Sg sg;
u32 sgKeypad;

static void psgRun(void) {
	do {
		u8 channels[4];
		sn76489Clock(&sg.psg.chip, channels);
		double output = 0.0;
		output += sn76489Level(&sg.psg.chip, sg.psg.volume, channels, 0);
		output += sn76489Level(&sg.psg.chip, sg.psg.volume, channels, 1);
		output += sn76489Level(&sg.psg.chip, sg.psg.volume, channels, 2);
		output += sn76489Level(&sg.psg.chip, sg.psg.volume, channels, 3);
		output /= 4.0;
		if (sg.model == SG_COLECO) {
			output += colecoAySample();
			colecoTick();
		}
		if (sg.psgSample) {
			sg.psgSample(output);
		}
		sg.psgThread.clock += sg.psgThread.scalar;
	} while (!(sg.cpuThread.clock < sg.psgThread.clock));
}

// The Z80's clock moved on, and the others catch up, in the order ares's scheduler has them.
static void tapeRun(void);

static bool recording;
static void recordRun(u64 time);

static inline void cpuStep(u32 clocks) {
	sg.cpuThread.clock += sg.cpuThread.scalar * clocks;
	if (sf7000On) {
		sf7000.cycles += clocks;
	}
	if (recording) {
		recordRun(sg.cpuThread.scalar * clocks);
	}
	if (sg.tape.high && sg.tapeThread.clock < sg.cpuThread.clock) {
		tapeRun();
	}
	if (sg.vdpThread.clock < sg.cpuThread.clock && sg.cpuThread.clock > sg.vdpHorizon) {
		sgVdpRun();
	}
	if (sg.psgThread.clock < sg.cpuThread.clock) {
		psgRun();
	}
	if (adamOn) {
		adamRun();
	}
}

// The cartridge. True if it answers at the address.

// The Terebi Oekaki's tablet: $6000 picks the axis read (bit 0: 1 X, 0 Y), $8000 its status (bit 0 low while
// the pen presses, bit 7 high while it measures: never, here) and $a000 the axis, 0 while the pen is up. The
// drawing software puts the pen 3 dots left of X's reading and 28 lines above Y's.
static bool oekakiRead(u16 address, u8* data) {
	if (address >= 0x8000 && address <= 0x9fff) {
		*data = (u8) !sg.pen.down;
		return true;
	}
	if (address >= 0xa000 && address <= 0xbfff) {
		i32 value = !sg.pen.down ? 0 : sg.cart.axis ? sg.pen.x + 3 : sg.pen.y + 28;
		*data = (u8) (value > 255 ? 255 : value);
		return true;
	}
	return false;
}

static bool cartRead(u16 address, u8* data) {
	if (sg.cart.oekaki && oekakiRead(address, data)) {
		return true;
	}
	switch (sg.cart.board) {
	case SG_BOARD_LINEAR:
		if (address <= 0x7fff || address < sg.cart.romSize) {
			*data = sg.cart.rom[address & sg.cart.romMask];
			return true;
		}
		if (sg.cart.ram && address >= 0x8000 && address <= sg.cart.ramEnd) {
			*data = sg.cart.ram[(address - 0x8000) & sg.cart.ramMask];
			return true;
		}
		return false;
	case SG_BOARD_TAIWAN_A:
		if (address >= 0x2000 && address <= 0x3fff) {
			*data = sg.cart.ram[(address - 0x2000) & sg.cart.ramMask];
			return true;
		}
		if (address < sg.cart.romSize) {
			*data = sg.cart.rom[address & sg.cart.romMask];
			return true;
		}
		return false;
	default:
		// (ares's own bounds: nothing answers at $bfff.)
		if (address < 0xbfff) {
			*data = sg.cart.rom[address & sg.cart.romMask];
			return true;
		}
		if (address >= 0xc000) {
			*data = sg.cart.ram[(address - 0xc000) & sg.cart.ramMask];
			return true;
		}
		return false;
	}
}

static bool cartWrite(u16 address, u8 data) {
	if (sg.cart.oekaki && address >= 0x6000 && address <= 0xbfff) {
		if (address <= 0x7fff) {
			sg.cart.axis = data & 1;
		}
		return true;
	}
	switch (sg.cart.board) {
	case SG_BOARD_LINEAR:
		if (address <= 0x7fff || address < sg.cart.romSize) {
			return true;
		}
		if (sg.cart.ram && address >= 0x8000 && address <= sg.cart.ramEnd) {
			sg.cart.ram[(address - 0x8000) & sg.cart.ramMask] = data;
			return true;
		}
		return false;
	case SG_BOARD_TAIWAN_A:
		if (address >= 0x2000 && address <= 0x3fff) {
			sg.cart.ram[(address - 0x2000) & sg.cart.ramMask] = data;
			return true;
		}
		return address < sg.cart.romSize;
	default:
		if (address < 0xbfff) {
			return true;
		}
		if (address >= 0xc000) {
			sg.cart.ram[(address - 0xc000) & sg.cart.ramMask] = data;
			return true;
		}
		return false;
	}
}

// The pads: read when the port is.

static u8 padRead(unsigned n) {
	u8 held = sg.pads[n];
	bool up = held & SG_UP, down = held & SG_DOWN, left = held & SG_LEFT, right = held & SG_RIGHT;
	if (!(up & down)) {
		sg.pad[n].yHold = 0, sg.pad[n].upLatch = up, sg.pad[n].downLatch = down;
	} else if (!sg.pad[n].yHold) {
		u8 swapped = sg.pad[n].upLatch;
		sg.pad[n].yHold = 1, sg.pad[n].upLatch = sg.pad[n].downLatch, sg.pad[n].downLatch = swapped;
	}
	if (!(left & right)) {
		sg.pad[n].xHold = 0, sg.pad[n].leftLatch = left, sg.pad[n].rightLatch = right;
	} else if (!sg.pad[n].xHold) {
		u8 swapped = sg.pad[n].leftLatch;
		sg.pad[n].xHold = 1, sg.pad[n].leftLatch = sg.pad[n].rightLatch, sg.pad[n].rightLatch = swapped;
	}
	u8 data = 0xff;
	data &= (u8) ~(sg.pad[n].upLatch << 0 | sg.pad[n].downLatch << 1 | sg.pad[n].leftLatch << 2 | sg.pad[n].rightLatch << 3);
	data &= (u8) ~(!!(held & SG_1) << 4 | !!(held & SG_2) << 5);
	return data;
}

// The SC-3000's keyboard (ares/sg/keyboard): a row read gives a bit for each column, low when held.
static const char* const keyNames[7][12] = {
	{"1", "Q", "A", "Z", "ED", ",", "K", "I", "8", "", "", ""},
	{"2", "W", "S", "X", "SPC", ".", "L", "O", "9", "", "", ""},
	{"3", "E", "D", "C", "HC", "/", ";", "P", "0", "", "", ""},
	{"4", "R", "F", "V", "ID", "PI", ":", "@", "-", "", "", ""},
	{"5", "T", "G", "B", "", "DA", "]", "[", "^", "", "", ""},
	{"6", "Y", "H", "N", "", "LA", "CR", "", "YEN", "", "", "FNC"},
	{"7", "U", "J", "M", "", "RA", "UA", "", "BRK", "GRP", "CTL", "SHF"},
};

const char* sgKeyName(unsigned row, unsigned column) {
	return row < 7 && column < 12 ? keyNames[row][column] : "";
}

static u16 keyboardRead(unsigned row) {
	u16 output = 0xff;  // the columns with no key: 1 up to 7, 0 after
	for (unsigned column = 0; column < 12; ++column) {
		if (*keyNames[row][column]) {
			output = (u16) ((output & ~(1u << column)) | (u32) !(sg.keys[row] >> column & 1) << column);
		}
	}
	return output;
}

// The SC-3000's 8255 (ares/component/io/i8255, ares/sg/ppi): port A is a keyboard row or the pads, B the
// rest of the row or of the second pad with the cartridge's, printer's and tape's lines, C picks the row.
static u8 ppiPortA(void) {
	if (sg.ppi.inputSelect == 7) {
		return (u8) ((padRead(0) & 0x3f) | (padRead(1) & 3) << 6);
	}
	return (u8) keyboardRead(sg.ppi.inputSelect);
}

static u8 ppiPortB(void) {
	u8 output = 0xff;
	if (sg.ppi.inputSelect == 7) {
		output = (u8) ((output & 0xf0) | (padRead(1) >> 2 & 15));
	} else {
		output = (u8) (keyboardRead(sg.ppi.inputSelect) >> 8);
	}
	output |= 1 << 4;   // the cartridge's B11 isn't grounded
	output |= 3 << 5;   // the printer: no fault, not busy
	output = (u8) ((output & 0x7f) | (sg.tape.playing && sg.tape.output) << 7);
	return output;
}

static u8 ppiRead(unsigned port) {
	switch (port) {
	case 0:
		return sg.ppi.portAInput ? ppiPortA() : sg.ppi.portA;
	case 1:
		return sg.ppi.portBInput ? ppiPortB() : sg.ppi.portB;
	case 2: {
		u8 result = 0xff;
		if (!sg.ppi.portCLowerInput) {
			result = (u8) ((result & 0xf0) | (sg.ppi.portC & 0x0f));
		}
		if (!sg.ppi.portCHigherInput) {
			result = (u8) ((result & 0x0f) | (sg.ppi.portC & 0xf0));
		}
		return result;
	}
	}
	return 0xff;
}

static void ppiPortC(u8 data) {
	sg.ppi.inputSelect = data & 7;
}

static void ppiWrite(unsigned port, u8 data) {
	switch (port) {
	case 0:
		sg.ppi.portA = data;
		return;
	case 1:
		sg.ppi.portB = data;
		return;
	case 2:
		sg.ppi.portC = data;
		ppiPortC(data);
		return;
	}
	if (!BIT(data, 7)) {
		// one bit of port C set or cleared
		unsigned bit = BITS(data, 1, 3);
		sg.ppi.portC = (u8) ((sg.ppi.portC & ~(1u << bit)) | (u32) BIT(data, 0) << bit);
		ppiPortC(sg.ppi.portC);
		return;
	}
	sg.ppi.portCLowerInput = (u8) BIT(data, 0);
	sg.ppi.portBInput = (u8) BIT(data, 1);
	sg.ppi.groupBMode = (u8) BIT(data, 2);
	sg.ppi.portCHigherInput = (u8) BIT(data, 3);
	sg.ppi.portAInput = (u8) BIT(data, 4);
	sg.ppi.groupAMode = (u8) BITS(data, 5, 6);
}

// The Z80's bus.

static u8 cpuRead(u16 address) {
	u8 data = 0xff;
	if (sg.model == SG_COLECO) {
		return colecoRead(address);
	}
	if (sf7000On) {
		return sf7000Read(address);
	}
	if (cartRead(address, &data)) {
		return data;
	}
	if (address >= 0xc000) {
		data = sg.ram[address & (sg.model != SG_SG1000 ? 0x7ff : 0x3ff)];
	}
	return data;
}

static void cpuWrite(u16 address, u8 data) {
	if (sg.model == SG_COLECO) {
		colecoWrite(address, data);
		return;
	}
	if (sf7000On) {
		sf7000Write(address, data);
		return;
	}
	if (cartWrite(address, data)) {
		return;
	}
	if (address >= 0xc000) {
		sg.ram[address & (sg.model != SG_SG1000 ? 0x7ff : 0x3ff)] = data;
	}
}

// The Othello Multivision's keypad, a row at a time (ports $c0-$c3, each mirrored every 8), low where held.
static u8 keypadRead(unsigned row) {
	static const u8 first[4] = {0, 6, 10, 16}, count[4] = {6, 4, 6, 2};
	u8 data = 0xff;
	for (unsigned n = 0; n < count[row]; ++n) {
		if (sgKeypad >> (first[row] + n) & 1) {
			data &= (u8) ~(1u << n);
		}
	}
	return data;
}

static u8 cpuIn(u16 address) {
	if (sg.model == SG_COLECO) {
		return colecoIn(address);
	}
	switch (address >> 6 & 3) {
	case 2:
		return !(address & 1) ? sgVdpDataRead() : sgVdpStatus();
	case 3: {
		if (sf7000On && (address & 0xf0) == 0xe0) {
			return sf7000In(address);
		}
		if (sg.model == SG_OMV && !(address & 4)) {
			return keypadRead(address & 3);
		}
		// (on the Othello Multivision, $c4 and $c5, each mirrored every 2 and 8: its stick, and the
		// second pad's lines, as the SG-1000 has them at $dc and $dd)
		if (sg.model == SG_SC3000) {
			return ppiRead(address & 3);
		}
		u8 output = 0xff;
		if (!(address & 1)) {
			output = (u8) ((padRead(0) & 0x3f) | (padRead(1) & 3) << 6);
		} else {
			output = (u8) ((output & 0xf0) | (padRead(1) >> 2 & 15));
		}
		return output;
	}
	}
	return 0xff;
}

static void cpuOut(u16 address, u8 data) {
	if (sg.model == SG_COLECO) {
		colecoOut(address, data);
		if (colecoWaits && (address & 0xe0) == 0xe0) {
			cpuStep(COLECO_PSG_WAIT);
		}
		return;
	}
	switch (address >> 6 & 3) {
	case 1:
		sn76489Write(&sg.psg.chip, data);
		return;
	case 2:
		if (!(address & 1)) {
			sgVdpDataWrite(data);
		} else {
			sgVdpControl(data);
		}
		return;
	case 3:
		if (sf7000On && (address & 0xf0) == 0xe0) {
			sf7000Out(address, data);
			return;
		}
		if (sg.model == SG_SC3000) {
			ppiWrite(address & 3, data);
		}
		return;
	}
}

static u8 cpuFetch(u16 address) {
	if (sg.model == SG_COLECO && colecoWaits) {
		cpuStep(1);
	}
	return cpuRead(address);
}

#define z80 sg.z80
#define Z80_STEP(clocks) cpuStep(clocks)
#define Z80_READ(address) cpuRead(address)
#define Z80_FETCH(address) cpuFetch(address)
#define Z80_WRITE(address, data) cpuWrite((address), (data))
#define Z80_IN(address) cpuIn(address)
#define Z80_OUT(address, data) cpuOut((address), (data))
#include "../z80.inc"
#undef z80

void sgRunFrame(void) {
	sg.frame = false;
	while (!sg.frame) {
		if (sg.nmiLine) {
			sg.nmiLine = 0;  // edge-sensitive
			if (sg.model == SG_COLECO && colecoWaits) {
				cpuStep(1);
			}
			z80Nmi();
		}
		if (sg.irqLine) {
			z80Irq(0xff);  // level-sensitive
		}
		z80Instruction();
	}
}

void sgSetCpuClock(int quarters) {
	sg.cpuClock = (u8) (quarters < 1 ? 1 : quarters > 16 ? 16 : quarters);
	threadCpuClock(&sg.cpuThread, sg.colorburst, sg.cpuClock);
}

void sgPower(void) {
	z80Power(MOSFET_NMOS);
	threadCpuClock(&sg.cpuThread, sg.colorburst, sg.cpuClock);
	sg.z80.pc = 0x0000;
	sg.nmiLine = sg.irqLine = false;

	if (sg.model == SG_COLECO) {
		colecoPower();
	}
	sgVdpPower();
	if (sf7000On) {
		sf7000Power();
	}
	threadFrequency(&sg.vdpThread, sg.colorburst * 3);
	memset(sg.canvas, 0, sizeof(u32) * SG_SCREEN_WIDTH * SG_SCREEN_HEIGHT);
	memset(sg.picture, 0, sizeof(u32) * SG_SCREEN_WIDTH * SG_SCREEN_HEIGHT);

	memset(&sg.ppi, 0, sizeof(sg.ppi));
	sg.ppi.portCLowerInput = sg.ppi.portBInput = sg.ppi.portCHigherInput = sg.ppi.portAInput = 1;
	sg.ppi.portA = sg.ppi.portB = sg.ppi.portC = 0xff;

	sn76489Power(&sg.psg.chip);
	threadFrequency(&sg.psgThread, sg.colorburst / 16.0);
	for (int level = 0; level < 15; ++level) {
		sg.psg.volume[level] = pow(2, level * -2.0 / 6.0);
	}
	sg.psg.volume[15] = 0;

	// Each part's clock starts at its place in ares's scheduler: the tape first, put in before the power came on.
	memset(sg.threads, 0, sizeof(sg.threads));
	u32 place = 0;
	if (sg.tape.high) {
		threadFrequency(&sg.tapeThread, sg.tape.frequency);
		sg.threads[place++] = &sg.tapeThread;
	}
	sg.threads[place++] = &sg.cpuThread;
	sg.threads[place++] = &sg.vdpThread;
	sg.threads[place++] = &sg.psgThread;
	if (adamOn) {
		sg.threads[place++] = adamPower();
	}
	for (u32 n = 0; n < place; ++n) {
		sg.threads[n]->clock = n;
	}
	sg.vdpHorizon = 0;
	sg.drawnFirst = ~0u, sg.drawnLast = 0;
}

static const struct {
	u8 sha256[32];
	u8 board;
	u32 ram;
} sgGames[] = {
#include "games.inc"
};

// A state: a header, the struct, the cartridge's RAM, and the rows of the picture being drawn on since the
// frame began. What points somewhere stays as the game loaded now has it.
struct StateHeader {
	char magic[8];
	u32 size, ram, rows;
};

static u32 drawnRows(u32 first, u32 last) {
	return first <= last ? last - first + 1 : 0;
}

// (with an SF-7000, its own after them, the disk too)
size_t sgStateSize(void) {
	return sizeof(struct StateHeader) + sizeof(sg) + (sg.cart.ram ? sg.cart.ramSize : 0) + (size_t) drawnRows(sg.drawnFirst, sg.drawnLast) * SG_SCREEN_WIDTH * sizeof(u32) +
	       sf7000StateSize() + (sg.model == SG_COLECO ? colecoStateSize() : 0) + adamStateSize();
}

void sgStateSave(u8* state) {
	struct StateHeader h = {"armGEN", (u32) sgStateSize(), sg.cart.ram ? sg.cart.ramSize : 0, drawnRows(sg.drawnFirst, sg.drawnLast)};
	u8* at = state;
	memcpy(at, &h, sizeof(h));
	at += sizeof(h);
	memcpy(at, &sg, sizeof(sg));
	at += sizeof(sg);
	if (h.ram) {  // (no RAM: sg.cart.ram is NULL)
		memcpy(at, sg.cart.ram, h.ram);
	}
	at += h.ram;
	memcpy(at, sg.canvas + (size_t) sg.drawnFirst * SG_SCREEN_WIDTH, (size_t) h.rows * SG_SCREEN_WIDTH * sizeof(u32));
	at += (size_t) h.rows * SG_SCREEN_WIDTH * sizeof(u32);
	if (sf7000On) {
		sf7000StateSave(at);
	}
	if (sg.model == SG_COLECO) {
		at = colecoStateSave(at);
	}
	if (adamOn) {
		adamStateSave(at);
	}
}

bool sgStateLoad(const u8* state, size_t size) {
	struct StateHeader h;
	if (size < sizeof(h)) {
		return false;
	}
	memcpy(&h, state, sizeof(h));
	if (memcmp(h.magic, "armGEN", 7) || h.size != size || h.ram != (sg.cart.ram ? sg.cart.ramSize : 0) || h.rows > SG_SCREEN_HEIGHT ||
	    size != sizeof(h) + sizeof(sg) + h.ram + (size_t) h.rows * SG_SCREEN_WIDTH * sizeof(u32) + sf7000StateSize() + (sg.model == SG_COLECO ? colecoStateSize() : 0) + adamStateSize()) {
		return false;
	}
	const u8* at = state + sizeof(h);
	// The rows of the picture come at the first the state has drawn on: they have to be the rows the
	// header counts, and in the picture.
	u32 first, last;
	memcpy(&first, at + offsetof(struct Sg, drawnFirst), sizeof(first));
	memcpy(&last, at + offsetof(struct Sg, drawnLast), sizeof(last));
	if (h.rows != drawnRows(first, last) || (h.rows && last >= SG_SCREEN_HEIGHT)) {
		return false;
	}
	struct Sg live = sg;
	u64 rates[4];
	threadRates(live.threads, 4, rates);
	memcpy(&sg, at, sizeof(sg));
	at += sizeof(sg);
	sg.canvas = live.canvas, sg.picture = live.picture, sg.cart.rom = live.cart.rom, sg.cart.ram = live.cart.ram, sg.tape.high = live.tape.high;
	// What the cartridge is, from the one plugged in (the same in any state it saved): its memories'
	// sizes and masks, where its RAM ends, its board, and whether it has the tablet.
	sg.cart.romSize = live.cart.romSize, sg.cart.romMask = live.cart.romMask, sg.cart.board = live.cart.board;
	sg.cart.ramSize = live.cart.ramSize, sg.cart.ramMask = live.cart.ramMask, sg.cart.ramEnd = live.cart.ramEnd;
	sg.cart.oekaki = live.cart.oekaki;
	// (the tape in the deck now, wound to where the state had it, or its end)
	sg.tape.length = live.tape.length, sg.tape.frequency = live.tape.frequency, sg.tapeThread.scalar = live.tapeThread.scalar;
	sg.tape.position = sg.tape.position < sg.tape.length ? sg.tape.position : sg.tape.length;
	memcpy(sg.threads, live.threads, sizeof(sg.threads));
	sg.model = live.model;
	if (!frequencyFits(sg.colorburst, live.colorburst)) {
		sg.colorburst = live.colorburst, sg.region = live.region;
	}
	sg.psgSample = live.psgSample;
	z80Loaded();
	sgVdpLoaded();
	sn76489Loaded(&sg.psg.chip);
	if (h.ram) {  // (no RAM: sg.cart.ram is NULL)
		memcpy(sg.cart.ram, at, h.ram);
	}
	at += h.ram;
	memset(sg.canvas, 0, sizeof(u32) * SG_SCREEN_WIDTH * SG_SCREEN_HEIGHT);
	if (h.rows) {
		memcpy(sg.canvas + (size_t) sg.drawnFirst * SG_SCREEN_WIDTH, at, (size_t) h.rows * SG_SCREEN_WIDTH * sizeof(u32));
	}
	at += (size_t) h.rows * SG_SCREEN_WIDTH * sizeof(u32);
	if (sf7000On) {
		sf7000StateLoad(at);
	}
	if (sg.model == SG_COLECO) {
		colecoStateLoad(at);
		at += colecoStateSize();
	}
	if (adamOn) {
		adamStateLoad(at);
	}
	threadsLoaded(live.threads, 4, rates);
	threadFrequency(&sg.vdpThread, sg.colorburst * 3);  // (the chips' rates come from the console's clock)
	threadFrequency(&sg.psgThread, sg.colorburst / 16.0);
	if (sg.vdpHorizon > THREAD_FAR) {
		sg.vdpHorizon = 0;
	}
	return true;
}

static int model = SG_SG1000;
static u8* tapeHigh;
static u32 tapeLength, tapeFrequency;

// The tape (ares/sg/tape): a sample at a time while it plays, and nothing once it has run out.
static void tapeRun(void) {
	do {
		sg.tape.output = 0;
		if (sg.tape.playing) {
			if (sg.tape.position >= sg.tape.length) {
				sg.tape.playing = false;
			} else {
				sg.tape.output = sg.tape.high[sg.tape.position++];
			}
		}
		sg.tapeThread.clock += sg.tapeThread.scalar;
	} while (!(sg.cpuThread.clock < sg.tapeThread.clock));
}

void sgTapePlay(bool playing) {
	sg.tape.playing = playing && sg.tape.high;
}

void sgTapeRewind(void) {
	sg.tape.position = 0;
}

bool sgTapeInsert(const u8* data, size_t size, bool wav) {
	if (!sgSetTape(data, size, wav)) {
		return false;
	}
	if (sg.model != SG_SC3000 || !sg.cart.rom || !tapeHigh) {
		return true;
	}
	u8* high = malloc(tapeLength ? tapeLength : 1);
	if (!high) {
		return false;
	}
	memcpy(high, tapeHigh, tapeLength);
	free(sg.tape.high);
	sg.tape.high = high;
	sg.tape.length = tapeLength, sg.tape.frequency = tapeFrequency, sg.tape.position = 0;
	sg.tape.playing = sg.tape.output = false;
	threadFrequency(&sg.tapeThread, tapeFrequency);
	// The tape's clock first in the scheduler, as at power-on, starting now
	if (sg.threads[0] != &sg.tapeThread) {
		memmove(&sg.threads[1], &sg.threads[0], sizeof(sg.threads) - sizeof(sg.threads[0]));
		sg.threads[0] = &sg.tapeThread;
	}
	sg.tapeThread.clock = sg.cpuThread.clock;
	return true;
}

static u8* recorded;
static u32 recordedCount, recordedCapacity;
static u64 recordOwed;

enum { RECORD_RATE = 44100, RECORD_MOST = RECORD_RATE * 60 * 30 };

static void recordRun(u64 time) {
	u64 const step = THREAD_SECOND / RECORD_RATE;
	recordOwed += time;
	u8 const level = (u8) BIT(sg.ppi.portC, 4);
	while (recordOwed >= step) {
		recordOwed -= step;
		if (recordedCount == recordedCapacity) {
			u32 grown = recordedCapacity ? recordedCapacity * 2 : RECORD_RATE * 10;
			grown = grown > RECORD_MOST ? RECORD_MOST : grown;
			u8* more = grown > recordedCapacity ? realloc(recorded, grown) : NULL;
			if (!more) {
				recording = false;  // (full)
				return;
			}
			recorded = more, recordedCapacity = grown;
		}
		recorded[recordedCount++] = level;
	}
}

void sgTapeRecord(bool on) {
	if (on && !recording) {
		recordedCount = 0, recordOwed = 0;
	}
	recording = on && sg.model == SG_SC3000;
}

const u8* sgTapeRecorded(u32* count) {
	*count = recordedCount;
	return recorded;
}

// A little-endian number of so many bytes.
static u64 littleEndian(const u8* data, unsigned bytes) {
	u64 value = 0;
	for (unsigned n = 0; n < bytes; ++n) {
		value |= (u64) data[n] << (n * 8);
	}
	return value;
}

bool sgSetTape(const u8* data, size_t size, bool wav) {
	free(tapeHigh);
	tapeHigh = NULL, tapeLength = 0;
	if (!data) {
		return true;
	}
	if (!wav) {
		// mia's: a gap is 1/1200 s low; a 0 one cycle at 1200 Hz, a 1 two at 2400 (44100 samples a second)
		u32 count = 0, half1200 = (u32) (0.5 + 44100.0 / 2400.0), half2400 = (u32) (0.5 + 44100.0 / 4800.0), gap = (u32) (0.5 + 44100.0 / 1200.0);
		for (size_t n = 0; n < size; ++n) {
			if (data[n] != ' ' && data[n] != '0' && data[n] != '1') {
				return false;
			}
			count += data[n] == ' ' ? gap : data[n] == '0' ? 2 * half1200 : 4 * half2400;
		}
		tapeHigh = malloc(count ? count : 1);
		bool level = false;
		u32 at = 0;
		for (size_t n = 0; n < size; ++n) {
			u32 halves = data[n] == ' ' ? 0 : data[n] == '0' ? 2 : 4, each = data[n] == '0' ? half1200 : half2400;
			if (!halves) {
				memset(tapeHigh + at, 0, gap);
				at += gap;
				level = false;
			}
			for (u32 half = 0; half < halves; ++half) {
				memset(tapeHigh + at, level, each);
				at += each;
				level = !level;
			}
		}
		tapeLength = count, tapeFrequency = 44100;
		return true;
	}
	// mia's, by nall's reader: the format chunk, then whatever follows the letters of "data" (looked for
	// loosely), each sample all its channels read as one number; scaled to the bit depth's range.
	if (size < 36 || memcmp(data, "RIFF", 4) || memcmp(data + 8, "WAVEfmt ", 8) || littleEndian(data + 16, 4) != 16 || littleEndian(data + 20, 2) != 1) {
		return false;
	}
	u32 channels = (u32) littleEndian(data + 22, 2), frequency = (u32) littleEndian(data + 24, 4), bits = (u32) littleEndian(data + 34, 2);
	size_t at = 36;
	for (const char* letter = "data"; *letter; ++letter) {
		while (at < size && data[at++] != *letter) {
		}
	}
	if (at >= size || !channels || bits < 8) {
		return false;
	}
	at += 4;
	u32 width = bits / 8 * channels, count = (u32) ((size > at ? size - at : 0) / (bits / 8) / channels);
	u64 range = bits >= 64 ? ~0ull : (1ull << bits) - 1, lowest = ~0ull, highest = 0;
	for (u32 n = 0; n < count; ++n) {
		u64 sample = littleEndian(data + at + (size_t) n * width, width) ^ (bits > 8 ? 1ull << (bits - 1) : 0);
		lowest = sample < lowest ? sample : lowest;
		highest = sample > highest ? sample : highest;
	}
	tapeHigh = malloc(count ? count : 1);
	for (u32 n = 0; n < count; ++n) {
		u64 sample = littleEndian(data + at + (size_t) n * width, width) ^ (bits > 8 ? 1ull << (bits - 1) : 0);
		if (highest > lowest && range) {
			sample = (sample - lowest) * range / (highest - lowest);
		}
		tapeHigh[n] = sample > range / 2;
	}
	tapeLength = count, tapeFrequency = frequency;
	return true;
}

static bool adamNext;

void sgSetAdam(bool on) {
	adamNext = on;
}

void sgSetModel(int which) {
	model = which;
}

bool sgLoad(const u8* rom, size_t size, int region) {
	void (*psgSample)(double) = sg.psgSample;
	sgUnload();
	sg.psgSample = psgSample;
	sg.model = (u8) model;
	if (tapeHigh && model == SG_SC3000) {
		sg.tape.high = malloc(tapeLength ? tapeLength : 1);
		memcpy(sg.tape.high, tapeHigh, tapeLength);
		sg.tape.length = tapeLength, sg.tape.frequency = tapeFrequency;
	}
	if (!size) {
		return false;
	}
	if (sg.model == SG_COLECO && !colecoBiosSet()) {
		return false;
	}
	bool const computer = sg.model == SG_COLECO && adamNext;
	if (computer && (!adamRomsSet() || !adamMedia(size))) {
		return false;
	}
	sg.region = (u8) (region == SG_PAL ? SG_PAL : SG_NTSC);
	sg.colorburst = sg.region == SG_PAL ? 4433618.75 * 4.0 / 5.0 : 315.0 / 88.0 * 1000000.0;

	u8 digest[32];
	arqSha256(rom, size, digest);
	u32 ram = 0;
	for (size_t n = 0; n < sizeof(sgGames) / sizeof(sgGames[0]); ++n) {
		if (sg.model != SG_COLECO && !memcmp(sgGames[n].sha256, digest, 32)) {
			sg.cart.board = sgGames[n].board;
			ram = sgGames[n].ram;
		}
	}
	static const u8 oekaki[32] = {0xfd, 0x29, 0x91, 0xf6, 0xc0, 0xfd, 0x3e, 0x4c, 0xa4, 0x78, 0xed, 0x16, 0xb7, 0x3a, 0xef, 0x25,
	                              0x74, 0x6c, 0x94, 0x82, 0xc8, 0x89, 0x6f, 0xd3, 0xbc, 0x3a, 0xe7, 0x12, 0xdc, 0x16, 0x6e, 0xe0};
	sg.cart.oekaki = !memcmp(digest, oekaki, 32);
	sg.cart.romSize = (u32) size;
	sg.cart.rom = memoryMake(rom, (u32) size, &sg.cart.romMask);
	if (sg.cart.board != SG_BOARD_LINEAR) {
		ram = 8192;
	}
	if (sg.model == SG_COLECO) {
		colecoInsert(computer ? 0x8000 : size, digest);
	}
	if (computer) {
		adamInsert(rom, size);
	}
	if (ram) {
		sg.cart.ramSize = ram;
		sg.cart.ram = memoryMake(NULL, ram, &sg.cart.ramMask);
		sg.cart.ramEnd = ram == 32768 ? 0xffff : 0xbfff;
	}

	memset(sg.ram, 0xff, sizeof(sg.ram));
	if (sg.model == SG_SC3000 && sf7000Wanted()) {
		// (the data a disk, in the SF-7000 in the cartridge slot)
		sf7000Insert(rom, size);
		sf7000On = true;
	}
	sg.canvas = calloc(SG_SCREEN_WIDTH * SG_SCREEN_HEIGHT, sizeof(u32));
	sg.picture = calloc(SG_SCREEN_WIDTH * SG_SCREEN_HEIGHT, sizeof(u32));
	sgPower();
	return true;
}

void sgUnload(void) {
	recording = false;
	sf7000Unload();
	adamUnload();
	free(sg.tape.high);
	free(sg.cart.rom);
	free(sg.cart.ram);
	free(sg.canvas);
	free(sg.picture);
	memset(&sg, 0, sizeof(sg));
}

u32 sgColor(u32 index) {
	static const u32 colors[16] = {
		0x000000, 0x000000, 0x21c842, 0x5edc78, 0x5455ed, 0x7d76fc, 0xd4524d, 0x42ebf5,
		0xfc5554, 0xff7978, 0xd4c154, 0xe6ce80, 0x21b03b, 0xc95bba, 0xcccccc, 0xffffff,
	};
	return colors[index & 15];
}
