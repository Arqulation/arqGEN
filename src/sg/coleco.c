/* Copyright (c) 2004-2025 ares team, Near et al
 * Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Ported from ares (ISC); see LICENSES/ISC-ares.txt. */
#include "sg.h"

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

bool colecoBiosSet(void) {
	return biosSet;
}

// The cartridge: 32 KiB at $8000. A bigger one switches a bank in by a read of its last 64 bytes: the
// MegaCart keeps its last 16 KiB at $8000 and has the bank at $c000; the pirate carts of many games in one
// switch all 32 KiB.
void colecoInsert(size_t size, const u8 sha256[32]) {
	static const u8 many[2][32] = {
		{0x8c, 0x05, 0x10, 0x91, 0x6f, 0x99, 0x0a, 0x69, 0xb4, 0x69, 0x9d, 0x70, 0xd4, 0x7e, 0x09, 0xa1,
		 0x3e, 0x9d, 0xa1, 0x2a, 0x29, 0x10, 0x93, 0x32, 0x96, 0x47, 0x67, 0xe7, 0x70, 0x00, 0xa5, 0xcf},
		{0x74, 0x13, 0x8e, 0x16, 0x4b, 0x0e, 0x60, 0x42, 0x6a, 0x9d, 0xcc, 0x71, 0xeb, 0x37, 0xe1, 0x1b,
		 0xe6, 0x0f, 0x7d, 0x87, 0x94, 0xf5, 0xaa, 0xa6, 0xe6, 0x37, 0x1b, 0x24, 0x75, 0xda, 0xce, 0x1a},
	};
	coleco.board = size > 0x8000 ? COLECO_MEGACART : COLECO_LINEAR;
	for (unsigned n = 0; n < 2; ++n) {
		if (!memcmp(sha256, many[n], 32)) {
			coleco.board = COLECO_XIN1;
		}
	}
	coleco.banks = (u16) (coleco.board == COLECO_XIN1 ? size / 0x8000 : (size + 0x3fff) / 0x4000);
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
}

// (after a state: what it says brought into range)
void colecoLoaded(void) {
	coleco.bank = (u16) (coleco.banks ? coleco.bank % coleco.banks : 0);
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
	}
	return romRead(address);
}

u8 colecoRead(u16 address) {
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
	if (address >= 0x8000) {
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

// A hand controller: its stick and left button, or its keypad and right button, as the last write to
// $80-$9f or $c0-$df chose. The keypad's twelve keys share four lines, so one of them reads at a time.
static u8 controllerRead(unsigned n) {
	static const u8 lines[12] = {0xa, 0xd, 0x7, 0xc, 0x2, 0x3, 0xe, 0x5, 0x1, 0xb, 0x9, 0x6};  // 0 to 9, *, #
	static const u8 order[12] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 0, 11};
	u8 const held = sg.pads[n];
	if (coleco.stick) {
		u8 const up = held & SG_UP && !(held & SG_DOWN), down = held & SG_DOWN && !(held & SG_UP);
		u8 const left = held & SG_LEFT && !(held & SG_RIGHT), right = held & SG_RIGHT && !(held & SG_LEFT);
		return (u8) (0x7f & ~(up | right << 1 | down << 2 | left << 3 | (held & SG_1 ? 0x40 : 0)));
	}
	u8 data = 0x7f;
	for (unsigned k = 0; k < 12; ++k) {
		if (colecoKeys[n] >> order[k] & 1) {
			data = (u8) (0x70 | lines[order[k]]);
			break;
		}
	}
	return (u8) (data & ~(held & SG_2 ? 0x40 : 0));
}

u8 colecoIn(u16 address) {
	address &= 0xff;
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
