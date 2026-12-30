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
enum { ROM_WORDS1, ROM_WORDS2, ROM_WORDS3, ROM_EOS, ROM_MASTER, ROM_KEYBOARD, ROM_PRINTER, ROM_TAPE, ROM_DISK, ROM_DISK2, ROMS };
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
		struct {
			i64 from;           // where the bit being written starts
			u16 shift, count;
			u8 level, one, bits;
			u8 data[1024];
		} write;
	} tape;
	struct {                    // the WD2793 and the drive
		u8 port, command, status, track, sector, data, step, head;
		u8 drq, stage, id[6];
		u16 count;
		i64 due, ready;         // (and when the drive is up to speed: its index hole seen twice since it started)
	} disk;
	u8 diskRam[1024], tapeRam[1024];
	u8 ram[0x10000], more[0x10000];
	u8 buffer[6250];            // the track or sector being written
} adam;

static u8 roms[0xe000];
static u32 romsSet;
static const struct {
	u32 crc;
	u16 size;
	u32 at;
} romChips[ROMS] = {
	{ 0x565b364a, 0x2000, 0x0000 }, { 0x44a1cff4, 0x2000, 0x2000 }, { 0x77657b90, 0x2000, 0x4000 }, { 0xef6403c5, 0x4000, 0x6000 },
	{ 0x035a7a3d, 0x800, 0xa000 }, { 0xef204746, 0x800, 0xa800 }, { 0xe8db783b, 0x800, 0xb000 }, { 0x6b9ea1cf, 0x800, 0xb800 },
	{ 0x4b0b7143, 0x1000, 0xc000 }, { 0xdcd865b3, 0x1000, 0xd000 },
};

static u8* media;               // the tape's 256 KiB, or the disk's 160 KiB, or 320 on both sides
static size_t mediaSize;
static bool mediaTape;
enum { TAPE_SIZE = 0x40000, DISK_SIZE = 0x28000, DISK2_SIZE = 0x50000 };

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
	return !(~romsSet & ((1u << ROM_DISK2) - 1));  // (all but the drive for both sides')
}

bool adamMedia(size_t size) {
	return size == TAPE_SIZE || size == DISK_SIZE || (size == DISK2_SIZE && romsSet >> ROM_DISK2 & 1);
}

// --- The tape: two tracks, each block of 1 KiB between marks, a bit in 70 us: the level turns at each, and after 31 us in a 1 ---

enum { TRACK_LEAD = 2753, BLOCK_BYTES = 10 + 21 + 1 + 1024 + 21 + 1 + 2 + 922 + 2, TRACK_BLOCKS = 131,
	TRACK_BYTES = TRACK_LEAD + TRACK_BLOCKS * BLOCK_BYTES, BIT_TIME = 70, BIT_TURN = 31, BYTE_TIME = BIT_TIME * 8 };

// The block the head is over, as the tape has it, made from the image as the head gets to it.
static struct {
	bool known;                 // whether .starts is of the image as it is now
	u8 starts[2][TRACK_BLOCKS]; // whether the level is high before each block
	int track, block;           // the one below (-1: none)
	u8 bytes[BLOCK_BYTES], high[BLOCK_BYTES];  // its bytes, and whether the level is high before each
} head = { .block = -1 };

static u8* put(u8* to, u8 data, unsigned count) {
	memset(to, data, count);
	return to + count;
}

// The first track has the image's second half. The second's halves are swapped; each ends with three blocks again.
static u8* tapeBlock(unsigned t, unsigned n) {
	return media + 1024 * (t == 0 ? 128 + (n < 128 ? n : n - 3) : n < 64 ? 64 + n : n < 128 ? n - 64 : n - 128 + 61);
}

static void blockMake(u8* to, unsigned t, unsigned n) {
	const u8* const from = tapeBlock(t, n);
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
	put(put(to, 0xaa, 922), 0, 2);
}

static u8 turns(const u8* bytes, unsigned count) {  // (eight a byte, which don't count, and one more for each 1)
	u8 all = 0;
	for (unsigned n = 0; n < count; ++n) {
		all ^= bytes[n];
	}
	return (u8) (__builtin_popcount(all) & 1);
}

static void headOver(unsigned t, unsigned n) {
	if (!head.known) {
		for (unsigned side = 0; side < 2; ++side) {
			u8 high = 0;
			for (unsigned i = 0; i < TRACK_BLOCKS; ++i) {
				head.starts[side][i] = high;
				blockMake(head.bytes, side, i);
				high ^= turns(head.bytes, BLOCK_BYTES);
			}
		}
		head.known = true;
		head.block = -1;
	}
	if (head.block == (int) n && head.track == (int) t) {
		return;
	}
	head.track = (int) t, head.block = (int) n;
	blockMake(head.bytes, t, n);
	u8 high = head.starts[t][n];
	for (unsigned i = 0; i < BLOCK_BYTES; ++i) {
		head.high[i] = high;
		high ^= turns(head.bytes + i, 1);
	}
}

