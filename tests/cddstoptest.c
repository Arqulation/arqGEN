/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// cddstoptest: a stopped drive stays stopped until the next command, as a real one does.
#include <stdio.h>

#include "md/mcd.h"

int main(void) {
	static struct CompactDisc disc;  // only asked for by being there: the stop reads nothing from it
	disc.session.leadIn.lba = -7350, disc.session.leadIn.end = -151;
	mcd.disc = &disc;
	mcdCddPower();
	mcd.cdd.hostClockEnable = 1;
	mcd.cdd.io.status = CDD_PAUSED;
	mcd.cdd.io.sector = 500;
	mcd.cdd.io.track = 1;

	mcd.cdd.command[0] = 0x1;
	mcd.cdd.command[9] = (u8) (~1 & 15);
	mcdCddProcess();
	for (int n = 0; n < 100 * 434; ++n) {
		mcdCddClock();
	}
	bool ok = mcd.cdd.io.status == CDD_STOPPED && mcd.cdd.io.sector == 0 && mcd.cdd.io.track == 0;
	printf("a stopped drive stays stopped, at the start: %s (status %X, sector %d, track %d)\n", ok ? "ok" : "WRONG",
	       mcd.cdd.io.status, mcd.cdd.io.sector, mcd.cdd.io.track);
	mcd.disc = NULL;
	return !ok;
}
