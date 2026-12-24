/* Copyright (c) Curt Coder, AJR
 * Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: BSD-3-Clause AND GPL-2.0-or-later
 *
 * How the parts are wired and the tape's and disk's formats after MAME's coleco/adam.cpp, bus/adamnet and formats/adam_cas.cpp and
 * adam_dsk.cpp (BSD-3-Clause); see LICENSES/BSD-3-Clause-MAME.txt. */
#include "sg.h"

#include "../cpu6801.h"
#include "../memory.h"

#include <stdlib.h>
#include <string.h>

// Coleco's Adam: a ColecoVision with 64 KiB of RAM (and 64 more in its expansion slot), a word processor and an operating system in
// ROM, and a network of 6801s, one in each of its parts: the master, which moves what goes over the network to and from the Z80's
// RAM by itself, the keyboard, the printer, the tape drive and the disk drive. Each runs its own program here, at 1 MHz.

enum { MASTER, KEYBOARD, PRINTER, TAPE, DISK, NODES };
enum { ROM_WORDS1, ROM_WORDS2, ROM_WORDS3, ROM_EOS, ROM_MASTER, ROM_KEYBOARD, ROM_PRINTER, ROM_TAPE, ROM_DISK, ROMS };
enum { NET_CLOCK = 1000000, NET_SLICE = 8 };

bool adamOn;
u16 adamKeys[ADAM_KEY_ROWS];

static struct {
	struct Thread thread;       // the network's, in cycles of 1 MHz
	i64 time;                   // and how many have passed
	struct Arc6801 node[NODES];
	u8 banks, net;              // the Z80's $60-$7f and $20-$3f: what its two halves see, and the network's reset and EOS in ROM
	u8 game;                    // the cartridge's reset was pressed last, not the computer's
	u8 dma, writes;             // the master's lines: off the Z80's bus, and reading (each 0 when it isn't)
	u8 toRam, fromRam;
	u16 address;
	u16 keyRows;                // the keyboard's rows picked, each low
	u8 printerPhases, printerSensors;
	struct {
		i64 at, seen;           // where the head is, in microseconds at the slow speed, and when it was there
		u8 port, back, track;
	} tape;
	struct {                    // the WD2793 and the drive
		u8 port, command, status, track, sector, data, step, head;
		u8 drq, stage, id[6];
		u16 count;
		i64 due;
	} disk;
	u8 diskRam[1024], tapeRam[1024];
	u8 ram[0x10000], more[0x10000];
	u8 buffer[6250];            // the track or sector being written
} adam;

static u8 roms[0xd000];
static u32 romsSet;
static const struct {
	u32 crc;
	u16 size;
	u32 at;
} romChips[ROMS] = {
	{ 0x565b364a, 0x2000, 0x0000 }, { 0x44a1cff4, 0x2000, 0x2000 }, { 0x77657b90, 0x2000, 0x4000 }, { 0xef6403c5, 0x4000, 0x6000 },
	{ 0x035a7a3d, 0x800, 0xa000 }, { 0xef204746, 0x800, 0xa800 }, { 0xe8db783b, 0x800, 0xb000 }, { 0x6b9ea1cf, 0x800, 0xb800 },
	{ 0x4b0b7143, 0x1000, 0xc000 },
};

static u8* media;               // the tape's 256 KiB, or the disk's 160 KiB
static size_t mediaSize;
static bool mediaTape;
enum { TAPE_SIZE = 0x40000, DISK_SIZE = 0x28000 };

bool adamRom(const u8* data, size_t size) {
	u32 crc = ~0u;
	for (size_t n = 0; n < size && size <= 0x4000; ++n) {
		crc ^= data[n];
		for (int bit = 0; bit < 8; ++bit) {
			crc = crc >> 1 ^ (crc & 1 ? 0xedb88320 : 0);
		}
	}
	for (unsigned n = 0; n < ROMS; ++n) {
		if (size == romChips[n].size && ~crc == romChips[n].crc) {
			// (the EOS chip's halves the other way round: the second is at $6000, the first in its place when switched in)
			for (size_t i = 0; i < size; ++i) {
				roms[romChips[n].at + (n == ROM_EOS ? i ^ 0x2000 : i)] = data[i];
			}
			romsSet |= 1u << n;
			return true;
		}
	}
	return false;
}

