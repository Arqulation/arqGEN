/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// cddstoptest: a stopped drive stays stopped until the next command, as a real one does, and one asked for the
// disc's contents wakes. An error of the drive's is said once.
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

	// Asked for the disc's length, it says so while stopped, and then spins up and reads the contents.
	mcd.cdd.command[0] = 0x2;
	mcd.cdd.command[3] = 0x3;
	mcd.cdd.command[9] = (u8) (~5 & 15);
	mcdCddProcess();
	bool wakes = mcd.cdd.io.status == CDD_STOPPED;
	int ticks = 0;
	for (; ticks < 200 && mcd.cdd.io.status == CDD_STOPPED; ++ticks) {
		for (int n = 0; n < 434; ++n) {
			mcdCddClock();
		}
	}
	wakes = wakes && ticks > 80 && ticks < 90 && mcd.cdd.io.status == CDD_READING_TOC;
	printf("one asked for the disc's contents wakes: %s (after %d ticks, status %X)\n", wakes ? "ok" : "WRONG", ticks,
	       mcd.cdd.io.status);

	// A bad checksum and a command it doesn't know are each reported once; the next status is what it was.
	mcd.cdd.io.status = CDD_PAUSED;
	bool once = true;
	for (int n = 0; n < 2; ++n) {
		mcd.cdd.command[0] = n ? 0xe : 0x0;
		mcd.cdd.command[3] = 0;
		mcd.cdd.command[9] = (u8) (n ? ~0xe & 15 : 0);
		mcdCddProcess();
		once = once && mcd.cdd.status[0] == (n ? CDD_COMMAND_ERROR : CDD_CHECKSUM_ERROR);
		mcd.cdd.command[0] = 0x0;
		mcd.cdd.command[9] = 15;
		mcdCddProcess();
		once = once && mcd.cdd.status[0] == CDD_PAUSED;
	}
	printf("an error is said once: %s\n", once ? "ok" : "WRONG");
	mcd.disc = NULL;
	return !(ok && wakes && once);
}