// Moves the tape to now.
static void tapeMove(void) {
	i64 const now = adam.node[TAPE].clock, most = (i64) TRACK_BYTES * BYTE_TIME - 1;
	if (!(adam.tape.port & 2)) {
		i64 const by = (now - adam.tape.seen) * (adam.tape.port & 1 ? 4 : 1);
		adam.tape.at += adam.tape.back ? -by : by;
		adam.tape.at = adam.tape.at < 0 ? 0 : adam.tape.at > most ? most : adam.tape.at;
	}
	adam.tape.seen = now;
}

// The level written turns. What the drive's program writes is a gap of 0s, $16, the 1024 bytes, and after another gap their sum;
// the image keeps the bytes, once all of a block's are there.
static void tapeTurns(void) {
	i64 const since = adam.tape.at - adam.tape.write.from;
	if (since >= 0 && since < (BIT_TURN + BIT_TIME) / 2) {
		adam.tape.write.one = 1;
		return;
	}
	bool const lost = since < 0 || since > BIT_TIME * 3 / 2;
	adam.tape.write.shift = lost ? 0xffff : (u16) (adam.tape.write.shift << 1 | adam.tape.write.one);
	adam.tape.write.from = adam.tape.at;
	adam.tape.write.one = 0;
	if (lost) {
		adam.tape.write.bits = 0;
	} else if (!adam.tape.write.bits) {
		adam.tape.write.bits = adam.tape.write.shift == 0x0016 && adam.tape.write.count < 1024;
	} else if (++adam.tape.write.bits == 9) {
		adam.tape.write.bits = 1;
		adam.tape.write.data[adam.tape.write.count] = (u8) adam.tape.write.shift;
		if (++adam.tape.write.count == 1024) {
			i64 const byte = adam.tape.at / BYTE_TIME - TRACK_LEAD;
			if (byte >= 0) {
				memcpy(tapeBlock(adam.tape.track, (unsigned) (byte / BLOCK_BYTES)), adam.tape.write.data, 1024);
				head.known = false;
			}
			adam.tape.write.bits = 0;
		}
	}
}

