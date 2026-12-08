/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
#include "sg.h"

#include <stdlib.h>
#include <string.h>

// The SF-7000 (not in ares): the SC-3000's disk unit, in its cartridge slot. 64 KiB of RAM over the whole
// of memory, its IPL ROM (8 KiB, twice) over the first 16 KiB until port C's bit 6 of its 8255 is set, a
// µPD765A with a 3" drive, an 8255 for the printer and the drive's lines, and an 8251 for RS-232. Its
// ports: $e0 the FDC's main status, $e1 its data; $e4-$e7 the 8255 (A: the FDC's interrupt in bit 0, the
// printer busy in 1, the drive's index in 2; B: the printer's data; C: 0 the drive in use, 1 its motor, 2
// the FDC's terminal count, 3 its reset, 5 ready, 6 the ROM out, 7 the printer's strobe); $e8 and $e9 the
// 8251. The FDC has no DMA here: the Z80 moves each byte, watching the main status. A disk is 40 tracks
// on one side, each 16 sectors of 256 bytes, as a .sf7 image holds them in order.

struct Sf7000 sf7000;
bool sf7000On;
static u8* ipl;      // the IPL ROM, for games loaded from now on (NULL: no SF-7000)
static u8* disk;     // the disk in the drive and its size (a whole number of tracks)
static size_t diskSize;

enum { SECTORS = 16, SECTOR_SIZE = 256, TRACK_SIZE = SECTORS * SECTOR_SIZE };
enum { PHASE_IDLE, PHASE_COMMAND, PHASE_READ, PHASE_WRITE, PHASE_FORMAT, PHASE_RESULT };

void sgSetSf7000(const u8* rom, size_t size) {
	free(ipl);
	ipl = NULL;
	if (rom && size) {
		ipl = malloc(8192);
		for (size_t n = 0; n < 8192; ++n) {
			ipl[n] = rom[n % size];
		}
	}
}

bool sf7000Wanted(void) {
	return ipl != NULL;
}

void sf7000Insert(const u8* image, size_t size) {
	free(disk);
	diskSize = size / TRACK_SIZE * TRACK_SIZE;
	disk = diskSize ? malloc(diskSize) : NULL;
	if (disk) {
		memcpy(disk, image, diskSize);
	} else {
		diskSize = 0;
	}
}

u8* sgDisk(size_t* size) {
	*size = sf7000On ? diskSize : 0;
	return sf7000On ? disk : NULL;
}

void sf7000Unload(void) {
	free(disk);
	disk = NULL, diskSize = 0;
	sf7000On = false;
	memset(&sf7000, 0, sizeof(sf7000));
}

static void fdcReset(void) {
	struct Sf7000Fdc* f = &sf7000.fdc;
	u8 cylinder = f->cylinder;  // (the head stays where it was)
	memset(f, 0, sizeof(*f));
	f->cylinder = cylinder;
}

void sf7000Power(void) {
	memset(sf7000.ram, 0, sizeof(sf7000.ram));
	sf7000.portA = sf7000.portB = 0;
	sf7000.portC = 0x8f;  // as it floats with port C an input: the ROM in, the FDC held in reset
	sf7000.ppiOutputs = 0;
	sf7000.cycles = 0;
	sf7000.fdc.cylinder = 0;
	fdcReset();
}

u8 sf7000Read(u16 address) {
	if (!(sf7000.portC & 0x40) && address < 0x4000) {
		return ipl[address & 0x1fff];
	}
	return sf7000.ram[address];
}

void sf7000Write(u16 address, u8 data) {
	sf7000.ram[address] = data;
}

// The FDC.

static u8 commandLength(u8 command) {
	switch (command & 0x1f) {
	case 0x02: case 0x05: case 0x06: case 0x09: case 0x0c: case 0x11: case 0x19: case 0x1d:
		return 9;
	case 0x03: case 0x0f:
		return 3;
	case 0x04: case 0x07: case 0x0a:
		return 2;
	case 0x0d:
		return 6;
	}
	return 1;
}

