/* Copyright (c) 2004-2025 ares team, Near et al
 * Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Ported from ares (ISC); see LICENSES/ISC-ares.txt. */
#include "md.h"

#include <stdlib.h>
#include <string.h>

// The Mega Drive's Z80, ares's (ares/md/apu).
//
// In ares it is a thread that hands over to the 68000 whenever its clock passes the 68000's, which can
// be anywhere in an instruction, and carries on from there later. Here it is run from the 68000's side
// and has to return instead. So an instruction that must stop is abandoned (a jump out), and run again
// from its start the next time: the Z80's registers are put back as they were, the things it had
// already done to the bus are skipped (reads give what they gave before, writes and clocks do
// nothing), and the one it stopped in goes on from where it stopped. Everything outside the Z80
// that the instruction looks at is looked at once, when it first gets there.

#define APU md.apu

// One clock step inside a bus event: the 68000 runs if it is now behind, and the Z80 goes on from
// "id" afterwards. As in ares, the bus request is latched once the Z80 has the turn again.
// (Fast stops only where the Z80 waits on the 68000's side, ids 2 and 3, and otherwise at the end of an
// instruction: see apuLoop.)
#define STEP(clocks, id) \
	md.apuThread.clock += md.apuThread.scalar * (clocks); \
	if (md.cpuThread.clock < md.apuThread.clock && (arq_genMode == MODE_EXACT || (id) == 2 || (id) == 3)) { \
		APU.stage = (id); \
		YIELD_JUMP(APU.yield); \
	} \
	/* fall through */ \
case (id): \
	APU.busreqLatch = mdApuBusOwnerCPU()

static inline bool replaying(void) {
	return APU.at < APU.done;
}

static inline void finish(void) {
	APU.stage = 0;
	APU.done++;
	APU.at++;
}

static inline void logValue(u8 value) {
	if (APU.logged >= sizeof(APU.log)) {
		abort();
	}
	APU.log[APU.logged++] = value;
	APU.logAt++;
}

// Something outside the Z80 it decides on: seen when first reached, and the same when run again.
static inline bool observe(bool value, bool* fresh) {
	if (APU.logAt < APU.logged) {
		*fresh = false;
		return APU.log[APU.logAt++];
	}
	*fresh = true;
	logValue(value);
	return value;
}

// Balanced: the YM2612 is behind the Z80 that reaches it.
static inline void opn2Sync(void) {
	u64 due = arq_genMode != MODE_EXACT ? md.apuThread.clock : mdSoundDue;
	if (arq_genMode != MODE_EXACT && md.active == MD_ACTIVE_APU && md.opn2Thread.clock < due) {
		mdOpn2RunTo(due);
	}
}

static void eventStep(u32 clocks) {
	if (replaying()) {
		APU.at++;
		return;
	}
	switch (APU.stage) {
	case 0:
		STEP(clocks, 1);
	}
	finish();
}

// The 68000's side of the bus, at bank << 15 or the VDP's ports.
static inline bool external(u16 address, u32* to) {
	if (address >= 0x7f00 && address <= 0x7fff) {
		*to = 0xc00000 | (address & 0xff);
		return true;
	}
	if (address >= 0x8000) {
		*to = (u32) APU.bank << 15 | (address & 0x7fff);
		return true;
	}
	return false;
}

static inline bool vdpDataPort(u32 address) {
	return address >= 0xc00000 && address <= 0xc0001f && !(address & 0x1c);
}

static u8 readExternal(u32 address) {
	u8 data = 0xff;
	u16 word;
	int clocks;
	switch (APU.stage) {
	case 0:
		STEP(3, 1);  // roughly the Z80's delay
		while (md.bus.acquired) {
			STEP(1, 2);
		}
		md.cpu.state.stolenMcycles += 68;  // roughly the 68000's: 68 master clocks, 9.7 of its cycles
		md.bus.acquired |= MD_BUS_APU;
		if (address <= 0x9fffff || (address >= 0xa10000 && address <= 0xa1ffff) || (address >= 0xc00000 && address <= 0xc000ff)) {
			if (vdpDataPort(address)) {
				mdVdpReadDataBegin();
				while (!mdVdpPrefetchFull()) {
					STEP(1, 3);
				}
				word = mdVdpReadDataEnd();
			} else {
				clocks = mdBusRefreshBegin(address);
				if (clocks) {
					STEP((u32) clocks, 4);
					mdBusRefreshEnd(address);
				}
				word = address & 1 ? mdBusAccessRead(0, 1, address & ~1u, 0x00) : mdBusAccessRead(1, 0, address & ~1u, 0x00);
			}
			data = (u8) (address & 1 ? word : word >> 8);
		}
		md.bus.acquired &= ~(u32) MD_BUS_APU;
	}
	return data;
}