bool adamRomsSet(void) {
	return romsSet == (1u << ROMS) - 1;
}

bool adamMedia(size_t size) {
	return size == TAPE_SIZE || size == DISK_SIZE;
}

// --- The tape: two tracks, each block of 1 KiB between marks, a bit in 70 us: the level turns at each, and after 31 us in a 1 ---

enum { TRACK_LEAD = 2753, BLOCK_BYTES = 10 + 21 + 1 + 1024 + 21 + 1 + 2 + 922 + 2, TRACK_BLOCKS = 131,
	TRACK_BYTES = TRACK_LEAD + TRACK_BLOCKS * BLOCK_BYTES, BIT_TIME = 70, BIT_TURN = 31, BYTE_TIME = BIT_TIME * 8 };
static u8 track[2][TRACK_BYTES], trackHigh[2][TRACK_BYTES];  // the bytes, and whether the level is high before each

static u8* put(u8* to, u8 data, unsigned count) {
	memset(to, data, count);
	return to + count;
}

static void tapeMake(void) {
	for (unsigned t = 0; t < 2; ++t) {
		u8* to = put(track[t], 0, TRACK_LEAD);
		for (unsigned n = 0; n < TRACK_BLOCKS; ++n) {
			// The first track has the image's second half. The second's halves are swapped; each ends with three blocks again.
			u32 const block = t == 0 ? 128 + (n < 128 ? n : n - 3) : n < 64 ? 64 + n : n < 128 ? n - 64 : n - 128 + 61;
			const u8* const from = media + block * 1024;
			u8 const mark[10] = { 0x16, 'H', 'E', 0, (u8) n, 0xff, (u8) ~n, 0, 0x80, 0xf4 };
			u16 sum = 0;
			memcpy(to, mark, sizeof(mark));
			to = put(to + sizeof(mark), 0, 21);
			*to++ = 0x16;
			for (unsigned i = 0; i < 1024; ++i) {
				sum = (u16) (sum + from[i]);
				*to++ = from[i];
			}
			to = put(to, 0, 21);
			*to++ = 0x16;
			*to++ = (u8) (sum >> 8);
			*to++ = (u8) sum;
			to = put(put(to, 0xaa, 922), 0, 2);
		}
		u8 high = 0;
		for (u32 n = 0; n < TRACK_BYTES; ++n) {
			trackHigh[t][n] = high;
			for (u8 bits = track[t][n]; bits; bits &= (u8) (bits - 1)) {
				high ^= 1;  // (eight turns, which don't count, and one more for each 1)
			}
		}
	}
}

// Moves the tape to now, and gives the level under the head.
static bool tapeHigh(void) {
	i64 const now = adam.node[TAPE].clock, most = (i64) TRACK_BYTES * BYTE_TIME - 1;
	if (!(adam.tape.port & 2)) {
		i64 const by = (now - adam.tape.seen) * (adam.tape.port & 1 ? 4 : 1);
		adam.tape.at += adam.tape.back ? -by : by;
		adam.tape.at = adam.tape.at < 0 ? 0 : adam.tape.at > most ? most : adam.tape.at;
	}
	adam.tape.seen = now;
	u32 const byte = (u32) (adam.tape.at / BYTE_TIME), in = (u32) (adam.tape.at % BYTE_TIME), bit = in / BIT_TIME;
	u8 const data = track[adam.tape.track][byte];
	bool high = trackHigh[adam.tape.track][byte] ^ !(bit & 1);
	for (unsigned n = 0; n < bit; ++n) {
		high ^= data >> (7 - n) & 1;
	}
	return high ^ ((data >> (7 - bit) & 1) && in % BIT_TIME >= BIT_TURN);
}