static u8 headDrive(void) {
	return sf7000.fdc.command[1] & 7;
}

static void result(u8 st0, u8 st1, u8 st2) {
	struct Sf7000Fdc* f = &sf7000.fdc;
	f->result[0] = st0, f->result[1] = st1, f->result[2] = st2;
	f->result[3] = f->c, f->result[4] = f->h, f->result[5] = f->r, f->result[6] = f->n;
	f->resultLength = 7, f->resultAt = 0;
	f->phase = PHASE_RESULT;
}

// The sector the command is at, as an offset into the disk; false (the command ended) if there's none.
static bool findSector(void) {
	struct Sf7000Fdc* f = &sf7000.fdc;
	if (!disk) {
		result(0x48 | headDrive(), 0, 0);  // not ready
		return false;
	}
	size_t track = (size_t) f->cylinder * TRACK_SIZE;
	if (f->c != f->cylinder || f->h || f->r < 1 || f->r > SECTORS || track >= diskSize) {
		result(0x40 | headDrive(), 0x04, f->c != f->cylinder ? 0x10 : 0);  // no data (and the wrong cylinder)
		return false;
	}
	f->at = (u32) (track + (size_t) (f->r - 1) * SECTOR_SIZE);
	f->left = SECTOR_SIZE;
	return true;
}

// A sector moved: on to the next, or after the last the command may reach (EOT), a wait for the terminal
// count, as the FDC reads or writes the sector's CRC before it looks; with none by then the command ends
// past the cylinder's end. (Software here sets it as soon as it has moved the last byte.)
enum { END_WAIT = 1000 };  // the Z80's clocks: about 280 µs

static void sectorDone(void) {
	struct Sf7000Fdc* f = &sf7000.fdc;
	if (f->r == f->eot) {
		f->ending = true;
		f->endAt = sf7000.cycles + END_WAIT;
		return;
	}
	++f->r;
	findSector();
}

static void endCheck(void) {
	struct Sf7000Fdc* f = &sf7000.fdc;
	if (f->ending && sf7000.cycles >= f->endAt) {
		f->ending = false;
		result(0x40 | headDrive(), 0x80, 0);
	}
}

static void execute(void) {
	struct Sf7000Fdc* f = &sf7000.fdc;
	const u8* c = f->command;
	switch (c[0] & 0x1f) {
	case 0x03:  // specify
		f->phase = PHASE_IDLE;
		return;
	case 0x04: {  // sense drive status
		f->result[0] = (u8) ((disk ? 0x20 : 0) | (f->cylinder == 0 ? 0x10 : 0) | (c[1] & 7));
		f->resultLength = 1, f->resultAt = 0;
		f->phase = PHASE_RESULT;
		return;
	}
	case 0x07:  // recalibrate
	case 0x0f:  // seek
		f->cylinder = (c[0] & 0x1f) == 0x07 ? 0 : c[2];
		f->seekStatus = (u8) (0x20 | (c[1] & 3));
		f->seekPending = true;
		f->phase = PHASE_IDLE;
		return;
	case 0x08:  // sense interrupt status
		if (f->seekPending) {
			f->result[0] = f->seekStatus, f->result[1] = f->cylinder;
			f->resultLength = 2;
			f->seekPending = false;
		} else {
			f->result[0] = 0x80;
			f->resultLength = 1;
		}
		f->resultAt = 0;
		f->phase = PHASE_RESULT;
		return;
	case 0x0a:  // read ID: the first sector's
		f->c = f->cylinder, f->h = 0, f->r = 1, f->n = 1;
		if (!disk || (size_t) f->cylinder * TRACK_SIZE >= diskSize) {
			result(disk ? 0x40 | (c[1] & 7) : 0x48 | (c[1] & 7), disk ? 0x01 : 0, 0);
		} else {
			result(c[1] & 7, 0, 0);
		}
		return;
	case 0x05: case 0x09:  // write data
	case 0x06: case 0x0c:  // read data
		f->c = c[2], f->h = c[3], f->r = c[4], f->n = c[5], f->eot = c[6];
		if (findSector()) {
			f->phase = (c[0] & 0x1f) == 0x05 || (c[0] & 0x1f) == 0x09 ? PHASE_WRITE : PHASE_READ;
		}
		return;
	case 0x0d:  // format a track: an ID (C, H, R, N) for each sector, its data all the filler byte
		f->c = f->cylinder, f->h = 0, f->r = 1, f->n = c[2];
		if (!disk) {
			result(0x48 | (c[1] & 7), 0, 0);
			return;
		}
		f->left = (u32) c[3] * 4;
		f->at = 0;
		f->phase = f->left ? PHASE_FORMAT : PHASE_IDLE;
		if (!f->left) {
			result(c[1] & 7, 0, 0);
		}
		return;
	}
	f->result[0] = 0x80;  // invalid
	f->resultLength = 1, f->resultAt = 0;
	f->phase = PHASE_RESULT;
}

