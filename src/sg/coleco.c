/* Copyright (c) 2004-2025 ares team, Near et al
 * Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Ported from ares (ISC); see LICENSES/ISC-ares.txt. */
#include "sg.h"

#include "../m24c.h"
#include "../memory.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

// Coleco's ColecoVision (ares/cv): an SG-1000's Z80, TMS9918 and SN76489 with its own memory map and
// ports, a BIOS, hand controllers with a keypad, and the VDP's interrupt on the Z80's NMI. With the Super Game
// Module in its expansion slot: 32 KiB of RAM that games switch in, and an AY-3-8910, which ares hasn't.

struct Coleco coleco;
u16 colecoKeys[2];
bool colecoWaits = true;
u8 colecoDevice[2];
i16 colecoSpin[2];
static int gameDevice;

#define AY8910_NAME(x) colecoAy##x
#include "../../arqulators/snd/ay8910/ay8910.inc"

static u8 bios[8192];
static bool biosSet;

void sgSetColecoBios(const u8* rom, size_t size) {
	biosSet = rom && size == sizeof(bios);
	if (biosSet) {
		memcpy(bios, rom, sizeof(bios));
	}
}

u8 colecoBiosRead(u16 address) {
	return bios[address & 0x1fff];
}

bool colecoBiosSet(void) {
	return biosSet;
}

// The games made for another controller than the console's own, by their SHA-256.
static const struct {
	u8 device, sha256[32];
} deviceGames[] = {
	{ COLECO_WHEEL, { 0xb5, 0x5d, 0xf6, 0x10, 0xc5, 0x50, 0xa7, 0x5b, 0x5e, 0x69, 0xa2, 0x00, 0xf9, 0xc8, 0x5a, 0xc3,
		  0x8f, 0x4b, 0x81, 0x5f, 0x26, 0x45, 0x21, 0xe8, 0x66, 0x3a, 0x33, 0x15, 0xea, 0x40, 0xc0, 0xf0 } },
	{ COLECO_WHEEL, { 0xcd, 0xda, 0x06, 0x4d, 0xf0, 0x54, 0xe3, 0x5d, 0x1f, 0x22, 0xc1, 0xfa, 0xfc, 0xe5, 0x5f, 0x36,
		  0xa8, 0x09, 0xb4, 0xe0, 0x78, 0x49, 0x6e, 0xdc, 0x57, 0xe8, 0x3b, 0x72, 0x39, 0xea, 0x71, 0x61 } },
	{ COLECO_ROLLER, { 0xd2, 0x3e, 0xef, 0xbd, 0x7f, 0x2a, 0x12, 0xb8, 0xdb, 0x6e, 0xe1, 0x5f, 0x42, 0xa6, 0x56, 0x58,
		  0xbd, 0x7c, 0x42, 0x1d, 0xc4, 0xe3, 0x54, 0x23, 0x84, 0xf5, 0x25, 0x05, 0x3f, 0x3b, 0x88, 0x4f } },
	{ COLECO_SUPER_ACTION, { 0xc4, 0x3a, 0xde, 0x70, 0xcd, 0x32, 0x8d, 0x46, 0x3a, 0xd5, 0x2a, 0xab, 0x20, 0x44, 0x3f, 0x56,
		  0xfc, 0x34, 0x2e, 0x0f, 0x61, 0x21, 0xe3, 0xba, 0x2b, 0x10, 0xa1, 0x0e, 0xbe, 0x3d, 0x33, 0x00 } },
	{ COLECO_SUPER_ACTION, { 0xf3, 0x17, 0x8b, 0x01, 0xbd, 0xb0, 0x30, 0x20, 0x42, 0x29, 0xd7, 0x44, 0x27, 0x75, 0x07, 0x41,
		  0xa4, 0x5d, 0x00, 0x47, 0x99, 0xf6, 0x09, 0x51, 0xd7, 0x52, 0x62, 0x62, 0xef, 0xf9, 0x1a, 0xa6 } },
	{ COLECO_SUPER_ACTION, { 0x38, 0x91, 0x3b, 0x10, 0xbd, 0x8f, 0x3b, 0x38, 0xbf, 0x35, 0xde, 0xcf, 0x1e, 0xc7, 0x11, 0x3a,
		  0x5f, 0xad, 0x1b, 0x0a, 0x3e, 0x84, 0x58, 0xbe, 0xcb, 0x4a, 0x51, 0xa3, 0xcc, 0xa6, 0x8e, 0x53 } },
	{ COLECO_SUPER_ACTION, { 0x77, 0x6b, 0x85, 0x72, 0x2e, 0x35, 0x79, 0x0a, 0x67, 0x1f, 0x98, 0xb9, 0x7f, 0xea, 0xf6, 0xa7,
		  0xb9, 0xca, 0x76, 0x9f, 0x02, 0x1b, 0xc7, 0x34, 0x42, 0x17, 0xad, 0x9c, 0xa2, 0x65, 0x30, 0x07 } },
	{ COLECO_SUPER_ACTION, { 0x74, 0x39, 0xfb, 0xf1, 0x22, 0x90, 0x08, 0x29, 0x18, 0xfe, 0x41, 0xce, 0x28, 0xa6, 0xd5, 0xe9,
		  0x1b, 0x61, 0xc7, 0x73, 0x1d, 0x0c, 0x88, 0x4c, 0x9b, 0x05, 0xbd, 0x74, 0xcb, 0xe6, 0xb9, 0x65 } },
};