// --- The disk: a WD2793 at 1 MHz, and a drive of 40 tracks, 8 sectors of 512 bytes, at 300 turns a minute ---

enum { S_BUSY = 1, S_INDEX = 2, S_DRQ = 2, S_TRACK0 = 4, S_LOST = 4, S_CRC = 8, S_MISSING = 0x10, S_LOADED = 0x20, S_NOT_READY = 0x80 };
enum { IDLE, STEPS, SEEK_ENDS, READ_FINDS, READ_BYTE, READ_ENDS, WRITE_FINDS, WRITE_BYTE, ID_BYTE, TRACK_FINDS, TRACK_BYTE, MISSING };
enum { TURN = 200000, BYTE = 32, SECTORS = 8, SECTOR_BYTES = 512, SECTOR_ID = 100 + 12 + 3, SECTOR_DATA = SECTOR_ID + 7 + 22 + 12 + 4,
	SECTOR_LENGTH = SECTOR_DATA + SECTOR_BYTES + 2 };

static bool diskIn(void) {
	return media && !mediaTape;
}

static bool diskTurns(void) {
	return diskIn() && (adam.disk.port & 0x60) == 0x60;
}

static u8* diskSector(u8 id) {  // (in the image as on the disk: the drive's own program does the interleaving)
	return media + (adam.disk.head * SECTORS + id - 1u) * SECTOR_BYTES;
}

static i64 diskWhen(i64 from, u32 bytes) {  // the next time so many bytes past the index hole are under the head
	i64 const at = (i64) bytes * BYTE, turn = from % TURN;
	return from - turn + at + (at < turn ? TURN : 0);
}

static void diskAsk(void) {
	if (adam.disk.drq) {
		adam.disk.status |= S_LOST;
	}
	adam.disk.drq = 1;
}

static void diskDone(u8 flags) {
	adam.disk.status = (u8) ((adam.disk.status | flags) & ~S_BUSY);
	adam.disk.stage = IDLE;
	adam.disk.drq = 0;
	arc6801Nmi(&adam.node[DISK]);
}

static void diskFormat(void) {  // the track just written, as the bytes the program gave
	const u8* const b = adam.buffer;
	u8 id = 0;
	for (u32 n = 0; n + 1 < sizeof(adam.buffer); ++n) {
		if (b[n] != 0xf5) {
			continue;
		}
		if (b[n + 1] == 0xfe && n + 5 < sizeof(adam.buffer)) {
			id = b[n + 4];
		} else if (b[n + 1] == 0xfb && id >= 1 && id <= SECTORS && n + 2 + SECTOR_BYTES <= sizeof(adam.buffer)) {
			memcpy(diskSector(id), b + n + 2, SECTOR_BYTES);
			id = 0;
		}
	}
}

