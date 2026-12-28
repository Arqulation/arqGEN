/* SPDX-License-Identifier: GPL-2.0-or-later */

// cddtest: the Mega CD's drive interrupt, for a program that turns HOCK on before it enables level 4.
#include "../src/md/mcd.h"

#include <stdio.h>

static void clockDrive(unsigned ticks) {
	while (ticks--) {
		mcdCddClock();
	}
}

int main(void) {
	enum { PERIOD = 434 };
	mcdCddPower();

	// The host starts the exchange before it unmasks level 4.
	mcdWrite(1, 1, 0xff8036, 4);
	mcdWrite(0, 1, 0xff8032, 0x10);
	clockDrive(PERIOD - 1);
	if (mcd.cdd.irq.pending) {
		fputs("CDD interrupt before the first status packet\n", stderr);
		return 1;
	}
	clockDrive(1);
	if (!mcdIrqLower(&mcd.cdd.irq)) {
		fputs("No CDD interrupt for the first status packet\n", stderr);
		return 1;
	}

	// The host replies with an idle command including its checksum.
	mcdWrite(0, 1, 0xff804a, 0x0f);
	clockDrive(PERIOD);
	if (!mcdIrqLower(&mcd.cdd.irq)) {
		fputs("No CDD interrupt after the idle command\n", stderr);
		return 1;
	}

	mcdWrite(1, 1, 0xff8036, 0);
	clockDrive(PERIOD);
	if (mcd.cdd.irq.pending) {
		fputs("CDD interrupt with HOCK off\n", stderr);
		return 1;
	}

	puts("PASS: CDD first status, idle command and HOCK off");
	return 0;
}
