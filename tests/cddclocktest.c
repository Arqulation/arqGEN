/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// cddclocktest: with its clock on, a Mega CD drive reports its status every 1/75 s, command or not.
#include <stdio.h>

#include "md/mcd.h"

static int failed;

// The interrupts a sub-CPU that takes each one at once would see in that many status periods.
static int interrupts(int periods) {
	int count = 0;
	for (int n = 0; n < periods * 434; ++n) {
		mcdCddClock();
		count += mcdIrqLower(&mcd.cdd.irq);
	}
	return count;
}

static void expect(const char* what, int got, int want) {
	printf("%s: %s (%d interrupts)\n", what, got == want ? "ok" : "WRONG", got);
	failed |= got != want;
}

int main(void) {
	mcdCddPower();
	mcdWrite(0, 1, 0xff8032, 0x10);
	expect("none with the clock off", interrupts(5), 0);
	mcdWrite(1, 1, 0xff8036, 4);
	expect("one a period with no command written", interrupts(5), 5);
	// Masked over some periods (their interrupts are lost), then unmasked: the next ones still come.
	mcdWrite(0, 1, 0xff8032, 0);
	interrupts(2);
	mcdWrite(0, 1, 0xff8032, 0x10);
	expect("still coming after a time masked", interrupts(3), 3);
	mcdWrite(1, 1, 0xff8036, 0);
	expect("none with the clock off again", interrupts(5), 0);
	return failed;
}