static void diskRun(void) {
	while (adam.disk.stage != IDLE && adam.node[DISK].clock >= adam.disk.due) {
		i64 const now = adam.disk.due;
		static const u16 steps[4] = { 6000, 12000, 20000, 30000 };
		u8 const command = adam.disk.command;
		if (adam.disk.stage >= READ_FINDS && !diskTurns()) {
			diskDone(S_NOT_READY);
			return;
		}
		switch (adam.disk.stage) {
		case STEPS: {
			bool const seeks = command < 0x20;
			if (seeks ? adam.disk.track == adam.disk.data : !adam.disk.count) {
				adam.disk.stage = SEEK_ENDS;
				adam.disk.due += command & 4 ? 30000 : 0;
				break;
			}
			adam.disk.count -= !seeks;
			if (seeks) {
				adam.disk.step = adam.disk.data > adam.disk.track;
			}
			if (command < 0x10 && !adam.disk.head) {  // (restoring: the drive says it's there)
				adam.disk.track = 0;
				break;
			}
			adam.disk.head = (u8) (adam.disk.step ? adam.disk.head + (adam.disk.head < 39) : adam.disk.head - (adam.disk.head > 0));
			if (seeks || command & 0x10) {
				adam.disk.track = (u8) (adam.disk.step ? adam.disk.track + 1 : adam.disk.track - 1);
			}
			adam.disk.due += steps[command & 3];
			break;
		}
		case SEEK_ENDS:
			diskDone(command & 4 && (adam.disk.track != adam.disk.head || !diskTurns()) ? S_MISSING : 0);
			break;
		case READ_FINDS: case WRITE_FINDS:
			adam.disk.count = 0;
			if (adam.disk.stage == READ_FINDS) {
				adam.disk.stage = READ_BYTE;
				adam.disk.due += BYTE;
			} else {
				adam.disk.stage = WRITE_BYTE;
				diskAsk();
				adam.disk.due += BYTE * 12;
			}
			break;
		case READ_BYTE:
			adam.disk.data = diskSector(adam.disk.sector)[adam.disk.count];
			diskAsk();
			adam.disk.due += BYTE;
			if (++adam.disk.count == SECTOR_BYTES) {
				adam.disk.stage = READ_ENDS;
				adam.disk.due += 2 * BYTE;
			}
			break;
		case READ_ENDS:
			if (command & 0x10 && command < 0xa0 && adam.disk.sector < SECTORS) {
				++adam.disk.sector;
				adam.disk.stage = READ_FINDS;
				adam.disk.due = diskWhen(now, (adam.disk.sector - 1u) * SECTOR_LENGTH + SECTOR_DATA);
				break;
			}
			diskDone(0);
			break;
		case WRITE_BYTE:
			adam.buffer[adam.disk.count] = adam.disk.drq ? 0 : adam.disk.data;
			adam.disk.due += BYTE;
			if (++adam.disk.count == SECTOR_BYTES) {
				memcpy(diskSector(adam.disk.sector), adam.buffer, SECTOR_BYTES);
				adam.disk.drq = 0;
				adam.disk.stage = READ_ENDS;
				adam.disk.due += 2 * BYTE;
				break;
			}
			diskAsk();
			break;
		case ID_BYTE:
			adam.disk.data = adam.disk.id[adam.disk.count];
			diskAsk();
			adam.disk.due += BYTE;
			if (++adam.disk.count == 6) {
				adam.disk.sector = adam.disk.head;
				adam.disk.stage = READ_ENDS;
			}
			break;
		case TRACK_FINDS:
			adam.disk.count = 0;
			adam.disk.stage = TRACK_BYTE;  // fall through
		case TRACK_BYTE:
			adam.buffer[adam.disk.count] = adam.disk.drq ? 0 : adam.disk.data;
			adam.disk.due += BYTE;
			if (++adam.disk.count == sizeof(adam.buffer)) {
				diskFormat();
				diskDone(0);
				break;
			}
			diskAsk();
			break;
		default:
			diskDone(S_MISSING);
			break;
		}
	}
}