int colecoGameDevice(void) {
	return gameDevice;
}

// The cartridge: 32 KiB at $8000. A bigger one switches a bank in by a read of its last 64 bytes: the
// MegaCart keeps its last 16 KiB at $8000 and has the bank at $c000; the pirate carts of many games in one
// switch all 32 KiB. A write to those bytes switches the MegaCart's bank as well (the connector has no read
// or write line), and some homebrew switches no other way. A few boards are told by the game's CRC-32: one
// with its first 16 KiB at $8000, a bank at $c000 switched by writes and perhaps a serial EEPROM, and one
// that is a flash chip in four banks of 8 KiB.

static struct M24c eeprom;

static const struct {
	u32 crc;
	u8 board, eeprom;
} boardGames[] = {
	{ 0xbb0f6678, COLECO_ACTIVISION, M24C_NONE },
	{ 0xdddd1396, COLECO_ACTIVISION, M24C_M24C02 },
	{ 0x62dacf07, COLECO_ACTIVISION, M24C_M24C256 },
	{ 0x30d337e4, COLECO_FLASH, M24C_NONE },
	{ 0xefe6a1a5, COLECO_FLASH, M24C_NONE },
};

static u32 crc32Of(const u8* data, size_t size) {
	u32 crc = ~0u;
	for (size_t n = 0; n < size; ++n) {
		crc ^= data[n];
		for (int bit = 0; bit < 8; ++bit) {
			crc = crc >> 1 ^ (crc & 1 ? 0xedb88320 : 0);
		}
	}
	return ~crc;
}

void colecoBoard(int board, int type, size_t size) {
	coleco.board = (u8) board;
	coleco.banks = (u16) (board == COLECO_XIN1 ? size / 0x8000 : board == COLECO_FLASH ? size / 0x2000 : (size + 0x3fff) / 0x4000);
	memset(&eeprom, 0, sizeof(eeprom));
	if (type != M24C_NONE) {
		m24cLoad(&eeprom, type);
	}
}

void colecoInsert(size_t size, const u8 sha256[32]) {
	static const u8 many[2][32] = {
		{0x8c, 0x05, 0x10, 0x91, 0x6f, 0x99, 0x0a, 0x69, 0xb4, 0x69, 0x9d, 0x70, 0xd4, 0x7e, 0x09, 0xa1,
		 0x3e, 0x9d, 0xa1, 0x2a, 0x29, 0x10, 0x93, 0x32, 0x96, 0x47, 0x67, 0xe7, 0x70, 0x00, 0xa5, 0xcf},
		{0x74, 0x13, 0x8e, 0x16, 0x4b, 0x0e, 0x60, 0x42, 0x6a, 0x9d, 0xcc, 0x71, 0xeb, 0x37, 0xe1, 0x1b,
		 0xe6, 0x0f, 0x7d, 0x87, 0x94, 0xf5, 0xaa, 0xa6, 0xe6, 0x37, 0x1b, 0x24, 0x75, 0xda, 0xce, 0x1a},
	};
	int board = size > 0x8000 ? COLECO_MEGACART : COLECO_LINEAR, type = M24C_NONE;
	for (unsigned n = 0; n < 2; ++n) {
		if (!memcmp(sha256, many[n], 32)) {
			board = COLECO_XIN1;
		}
	}
	if (size == 0x10000 || size == 0x20000) {
		u32 const crc = crc32Of(sg.cart.rom, size);
		for (size_t n = 0; n < sizeof(boardGames) / sizeof(boardGames[0]); ++n) {
			if (crc == boardGames[n].crc) {
				board = boardGames[n].board, type = boardGames[n].eeprom;
			}
		}
	}
	gameDevice = COLECO_HAND;
	for (size_t n = 0; n < sizeof(deviceGames) / sizeof(deviceGames[0]); ++n) {
		if (!memcmp(sha256, deviceGames[n].sha256, 32)) {
			gameDevice = deviceGames[n].device;
		}
	}
	colecoBoard(board, type, size);
}

