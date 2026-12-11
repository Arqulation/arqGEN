/* Copyright (c) 2004-2025 ares team, Near et al
 * Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Ported from ares (ISC); see LICENSES/ISC-ares.txt. */
#include "md.h"

#include <string.h>

// Fast's Z80: the same core as apu.c's, run with the rest of the console at the 68000's catch-up points a
// whole instruction at a time, so it never stops partway and nothing is logged to run it again. Where it
// waits on the 68000's side (the VDP's FIFO full, or its read not yet fetched), the VDP is run on to the
// Z80's clock instead of the 68000 taking a turn.

static inline void step(u32 clocks) {
	md.apuThread.clock += md.apuThread.scalar * clocks;
	md.apu.busreqLatch = mdApuBusOwnerCPU();
}

// The VDP brought up to the Z80, which may be a little ahead of the 68000 here.
static inline void vdpToZ80(void) {
	if (md.vdpDue < md.apuThread.clock) {
		md.vdpDue = md.apuThread.clock;
	}
}

static inline bool vdpDataPort(u32 address) {
	return address >= 0xc00000 && address <= 0xc0001f && !(address & 0x1c);
}

static inline bool reachable(u32 address) {
	return address <= 0x9fffff || (address >= 0xa10000 && address <= 0xa1ffff) || (address >= 0xc00000 && address <= 0xc000ff);
}

static u8 readExternal(u32 address) {
	u8 data = 0xff;
	step(3);  // roughly the Z80's delay
	md.cpu.state.stolenMcycles += 68;  // roughly the 68000's: 68 master clocks, 9.7 of its cycles
	md.bus.acquired |= MD_BUS_APU;
	if (reachable(address)) {
		u16 word;
		if (vdpDataPort(address)) {
			vdpToZ80();
			mdVdpReadDataBegin();
			while (!mdVdpPrefetchFull()) {
				step(1);
				vdpToZ80();
			}
			word = mdVdpReadDataEnd();
		} else {
			int clocks = mdBusRefreshBegin(address);
			if (clocks) {
				step((u32) clocks);
				mdBusRefreshEnd(address);
			}
			word = address & 1 ? mdBusAccessRead(0, 1, address & ~1u, 0x00) : mdBusAccessRead(1, 0, address & ~1u, 0x00);
		}
		data = (u8) (address & 1 ? word : word >> 8);
	}
	md.bus.acquired &= ~(u32) MD_BUS_APU;
	return data;
}

static void writeExternal(u32 address, u8 data) {
	u16 word = (u16) (data << 8 | data);
	step(3);
	md.cpu.state.stolenMcycles += 68;
	md.bus.acquired |= MD_BUS_APU;
	if (reachable(address) || address >= 0xe00000) {
		if (vdpDataPort(address)) {
			vdpToZ80();
			mdVdpWriteDataBegin();
			while (mdVdpFifoFull()) {
				step(1);
				vdpToZ80();
			}
			mdVdpWriteDataEnd(word);
		} else {
			int clocks = mdBusRefreshBegin(address);
			if (clocks) {
				step((u32) clocks);
				mdBusRefreshEnd(address);
			}
			if (address & 1) {
				mdBusAccessWrite(0, 1, address & ~1u, word);
			} else {
				mdBusAccessWrite(1, 0, address & ~1u, word);
			}
		}
	}
	md.bus.acquired &= ~(u32) MD_BUS_APU;
}

// The YM2612 brought up to the Z80 that reaches it.
static inline void opn2Sync(void) {
	if (md.opn2Thread.clock < md.apuThread.clock) {
		mdOpn2RunTo(md.apuThread.clock);
	}
}

// Reads past the Z80's RAM and all its writes, counted for the loops it waits in (mdApuRunFast).
static u32 farReads, writes;

// A round of a loop the Z80 waits in, as it went (mdApuRunFast): the Z80 before each of its instructions
// and how many clocks into the round that was, and the bytes of its RAM it read (code and data).
#define ROUND_STEPS 24
#define ROUND_BYTES 32
static struct {
	bool on;  // being written down
	u8 steps, bytes;
	bool full;
	struct Z80 z80[ROUND_STEPS];
	u64 at[ROUND_STEPS];
	u16 address[ROUND_BYTES];
	u8 data[ROUND_BYTES];
} rec;
// The head of the last loop found going round the same way. Rounds are written down only from there, as
// writing them down from every loop's head costs where the loops do something.
static struct {
	bool on;
	u16 pc;
} proven;