static u8 fdcStatus(void) {
	endCheck();
	if (sf7000.fdc.ending) {
		return 0x30;  // still executing, no byte to move
	}
	switch (sf7000.fdc.phase) {
	case PHASE_COMMAND:
		return 0x90;
	case PHASE_READ:
		return 0xf0;
	case PHASE_WRITE:
	case PHASE_FORMAT:
		return 0xb0;
	case PHASE_RESULT:
		return 0xd0;
	}
	return 0x80;
}

static u8 fdcDataRead(void) {
	struct Sf7000Fdc* f = &sf7000.fdc;
	endCheck();
	if (f->ending) {
		return 0xff;
	}
	if (f->phase == PHASE_RESULT) {
		u8 data = f->result[f->resultAt++];
		if (f->resultAt >= f->resultLength) {
			f->phase = PHASE_IDLE;
		}
		return data;
	}
	if (f->phase == PHASE_READ) {
		u8 data = disk[f->at++];
		if (!--f->left) {
			sectorDone();
		}
		return data;
	}
	return 0xff;
}

static void fdcDataWrite(u8 data) {
	struct Sf7000Fdc* f = &sf7000.fdc;
	endCheck();
	if (f->ending) {
		return;
	}
	switch (f->phase) {
	case PHASE_IDLE:
		f->command[0] = data;
		f->commandAt = 1;
		f->phase = PHASE_COMMAND;
		if (commandLength(data) == 1) {
			execute();
		}
		return;
	case PHASE_COMMAND:
		f->command[f->commandAt++] = data;
		if (f->commandAt >= commandLength(f->command[0])) {
			execute();
		}
		return;
	case PHASE_WRITE:
		disk[f->at++] = data;
		if (!--f->left) {
			sectorDone();
		}
		return;
	case PHASE_FORMAT: {
		u8* id = &f->format[f->at++ & 3];
		*id = data;
		if (!(f->at & 3)) {
			f->c = f->format[0], f->h = f->format[1], f->r = f->format[2], f->n = f->format[3];
			size_t track = (size_t) f->cylinder * TRACK_SIZE;
			if (f->r >= 1 && f->r <= SECTORS && track < diskSize) {
				memset(disk + track + (size_t) (f->r - 1) * SECTOR_SIZE, f->command[5], SECTOR_SIZE);
			}
		}
		if (!--f->left) {
			result(f->command[1] & 7, 0, 0);
		}
		return;
	}
	}
}