static void writeExternal(u32 address, u8 data) {
	u16 word = (u16) (data << 8 | data);
	int clocks;
	switch (APU.stage) {
	case 0:
		STEP(3, 1);
		while (md.bus.acquired) {
			STEP(1, 2);
		}
		md.cpu.state.stolenMcycles += 68;
		md.bus.acquired |= MD_BUS_APU;
		if (address <= 0x9fffff || (address >= 0xa10000 && address <= 0xa1ffff) || (address >= 0xc00000 && address <= 0xc000ff) || address >= 0xe00000) {
			if (vdpDataPort(address)) {
				mdVdpWriteDataBegin();
				if (mdVdpFifoFull()) {
					md.bus.acquired |= MD_BUS_VDPFIFO;
					while (mdVdpFifoFull()) {
						STEP(1, 3);
					}
					md.bus.acquired &= ~(u32) MD_BUS_VDPFIFO;
				}
				mdVdpWriteDataEnd(word);
			} else {
				clocks = mdBusRefreshBegin(address);
				if (clocks) {
					STEP((u32) clocks, 4);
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
}

static u8 eventRead(u16 address) {
	if (replaying()) {
		APU.at++;
		return APU.log[APU.logAt++];
	}
	u8 data = 0x00;
	u32 to;
	if (external(address, &to)) {
		data = readExternal(to);
	} else if (address <= 0x3fff) {
		data = APU.ram[address & 0x1fff];  // $2000-3fff mirrors $0000-1fff
	} else if (address <= 0x5fff) {
		opn2Sync();
		data = ym2612ReadStatus(&md.opn2.chip);
	}
	finish();
	logValue(data);
	return data;
}

static void opn2Write(u16 address, u8 data) {
	opn2Sync();
	mdOpn2Write(address, data);
}

static void eventWrite(u16 address, u8 data) {
	if (replaying()) {
		APU.at++;
		return;
	}
	u32 to;
	if (external(address, &to)) {
		writeExternal(to, data);
	} else if (address <= 0x3fff) {
		APU.ram[address & 0x1fff] = data;
	} else if (address <= 0x5fff) {
		opn2Write(address, data);
	} else if (address <= 0x60ff) {
		APU.bank = (u16) ((data & 1) << 8 | APU.bank >> 1);
	}
	finish();
}

// For the 68000 while it holds the Z80's bus. (Through $7f00-7fff ares would wait for itself for ever.)
u8 mdApuRead(u16 address) {
	if (address <= 0x3fff) {
		return APU.ram[address & 0x1fff];
	}
	if (address <= 0x5fff) {
		return ym2612ReadStatus(&md.opn2.chip);
	}
	return address >= 0x7f00 ? 0xff : 0x00;
}

void mdApuWrite(u16 address, u8 data) {
	if (address <= 0x3fff) {
		APU.ram[address & 0x1fff] = data;
	} else if (address <= 0x5fff) {
		opn2Write(address, data);
	} else if (address <= 0x60ff) {
		APU.bank = (u16) ((data & 1) << 8 | APU.bank >> 1);
	}
}

static void opn2Power(void) {
	if (mdRenderFm()) {
		mdRenderFmPower();  // (the thread's chip too, in its turn)
	}
	ym2612Power(&md.opn2.chip);
	md.opn2.stepped = false;
}

// Everything below this is the Z80 itself, whose short names (A, B, C ...) would get in the way above.
#define z80 md.apu.z80
#define Z80_STEP(clocks) eventStep(clocks)
#define Z80_READ(address) eventRead(address)
#define Z80_FETCH(address) eventRead(address)
#define Z80_WRITE(address, data) eventWrite((address), (data))
#define Z80_IN(address) ((void) (address), 0xff)
#define Z80_OUT(address, data) ((void) (address), (void) (data))
#include "../z80.inc"
#undef z80

// After a state is loaded: the Z80, and the one it goes back to while an instruction is under way.
// An instruction under way keeps its bus events and the values it logged (replayed from log when it
// is run again). No instruction comes near 32 of either, and log holds 64: a state with more is put back
// to the instruction's start, to be run afresh; the event and log entry it is at are kept to them.
void mdApuLoaded(void) {
	if (md.apu.done > 32 || md.apu.logged > 32) {
		md.apu.z80 = md.apu.start;
		md.apu.running = false;
		md.apu.done = md.apu.at = md.apu.stage = md.apu.logged = md.apu.logAt = 0;
	}
	md.apu.at = md.apu.at < md.apu.done ? md.apu.at : md.apu.done;
	md.apu.logAt = md.apu.logAt < md.apu.logged ? md.apu.logAt : md.apu.logged;
	struct Z80 now = md.apu.z80;
	md.apu.z80 = md.apu.start;
	z80Loaded();
	md.apu.start = md.apu.z80;
	md.apu.z80 = now;
	z80Loaded();
}

static void apuMain(void) {
	bool fresh;
	// Stalled until the 68000 lets go of the bus.
	if (observe(!md.apu.resLine || md.apu.busreqLatch, &fresh)) {
		// Nothing frees it before the 68000 runs again: every clock up to the one past the 68000's at once.
		u64 behind = md.cpuThread.clock >= md.apuThread.clock ? md.cpuThread.clock - md.apuThread.clock : 0;
		eventStep(fresh ? (u32) (behind / md.apuThread.scalar) + 1 : 1);
		return;
	}
	if (observe(md.apu.nmiLine, &fresh)) {
		if (fresh) {
			md.apu.nmiLine = 0;  // edge-sensitive
		}
		z80Nmi();
	}
	if (observe(md.apu.intLine, &fresh)) {
		z80Irq(0xff);  // level-sensitive
	}
	z80Instruction();
}

// Until the Z80 is ahead of the 68000.
static NOINLINE void apuLoop(void) {
	while (true) {
		if (arq_genMode != MODE_EXACT && !md.apu.running && md.cpuThread.clock < md.apuThread.clock) {
			return;
		}
		if (md.apu.running) {
			md.apu.z80 = md.apu.start;
		} else {
			md.apu.start = md.apu.z80;
			md.apu.running = true;
			md.apu.done = 0;
			md.apu.stage = 0;
			md.apu.logged = 0;
		}
		md.apu.at = 0;
		md.apu.logAt = 0;
		apuMain();
		md.apu.running = false;
		if (md.bus.acquired & MD_BUS_APU) {
			// Let go of within the instruction that took it, but for one a damaged state had it halfway through.
			md.bus.acquired &= ~(u32) (MD_BUS_APU | MD_BUS_VDPFIFO);
		}
	}
}

void mdApuRun(void) {
	md.active = MD_ACTIVE_APU;
	if (!YIELD_SET(md.apu.yield)) {
		apuLoop();
	}
	md.active = MD_ACTIVE_CPU;
}

static void restart(void) {
	z80Reset();
	md.apu.running = false;
	md.apu.nmiLine = 0;
	md.apu.intLine = 0;
	md.apu.busreqLatch = md.apu.busreqLine;
	opn2Power();
}

void mdApuSetRES(unsigned line) {
	if (!md.apu.resLine && line) {
		restart();
	}
	md.apu.resLine = (u8) line;
}

void mdApuPower(bool reset) {
	z80Power(MOSFET_NMOS);
	threadFrequency(&md.apuThread, md.frequency / 15.0);
	md.apu.running = false;
	if (!reset) {
		z80Power(MOSFET_NMOS);
		memset(md.apu.ram, 0xff, sizeof(md.apu.ram));
		md.apu.resLine = 0;
		md.apu.busreqLine = 0;
		md.apu.busreqLatch = 0;
	} else {
		z80Reset();
	}
	md.apu.nmiLine = 0;
	md.apu.intLine = 0;
	md.apu.bank = 0;
	opn2Power();
	threadFrequency(&md.opn2Thread, md.frequency / 7.0);
}
