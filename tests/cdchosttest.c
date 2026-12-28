/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// cdchosttest: a sector taken from the CD decoder by the main 68000, at $A12008.
#include <stdio.h>

#include "md/mcd.h"

static int failures;

static void check(bool ok, const char* what) {
	printf("%s: %s\n", what, ok ? "ok" : "WRONG");
	failures += !ok;
}

// Four bytes waiting for the processor the destination names (2: the main one, 3: the sub one).
static void offer(u8 destination) {
	mcdCdcPower();
	mcd.cdc.ram[0] = 0x1234, mcd.cdc.ram[1] = 0x5678;
	mcd.cdc.transfer.destination = destination;
	mcd.cdc.transfer.source = 0;
	mcd.cdc.transfer.length = 3;
	mcd.cdc.transfer.active = mcd.cdc.transfer.ready = 1;
	mcd.cdc.transfer.completed = 0;
}

static u16 mainReads(void) {
	return mcdReadExternalIO(1, 1, 0xa12008, 0xbeef);
}

int main(void) {
	// A transfer meant for the sub 68000 is left alone; one meant for the main one is read.
	offer(3);
	mainReads();
	bool const alone = mcd.cdc.transfer.ready && mcd.cdc.transfer.source == 0;

	offer(2);
	u16 first = mainReads(), second = mainReads();
	check(alone && first == 0x1234 && second == 0x5678, "the main 68000 reads the words in turn, and only its own");
	check(mcd.cdc.transfer.completed && !mcd.cdc.transfer.ready, "the last word ends the transfer");

	return failures != 0;
}
