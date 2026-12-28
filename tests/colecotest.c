/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// colecotest: the ColecoVision's cartridge boards, driven through the bus as a game drives them.
#include "../src/m24c.h"
#include "../src/sg/sg.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;

static void check(bool ok, const char* what) {
	printf("%s: %s\n", what, ok ? "ok" : "WRONG");
	failures += !ok;
}

static void none(double sample) {
	(void) sample;
}

static void load(int board, int type, u32 size) {
	static u8 bios[8192];
	u8* rom = malloc(size);
	for (u32 n = 0; n < size; ++n) {
		rom[n] = (u8) (n >> 13);  // each 8 KiB its number
	}
	sgSetColecoBios(bios, sizeof(bios));
	sgSetModel(SG_COLECO);
	sg.psgSample = none;
	check(sgLoad(rom, size, SG_NTSC), "loads");
	free(rom);
	colecoBoard(board, type, size);
	colecoPower();
}

static void scl(int v) { colecoWrite(v ? 0xffd0 : 0xffc0, 0); }
static void sda(int v) { colecoWrite(v ? 0xfff0 : 0xffe0, 0); }
static void start(void) { sda(1), scl(1), sda(0), scl(0); }
static void stop(void) { sda(0), scl(1), sda(1); }

static bool send(u8 v) {
	for (int n = 7; n >= 0; --n) {
		sda(v >> n & 1), scl(1), scl(0);
	}
	sda(1), scl(1);
	bool const acknowledged = !(colecoRead(0xff80) & 1);
	scl(0);
	return acknowledged;
}

static u8 receive(void) {
	u8 v = 0;
	sda(1);
	for (int n = 0; n < 8; ++n) {
		scl(1), v = (u8) (v << 1 | (colecoRead(0xff80) & 1)), scl(0);
	}
	sda(1), scl(1), scl(0);
	return v;
}

static bool address(u32 at, bool wide) {
	start();
	return send(0xa0) && (!wide || send((u8) (at >> 8))) && send((u8) at);
}

static void eeprom(int type, bool wide, u32 size, const char* name) {
	printf("%s\n", name);
	load(COLECO_ACTIVISION, type, 0x10000);
	check(colecoRead(0x8000) == 0 && colecoRead(0xa000) == 1, "the first 16 KiB stays");
	colecoWrite(0xffb0, 0);
	check(colecoRead(0xc000) == 6 && colecoRead(0xe000) == 7, "bank 3");
	colecoWrite(0xff90, 0);
	check(colecoRead(0xc000) == 2, "bank 1");
	size_t kept = 0;
	u8* const save = colecoSave(&kept);
	check(save && kept == size, "save size");
	u32 const at = size - 3;
	check(address(at, wide) && send(0x5a) && send(0xc3), "write acknowledged");
	stop();
	check(save[at] == 0x5a && save[at + 1] == 0xc3, "in the save");
	check(address(at, wide), "read's address acknowledged");
	start();
	check(send(0xa1), "read acknowledged");
	check(receive() == 0x5a, "read back");
	stop();
	u32 const states = colecoStateSize();
	u8* state = malloc(states);
	check(colecoStateSave(state) == state + states, "state size");
	save[at] = 0;
	colecoStateLoad(state);
	check(save[at] == 0x5a && colecoRead(0xc000) == 2, "state put back");
	free(state);
}

static void flashByte(u16 at, u8 v) {
	// (the command addresses $5555 and $2aaa, through the banks at $8000 to $dfff: 2 and 1 in slots 1 and 2)
	colecoWrite(0xa000 | 0x1555, 0xaa), colecoWrite(0xc000 | 0x0aaa, 0x55), colecoWrite(0xa000 | 0x1555, 0xa0);
	colecoWrite(at, v);
}

static void flash(void) {
	printf("flash\n");
	load(COLECO_FLASH, M24C_NONE, 0x20000);
	check(colecoRead(0x8000) == 0 && colecoRead(0xe000) == 0, "banks at power on");
	colecoWrite(0xfffc, 2), colecoWrite(0xfffd, 1), colecoWrite(0xfffe, 7);
	check(colecoRead(0xa000) == 2 && colecoRead(0xc000) == 1 && colecoRead(0xe000) == 7, "banks");
	colecoWrite(0xfffe, 0xaa);
	check(colecoRead(0xe000) == 7, "a bank it hasn't is ignored");
	colecoWrite(0xe123, 0x01);
	check(colecoRead(0xe123) == 7, "a plain write does nothing");
	flashByte(0xe123, 0x05);
	check(colecoRead(0xe123) == 5 && colecoRead(0xe124) == 7, "a byte written");
	colecoWrite(0xa000 | 0x1555, 0xaa), colecoWrite(0xc000 | 0x0aaa, 0x55), colecoWrite(0xa000 | 0x1555, 0x80);
	colecoWrite(0xa000 | 0x1555, 0xaa), colecoWrite(0xc000 | 0x0aaa, 0x55), colecoWrite(0xe000, 0x30);
	check(colecoRead(0xe123) == 0xff && colecoRead(0xf000) == 7 && colecoRead(0xa000) == 2, "4 KiB erased");
	size_t kept = 0;
	check(colecoSave(&kept) && kept == 0x20000, "save size");
}

static void megaCart(void) {
	printf("MegaCart\n");
	load(COLECO_MEGACART, M24C_NONE, 0x10000);
	check(colecoRead(0x8000) == 6 && colecoRead(0xc000) == 0, "banks at power on");
	colecoRead(0xffc2);
	check(colecoRead(0xc000) == 4, "a read switches");
	// (the connector has no write line: a game that writes there switches the bank the same way)
	colecoWrite(0xffc1, 0);
	check(colecoRead(0xc000) == 2, "a write switches");
	colecoRead(0xffc3);
	colecoWrite(0xfffd, 2);
	check(colecoRead(0xc000) == 2, "the address picks the bank, not the byte");
	colecoRead(0xffc2);
	colecoWrite(0xc000, 3);
	check(colecoRead(0xc000) == 4 && colecoRead(0x8000) == 6, "a write elsewhere does nothing");
}

int main(void) {
	eeprom(M24C_M24C02, false, 256, "24C02");
	eeprom(M24C_M24C256, true, 32768, "24C256");
	flash();
	megaCart();
	sgUnload();
	printf(failures ? "%d WRONG\n" : "all ok\n", failures);
	return failures != 0;
}