static void diskCommand(u8 command) {
	i64 const now = adam.node[DISK].clock;
	if ((command & 0xf0) == 0xd0) {
		if (adam.disk.stage != IDLE) {
			adam.disk.stage = IDLE;
			adam.disk.status &= (u8) ~S_BUSY;
		} else {
			adam.disk.command = 0;
			adam.disk.status = 0;
		}
		adam.disk.drq = 0;
		if (command & 8) {
			arc6801Nmi(&adam.node[DISK]);
		}
		return;
	}
	if (adam.disk.status & S_BUSY) {
		return;
	}
	adam.disk.command = command;
	adam.disk.status = S_BUSY;
	adam.disk.drq = 0;
	adam.disk.due = now + 12;
	if (command < 0x80) {
		adam.disk.count = 1;
		if (command < 0x10) {
			adam.disk.track = 0xff, adam.disk.data = 0;
		} else if (command >= 0x40) {
			adam.disk.step = !(command & 0x20);
		}
		adam.disk.stage = STEPS;
		return;
	}
	if (!diskTurns()) {
		diskDone(S_NOT_READY);
		return;
	}
	i64 const from = now + (command & 4 ? 30000 : 0);
	if (command < 0xc0) {
		bool const there = adam.disk.track == adam.disk.head && adam.disk.sector >= 1 && adam.disk.sector <= SECTORS && !(adam.disk.port & 8);
		adam.disk.stage = !there ? MISSING : command < 0xa0 ? READ_FINDS : WRITE_FINDS;
		adam.disk.due = !there ? from + 5 * TURN : diskWhen(from, (adam.disk.sector - 1u) * SECTOR_LENGTH + (command < 0xa0 ? SECTOR_DATA : SECTOR_ID + 7 + 2));
	} else if (command < 0xe0) {
		u32 const at = (u32) (from % TURN) / BYTE, next = at < SECTOR_ID ? 0 : (at - SECTOR_ID) / SECTOR_LENGTH + 1;
		u8 const n = (u8) (next < SECTORS ? next : 0), id[5] = { 0xfe, adam.disk.head, 0, (u8) (n + 1), 2 };
		u16 crc = 0xcdb4;  // (of the three marks before)
		for (unsigned i = 0; i < sizeof(id); ++i) {
			crc ^= (u16) (id[i] << 8);
			for (int bit = 0; bit < 8; ++bit) {
				crc = (u16) (crc << 1 ^ (crc & 0x8000 ? 0x1021 : 0));
			}
		}
		memcpy(adam.disk.id, id + 1, 4);
		adam.disk.id[4] = (u8) (crc >> 8), adam.disk.id[5] = (u8) crc;
		adam.disk.count = 0;
		adam.disk.stage = ID_BYTE;
		adam.disk.due = diskWhen(from, n * SECTOR_LENGTH + SECTOR_ID + 2);
	} else if (command < 0xf0) {
		adam.disk.stage = MISSING;  // (a whole track read: nothing here does)
		adam.disk.due = from + 5 * TURN;
	} else {
		adam.disk.stage = TRACK_FINDS;
		diskAsk();
		adam.disk.due = diskWhen(from, 0);
	}
}

static u8 diskStatus(void) {
	u8 status = (u8) (adam.disk.status | (diskTurns() ? 0 : S_NOT_READY));
	if (adam.disk.command < 0x80) {
		status &= (u8) ~(S_INDEX | S_TRACK0);
		status |= diskTurns() && adam.node[DISK].clock % TURN < 4000 ? S_INDEX : 0;
		status |= adam.disk.head ? 0 : S_TRACK0;
		status |= adam.disk.command & 8 ? S_LOADED : 0;
	} else {
		status = (u8) ((status & ~S_DRQ) | (adam.disk.drq ? S_DRQ : 0));
	}
	return status;
}

static u8 diskRead(u16 address) {
	diskRun();
	switch (address >> 10) {
	case 0x0800 >> 10: return diskStatus();
	case 0x1400 >> 10: return adam.diskRam[address & 0x3ff];
	case 0x2800 >> 10: return adam.disk.track;
	case 0x4800 >> 10: return adam.disk.sector;
	case 0x6800 >> 10: case 0x6c00 >> 10:  // (the second into the RAM at the same time,
		adam.disk.drq = 0;
		if (address & 0x400) {
			adam.diskRam[address & 0x3ff] = adam.disk.data;
		}
		return adam.disk.data;
	case 0x7c00 >> 10:                     // and from it)
		adam.disk.drq = 0;
		return adam.disk.data = adam.diskRam[address & 0x3ff];
	}
	return 0xff;
}

static void diskWrite(u16 address, u8 data) {
	diskRun();
	switch (address >> 10) {
	case 0x0400 >> 10: adam.diskRam[address & 0x3ff] = data; break;
	case 0x1800 >> 10: diskCommand(data); break;
	case 0x3800 >> 10: adam.disk.track = data; break;
	case 0x5800 >> 10: adam.disk.sector = data; break;
	case 0x7800 >> 10:
		adam.disk.drq = 0;
		adam.disk.data = data;
		break;
	}
}