void colecoPower(void) {
	u8 const board = coleco.board;
	u16 const banks = coleco.banks;
	memset(&coleco, 0, sizeof(coleco));
	coleco.board = board;
	coleco.banks = banks;
	coleco.bank = (u16) (board == COLECO_XIN1 && banks ? banks - 1 : 0);
	memset(sg.ram, 0, sizeof(sg.ram));
	colecoAyPower(&coleco.ay);
	if (eeprom.type != M24C_NONE) {
		m24cPower(&eeprom);
	}
}

u8* colecoSave(size_t* size) {
	*size = 0;
	if (sg.model != SG_COLECO) {
		return NULL;
	}
	if (coleco.board == COLECO_FLASH) {
		*size = sg.cart.romSize;
		return sg.cart.rom;
	}
	if (eeprom.type != M24C_NONE) {
		*size = m24cSize(&eeprom);
		return eeprom.memory;
	}
	return NULL;
}

// The state: the console's part, and the cartridge's EEPROM or flash.
u32 colecoStateSize(void) {
	return (u32) (sizeof(coleco) + (eeprom.type != M24C_NONE ? sizeof(eeprom) : 0) + (coleco.board == COLECO_FLASH ? sg.cart.romSize : 0));
}

u8* colecoStateSave(u8* to) {
	memcpy(to, &coleco, sizeof(coleco)), to += sizeof(coleco);
	if (eeprom.type != M24C_NONE) {
		memcpy(to, &eeprom, sizeof(eeprom)), to += sizeof(eeprom);
	}
	if (coleco.board == COLECO_FLASH) {
		memcpy(to, sg.cart.rom, sg.cart.romSize), to += sg.cart.romSize;
	}
	return to;
}

void colecoStateLoad(const u8* from) {
	u8 const board = coleco.board, type = eeprom.type;
	u16 const banks = coleco.banks;
	memcpy(&coleco, from, sizeof(coleco)), from += sizeof(coleco);
	coleco.board = board, coleco.banks = banks;
	if (type != M24C_NONE) {
		memcpy(&eeprom, from, sizeof(eeprom)), from += sizeof(eeprom);
		eeprom.type = type;
	}
	if (board == COLECO_FLASH) {
		memcpy(sg.cart.rom, from, sg.cart.romSize);
	}
	colecoLoaded();
}

// (after a state: what it says brought into range)
void colecoLoaded(void) {
	coleco.bank = (u16) (coleco.banks ? coleco.bank % coleco.banks : 0);
	for (unsigned n = 0; n < 4; ++n) {
		coleco.slots[n] = (u8) (coleco.banks ? coleco.slots[n] % coleco.banks : 0);
	}
	colecoAyLoaded(&coleco.ay);
}

static u8 romRead(u32 offset) {
	return offset < sg.cart.romSize ? sg.cart.rom[offset & sg.cart.romMask] : 0xff;
}

static u8 cartRead(u16 address) {
	switch (coleco.board) {
	case COLECO_MEGACART:
		if (address >= 0x7fc0) {
			coleco.bank = (u16) (address % coleco.banks);
		}
		return romRead(address >= 0x4000 ? coleco.bank * 0x4000u + (address - 0x4000u) : (coleco.banks - 1) * 0x4000u + address);
	case COLECO_XIN1:
		if (address >= 0x7fc0) {
			coleco.bank = (u16) ((address - 0x7fc0) % coleco.banks);
		}
		return romRead(coleco.bank * 0x8000u + address);
	case COLECO_ACTIVISION:
		if (address == 0x7f80 && eeprom.type != M24C_NONE) {
			return m24cRead(&eeprom);
		}
		if (address >= 0x7f80) {
			return 0xff;
		}
		return romRead(address >= 0x4000 ? coleco.bank * 0x4000u + (address - 0x4000u) : address);
	case COLECO_FLASH:
		return romRead(coleco.slots[address >> 13] * 0x2000u + (address & 0x1fff));
	}
	return romRead(address);
}