// (out of line, so read() stays as small as it was where nothing is written down)
static __attribute__((noinline, cold)) void recRead(u16 address) {
	for (u8 n = 0; n < rec.bytes; ++n) {
		if (rec.address[n] == address) {
			return;
		}
	}
	if (rec.bytes == ROUND_BYTES) {
		rec.full = true;
		return;
	}
	rec.address[rec.bytes] = address;
	rec.data[rec.bytes++] = md.apu.ram[address];
}

static u8 read(u16 address) {
	if (address >= 0x2000) {
		farReads++;  // (past the RAM's first 8 KiB: its mirror too, to keep the test short)
	} else if (__builtin_expect(rec.on, 0)) {
		recRead(address);
	}
	if (address >= 0x8000) {
		return readExternal((u32) md.apu.bank << 15 | (address & 0x7fff));
	}
	if (address >= 0x7f00) {
		return readExternal(0xc00000 | (address & 0xff));
	}
	if (address <= 0x3fff) {
		return md.apu.ram[address & 0x1fff];  // $2000-3fff mirrors $0000-1fff
	}
	if (address <= 0x5fff) {
		opn2Sync();
		return ym2612ReadStatus(&md.opn2.chip);
	}
	return 0x00;
}

static void write(u16 address, u8 data) {
	writes++;
	if (address >= 0x7f00 && address <= 0x7fff) {
		writeExternal(0xc00000 | (address & 0xff), data);
	} else if (address >= 0x8000) {
		writeExternal((u32) md.apu.bank << 15 | (address & 0x7fff), data);
	} else if (address <= 0x3fff) {
		md.apu.ram[address & 0x1fff] = data;
	} else if (address <= 0x5fff) {
		opn2Sync();
		mdOpn2Write(address, data);
	} else if (address <= 0x60ff) {
		md.apu.bank = (u16) ((data & 1) << 8 | md.apu.bank >> 1);
	}
}

#define z80 md.apu.z80
#define Z80_STEP(clocks) step(clocks)
#define Z80_READ(address) read(address)
#define Z80_FETCH(address) read(address)
#define Z80_WRITE(address, data) write((address), (data))
#define Z80_IN(address) ((void) (address), 0xff)
#define Z80_OUT(address, data) ((void) (address), (void) (data))
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#include "../z80.inc"
#pragma GCC diagnostic pop
#undef z80

// The loop the Z80 was last left waiting in: a round of it as written down (rec), where in it the Z80
// stands, and how far R has moved on since. While the Z80 and the bytes the round reads are as they were
// left, it is still going round, and where it is at any clock is worked out instead of run.
static struct {
	bool on;
	u8 steps, bytes, pos;
	u8 rStep, rAdd;  // R's 7 bits: moved on each round, and since the round written down
	u64 round;  // (in the thread's clock, as at)
	struct Z80 z80[ROUND_STEPS];
	u64 at[ROUND_STEPS];
	u16 address[ROUND_BYTES];
	u8 data[ROUND_BYTES];
	struct Z80 left;
} idle;

static inline bool idleHolds(void) {
	// (A bus request since: the Z80 takes one more instruction before it stops, as it runs.)
	if (!idle.on || !md.apu.resLine || md.apu.busreqLatch || mdApuBusOwnerCPU() || md.apu.nmiLine || md.apu.intLine || memcmp(&idle.left, &md.apu.z80, sizeof(idle.left))) {
		return false;
	}
	for (u8 n = 0; n < idle.bytes; ++n) {
		if (md.apu.ram[idle.address[n]] != idle.data[n]) {
			return false;
		}
	}
	return true;
}

// The Z80 put where running would leave it: at the first instruction to start past the 68000's clock.
static void idleTo(void) {
	u64 head = md.apuThread.clock - idle.at[idle.pos];
	u64 d = md.cpuThread.clock - head;
	u64 k = d / idle.round;
	u64 rem = d - k * idle.round;
	u8 i = 0;
	while (i < idle.steps && idle.at[i] <= rem) {
		++i;
	}
	if (i == idle.steps) {
		++k, i = 0;
	}
	idle.rAdd = (u8) ((idle.rAdd + k * idle.rStep) & 0x7f);
	idle.pos = i;
	md.apu.z80 = idle.z80[i];
	u8 r = md.apu.z80.ir.byte.lo;
	md.apu.z80.ir.byte.lo = (u8) ((r & 0x80) | ((r + idle.rAdd) & 0x7f));
	md.apuThread.clock = head + k * idle.round + idle.at[i];
	md.apu.busreqLatch = mdApuBusOwnerCPU();
	idle.left = md.apu.z80;
}