// The level under the head now.
static bool tapeHigh(void) {
	tapeMove();
	u32 const byte = (u32) (adam.tape.at / BYTE_TIME), in = (u32) (adam.tape.at % BYTE_TIME), bit = in / BIT_TIME;
	u8 data = 0;
	bool high = !(bit & 1);
	if (byte >= TRACK_LEAD) {
		u32 const place = (byte - TRACK_LEAD) % BLOCK_BYTES;
		headOver(adam.tape.track, (byte - TRACK_LEAD) / BLOCK_BYTES);
		data = head.bytes[place];
		high ^= head.high[place];
	}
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

static bool diskReady(void) {
	return diskTurns() && adam.node[DISK].clock >= adam.disk.ready;
}

static u8* diskSector(u8 id) {  // (in the image as on the disk: the drive's own program does the interleaving)
	u32 const side = mediaSize == DISK2_SIZE && !(adam.disk.port & 0x10) ? DISK_SIZE : 0;  // (one after the other)
	return media + side + (adam.disk.head * SECTORS + id - 1u) * SECTOR_BYTES;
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
		if (adam.disk.stage >= READ_FINDS && !diskReady()) {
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
			diskDone(command & 4 && (adam.disk.track != adam.disk.head || !diskReady()) ? S_MISSING : 0);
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
	if (!diskReady()) {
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
		u8 const n = (u8) (next < SECTORS ? next : 0), id[5] = { 0xfe, adam.disk.head, mediaSize == DISK2_SIZE && !(adam.disk.port & 0x10), (u8) (n + 1), 2 };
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
	u8 status = (u8) (adam.disk.status | (diskReady() ? 0 : S_NOT_READY));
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
		tapeMove();  // (as far as it got the way it went)
	}
	if (port == 0) {
		if ((adam.tape.port ^ data) & 0x40) {  // (starts or stops writing)
			adam.tape.write.from = adam.tape.at;
			adam.tape.write.shift = 0xffff;
			adam.tape.write.count = adam.tape.write.one = adam.tape.write.bits = 0;
		}
		adam.tape.port = data;
		adam.tape.back = !(data & 8) ? 0 : !(data & 0x10) ? 1 : adam.tape.back;
	} else if (port == 1) {
		bool const writing = media && mediaTape && !(adam.tape.port & 0x42) && !adam.tape.back;
		if (writing && (data & 1) != adam.tape.write.level) {
			tapeTurns();
		}
		adam.tape.write.level = data & 1;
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
		if ((data & 0x60) == 0x60 && (adam.disk.port & 0x60) != 0x60) {
			adam.disk.ready = (adam.node[DISK].clock / TURN + 2) * TURN;
		}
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
	// RETN where the NMI goes, as the word processor leaves it there: some disks turn the interrupt on before they put their own
	// there, or never do, and were started with the reset switch.
	adam.ram[0x66] = 0xed, adam.ram[0x67] = 0x45;
	adam.keyRows = 0x1fff;
	adam.dma = adam.writes = 1;
	adam.tape.port = 0xff;
	threadFrequency(&adam.thread, NET_CLOCK);
	for (unsigned i = 0; i < 0x80; ++i) {  // (the disk drive's program is outside its processor, 4 KiB over and over)
		buses[DISK].pages[0x80 + i] = roms + (mediaSize == DISK2_SIZE ? 0xd000 : 0xc000) + ((i & 15) << 8);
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
	head.known = false;  // (and made when the head first reads, after any save has been put in place)
	adamOn = true;
}

void adamUnload(void) {
	free(media);
	media = NULL;
	mediaSize = 0;
	adamOn = false;
}

// The state: the computer's, and the tape or disk as it has been written to.
u8* adamSaved(size_t* size) {
	*size = adamOn ? mediaSize : 0;
	return adamOn ? media : NULL;
}

u32 adamStateSize(void) {
	return adamOn ? (u32) (sizeof(adam) + mediaSize) : 0;
}

void adamStateSave(u8* to) {
	memcpy(to, &adam, sizeof(adam));
	if (media) {
		memcpy(to + sizeof(adam), media, mediaSize);
	}
}

void adamStateLoad(const u8* from) {
	memcpy(&adam, from, sizeof(adam));
	if (media && memcmp(media, from + sizeof(adam), mediaSize)) {
		memcpy(media, from + sizeof(adam), mediaSize);
		head.known = false;
	}
	// (what it says brought into range)
	i64 const most = (i64) TRACK_BYTES * BYTE_TIME - 1;
	adam.time = adam.time < 0 || adam.time > (i64) 1 << 60 ? 0 : adam.time;
	adam.tape.at = adam.tape.at < 0 ? 0 : adam.tape.at > most ? most : adam.tape.at;
	adam.tape.track &= 1;
	adam.tape.write.count = adam.tape.write.count < 1024 ? adam.tape.write.count : 1023;
	adam.tape.write.bits = adam.tape.write.bits < 9 ? adam.tape.write.bits : 0;
	adam.disk.head = adam.disk.head < 40 ? adam.disk.head : 39;
	adam.disk.sector = adam.disk.stage && (adam.disk.sector < 1 || adam.disk.sector > SECTORS) && adam.disk.stage != ID_BYTE ? 1 : adam.disk.sector;
	unsigned const room = adam.disk.stage == ID_BYTE ? 5 : adam.disk.stage == TRACK_BYTE ? sizeof(adam.buffer) - 1 : SECTOR_BYTES - 1;
	adam.disk.count = (u16) (adam.disk.count > room && adam.disk.stage != READ_ENDS ? room : adam.disk.count);
	threadFrequency(&adam.thread, NET_CLOCK);
	for (unsigned n = 0; n < NODES; ++n) {
		// (the network's parts are never more than an instruction apart)
		struct Arc6801* const p = &adam.node[n];
		if (p->clock < adam.time - 1000 || p->clock > adam.time + 1000) {
			p->clock = adam.time;
		}
		arc6801Loaded(p);
	}
	i64 const now = adam.node[DISK].clock;
	if (adam.disk.stage != IDLE && (adam.disk.due < now - 1000 || adam.disk.due > now + 10 * TURN)) {
		adam.disk.due = now;
	}
	adam.disk.ready = adam.disk.ready > now + 3 * TURN ? now + 2 * TURN : adam.disk.ready;
	i64 const moved = adam.node[TAPE].clock;
	if (adam.tape.seen > moved || adam.tape.seen < moved - ((i64) 1 << 40)) {
		adam.tape.seen = moved;
	}
	adam.tape.write.from = adam.tape.write.from < 0 || adam.tape.write.from > most ? adam.tape.at : adam.tape.write.from;
}
