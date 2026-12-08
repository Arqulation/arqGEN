/* Copyright (c) 2004-2025 ares team, Near et al
 * Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Ported from ares (ISC); see LICENSES/ISC-ares.txt. */
#include "ms.h"

// The cartridges' boards: ares/ms/cartridge/board.

#define C ms.cart

static u8 rom(u32 address) {
	return C.rom[address & C.romMask];
}

static u8 segaRead(u16 address, u8 data) {
	u32 const low = address & 0x3fff;
	if (address <= 0x03ff) return rom(address);
	if (address <= 0x3fff) return rom((u32) C.romBankUpper << 17 | (u32) C.romBank[0] << 14 | low);
	if (address <= 0x7fff) return rom((u32) C.romBankUpper << 17 | (u32) C.romBank[1] << 14 | low);
	if (address <= 0xbfff) {
		if (C.ram && C.ramEnableBank2) {
			return C.ram[((u32) C.ramBank2 << 14 | low) & C.ramMask];
		}
		return rom((u32) C.romBankUpper << 17 | (u32) C.romBank[2] << 14 | low);
	}
	if (C.ram && C.ramEnableBank3) {
		return C.ram[low & C.ramMask];
	}
	return data;
}

// ROM is only written on development hardware with RAM in its place, and ares's ROM ignores writes.
static void segaWrite(u16 address, u8 data) {
	u32 const low = address & 0x3fff;
	switch (address) {
	case 0xfffc:
		C.romBankShift = (u8) ((4 - BITS(data, 0, 1)) & 3);
		C.ramBank2 = BIT(data, 2);
		C.ramEnableBank2 = BIT(data, 3);
		C.ramEnableBank3 = BIT(data, 4);
		C.romWriteEnable = BIT(data, 7);
		break;
	case 0xfffd:
		C.romBankUpper = C.romBankShift;
		C.romBank[0] = data;
		break;
	case 0xfffe:
		C.romBankUpper = C.romBankShift;
		C.romBank[1] = data;
		break;
	case 0xffff:
		C.romBankUpper = C.romBankShift;
		C.romBank[2] = data;
		break;
	}
	if (address <= 0x7fff) {
		return;
	}
	if (address <= 0xbfff) {
		if (C.ram && C.ramEnableBank2) {
			C.ram[((u32) C.ramBank2 << 14 | low) & C.ramMask] = data;
		}
		return;
	}
	if (C.ram && C.ramEnableBank3) {
		C.ram[low & C.ramMask] = data;
	}
}

u8 msCartRead(u16 address, u8 data) {
	u32 const low14 = address & 0x3fff, low13 = address & 0x1fff;
	switch (C.board) {
	case MS_BOARD_SEGA:
		return segaRead(address, data);
	case MS_BOARD_CODEMASTERS:
		if (address <= 0x3fff) return rom((u32) C.romBank[0] << 14 | low14);
		if (address <= 0x7fff) return rom((u32) C.romBank[1] << 14 | low14);
		if (address <= 0x9fff) return rom((u32) C.romBank[2] << 14 | low14);
		if (address <= 0xbfff) {
			if (C.ram && C.ramEnable) {
				return C.ram[low13 & C.ramMask];
			}
			return rom((u32) C.romBank[2] << 14 | low14);
		}
		return data;
	case MS_BOARD_KOREA:
		if (address <= 0x7fff) return rom(address);
		if (address <= 0xbfff) return rom((u32) C.romBank[0] << 14 | low14);
		return data;
	case MS_BOARD_ZEMINA:
	case MS_BOARD_ZEMINA_NEMESIS:
		if (address <= 0x1fff) return rom((u32) C.romBank[4] << 13 | low13);
		if (address <= 0x3fff) return rom((u32) C.romBank[5] << 13 | low13);
		if (address <= 0xbfff) return rom((u32) C.romBank[(address >> 13) - 2] << 13 | low13);
		return data;
	case MS_BOARD_JANGGUN:
		if (address <= 0xbfff) return rom((u32) C.romBank[address >> 13] << 13 | low13);
		return data;
	case MS_BOARD_PAK4:
		if (address <= 0xbfff) return rom(((u32) C.romBank[address >> 14] << 14) + low14);
		return data;
	case MS_BOARD_HICOM:
		if (address <= 0x7fff) return rom(((u32) C.romBank[0] * 0x8000) | (address & 0x7fff));
		return data;
	case MS_BOARD_HAP2000:
		if (address <= 0x3fff) return rom(low14);
		if (address < 0xbfff) return rom(((u32) C.romBank[0] * 0x8000) + address);
		return data;
	case MS_BOARD_K188IN1:
		if (address <= 0x3fff) return rom(low14);
		if (address <= 0xbfff) return rom((u32) (address - 0x4000) + ((u32) C.bank16 * 0x2000));
		return data;
	}
	return data;
}

const u8 msPagePass[1];

static const u8* romPage(u32 address) {
	return (C.romMask & 0x3ff) == 0x3ff ? &C.rom[address & C.romMask] : NULL;
}

static const u8* ramPage(u32 address) {
	return C.ram && (C.ramMask & 0x3ff) == 0x3ff ? &C.ram[address & C.ramMask] : NULL;
}