// --- The network: one wire, which any of them pulls low ---

static struct Arc6801Bus buses[NODES];

static bool wire(unsigned node) {
	i64 const now = adam.node[node].clock;
	bool high = true;
	for (unsigned n = 0; n < NODES; ++n) {
		const struct Arc6801* const p = &adam.node[n];
		// (sending or not, its port 2's pin 4 when the serial port doesn't have it)
		high &= p->serial & 2 ? arc6801SendLine(p, now) : !(p->direction[1] & 0x10) || p->latch[1] & 0x10;
	}
	return high;
}

static void sent(u8 data, i64 start) {
	unsigned ones = 0;
	while (ones < 8 && data >> (7 - ones) & 1) {
		++ones;
	}
	for (unsigned n = 0; n < NODES; ++n) {
		arc6801Receive(&adam.node[n], data);
		adam.node[n].idleFrom = start + (9 - (i64) ones) * 16;
	}
}

// The master: its ports 1 and 4 the address, 3 the data; and port 3's strobe moves a byte, if it has the bus.
static u8 masterIn(unsigned port) {
	return port == 1 ? (u8) (7 | wire(MASTER) << 3) : port == 2 ? adam.fromRam : 0xff;
}

static void masterOut(unsigned port, u8 data, u8 driven) {
	(void) driven;
	switch (port) {
	case 0: adam.address = (u16) (data << 8 | (adam.address & 0xff)); break;
	case 1: adam.dma = data & 1, adam.writes = data >> 2 & 1; break;
	case 2: adam.toRam = data; break;
	default: adam.address = (u16) ((adam.address & 0xff00) | data); break;
	}
}

static void masterStrobe(void) {
	if (adam.dma) {
		return;
	}
	if (!adam.writes) {
		adam.ram[adam.address] = adam.toRam;
	} else {
		adam.fromRam = adam.ram[adam.address];
		arc6801Strobe(&adam.node[MASTER], &buses[MASTER]);
	}
}

static u8 keyboardIn(unsigned port) {
	u8 data = 0xff;
	if (port == 1) {
		return (u8) (7 | wire(KEYBOARD) << 3);
	}
	for (unsigned n = 0; port == 0 && n < ADAM_KEY_ROWS; ++n) {
		data &= adam.keyRows >> n & 1 ? 0xff : (u8) ~adamKeys[n];
	}
	return data;
}

static void keyboardOut(unsigned port, u8 data, u8 driven) {
	(void) driven;
	if (port == 2) {
		adam.keyRows = (u16) ((adam.keyRows & 0x1f00) | data);
	} else if (port == 3) {
		adam.keyRows = (u16) ((adam.keyRows & 0xff) | (data & 0x1f) << 8);
	}
}

static u8 printerIn(unsigned port) {  // (its sensors turn with its motors; what it prints isn't kept yet)
	return port == 1 ? (u8) (7 | wire(PRINTER) << 3) : port == 3 ? (u8) (0x80 | adam.printerSensors) : 0xff;
}

static void printerOut(unsigned port, u8 data, u8 driven) {
	(void) driven;
	if (port == 0) {
		u8 const turned = data ^ adam.printerPhases;
		adam.printerSensors ^= (u8) ((turned & 0x0f ? 0x10 : 0) | (turned & 0xf0 ? 0x40 : 0));
		adam.printerPhases = data;
	}
}

static u8 tapeIn(unsigned port) {
	if (port == 1) {
		return (u8) (wire(TAPE) << 3);
	}
	if (port != 3) {
		return 0xff;
	}
	return (u8) (0x40 | (media && mediaTape ? 0x28 | !tapeHigh() << 7 : 0));
}