// Until the Z80 is ahead of the 68000, as apu.c's apuMain does it one instruction at a time.
//
// Nothing else runs meanwhile: no interrupt comes and nothing else reaches its RAM. So a halt goes on to the
// end at once, and a loop back that goes round once to its head with every register as it was (but R),
// having written nothing and read only its RAM, goes round the same way to the end: where it stops is
// worked out from the round, written down as it went, without running it (idleTo); and so from call to
// call while it is left the same (idleHolds). Without the round written down (too long, or an interrupt
// line up), the rounds before the last are skipped, their clocks counted at once and R moved on as they
// move it.
void mdApuRunFast(void) {
	if (md.cpuThread.clock < md.apuThread.clock) {
		return;
	}
	if (idleHolds()) {
		idleTo();
		return;
	}
	idle.on = false;
	u8 active = md.active;
	md.active = MD_ACTIVE_APU;
	bool watching = false;
	u16 head = 0;
	u32 watchReads = 0, watchWrites = 0;
	u64 watchClock = 0;
	struct Z80 watched;
	rec.on = false;
	while (!(md.cpuThread.clock < md.apuThread.clock)) {
		if (!md.apu.resLine || md.apu.busreqLatch) {
			// Stalled until the 68000 lets go of the bus, which it can't before it runs again.
			step((u32) ((md.cpuThread.clock - md.apuThread.clock) / md.apuThread.scalar) + 1);
			break;
		}
		if (md.apu.nmiLine) {
			md.apu.nmiLine = 0;  // edge-sensitive
			z80Nmi();
		}
		if (md.apu.intLine) {
			z80Irq(0xff);  // level-sensitive
		}
		if (md.apu.z80.halt && !md.apu.intLine) {
			// (a clock at a time to the end, as z80Instruction does it)
			md.apu.z80.ei = md.apu.z80.p = 0;
			step((u32) ((md.cpuThread.clock - md.apuThread.clock) / md.apuThread.scalar) + 1);
			break;
		}
		u16 from = md.apu.z80.pc;
		if (__builtin_expect(rec.on, 0)) {
			if (rec.steps == ROUND_STEPS) {
				rec.full = true;
			} else {
				rec.z80[rec.steps] = md.apu.z80;
				rec.at[rec.steps++] = md.apuThread.clock - watchClock;
			}
		}
		z80Instruction();
		u16 to = md.apu.z80.pc;
		if (to > from || from - to > 32) {
			continue;
		}
		// Back to a loop's head (or a jump back to one).
		if (watching && to == head && farReads == watchReads && writes == watchWrites) {
			u8 r = md.apu.z80.ir.byte.lo, r0 = watched.ir.byte.lo;
			watched.ir.byte.lo = r;
			if (!memcmp(&watched, &md.apu.z80, sizeof(watched))) {
				u64 round = md.apuThread.clock - watchClock;
				proven.on = true, proven.pc = head;
				if (!rec.full && rec.steps && round && !md.apu.intLine) {
					// (the Z80 at the round's head again, R moved on by one round)
					idle.on = true;
					idle.steps = rec.steps, idle.bytes = rec.bytes, idle.pos = 0;
					idle.rStep = idle.rAdd = (u8) ((r - r0) & 0x7f);
					idle.round = round;
					memcpy(idle.z80, rec.z80, sizeof(rec.z80[0]) * rec.steps);
					memcpy(idle.at, rec.at, sizeof(rec.at[0]) * rec.steps);
					memcpy(idle.address, rec.address, sizeof(rec.address[0]) * rec.bytes);
					memcpy(idle.data, rec.data, rec.bytes);
					if (md.cpuThread.clock < md.apuThread.clock) {
						idle.left = md.apu.z80;  // (already past the 68000: left at the head)
					} else {
						idleTo();
					}
					break;
				}
				u64 rounds = round && md.cpuThread.clock > md.apuThread.clock ? (md.cpuThread.clock - md.apuThread.clock) / round : 0;
				if (rounds > 1) {
					md.apuThread.clock += (rounds - 1) * round;
					md.apu.z80.ir.byte.lo = (u8) ((r & 0x80) | ((r + (rounds - 1) * (u64) ((r - r0) & 0x7f)) & 0x7f));
				}
				watching = false;
				continue;
			}
		}
		watching = true;
		head = to;
		rec.on = proven.on && to == proven.pc, rec.full = false, rec.steps = rec.bytes = 0;
		watchReads = farReads, watchWrites = writes;
		watchClock = md.apuThread.clock;
		watched = md.apu.z80;
	}
	md.active = active;
}