const u8* msCartPage(u16 address) {
	u32 const low14 = address & 0x3fff, low13 = address & 0x1fff;
	switch (C.board) {
	case MS_BOARD_SEGA:
		if (address <= 0x03ff) return romPage(address);
		if (address <= 0x3fff) return romPage((u32) C.romBankUpper << 17 | (u32) C.romBank[0] << 14 | low14);
		if (address <= 0x7fff) return romPage((u32) C.romBankUpper << 17 | (u32) C.romBank[1] << 14 | low14);
		if (address <= 0xbfff) {
			if (C.ram && C.ramEnableBank2) {
				return ramPage((u32) C.ramBank2 << 14 | low14);
			}
			return romPage((u32) C.romBankUpper << 17 | (u32) C.romBank[2] << 14 | low14);
		}
		if (C.ram && C.ramEnableBank3) {
			return ramPage(low14);
		}
		return msPagePass;
	case MS_BOARD_CODEMASTERS:
		if (address <= 0x3fff) return romPage((u32) C.romBank[0] << 14 | low14);
		if (address <= 0x7fff) return romPage((u32) C.romBank[1] << 14 | low14);
		if (address <= 0x9fff) return romPage((u32) C.romBank[2] << 14 | low14);
		if (address <= 0xbfff) {
			if (C.ram && C.ramEnable) {
				return ramPage(low13);
			}
			return romPage((u32) C.romBank[2] << 14 | low14);
		}
		return msPagePass;
	}
	return NULL;
}

void msCartWrite(u16 address, u8 data) {
	switch (C.board) {
	case MS_BOARD_SEGA:
		segaWrite(address, data);
		return;
	case MS_BOARD_CODEMASTERS:
		if (address <= 0x3fff) {
			C.romBank[0] = data;
		} else if (address <= 0x7fff) {
			C.romBank[1] = data;
			C.ramEnable = BIT(data, 7);
		} else if (address <= 0x9fff) {
			C.romBank[2] = data;
		} else if (address <= 0xbfff) {
			if (C.ram && C.ramEnable) {
				C.ram[(address & 0x1fff) & C.ramMask] = data;
			} else {
				C.romBank[2] = data;
			}
		}
		return;
	case MS_BOARD_KOREA:
		if (address >= 0xa000 && address <= 0xbfff) {
			C.romBank[0] = data;
		}
		return;
	case MS_BOARD_ZEMINA:
	case MS_BOARD_ZEMINA_NEMESIS:
		switch (address) {
		case 0x0000: C.romBank[2] = data; return;
		case 0x0001: C.romBank[3] = data; return;
		case 0x0002: C.romBank[0] = data; return;
		case 0x0003: C.romBank[1] = data; return;
		}
		return;
	case MS_BOARD_JANGGUN:
		switch (address) {
		case 0x4000: C.romBank[2] = data; return;
		case 0x6000: C.romBank[3] = data; return;
		case 0x8000: C.romBank[4] = data; return;
		case 0xa000: C.romBank[5] = data; return;
		case 0xfffe: C.romBank[2] = (u8) (data << 1 | 0), C.romBank[3] = (u8) (data << 1 | 1); return;
		case 0xffff: C.romBank[4] = (u8) (data << 1 | 0), C.romBank[5] = (u8) (data << 1 | 1); return;
		}
		return;
	case MS_BOARD_PAK4:
		// ares's bank count is 0xff ("idk what values correct").
		switch (address) {
		case 0x3ffe:
			C.reg[0] = data;
			C.romBank[0] = data % 0xff;
			C.romBank[2] = (u8) (((C.reg[0] & 0x30) + C.reg[2]) % 0xff);
			break;
		case 0x7fff:
			C.reg[1] = data;
			C.romBank[1] = data % 0xff;
			break;
		case 0xbfff:
			C.reg[2] = data;
			C.romBank[2] = (u8) (((C.reg[0] & 0x30) + C.reg[2]) % 0xff);
			break;
		}
		return;
	case MS_BOARD_HICOM:
		if (address == 0xffff) {
			C.romBank[0] = data % (5 << 1);
		}
		return;
	case MS_BOARD_HAP2000:
		if (address == 0x2000) {
			C.romBank[0] = data;
		}
		return;
	case MS_BOARD_K188IN1:
		if ((address & 0x6000) == 0x2000) {
			C.bank16 = data ^ 0x1f;
		}
		return;
	}
}

void msCartPower(void) {
	C.romBankUpper = C.romBankShift = C.ramBank2 = C.ramEnableBank2 = C.ramEnableBank3 = C.romWriteEnable = C.ramEnable = 0;
	C.reg[0] = C.reg[1] = C.reg[2] = C.reg[3] = 0;
	C.bank16 = 0;
	for (int n = 0; n < 6; ++n) {
		C.romBank[n] = (u8) n;
	}
	switch (C.board) {
	case MS_BOARD_CODEMASTERS:
		C.romBank[2] = 0;  // verified (ares)
		break;
	case MS_BOARD_KOREA:
	case MS_BOARD_HICOM:
	case MS_BOARD_HAP2000:
		C.romBank[0] = 0;
		break;
	case MS_BOARD_ZEMINA:
	case MS_BOARD_ZEMINA_NEMESIS:
		// The two fixed banks.
		C.romBank[4] = C.board == MS_BOARD_ZEMINA_NEMESIS ? (u8) (C.romSize / 0x2000 - 1) : 0;
		C.romBank[5] = 1;
		break;
	}
}