// The flash chip (SST's 39SF010): $aa at $5555 and $55 at $2aaa, then at $5555 $a0 to write a byte (which only
// clears bits), or $80 and the two again to erase 4 KiB ($30) or everything ($10 at $5555).
static void flashWrite(u32 address, u8 data) {
	u32 const command = address & 0x7fff;
	address &= sg.cart.romMask;
	switch (coleco.flashStep) {
	case 0: case 3:
		coleco.flashStep = (u8) (command == 0x5555 && data == 0xaa ? coleco.flashStep + 1 : 0);
		return;
	case 1: case 4:
		coleco.flashStep = (u8) (command == 0x2aaa && data == 0x55 ? coleco.flashStep + 1 : 0);
		return;
	case 2:
		coleco.flashStep = (u8) (command != 0x5555 ? 0 : data == 0xa0 ? 6 : data == 0x80 ? 3 : 0);
		return;
	case 5:
		if (data == 0x30) {
			memset(sg.cart.rom + (address & ~0xfffu), 0xff, 0x1000);
		} else if (data == 0x10 && command == 0x5555) {
			memset(sg.cart.rom, 0xff, sg.cart.romSize);
		}
		break;
	case 6:
		sg.cart.rom[address] &= data;
		break;
	}
	coleco.flashStep = 0;
}

static void cartWrite(u16 address, u8 data) {
	if (coleco.board == COLECO_MEGACART) {
		if (address >= 0x7fc0) {
			coleco.bank = (u16) (address % coleco.banks);
		}
	} else if (coleco.board == COLECO_ACTIVISION) {
		bool const line = address >> 4 & 1;
		switch (address) {
		case 0x7f90: case 0x7fa0: case 0x7fb0:
			coleco.bank = (u16) ((address >> 4 & 3) % coleco.banks);
			return;
		case 0x7fc0: case 0x7fd0: case 0x7fe0: case 0x7ff0:
			if (eeprom.type != M24C_NONE) {
				// (the line not written stays as it was)
				m24cSet(&eeprom.clock, address < 0x7fe0 ? line : eeprom.clock.value);
				m24cSet(&eeprom.data, address < 0x7fe0 ? eeprom.data.value : line);
				m24cWrite(&eeprom);
			}
			return;
		}
	} else if (coleco.board == COLECO_FLASH) {
		if (address == 0x7fff) {
			coleco.flashHigh = data & 1;
		} else if (address >= 0x7ffc) {
			if (data < coleco.banks) {
				coleco.slots[address - 0x7ffb] = data;
			}
		} else {
			flashWrite((u32) coleco.flashHigh << 16 | (coleco.slots[address >> 13] * 0x2000u + (address & 0x1fff)), data);
		}
	}
}

u8 colecoRead(u16 address) {
	if (adamOn) {
		return adamRead(address);
	}
	if (address >= 0x8000) {
		return cartRead(address & 0x7fff);
	}
	if (address <= 0x1fff) {
		return coleco.biosOff ? coleco.ram[address] : bios[address];
	}
	if (coleco.ramOn) {
		return coleco.ram[address];
	}
	return address >= 0x6000 ? sg.ram[address & 0x3ff] : 0xff;
}

void colecoWrite(u16 address, u8 data) {
	if (adamOn) {
		adamWrite(address, data);
		return;
	}
	if (address >= 0x8000) {
		cartWrite(address & 0x7fff, data);
		return;
	}
	if (address <= 0x1fff) {
		if (coleco.biosOff) {
			coleco.ram[address] = data;
		}
	} else if (coleco.ramOn) {
		coleco.ram[address] = data;
	} else if (address >= 0x6000) {
		sg.ram[address & 0x3ff] = data;
	}
}

// A controller: its stick and left button, or its keypad and right button, as the last write to $80-$9f or
// $c0-$df chose. The keypad's twelve keys, and a Super Action Controller's two more buttons, each pull some of
// four lines low, so several at once read as another. With the stick: the spinner's pulse on the fifth line,
// and on the sixth too turning one way.
static u8 controllerRead(unsigned n) {
	static const u8 lines[14] = {0xa, 0xd, 0x7, 0xc, 0x2, 0x3, 0xe, 0x5, 0x1, 0xb, 0x9, 0x6, 0x8, 0x4};  // 0 to 9, *, #, purple, blue
	u8 const held = sg.pads[n];
	bool const wheel = colecoDevice[n] == COLECO_WHEEL;
	u8 data = 0x7f;
	if (coleco.stick) {
		if (held & SG_1) {
			data &= (u8) ~0x40;
		}
		if (!wheel) {
			u8 const up = held & SG_UP && !(held & SG_DOWN), down = held & SG_DOWN && !(held & SG_UP);
			u8 const left = held & SG_LEFT && !(held & SG_RIGHT), right = held & SG_RIGHT && !(held & SG_LEFT);
			data &= (u8) ~(up | right << 1 | down << 2 | left << 3);
		}
		if (coleco.spinPulse[n]) {
			data &= (u8) ~(coleco.spinBack[n] ? 0x30 : 0x10);
		}
		return data;
	}
	if (wheel) {
		return data;
	}
	for (unsigned k = 0; k < 14; ++k) {
		if (colecoKeys[n] >> k & 1) {
			data &= (u8) (0x70 | lines[k]);
		}
	}
	return (u8) (data & ~(held & SG_2 ? 0x40 : 0));
}

