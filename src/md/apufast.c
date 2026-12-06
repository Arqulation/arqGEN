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

static u8 read(u16 address) {
	if (address >= 0x2000) {
		farReads++;  // (past the RAM's first 8 KiB: its mirror too, to keep the test short)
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

// Until the Z80 is ahead of the 68000, as apu.c's apuMain does it one instruction at a time.
//
// Nothing else runs meanwhile: no interrupt comes and nothing else reaches its RAM. So a halt goes on to the
// end at once, and a short loop back that goes round once to its head with every register as it was
// (but R), having written nothing and read only its RAM, goes round the same way to the end: the rounds
// before the last are skipped, their clocks counted at once and R moved on as they move it.
void mdApuRunFast(void) {
	u8 active = md.active;
	md.active = MD_ACTIVE_APU;
	bool watching = false;
	u16 head = 0;
	u32 watchReads = 0, watchWrites = 0;
	u64 watchClock = 0;
	struct Z80 watched;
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
		watchReads = farReads, watchWrites = writes;
		watchClock = md.apuThread.clock;
		watched = md.apu.z80;
	}
	md.active = active;
}