// The terminal count: a read or write ends where it is.
static void fdcTerminalCount(void) {
	struct Sf7000Fdc* f = &sf7000.fdc;
	endCheck();
	if (f->phase != PHASE_READ && f->phase != PHASE_WRITE) {
		return;
	}
	f->ending = false;
	if (!f->left) {
		// after the last sector it may reach: the result names the next cylinder's first (anywhere else
		// it names the sector it was at, already the next one if it was at a sector's start)
		f->r = 1, ++f->c;
	}
	result(headDrive(), 0, 0);
}

static bool fdcInterrupt(void) {
	struct Sf7000Fdc* f = &sf7000.fdc;
	endCheck();
	// with no DMA: a byte waiting to move, the result ready, or a seek ended
	return (!f->ending && (f->phase == PHASE_READ || f->phase == PHASE_WRITE || f->phase == PHASE_FORMAT)) ||
	       (f->phase == PHASE_RESULT && !f->resultAt && f->resultLength == 7) || f->seekPending;
}

// The 8255.

static void portCChanged(u8 old) {
	u8 now = sf7000.portC;
	if (now & 0x08) {
		fdcReset();
	}
	if ((now & ~old) & 0x04) {
		fdcTerminalCount();
	}
}

static u8 portA(void) {
	// the drive turns five times a second; its index hole passes in a fiftieth of a turn
	u64 const turn = 3579545 / 5;
	bool index = disk && sf7000.cycles % turn < turn / 50;
	return (u8) (fdcInterrupt() | index << 2);
}

static u8 ppiRead(unsigned port) {
	u8 const control = sf7000.ppiControl;
	switch (port) {
	case 0:
		return control & 0x10 || !sf7000.ppiOutputs ? portA() : sf7000.portA;
	case 1:
		return control & 0x02 || !sf7000.ppiOutputs ? 0xff : sf7000.portB;
	case 2:
		return sf7000.portC;
	}
	return 0xff;
}

static void ppiWrite(unsigned port, u8 data) {
	u8 const old = sf7000.portC;
	switch (port) {
	case 0:
		sf7000.portA = data;
		return;
	case 1:
		sf7000.portB = data;
		return;
	case 2:
		sf7000.portC = data;
		break;
	default:
		if (data & 0x80) {
			// a mode set: the outputs cleared
			sf7000.ppiControl = data;
			sf7000.ppiOutputs = 1;
			sf7000.portA = sf7000.portB = 0;
			// (a half of port C left an input floats as it does at power: 1s low, only bit 7 high)
			sf7000.portC = (u8) ((data & 0x01 ? 0x0f : 0) | (data & 0x08 ? 0x80 : 0));
		} else {
			unsigned const bit = data >> 1 & 7;
			sf7000.portC = (u8) ((sf7000.portC & ~(1u << bit)) | (u32) (data & 1) << bit);
		}
		break;
	}
	portCChanged(old);
}

u8 sf7000In(u16 address) {
	switch (address & 0x0c) {
	case 0x00:
		return address & 1 ? fdcDataRead() : fdcStatus();
	case 0x04:
		return ppiRead(address & 3);
	case 0x08:
		return address & 1 ? 0x05 : 0x00;  // the 8251: ready to send, nothing come in
	}
	return 0xff;
}

void sf7000Out(u16 address, u8 data) {
	switch (address & 0x0c) {
	case 0x00:
		if (address & 1) {
			fdcDataWrite(data);
		}
		return;
	case 0x04:
		ppiWrite(address & 3, data);
		return;
	}
}

// For states: the disk is in them too.
size_t sf7000StateSize(void) {
	return sf7000On ? sizeof(sf7000) + diskSize : 0;
}

void sf7000StateSave(u8* state) {
	memcpy(state, &sf7000, sizeof(sf7000));
	if (diskSize) {
		memcpy(state + sizeof(sf7000), disk, diskSize);
	}
}

void sf7000StateLoad(const u8* state) {
	memcpy(&sf7000, state, sizeof(sf7000));
	if (diskSize) {
		memcpy(disk, state + sizeof(sf7000), diskSize);
	}
}