static void tapeOut(unsigned port, u8 data, u8 driven) {
	(void) driven;
	if (media && mediaTape) {
		tapeHigh();  // (as far as it got the way it went)
	}
	if (port == 0) {
		adam.tape.port = data;
		adam.tape.back = !(data & 8) ? 0 : !(data & 0x10) ? 1 : adam.tape.back;
	} else if (port == 1) {
		adam.tape.track = !(data & 4);
	}
}

static u8 tapeRead(u16 address) {
	return address >> 10 == 1 ? adam.tapeRam[address & 0x3ff] : 0xff;
}

static void tapeWrite(u16 address, u8 data) {
	if (address >> 10 == 1) {
		adam.tapeRam[address & 0x3ff] = data;
	}
}

static u8 diskIn6803(unsigned port) {
	if (port == 0) {
		diskRun();
		return (u8) ((diskIn() ? 0 : 1) | adam.disk.drq << 2);
	}
	return port == 1 ? (u8) (2 | wire(DISK) << 3) : 0xff;
}

static void diskOut(unsigned port, u8 data, u8 driven) {
	(void) driven;
	if (port == 0) {
		diskRun();
		adam.disk.port = data;
	}
}

static struct Arc6801Bus buses[NODES] = {
	[MASTER] = { .kind = ARC_6801, .program = roms + 0xa000, .size = 0x800, .in = masterIn, .out = masterOut, .strobe = masterStrobe, .sent = sent },
	[KEYBOARD] = { .kind = ARC_6801, .program = roms + 0xa800, .size = 0x800, .in = keyboardIn, .out = keyboardOut, .sent = sent },
	[PRINTER] = { .kind = ARC_6801, .program = roms + 0xb000, .size = 0x800, .in = printerIn, .out = printerOut, .sent = sent },
	[TAPE] = { .kind = ARC_6801, .program = roms + 0xb800, .size = 0x800, .read = tapeRead, .write = tapeWrite, .in = tapeIn, .out = tapeOut, .sent = sent },
	[DISK] = { .kind = ARC_6803, .read = diskRead, .write = diskWrite, .in = diskIn6803, .out = diskOut, .sent = sent },
};

static void netReset(unsigned from) {
	adam.disk.stage = IDLE, adam.disk.status = adam.disk.command = adam.disk.drq = 0;
	for (unsigned n = from; n < NODES; ++n) {
		arc6801Reset(&adam.node[n], &buses[n]);
	}
}

// The network up to the Z80's time.
void adamRun(void) {
	while (adam.thread.clock < sg.cpuThread.clock) {
		adam.thread.clock += adam.thread.scalar * NET_SLICE;
		adam.time += NET_SLICE;
		bool busy = false;
		for (unsigned n = 0; n < NODES; ++n) {
			busy |= adam.node[n].sending;
		}
		for (unsigned n = 0; n < NODES; ++n) {
			if (busy) {
				adam.node[n].idleFrom = adam.node[n].clock;
			}
			arc6801Run(&adam.node[n], &buses[n], adam.time);
		}
		diskRun();
	}
}

// --- The Z80's side ---

static u8 cartridge(u16 address) {
	(void) address;
	return 0xff;  // (none yet)
}

u8 adamRead(u16 address) {
	if (address < 0x8000) {
		switch (adam.banks & 3) {
		case 0:
			return address < 0x6000 ? roms[address] : roms[address + (adam.net & 2 ? 0x2000 : 0)];
		case 1:
			return adam.ram[address];
		case 2:
			return adam.more[address];
		}
		return address < 0x2000 ? colecoBiosRead(address) : adam.ram[address];
	}
	switch (adam.banks >> 2 & 3) {
	case 0:
		return adam.ram[address];
	case 1:
		return 0xff;  // (a ROM in the expansion slot)
	case 2:
		return adam.game ? cartridge(address) : adam.more[address];
	}
	return cartridge(address);
}