// A spinner's notch pulls its line low for about half a millisecond and the Z80's INT for about eleven
// microseconds (as MAME has them: not measured), too short to be taken once an interrupt handler is done.
enum { SPIN_PULSE = 112, SPIN_IRQ = 3, SAMPLES = 223722 };

void colecoTick(void) {
	for (unsigned n = 0; n < 2; ++n) {
		int const speed = colecoDevice[n] == COLECO_HAND ? 0 : colecoSpin[n];
		coleco.spinPulse[n] -= coleco.spinPulse[n] != 0;
		coleco.spinIrq[n] -= coleco.spinIrq[n] != 0;
		if (coleco.spinWait[n]) {
			--coleco.spinWait[n];
		}
		if (!speed) {
			continue;
		}
		// (a pulse ends before the next begins)
		int const rate = speed < 0 ? -speed : speed, wait = SAMPLES / rate < 2 * SPIN_PULSE ? 2 * SPIN_PULSE : SAMPLES / rate > 65535 ? 65535 : SAMPLES / rate;
		if (coleco.spinWait[n] > wait) {
			coleco.spinWait[n] = (u16) wait;
		}
		if (!coleco.spinWait[n]) {
			coleco.spinWait[n] = (u16) wait;
			coleco.spinPulse[n] = SPIN_PULSE;
			coleco.spinIrq[n] = SPIN_IRQ;
			// (the sixth line goes low too turning right, or rolling the roller up)
			coleco.spinBack[n] = n == 1 && colecoDevice[n] == COLECO_ROLLER ? speed < 0 : speed > 0;
		}
	}
	sg.irqLine = coleco.spinIrq[0] || coleco.spinIrq[1];
}

u8 colecoIn(u16 address) {
	address &= 0xff;
	u8 data;
	if (adamOn && adamIn(address, &data)) {
		return data;
	}
	switch (address >> 5) {
	case 2:
		return address == 0x52 ? colecoAyLoad(&coleco.ay, coleco.ay.address) : 0xff;
	case 5:
		return !(address & 1) ? sgVdpDataRead() : sgVdpStatus();
	case 7:
		return controllerRead(address >> 1 & 1);
	}
	return 0xff;
}

void colecoOut(u16 address, u8 data) {
	address &= 0xff;
	if (adamOn && adamOut(address, data)) {
		return;
	}
	switch (address >> 5) {
	case 2:
		if (address == 0x50) {
			coleco.ay.address = data & 15;
		} else if (address == 0x51) {
			colecoAyStore(&coleco.ay, coleco.ay.address, data);
			coleco.ayUsed = 1;
		} else if (address == 0x53) {
			coleco.ramOn = data & 1;
		}
		return;
	case 3:
		if (address == 0x7f) {
			coleco.biosOff = !(data & 2);  // ($0f: the BIOS; $0d: RAM in its place)
		}
		return;
	case 4:
		coleco.stick = 0;
		return;
	case 5:
		if (!(address & 1)) {
			sgVdpDataWrite(data);
		} else {
			sgVdpControl(data);
		}
		return;
	case 6:
		coleco.stick = 1;
		return;
	case 7:
		sn76489Write(&sg.psg.chip, data);
		return;
	}
}

// The VDP's interrupt line: the Z80's NMI, taken when it rises.
void colecoVdpLine(bool line) {
	if (line && !coleco.nmiLevel) {
		sg.nmiLine = true;
	}
	coleco.nmiLevel = line;
}

// The module's sound, a step for each of the SN76489's samples (both a sixteenth of the Z80's clock: the
// AY has half that clock, and steps every 8 of it), from 0 to 1. Its levels are 3 dB apart, from 15 down; 0 is none.
double colecoAySample(void) {
	static double levels[16];
	if (!coleco.ayUsed) {
		return 0;
	}
	if (levels[15] == 0) {
		for (int n = 1; n < 16; ++n) {
			levels[n] = pow(2, (n - 15) / 2.0);
		}
	}
	u8 level[3];
	colecoAyStep(&coleco.ay, level);
	return (levels[level[0] & 15] + levels[level[1] & 15] + levels[level[2] & 15]) / 3.0;
}