void adamWrite(u16 address, u8 data) {
	u8 const bank = address < 0x8000 ? adam.banks & 3 : adam.banks >> 2 & 3;
	if (address < 0x8000 ? bank == 1 || (bank == 3 && address >= 0x2000) : bank == 0) {
		adam.ram[address] = data;
	} else if (bank == 2 && !(address >= 0x8000 && adam.game)) {
		adam.more[address] = data;
	}
}

// Whether the port is the Adam's own; the others are the ColecoVision's (coleco.c).
bool adamIn(u16 address, u8* data) {
	switch (address >> 5 & 7) {
	case 1:
		*data = adam.net & 15;
		return true;
	case 2:
		*data = 0xff;
		return true;
	case 3:
		*data = adam.banks & 15;
		return true;
	}
	return false;
}

bool adamOut(u16 address, u8 data) {
	switch (address >> 5 & 7) {
	case 1:
		if (adam.net & 1 && !(data & 1)) {
			netReset(KEYBOARD);
		}
		adam.net = data;
		return true;
	case 2:
		return true;
	case 3:
		adam.banks = data;
		return true;
	}
	return false;
}

struct Thread* adamPower(void) {
	memset(&adam, 0, sizeof(adam));
	adam.keyRows = 0x1fff;
	adam.dma = adam.writes = 1;
	adam.tape.port = 0xff;
	threadFrequency(&adam.thread, NET_CLOCK);
	for (unsigned i = 0; i < 0x80; ++i) {  // (the disk drive's program is outside its processor, 4 KiB over and over)
		buses[DISK].pages[0x80 + i] = roms + 0xc000 + ((i & 15) << 8);
	}
	for (unsigned n = 0; n < NODES; ++n) {
		arc6801Power(&adam.node[n], &buses[n]);
	}
	return &adam.thread;
}

void adamInsert(const u8* data, size_t size) {
	adamUnload();
	media = malloc(size);
	memcpy(media, data, size);
	mediaSize = size;
	mediaTape = size == TAPE_SIZE;
	if (mediaTape) {
		tapeMake();
	}
	adamOn = true;
}

void adamUnload(void) {
	free(media);
	media = NULL;
	mediaSize = 0;
	adamOn = false;
}

// The state: the computer's, and the disk as it has been written to.
u8* adamDisk(size_t* size) {
	bool const disk = adamOn && !mediaTape;
	*size = disk ? mediaSize : 0;
	return disk ? media : NULL;
}

u32 adamStateSize(void) {
	return adamOn ? (u32) (sizeof(adam) + (diskIn() ? mediaSize : 0)) : 0;
}

void adamStateSave(u8* to) {
	memcpy(to, &adam, sizeof(adam));
	if (diskIn()) {
		memcpy(to + sizeof(adam), media, mediaSize);
	}
}

void adamStateLoad(const u8* from) {
	memcpy(&adam, from, sizeof(adam));
	if (diskIn()) {
		memcpy(media, from + sizeof(adam), mediaSize);
	}
	// (what it says brought into range)
	i64 const most = (i64) TRACK_BYTES * BYTE_TIME - 1;
	adam.time = adam.time < 0 ? 0 : adam.time;
	adam.tape.at = adam.tape.at < 0 ? 0 : adam.tape.at > most ? most : adam.tape.at;
	adam.tape.track &= 1;
	adam.disk.head = adam.disk.head < 40 ? adam.disk.head : 39;
	adam.disk.sector = adam.disk.stage && (adam.disk.sector < 1 || adam.disk.sector > SECTORS) && adam.disk.stage != ID_BYTE ? 1 : adam.disk.sector;
	unsigned const room = adam.disk.stage == ID_BYTE ? 5 : adam.disk.stage == TRACK_BYTE ? sizeof(adam.buffer) - 1 : SECTOR_BYTES - 1;
	adam.disk.count = (u16) (adam.disk.count > room && adam.disk.stage != READ_ENDS ? room : adam.disk.count);
	threadFrequency(&adam.thread, NET_CLOCK);
	for (unsigned n = 0; n < NODES; ++n) {
		arc6801Loaded(&adam.node[n]);
	}
}
