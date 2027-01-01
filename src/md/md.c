/* Copyright (c) 2004-2025 ares team, Near et al
 * Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Ported from ares (ISC); see LICENSES/ISC-ares.txt. */
#include "md.h"
#include "crc32.h"

#include "c2.h"
#include "m32x.h"
#include "mcd.h"

#include "sha256.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

// Sega Mega Drive: the system, its bus, the 68000, the cartridge and the pads (ares/md).

struct Md md;

static u8 tmssRomBytes[2048];
static bool tmssRom;

static bool tmss;

void mdSetTmss(bool on) {
	tmss = on;
}

void mdSetTmssRom(const u8* rom) {
	tmssRom = rom != NULL;
	if (rom) {
		memcpy(tmssRomBytes, rom, sizeof(tmssRomBytes));
	}
}

// The YM2612 up to a clock (the 68000's, or in Balanced the Z80's when it reaches the chip): its clocks
// first, then the sample once that clock has caught up with them.
void mdOpn2RunTo(u64 until) {
	while (true) {
		if (!md.opn2.stepped) {
			md.opn2Thread.clock += md.opn2Thread.scalar * 144;
			md.opn2.stepped = true;
			if (until < md.opn2Thread.clock) {
				return;
			}
		}
		md.opn2.stepped = false;
		if (mdRenderFm()) {
			mdRenderFmSample();  // (first: the thread's chip may start as a copy of this one)
			ym2612Timers(&md.opn2.chip);
			continue;
		}
		i16 out[2];
		ym2612Clock(&md.opn2.chip, out);
		if (md.opn2Sample) {
			md.opn2Sample(out[0] / 32768.0, out[1] / 32768.0);
		}
	}
}

void mdOpn2Write(u16 address, u8 data) {
	if (mdRenderFm()) {
		mdRenderFmWrite(address, data);  // (first, as for a sample)
	}
	switch (address & 3) {
	case 0:
		ym2612WriteAddress(&md.opn2.chip, data);
		break;
	case 2:
		ym2612WriteAddress(&md.opn2.chip, (u16) (1 << 8 | data));
		break;
	default:
		ym2612WriteData(&md.opn2.chip, data);
		break;
	}
}

// A six-button pad's timer: a microsecond at a time. The mouse's: half a microsecond, after which it moves
// on to the next nibble (10 us after the game's clock) and answers it (14 us).
static void padRun(int n) {
	struct MdPort* port = &md.ports[n];
	if (port->device != MD_PAD_MOUSE) {
		// (the pad's microseconds all at once: only its timer counts down)
		struct Thread* t = &md.padThread[n];
		// (Exact syncs after every instruction: a gap of a step or two counted, not divided)
		u64 gap = md.cpuThread.clock - t->clock;
		u64 s = t->scalar;
		u64 steps = gap < 4 * s ? 1 + (gap >= s) + (gap >= 2 * s) + (gap >= 3 * s) : gap / s + 1;
		if (port->timeout) {
			if (steps >= port->timeout) {
				port->timeout = 0;
				port->counter = 0;
			} else {
				port->timeout -= (u32) steps;
			}
		}
		t->clock += steps * t->scalar;
		return;
	}
	do {
		if (port->device == MD_PAD_MOUSE) {
			if (port->timeout) {
				port->timeout--;
				if (port->timeout == 20 && ++port->index > 9) {
					port->index = 1;
				}
				if (port->timeout == 0) {
					port->tl = port->tr;
				}
			}
		} else if (port->timeout) {
			if (!--port->timeout) {
				port->counter = 0;
			}
		}
		md.padThread[n].clock += md.padThread[n].scalar;
	} while (!(md.cpuThread.clock < md.padThread[n].clock));
}

// The Mega Mouse (ares/md/controller/mega-mouse): with TH high it sends a constant; with TH low, the
// nibble the game has clocked it to with TR, answering on TL.
static u8 mouseRead(const struct MdPort* port) {
	return (u8) ((port->th ? port->status[0] : port->status[port->index]) | port->tl << 4);
}

static void mouseWrite(struct MdPort* port, unsigned n, u8 data) {
	if (port->tr == BIT(data, 5) && port->th == BIT(data, 6)) {
		return;
	}
	if (!BIT(data, 6) && port->th) {
		// TH falling: what it holds and how far it moved, from the second nibble on.
		port->index = 1;
		u32 held = md.pads[n];
		port->status[5] = (u8) ((held & MD_MOUSE_LEFT ? 1 : 0) | (held & MD_MOUSE_RIGHT ? 2 : 0) | (held & MD_MOUSE_MIDDLE ? 4 : 0) | (held & MD_MOUSE_START ? 8 : 0));
		i32 x = md.mouseX[n], y = -md.mouseY[n];
		x = (i16) x, y = (i16) y;
		x = x > 255 ? 255 : x < -255 ? -255 : x;
		y = y > 255 ? 255 : y < -255 ? -255 : y;
		port->status[4] = (u8) (BIT(x, 8) | BIT(y, 8) << 1);
		port->status[6] = (u8) BITS(x, 4, 7);
		port->status[7] = (u8) BITS(x, 0, 3);
		port->status[8] = (u8) BITS(y, 4, 7);
		port->status[9] = (u8) BITS(y, 0, 3);
	}
	port->tr = BIT(data, 5);
	if (port->tr != port->tl) {
		port->timeout = 28;
	}
	port->th = BIT(data, 6);
}

static NOINLINE void megasdStep(u32 clocks) {
	md.megasd.counter += clocks;
	while (md.megasd.counter >= md.frequency / 7.0 / 44100.0) {
		md.megasd.counter -= md.frequency / 7.0 / 44100.0;
		mdMegasdSample();
	}
}

u32 mdCpuDivider(void) {
	return mdC2 ? 6 : 7;
}

static inline void cpuStep(u32 clocks) {
	if (md.cpu.state.stolenMcycles >= 7) {
		int const divider = (int) mdCpuDivider();
		clocks += (u32) (md.cpu.state.stolenMcycles / divider);
		md.cpu.state.stolenMcycles %= divider;
	}
	// (Kept as two stores: GCC would pair them in one 8-byte load and store, which stalls on the 4-byte
	// stores the bus makes to them.)
	int external = md.cpu.refresh.external + (int) clocks;
	md.cpu.refresh.ram += (int) clocks;
	__asm__("" : "+r"(external));
	md.cpu.refresh.external = external;
	md.cpuThread.clock += md.cpuThread.scalar * clocks;
	md.cpu.cyclesUntilFullSync -= (int) clocks;
	if (md.megasd.disc) {
		megasdStep(clocks);
	}
	if (mdC2) {
		md.cpu.refresh.ram = md.cpu.refresh.external = 0;  // (its memories are static: none waits for a refresh)
	}
}

// Balanced: the clock before which the 68000 runs on alone (0: it doesn't). Not in a state.
static u64 catchAt;
// Whether an interrupt may come with that event: no recompiled block is to run on past it (jit68Block).
static bool irqNear;
// Balanced and Fast: whether readPages (below) are made for what the cartridge maps now.
static bool pagesMade;
// Balanced and Fast: the clocks the 68000 has taken that the rest hasn't been told of yet (cpuPay).
static u32 owed;

// The parts behind the 68000 catch up with it, in ares's order.
#ifndef SYNC32X
#define SYNC32X 1024
#endif
static void catchUp(void) {
	if (md.apuThread.clock < md.cpuThread.clock) {
		if (arq_genMode != MODE_EXACT && !md.apu.running && !md.bus.acquired) {
			mdApuRunFast();
		} else {
			mdApuRun();
		}
	}
	if (md.cart.board == MD_BOARD_SVP) {
		mdSvpUntil = md.cpuThread.clock;  // (run when something would see it: mdSvpSync)
	}
	if (md.opn2Thread.clock < md.cpuThread.clock) {
		mdOpn2RunTo(md.cpuThread.clock);
		if (mdC2) {
			c2Irq();
		}
	}
	// Balanced and Fast pay for a DMA at once, many lines of it. The SH-2s and the VDP go through those event
	// by event: run to its end first, the SH-2s would find each line's interrupt come and gone.
	if (md.mega32X && arq_genMode != MODE_EXACT) {
		while (md.vdpHorizon > md.vdpThread.clock && md.cpuThread.clock > md.vdpHorizon + 100 * md.cpuThread.scalar) {
			md.vdpDue = md.vdpUntil = md.vdpHorizon;
			m32xSyncTo(md.vdpHorizon);
			mdVdpRun();
		}
	}
	md.vdpDue = md.cpuThread.clock;
	if (md.vdpThread.clock < md.cpuThread.clock && md.cpuThread.clock > md.vdpHorizon) {
		if (md.mega32X && arq_genMode != MODE_EXACT) {
			m32xSync();  // (Balanced and Fast: the SH-2s up to the VDP's event, before its interrupts reach them)
		}
		md.vdpUntil = md.cpuThread.clock;
		mdVdpRun();
	}
	// The Mega CD's sub 68000 keeps step with this one whatever else is there: the two pass commands through
	// flags each must see the other change within a few instructions (and a 32X's coarser sync, below, let
	// a disc's first program take a stale answer for a new one).
	if (md.megaCD && mcd.thread.clock < md.cpuThread.clock) {
		mcdRun();
	}
	if (md.cpu.cyclesUntilFullSync <= 0) {
		// (Fast syncs the 32X's SH-2s more coarsely, and before the 68000 reaches the 32X: mdBusRead.)
		md.cpu.cyclesUntilFullSync = arq_genMode != MODE_EXACT && md.mega32X ? SYNC32X : md.cpu.minCyclesBetweenSyncs;
		for (int n = 0; n < 2; ++n) {
			if ((md.ports[n].device == MD_PAD_FIGHTING || md.ports[n].device == MD_PAD_MOUSE) && md.padThread[n].clock < md.cpuThread.clock) {
				padRun(n);
			}
		}
		if (md.mega32X) {
			m32xSync();
		}
		if (md.psgThread.clock < md.cpuThread.clock) {
			mdPsgRunTo(md.cpuThread.clock);
		}
		if (mdPico) {
			picoRunTo(md.cpuThread.clock);
		}
		if (mdC2) {
			c2RunTo(md.cpuThread.clock);
		}
	}
	// Balanced: nothing else is seen by the 68000 before the VDP's next line event but through the bus, and
// the Z80 (cpuWait).
	catchAt = arq_genMode != MODE_EXACT ? md.vdpHorizon : 0;
	if (mdC2 && catchAt) {
		u64 const timer = c2TimerClock();  // (an interrupt there)
		catchAt = timer < catchAt ? timer : catchAt;
	}
	irqNear = arq_genMode != MODE_EXACT && mdVdpIrqNear();
}

// The 68000's clock moved on, and the parts behind it catch up.
// Balanced: the Z80 still keeps step with the 68000 (its bus cycles take the 68000's), and the sound chips
// it reaches are brought to where the 68000 was at its wait before, as in Exact. Fast: the Z80 catches up
// with the rest, and the chips are brought to its own clock (apu.c).
u64 mdSoundDue;
static u64 waited;  // the 68000's clock at its last wait

// Set by an access past RAM and a plain cartridge, and when the rest of the console catches up: compiled
// code leaves after the instruction (an event or an interrupt may be due). And the clocks the recompiler's
// linked blocks may still run on for before the next event (m68kjit.inc), less what is paid meanwhile.
static u8 jit68Stop;
static u32 jit68Limit;
// Fast: it stays after such an access that brought neither (jit68Access). Set as the blocks are entered.
static bool jit68Stays;
enum { JIT68_WHOLE = 512 };  // (m68kjit.inc's JIT68_LINKED)

static NOINLINE void cpuCatchUp(u64 before) {
	mdSoundDue = before;
	jit68Stop = 1;
	catchUp();
}

static inline void cpuWait(u32 clocks) {
	u64 before = waited;
	cpuStep(clocks);
	waited = md.cpuThread.clock;
	if (md.cpuThread.clock >= catchAt) {
		cpuCatchUp(before);
	}
}

// Balanced and Fast: the 68000's idle and bus clocks kept count of, and handed on at once before it
// reaches anything outside its RAM and ROM, and after each instruction.
static inline void cpuOwe(u32 clocks, bool wait) {
	if (arq_genMode != MODE_EXACT) {
		owed += clocks;
	} else if (wait) {
		cpuWait(clocks);
	} else {
		cpuStep(clocks);
	}
}

// The memory refreshes compiled code waits for. The RAM's comes every 132 clocks and the cartridge's (below
// $800000) every 128, and a word fetched in the last 19 or 7 of them waits up to 3 or 2 clocks, as the
// interpreter's fetches do (ramRefresh, cpuReadSlow). Code with a longer gap between two fetches there, or a
// loop in step with it, misses it and goes on. So the compiled code says when it last fetched: bit n of
// fetched for a word read (its 4 clocks over) 2n clocks before the clocks owed so far. A refresh is looked at
// once it has begun, before the clocks are paid; one still to be met stays in the count for the code after.
static u8 jit68Refresh;  // what the code running comes from: 1 the RAM, 2 below $800000, 0 neither
// The same for the words the instruction reads and writes, all reached at its end (spots), and the first's
// address. Compiled code names the two by where they are in a table (jit68NoteOf), 0 once looked at.
enum { JIT68_NOTES = 0xf000 };
static struct { u32 fetched, spots; } jit68Notes[JIT68_NOTES];
static u32 jit68Note, jit68SpotsAt;

static u8 jit68RefreshAt(u32 address) {
	address &= 0xffffff;
	return address >= 0xe00000 ? 1 : address < 0x800000 ? 2 : 0;
}

// (Out of line: cpuPay is in every way to memory, and a small processor's instruction cache is soon full.)
static NOINLINE void jit68Refreshes(void) {
	u32 const spots = jit68Notes[jit68Note].spots;
	u8 const where = spots ? jit68RefreshAt(jit68SpotsAt) : 0;
	// What the code comes from, then the other. A count is left below its period, so cpuPay seldom comes here.
	for (int n = 0; n < 2; n++) {
		u8 const of = n ? 3 - jit68Refresh : jit68Refresh;
		bool const ram = of == 1;
		int* count = ram ? &md.cpu.refresh.ram : &md.cpu.refresh.external;
		int const every = ram ? 132 : 128, from = ram ? 113 : 121;
		int at = *count + (int) owed;
		if (at < from) {
			continue;
		}
		u32 const begun = (n ? 0 : jit68Notes[jit68Note].fetched) | (where == of ? spots : 0);
		do {
			int const began = at - from, ended = at - (every - 1);  // (both so many clocks ago)
			int met;
			if (ended >= 64) {
				met = !n || begun >> 30 ? ended : -1;  // (further back than is known: a fetch comes every few clocks)
			} else {
				// (the first word read since it began, if that was before it ended)
				u32 since = began < 62 ? begun & ((2u << (began >> 1)) - 1) : begun;
				met = since ? 2 * (31 - __builtin_clz(since)) : -1;
				met = met >= ended ? met : -1;
			}
			if (met >= 0) {
				int const left = every - (at - met), most = ram ? 3 : 2, wait = left < most ? left : most;
				owed += (u32) wait;
				at = ram ? met : at + wait - every;
			} else if (ended > 0) {
				at -= every;
			} else {
				break;
			}
		} while (at >= from);
		*count = at - (int) owed;
	}
}

static inline void cpuPay(void) {
	if (jit68Refresh) {
		// (no refresh has begun: none to look for)
		if (md.cpu.refresh.ram + (int) owed >= 113 || md.cpu.refresh.external + (int) owed >= 121) {
			jit68Refreshes();
		}
		jit68Note = 0;
	}
	if (owed) {
		u32 clocks = owed;
		owed = 0;
		jit68Limit = jit68Limit > clocks ? jit68Limit - clocks : 0;  // (owed counts from 0 again)
		cpuWait(clocks);
	}
}

void mdCpuWait(u32 clocks) {
	cpuPay();
	cpuWait(clocks);
}

// The VDP has to keep step again (something reached it): so does everything else.
void mdCatchNow(void) {
	catchAt = 0;
}

// Every clock was put back at a frame's end.
void mdClocksReduced(u64 reduce) {
	catchAt = 0;
	waited = waited >= reduce ? waited - reduce : 0;
	mdSoundDue = mdSoundDue >= reduce ? mdSoundDue - reduce : 0;
	if (md.mega32X) {
		m32xClocksReduced(reduce);
	}
}

// The cartridge: ares's Standard board (save RAM or a serial EEPROM, and the Sega mapper's banks), the
// J-Cart on top of it, and Realtec's.

static u16 realtecRead(u32 address, u16 data) {
	const struct MdCart* c = &md.cart;
	if (c->realtec.enable) {
		address = (address & ((0x20000u << c->realtec.size) - 1)) + c->realtec.bank * (0x20000u << c->realtec.size);
	} else {
		address = (address & 0x1fff) + 0x7e000;
	}
	return address >> 1 < c->romSize ? c->rom[address >> 1 & c->romMask] : data;
}

static void realtecWrite(unsigned upper, u32 address, u16 data) {
	struct MdCart* c = &md.cart;
	if (address == 0x400000 && upper) {
		c->realtec.bank = (u8) ((c->realtec.bank & 3) | BITS(data, 9, 10) << 2);
		c->realtec.enable = BIT(data, 8);
	}
	if (address == 0x402000 && upper) {
		c->realtec.size = BITS(data, 9, 10);
	}
	if (address == 0x404000 && upper) {
		c->realtec.bank = (u8) ((c->realtec.bank & 12) | BITS(data, 9, 10));
	}
}

// The T-5740 board's SPI EEPROM, an M95320 (4 KiB, 32-byte pages) as its datasheet has it, on $a13009's
// bits: 0 the data in, 1 the clock, 2 hold (low holds it), 3 select (low selects it); the data out is
// bit 0 of a read in $a130xx. A bit is taken on the clock's rise and given on its fall, highest first;
// a write's page is kept until select goes high, then written, and the write latch cleared.
enum { SPI_OPCODE, SPI_ADDRESS_HIGH, SPI_ADDRESS_LOW, SPI_READ, SPI_WRITE, SPI_STATUS, SPI_STATUS_WRITE, SPI_IGNORE };
#define SPI_SIZE 4096

static void spiByte(struct MdCart* c, u8 byte) {
	switch (c->spi.state) {
	case SPI_OPCODE:
		c->spi.opcode = byte;
		if (byte == 0x06) {
			c->spi.status |= 2;  // WREN
		} else if (byte == 0x04) {
			c->spi.status &= (u8) ~2;  // WRDI
		} else if (byte == 0x05) {
			c->spi.state = SPI_STATUS;
			c->spi.outByte = c->spi.status;
			c->spi.outBits = 0;
			return;
		} else if (byte == 0x01) {
			c->spi.state = SPI_STATUS_WRITE;
			return;
		} else if (byte == 0x03 || byte == 0x02) {
			c->spi.state = SPI_ADDRESS_HIGH;
			return;
		}
		c->spi.state = SPI_IGNORE;
		return;
	case SPI_ADDRESS_HIGH:
		c->spi.address = (u16) (byte << 8);
		c->spi.state = SPI_ADDRESS_LOW;
		return;
	case SPI_ADDRESS_LOW:
		c->spi.address = (u16) ((c->spi.address | byte) & (SPI_SIZE - 1));
		if (c->spi.opcode == 0x03) {
			c->spi.state = SPI_READ;
			c->spi.outByte = c->ram[c->spi.address];
			c->spi.outBits = 0;
		} else {
			c->spi.state = (c->spi.status & 2) ? SPI_WRITE : SPI_IGNORE;
			c->spi.pageCount = 0;
		}
		return;
	case SPI_WRITE:
		// Up to a page, wrapping within it
		c->spi.page[(c->spi.address + c->spi.pageCount) & 31] = byte;
		c->spi.pageCount = (u8) (c->spi.pageCount < 32 ? c->spi.pageCount + 1 : 32);
		return;
	case SPI_STATUS_WRITE:
		if (c->spi.status & 2) {
			c->spi.status = (u8) ((c->spi.status & 3) | (byte & 0x8c));
		}
		c->spi.state = SPI_IGNORE;
		return;
	default:
		return;
	}
}

static void spiWrite(struct MdCart* c, u8 data) {
	u8 const select = BIT(data, 3), clock = BIT(data, 1), hold = BIT(data, 2);
	if (select && !c->spi.select) {
		// Deselected: a write's page written, and the latch cleared
		if (c->spi.state == SPI_WRITE && c->spi.pageCount) {
			u16 base = c->spi.address & (u16) ~31;
			for (u8 n = 0; n < c->spi.pageCount; ++n) {
				u16 at = (u16) (base | ((c->spi.address + n) & 31));
				c->ram[at] = c->spi.page[(c->spi.address + n) & 31];
			}
		}
		if (c->spi.state == SPI_WRITE || (c->spi.opcode == 0x01 && c->spi.state != SPI_STATUS_WRITE)) {
			c->spi.status &= (u8) ~2;
		}
		c->spi.state = SPI_OPCODE;
		c->spi.inBits = 0;
		c->spi.out = 1;
	}
	if (!select && c->spi.select) {
		c->spi.state = SPI_OPCODE;
		c->spi.inBits = 0;
	}
	if (!select && hold && c->spi.hold) {
		if (clock && !c->spi.clock) {
			c->spi.in = (u8) (c->spi.in << 1 | BIT(data, 0));
			if (++c->spi.inBits == 8) {
				c->spi.inBits = 0;
				spiByte(c, c->spi.in);
			}
		} else if (!clock && c->spi.clock && (c->spi.state == SPI_READ || c->spi.state == SPI_STATUS)) {
			c->spi.out = BIT(c->spi.outByte, 7 - c->spi.outBits);
			if (++c->spi.outBits == 8) {
				c->spi.outBits = 0;
				if (c->spi.state == SPI_READ) {
					c->spi.address = (u16) ((c->spi.address + 1) & (SPI_SIZE - 1));
					c->spi.outByte = c->ram[c->spi.address];
				} else {
					c->spi.outByte = c->spi.status;
				}
			}
		}
	}
	c->spi.select = select;
	c->spi.clock = clock;
	c->spi.hold = hold;
}

static u16 cartRead(unsigned upper, unsigned lower, u32 address, u16 data) {
	const struct MdCart* c = &md.cart;
	if (c->board == MD_BOARD_T5740 && (address & 0xffff00) == 0x018100 && !(upper && lower)) {
		// A byte read here at power on finds the first 32 KiB mirrored, which the game looks for
		return c->rom[(address & 0x7fff) >> 1];
	}
	if (c->replayRom && !c->replayGame && address < 0x10000) {
		return c->replayRom[address >> 1 & 0x3fff];
	}
	if (c->board == MD_BOARD_REALTEC) {
		return realtecRead(address, data);
	}
	if (c->board == MD_BOARD_SVP) {
		return mdSvpRead(address, data);
	}
	if (md.megasd.open && address >= 0x03f7f6 && address <= 0x03ffff) {
		return mdMegasdRead(address, data);
	}
	if (c->board == MD_BOARD_JCART && address >= 0x380000) {
		// The J-Cart's two ports, with nothing plugged in.
		data = (u16) ((data & 0x8080) | 0x3f3f | c->jcartSelect << 6);
	}
	if (address >= 0x400000) {
		if (address >= c->romSize * 2) {
			return data;
		}
		return c->rom[address >> 1 & c->romMask];
	}
	u32 bank = c->romBank[address >> 19];
	if (address >= c->sramAddr && address < c->sramAddr + c->sramSize) {
		if (c->ramMode && (c->ramEnable || bank > 0x3f)) {
			u32 at = address >> 1 & c->ramMask;
			if (c->ramMode == 1) {
				return (u16) (c->ram[at * 2] << 8 | c->ram[at * 2 + 1]);
			}
			return (u16) (c->ram[at] * 0x0101);
		}
		if (c->m24c && (c->eepromEnable || bank > 0x3f)) {
			if ((upper && c->rsda >> 3 == 1) || (lower && c->rsda >> 3 == 0)) {
				data = (u16) ((data & ~(1u << c->rsda)) | (u32) m24cRead(c->m24c) << c->rsda);
			}
			return data;
		}
	}
	if (bank > 0x3f) {
		return data;
	}
	if (c->upmem && c->ramEnable && address >= 0x300000) {
		return c->upmem[address >> 1 & 0x1ffff];
	}
	u32 offset = bank << 19 | (address & 0x7ffff);
	if (offset >= c->romSize * 2) {
		return data;
	}
	return c->rom[offset >> 1 & c->romMask];
}

// The Action Replay's patches put into the game's ROM, or taken out (in reverse, for patches to one word).
static void replayPatch(bool on) {
	struct MdCart* c = &md.cart;
	if (on == c->replayPatched) {
		return;
	}
	for (int n = on ? 0 : 3; n >= 0 && n < 4; n += on ? 1 : -1) {
		u16* word = &c->rom[c->replayAddress[n] & c->romMask];
		if (on) {
			static const u8 data[4] = {0, 4, 7, 10};
			c->replayOld[n] = *word;
			*word = c->replayRegs[data[n]];
		} else {
			*word = c->replayOld[n];
		}
	}
	c->replayPatched = on;
}

static void replayWrite(u32 address, u16 data) {
	struct MdCart* c = &md.cart;
	if ((address & 0xffff) >> 1 > 12) {
		return;
	}
	c->replayRegs[(address & 0xffff) >> 1] = data;
	if (c->replayRegs[3] == 0xffff) {
		// the game started from the menu: the patches as they are now
		static const u8 low[4] = {1, 5, 8, 11};
		replayPatch(false);
		for (int n = 0; n < 4; ++n) {
			c->replayAddress[n] = c->replayRegs[low[n]] | (u32) (c->replayRegs[low[n] + 1] & 0x3f00) << 8;
		}
		replayPatch(c->replaySwitch);
		c->replayGame = 1;
	}
}

static void cartWrite(unsigned upper, unsigned lower, u32 address, u16 data) {
	struct MdCart* c = &md.cart;
	if (c->replayRom && address >= 0x10000 && address < 0x20000) {
		if (upper && lower) {
			replayWrite(address, data);
		}
		return;
	}
	if (c->board == MD_BOARD_REALTEC) {
		realtecWrite(upper, address, data);
		return;
	}
	if (c->board == MD_BOARD_SVP) {
		mdSvpWrite(upper, lower, address, data);
		return;
	}
	if (md.megasd.disc && mdMegasdWrite(upper, lower, address, data)) {
		return;
	}
	if (c->board == MD_BOARD_JCART && address >= 0x380000) {
		c->jcartSelect = BIT(data, 0);
	}
	if (address >= c->sramAddr && address < c->sramAddr + c->sramSize) {
		if (c->ramMode && c->ramWritable) {
			u32 at = address >> 1 & c->ramMask;
			if (c->ramMode == 1) {
				if (upper) {
					c->ram[at * 2] = (u8) (data >> 8);
				}
				if (lower) {
					c->ram[at * 2 + 1] = (u8) data;
				}
			} else if (c->ramMode == 2) {
				if (upper) {
					c->ram[at] = (u8) data;
				}
			} else if (lower) {
				c->ram[at] = (u8) data;
			}
			return;
		}
		if (c->m24c) {
			// The 32-megabit Acclaim mappers switch the EEPROM in with a word.
			if (c->wscl == 8 && upper && lower) {
				c->eepromEnable = !BIT(data, 0);
				return;
			}
			if (upper && c->wscl >> 3 == 1) {
				m24cSet(&c->m24c->clock, BIT(data, c->wscl));
			}
			if (upper && c->wsda >> 3 == 1) {
				m24cSet(&c->m24c->data, BIT(data, c->wsda));
			}
			if (lower && c->wscl >> 3 == 0) {
				m24cSet(&c->m24c->clock, BIT(data, c->wscl));
			}
			if (lower && c->wsda >> 3 == 0) {
				m24cSet(&c->m24c->data, BIT(data, c->wsda));
			}
			m24cWrite(c->m24c);
		}
	}
}

static void cartWriteIO(unsigned upper, unsigned lower, u32 address, u16 data) {
	(void) upper;
	struct MdCart* c = &md.cart;
	if (c->board == MD_BOARD_SVP) {
		mdSvpWriteIO(address, data);
		return;
	}
	if (c->board == MD_BOARD_REALTEC || !lower) {
		return;
	}
	if (c->board == MD_BOARD_T5740) {
		// Its registers by the address's low byte: $a13001 the mode, 03, 05 and 07 the banks at
		// $280000, $300000 and $380000 (of sixteen), 09 the EEPROM's pins. The game sets the mode's
		// bit 1 around each bank it chooses and clears it after; its attract demo then writes other
		// values to 03 and 05 many times a frame, which mustn't move the banks.
		u8 const reg = (u8) (address & 0xfe);
		if (reg == 0x00) {
			c->t5740Mode = (u8) data;
		} else if (reg >= 0x02 && reg <= 0x06 && BIT(c->t5740Mode, 1)) {
			c->romBank[5 + ((reg - 2) >> 1)] = data & 0x0f;
		} else if (reg == 0x08) {
			spiWrite(c, (u8) data);
		}
		return;
	}
	if (address == 0xa130f0) {
		c->ramEnable = BIT(data, 0);
		c->ramWritable = !BIT(data, 1);
	}
	if (address >= 0xa130f2 && address <= 0xa130fe && !(address & 1)) {
		c->romBank[(address - 0xa130f0) >> 1] = data & 0x3f;
	}
}

static void cartPower(void) {
	struct MdCart* c = &md.cart;
	if (c->board == MD_BOARD_REALTEC) {
		memset(&c->realtec, 0, sizeof(c->realtec));
		return;
	}
	if (c->board == MD_BOARD_SVP) {
		mdSvpPower();
		return;
	}
	for (u32 index = 0; index < 8; ++index) {
		c->romBank[index] = c->romSize * 2 > index << 19 ? (u8) index : 0x7f;
	}
	c->ramWritable = 1;
	c->eepromEnable = c->m24c && c->wscl != 8;
	memset(&c->spi, 0, sizeof(c->spi));
	c->spi.select = c->spi.hold = c->spi.out = 1;
	c->t5740Mode = 0;
	if (c->m24c) {
		m24cPower(c->m24c);
	}
}

u16 mdCartStandardRead(unsigned upper, unsigned lower, u32 address, u16 data) {
	return cartRead(upper, lower, address, data);
}

void mdCartStandardWrite(unsigned upper, unsigned lower, u32 address, u16 data) {
	cartWrite(upper, lower, address, data);
}

void mdCartHblank(bool line) {
	if (md.cart.board == MD_BOARD_SVP) {
		mdSvpHblank(line);
	}
	if (md.mega32X) {
		m32xHblank(line);
	}
}

void mdCartVblank(bool line) {
	if (md.mega32X) {
		m32xVblank(line);
	}
}

// The pads.

static void padPoll(struct MdPort* port, u32 held) {
	bool up = held & MD_UP, down = held & MD_DOWN, left = held & MD_LEFT, right = held & MD_RIGHT;
	if (!(up & down)) {
		port->yHold = 0, port->upLatch = up, port->downLatch = down;
	} else if (!port->yHold) {
		u8 swapped = port->upLatch;
		port->yHold = 1, port->upLatch = port->downLatch, port->downLatch = swapped;
	}
	if (!(left & right)) {
		port->xHold = 0, port->leftLatch = left, port->rightLatch = right;
	} else if (!port->xHold) {
		u8 swapped = port->leftLatch;
		port->xHold = 1, port->leftLatch = port->rightLatch, port->rightLatch = swapped;
	}
}

static u8 padRead(const struct MdPort* port, u32 held) {
	u8 data = 0;
	u8 const counter = port->device == MD_PAD_FIGHTING ? port->counter : 0;
	if (port->select == 0) {
		if (counter == 0 || counter == 1 || counter == 4) {
			data |= (u8) (port->upLatch << 0 | port->downLatch << 1 | 3 << 2);
		}
		if (counter == 2) {
			data |= 15;  // how a game tells there are six buttons
		}
		data |= (u8) (!!(held & MD_A) << 4 | !!(held & MD_START) << 5);
	} else {
		if (counter == 3) {
			data |= (u8) (!!(held & MD_Z) << 0 | !!(held & MD_Y) << 1 | !!(held & MD_X) << 2 | !!(held & MD_MODE) << 3);
		} else if (counter <= 4) {
			data |= (u8) (port->upLatch << 0 | port->downLatch << 1 | port->leftLatch << 2 | port->rightLatch << 3);
		}
		data |= (u8) (!!(held & MD_B) << 4 | !!(held & MD_C) << 5);
	}
	return ~data & 0x3f;
}

static void padWrite(struct MdPort* port, u8 data) {
	if (port->device == MD_PAD_FIGHTING && !port->select && BIT(data, 6)) {
		if (port->counter < 4) {
			++port->counter;
		}
		port->timeout = 1600;  // about 1.6 ms
	}
	port->select = BIT(data, 6);
}

// The Team Player: with TH low, each change of TH or TR moves on one nibble, TL echoing TR: 3, 15, 0, 0,
// the four pads' types (1: six buttons), then each pad's up/down/left/right, B/C/A/Start and Z/Y/X/Mode.
static u8 nibble(u32 held, unsigned which) {
	static const u32 bits[3][4] = {{MD_UP, MD_DOWN, MD_LEFT, MD_RIGHT}, {MD_B, MD_C, MD_A, MD_START}, {MD_Z, MD_Y, MD_X, MD_MODE}};
	u8 value = 15;
	for (int n = 0; n < 4; ++n) {
		value &= (u8) ~(held & bits[which][n] ? 1 << n : 0);
	}
	return value;
}

static u8 teamPlayerRead(const struct MdPort* port, unsigned n) {
	u8 data;
	switch (port->counter) {
	case 0: data = 3; break;
	case 1: data = 15; break;
	case 2: case 3: data = 0; break;
	case 4: case 5: case 6: case 7: data = 1; break;
	default:
		data = port->counter - 8 < 12 ? nibble(md.pads[4 * n + (port->counter - 8u) / 3], (port->counter - 8u) % 3) : 15;
	}
	return (u8) (data | port->tr << 4);
}

static void teamPlayerWrite(struct MdPort* port, u8 lines) {
	u8 th = BIT(lines, 6), tr = BIT(lines, 5);
	if (th) {
		port->counter = 0;
	} else if (th != port->th || tr != port->tr) {
		port->counter = port->counter < 255 ? port->counter + 1 : 255;
	}
	port->th = th, port->tr = tr;
}

// The XE-1AP: each fall of TH starts its twelve nibbles over (buttons; the channels' high halves, then
// low; the last buttons), one a read; TL tells which half of a byte it is, TR is high for the first
// reads of each while it isn't ready.
static u8 xe1apRead(struct MdPort* port, unsigned n) {
	u32 held = md.pads[n];
	const u8* axis = md.xeAxis[n];
	u8 data;
	switch (port->counter) {
	case 0: data = (u8) (~((held & MD_XE_SELECT ? 1 : 0) | (held & MD_XE_START ? 2 : 0) | (held & MD_XE_E2 ? 4 : 0) | (held & MD_XE_E1 ? 8 : 0)) & 15); break;
	case 1: data = (u8) (~((held & MD_XE_D ? 1 : 0) | (held & MD_XE_C ? 2 : 0) | (held & (MD_XE_B | MD_XE_B2) ? 4 : 0) | (held & (MD_XE_A | MD_XE_A2) ? 8 : 0)) & 15); break;
	case 2: data = axis[0] >> 4; break;
	case 3: data = axis[1] >> 4; break;
	case 5: data = axis[2] >> 4; break;
	case 6: data = axis[0] & 15; break;
	case 7: data = axis[1] & 15; break;
	case 9: data = axis[2] & 15; break;
	case 4: case 8: data = 0; break;
	case 11: data = (u8) (~((held & MD_XE_B2 ? 1 : 0) | (held & MD_XE_A2 ? 2 : 0) | (held & MD_XE_B ? 4 : 0) | (held & MD_XE_A ? 8 : 0)) & 15); break;
	default: data = 15;
	}
	data |= (u8) ((port->counter & 1) << 4);
	if (port->index) {
		data |= port->index > 1 ? 0x20 : 0;
		--port->index;
	} else if (port->counter <= 10) {
		++port->counter;
		port->index = 3;
	}
	return data;
}

// Sega's Activator: while the game drives D0 (and TH) it talks in packets, else it is a three-button pad.
// TH and D0 low start one, answered by its ID (4); each change of D0 after that gives the next nibble on
// D2-D5 (the low beams 0-3, 4-7, then the high beams 0-3, 4-7), D1 following D0 as it is ready. TH high
// ends it. (A game may write the heights the beams look at back to it in a packet: those go unheard.)
static u8 activatorRead(struct MdPort* port, unsigned n) {
	u8 out = port->dataLatch & port->control;
	bool th = BIT(out, 6), d0 = BIT(out, 0);
	if (th) {
		port->th = 1;
		return 0;
	}
	if (port->th) {
		port->th = 0, port->index = 0, port->tr = d0;
	} else if (d0 != port->tr) {
		port->tr = d0;
		port->index += port->index < 4;
	}
	u32 beams = md.pads[n] >> MD_ACTIVATOR_LOW;
	u8 nibble = port->index ? (u8) (beams >> 4 * (port->index - 1) & 15) : 1;
	return (u8) (nibble << 2 | d0 << 1);
}

static void portUpdate(unsigned n) {
	struct MdPort* port = &md.ports[n];
	u8 inputData = 0x7f, inputMask = 0x7f;
	struct MdPort* tap = &md.taps[md.wayLatch & 3];
	if (port->device == MD_PAD_MOUSE) {
		inputData = mouseRead(port);
		inputMask = 0x1f;
	} else if (port->device == MD_PAD_TEAM_PLAYER) {
		inputData = teamPlayerRead(port, n);
		inputMask = 0x1f;
	} else if (port->device == MD_PAD_MENACER) {
		// its buttons high when held; TH high but for the moment the light reaches it
		u32 held = md.pads[n];
		inputData = (u8) ((held & MD_GUN_B ? 1 : 0) | (held & MD_GUN_TRIGGER ? 2 : 0) | (held & MD_GUN_A ? 4 : 0) | (held & MD_GUN_START ? 8 : 0) | 0x40);
		inputMask = 0x4f;
	} else if (port->device == MD_PAD_XE1AP) {
		inputData = port->status[0];
		inputMask = 0x3f;
	} else if (port->device == MD_PAD_ACTIVATOR && (port->control & 1)) {
		inputData = activatorRead(port, n);
		inputMask = 0x3e;
	} else if (port->device == MD_PAD_JUSTIFIER) {
		// with TH high, the 0x30 that says it is there; else the chosen gun's trigger and start, low when held
		u32 held = md.pads[n + 4 * md.justifierGun];
		inputData = BIT(md.justifierLines, 6) ? 0x30 : (u8) (0x70 | (held & MD_GUN_TRIGGER ? 0 : 1) | (held & MD_GUN_START ? 0 : 2));
		inputMask = 0x7f;
	} else if (port->device == MD_PAD_4WAY_PLAY) {
		// port B is all outputs; port A reads the pad port B chose, or 0 on up and down (TH chosen: "here")
		inputData = n ? 0x7f : md.wayLatch & 4 ? 0x7c : padRead(tap, md.pads[md.wayLatch & 3]);
		inputMask = n ? 0x7f : 0x3f;
	} else if (port->device) {
		inputData = padRead(port, md.pads[n]);
		inputMask = 0x3f;
	}
	u8 outputMask = 0x80 | port->control;
	u8 prevLines = port->dataLines;
	port->dataLines = (u8) ((inputData & inputMask) | (port->dataLines & ~inputMask));
	port->dataLines = (u8) ((port->dataLatch & outputMask) | (port->dataLines & ~outputMask));
	if (port->device == MD_PAD_MOUSE && prevLines != port->dataLines) {
		mouseWrite(port, n, port->dataLines);
	} else if (port->device == MD_PAD_TEAM_PLAYER && prevLines != port->dataLines) {
		teamPlayerWrite(port, port->dataLines);
	} else if (port->device == MD_PAD_XE1AP) {
		if (port->th && !BIT(port->dataLines, 6)) {
			port->counter = 0, port->index = 3;
		}
		port->th = BIT(port->dataLines, 6);
	} else if (port->device == MD_PAD_JUSTIFIER) {
		// TR chooses the gun; TH high asks whether it is there
		md.justifierLines = port->dataLines & outputMask;
		md.justifierGun = BIT(md.justifierLines, 5);
	} else if (port->device == MD_PAD_4WAY_PLAY) {
		if (n && !(port->dataLines & 3)) {
			md.wayLatch = BITS(port->dataLines, 4, 6);
		} else if (!n && prevLines != port->dataLines) {
			padWrite(tap, port->dataLines);
		}
	} else if (port->device && prevLines != port->dataLines) {
		padWrite(port, port->dataLines);
	}
}

static u8 portReadData(unsigned n) {
	if (md.ports[n].device == MD_PAD_CONTROL || md.ports[n].device == MD_PAD_FIGHTING || (md.ports[n].device == MD_PAD_ACTIVATOR && !(md.ports[n].control & 1))) {
		padPoll(&md.ports[n], md.pads[n]);
	} else if (md.ports[n].device == MD_PAD_4WAY_PLAY && !n) {
		padPoll(&md.taps[md.wayLatch & 3], md.pads[md.wayLatch & 3]);
	} else if (md.ports[n].device == MD_PAD_XE1AP) {
		md.ports[n].status[0] = xe1apRead(&md.ports[n], n);  // a nibble a read
	}
	portUpdate(n);
	return md.ports[n].dataLines;
}

// The 68000's own ports, at $a10000-bfffff.

static u16 cpuReadIO(unsigned upper, unsigned lower, u32 address, u16 data) {
	(void) upper;
	if (address >= 0xa10000 && address <= 0xa100ff) {
		if (!lower) {
			return (u16) ((data & 0xff) << 8);
		}
		address &= ~0xe0u;  // $a10020-a100ff mirror $a10000-a1001f
		u8 low = (u8) data;
		u32 reg = address - 0xa10000;
		if (reg == 0x00) {
			low = (u8) ((low & ~0xe1) | md.cpu.io.version);  // 0: Model 1
			low |= !md.megaCD << 5;                          // 0: an expansion unit is connected
			low |= (md.region == MD_PAL) << 6;
			low |= (md.region != MD_NTSC_J) << 7;            // 0: domestic (Japan)
		} else if (!(reg & 1) && reg <= 0x1e) {
			struct MdPort* port = &md.ports[(reg - 2) / 2 % 3];
			switch (reg) {
			case 0x02: case 0x04: case 0x06:
				low = portReadData((reg - 2) / 2);
				break;
			case 0x08: case 0x0a: case 0x0c:
				low = port->control;
				break;
			default:
				// Serial: transmit data, receive data and control for each port in turn.
				port = &md.ports[(reg - 0x0e) / 6];
				low = (reg - 0x0e) % 6 == 0 ? port->serialTxBuffer : (reg - 0x0e) % 6 == 2 ? port->serialRxBuffer : port->serialControl;
				break;
			}
		}
		return (u16) (low << 8 | low);
	}
	if (address >= 0xa11100 && address <= 0xa111ff) {
		return (u16) ((data & ~0x100) | !mdApuBusGrantedCPU() << 8);
	}
	return data;
}

static void cpuWriteIO(unsigned upper, unsigned lower, u32 address, u16 data) {
	if (address >= 0xa10000 && address <= 0xa100ff) {
		if (!lower) {
			return;  // a byte written to an even address is ignored
		}
		address &= ~0xe0u;
		u32 reg = address - 0xa10000;
		if (reg & 1 || reg < 0x02 || reg > 0x1e) {
			return;
		}
		if (reg <= 0x06) {
			md.ports[(reg - 2) / 2].dataLatch = (u8) data;
			portUpdate((reg - 2) / 2);
		} else if (reg <= 0x0c) {
			md.ports[(reg - 8) / 2].control = (u8) data;
			portUpdate((reg - 8) / 2);
		} else {
			struct MdPort* port = &md.ports[(reg - 0x0e) / 6];
			if ((reg - 0x0e) % 6 == 0) {
				port->serialTxBuffer = (u8) data;
			} else if ((reg - 0x0e) % 6 == 4) {
				port->serialControl = (u8) ((port->serialControl & 7) | (data & 0xf8));
			}
		}
		return;
	}
	if (address >= 0xa11100 && address <= 0xa111ff) {
		if (!upper) {
			return;
		}
		// Balanced and Fast: the Z80 runs whole instructions when the rest catches up, so it is brought up to
		// this write first and sees the line at once. (Left to its next step, it ran one instruction more
		// than it would have: a compilation loads a game's sound program over its menu's with the Z80
		// stopped mid-routine and lets it go on from there, and from one instruction on it never answers.)
		if (arq_genMode != MODE_EXACT && !md.apu.running) {
			if (!md.bus.acquired && md.active == MD_ACTIVE_CPU && md.apuThread.clock < md.cpuThread.clock) {
				mdApuRunFast();
			}
			md.apu.busreqLine = BIT(data, 8);
			md.apu.busreqLatch = (u8) mdApuBusOwnerCPU();
			return;
		}
		md.apu.busreqLine = BIT(data, 8);
		return;
	}
	if (address >= 0xa11200 && address <= 0xa112ff) {
		if (!upper) {
			return;
		}
		mdApuSetRES(BIT(data, 8));
		return;
	}
	// The TMSS's registers. (ares has them work whether or not the console is one with a TMSS.)
	if (address == 0xa14000 && upper && lower) {
		md.cpu.io.vdpEnable[0] = data == 0x5345;
	}
	if (address == 0xa14002 && upper && lower) {
		md.cpu.io.vdpEnable[1] = data == 0x4741;
	}
	if (address == 0xa14100 && lower) {
		md.cpu.io.romEnable = BIT(data, 0);
	}
}

// The bus.

int mdBusRefreshBegin(u32 address) {
	// (While the VDP has the bus for DMA the refresh goes with it.)
	if (md.active == MD_ACTIVE_VDP || md.bus.acquired & MD_BUS_VDPDMA) {
		return 0;
	}
	if (address <= 0x7fffff) {
		while (md.cpu.refresh.external >= 128) {
			md.cpu.refresh.external -= 128;
		}
		if (md.cpu.refresh.external < 121) {
			return 0;
		}
		int left = 128 - md.cpu.refresh.external;
		return left < 2 ? left : 2;
	}
	if (address >= 0xe00000) {
		while (md.cpu.refresh.ram >= 132) {
			md.cpu.refresh.ram -= 132;
		}
		if (md.cpu.refresh.ram < 113) {
			return 0;
		}
		int left = 132 - md.cpu.refresh.ram;
		return left < 3 ? left : 3;
	}
	return 0;
}

void mdBusRefreshEnd(u32 address) {
	if (address <= 0x7fffff) {
		md.cpu.refresh.external -= 128;
	} else {
		md.cpu.refresh.ram = 0;
	}
}

u16 mdBusAccessRead(unsigned upper, unsigned lower, u32 address, u16 data) {
	if (address <= 0x3fffff && !md.cpu.io.romEnable) {
		return md.cpu.tmss[address >> 1 & 1023];  // the boot ROM in the cartridge's place
	}
	if (mdC2 && address >= 0x200000 && address <= 0xbfffff) {
		return c2Read(upper, lower, address, data);
	}
	if (md.megaCD && address <= 0x9fffff && !md.cart.rom) {
		// With no cartridge the Mega CD answers below $400000, and nothing above (but a RAM cartridge,
		// and a 32X's frame buffer: the 32X leaves the Mega CD's memory and the vectors as they are).
		if (address <= 0x3fffff) {
			return mcdReadExternal(upper, lower, address, data);
		}
		if (md.mega32X && address >= 0x800000) {
			return m32xReadExternal(upper, lower, address, data);
		}
		if (mcd.cartRamId && address <= 0x7fffff) {
			u8 value = address < 0x600000 ? mcd.cartRamId : address < 0x700000 ? mcd.cartRam[address >> 1 & 0x7ffff] : mcd.cartRamWritable;
			return (u16) (0xff00 | value);
		}
		return data;
	}
	if (md.megaCD && address >= 0x400000 && address <= 0x7fffff) {
		// With a cartridge in, the Mega CD is at $400000.
		return mcdReadExternal(upper, lower, address & 0x3fffff, data);
	}
	if (md.mega32X && address <= 0x9fffff) {
		return address <= 0x7fffff ? m32xCartRead(upper, lower, address, data) : m32xReadExternal(upper, lower, address, data);
	}
	if (mdPico && address >= 0x800000 && address <= 0x9fffff) {
		return picoRead(upper, lower, address, data);
	}
	if (mdPicoKeyboard && (address & 0xff0000) == 0x200000) {
		u8 const byte = picoKeyboardRead();
		return (u16) (byte << 8 | byte);
	}
	if (mdPico && address <= 0x3fffff && address >= md.cart.romSize * 2) {
		return 0;  // (past a Pico cartridge's ROM, where its accessories would answer: nothing there)
	}
	if (address <= 0x9fffff) {
		return cartRead(upper, lower, address, data);
	}
	if (address <= 0xa0ffff) {
		if (!mdApuBusGrantedCPU()) {
			return data;
		}
		if (md.active == MD_ACTIVE_CPU) {
			mdCpuWait(1);  // a wait cycle for the 68000 to reach the Z80's bus
		}
		// $a08000-a0ffff mirrors $a00000-a07fff; a word read gives the even byte in both halves.
		u8 byte = mdApuRead((u16) ((address & 0x7fff) | !upper));
		return (u16) (byte << 8 | byte);
	}
	if (address <= 0xbfffff) {
		if (md.cart.board == MD_BOARD_SVP) {
			data = mdSvpReadIO(address, data);
		}
		if (md.mega32X && m32xIo(address)) {
			data = m32xReadExternalIO(upper, lower, address, data);
		}
		if (md.megaCD) {
			data = mcdReadExternalIO(upper, lower, address, data);
		}
		data = cpuReadIO(upper, lower, address, data);
		if (md.cart.board == MD_BOARD_T5740 && (address & 0xffff00) == 0xa13000) {
			// The EEPROM's data out
			data = (u16) ((data & 0xfefe) | md.cart.spi.out | md.cart.spi.out << 8);
		}
		return data;
	}
	if (address <= 0xdfffff) {
		// (These should lock the machine up, or read the VDP's open bus.)
		if (address & 0xe0 || address & 0x070000) {
			return md.cpu.m68k.r.ird;
		}
		address &= ~0x1fff00u;
		if ((address >> 2 & 3) == 3) {
			return md.cpu.m68k.r.ird;
		}
		return mdVdpRead(upper, lower, address, data);
	}
	return md.cpu.ram[address >> 1 & 0x7fff];
}

void mdBusAccessWrite(unsigned upper, unsigned lower, u32 address, u16 data) {
	if (mdC2 && address <= 0xbfffff) {
		if (address >= 0x200000) {
			c2Write(upper, lower, address, data);
		}
		return;
	}
	if (md.megaCD && address <= 0x9fffff && !md.cart.rom) {
		if (address <= 0x3fffff) {
			mcdWriteExternal(upper, lower, address, data);
		} else if (md.mega32X && address >= 0x800000) {
			m32xWriteExternal(upper, lower, address, data);
		} else if (mcd.cartRamId && lower && address >= 0x600000 && address <= 0x7fffff) {
			if (address >= 0x700000) {
				mcd.cartRamWritable = data & 1;
			} else if (mcd.cartRamWritable) {
				mcd.cartRam[address >> 1 & 0x7ffff] = (u8) data;
			}
		}
		return;
	}
	if (md.megaCD && address >= 0x400000 && address <= 0x7fffff) {
		mcdWriteExternal(upper, lower, address & 0x3fffff, data);
		return;
	}
	if (md.mega32X && address <= 0x9fffff) {
		if (address <= 0x7fffff) {
			m32xCartWrite(upper, lower, address, data);
		} else {
			m32xWriteExternal(upper, lower, address, data);
		}
		return;
	}
	if (mdPico && address >= 0x800000 && address <= 0x9fffff) {
		picoWrite(upper, lower, address, data);
		return;
	}
	if (mdPicoKeyboard && (address & 0xff0000) == 0x200000) {
		if (lower) {
			picoKeyboardWrite((u8) data);
		}
		return;
	}
	if (address <= 0x9fffff) {
		cartWrite(upper, lower, address, data);
		return;
	}
	if (address <= 0xa0ffff) {
		if (!mdApuBusGrantedCPU()) {
			return;
		}
		if (md.active == MD_ACTIVE_CPU) {
			mdCpuWait(1);
		}
		// A word write stores its upper byte.
		mdApuWrite((u16) ((address & 0x7fff) | !upper), (u8) (upper ? data >> 8 : data));
		return;
	}
	if (address <= 0xbfffff) {
		cartWriteIO(upper, lower, address, data);
		if (md.mega32X && m32xIo(address)) {
			m32xWriteExternalIO(upper, lower, address, data);
		}
		if (md.megaCD) {
			mcdWriteExternalIO(upper, lower, address, data);
		}
		cpuWriteIO(upper, lower, address, data);
		return;
	}
	if (address <= 0xdfffff) {
		if (address & 0xe0 || address & 0x070000) {
			return;
		}
		address &= ~0x1fff00u;
		mdVdpWrite(upper, lower, address, data);
		return;
	}
	u16* word = &md.cpu.ram[address >> 1 & 0x7fff];
	if (upper) {
		*word = (u16) ((*word & 0x00ff) | (data & 0xff00));
	}
	if (lower) {
		*word = (u16) ((*word & 0xff00) | (data & 0x00ff));
	}
}

static bool mcdAsked;  // the 68000 has read or written the Mega CD's registers since it last reached word RAM

// Balanced: the rest brought up to the 68000 before it reaches them.
// As Exact has them: up to the 68000's last wait (its idle cycles since then aren't waits).
// (Not for the 32X's registers: nothing behind them waits on the Z80, the sound chips or the VDP but at
// the VDP's events, which keep catching up anyway, and sync32x brings the SH-2s up. A game polling them
// otherwise paid for two catch-ups a read.)
// Fast: nor for the Z80's RAM and its bus: only the Z80 is brought up. (A game that feeds its sound program
// samples asks for the bus hundreds of times a frame.)
static inline bool catchUpZ80(u32 address) {
	if (arq_genMode != MODE_FAST || !((address >= 0xa00000 && address <= 0xa03fff) || (address >= 0xa11100 && address <= (md.apu.resLine ? 0xa112ffu : 0xa111ffu))) ||
	    md.apu.running || md.bus.acquired) {
		return false;
	}
	if (md.apuThread.clock < waited) {
		u64 now = md.cpuThread.clock;
		md.cpuThread.clock = mdSoundDue = waited;
		mdApuRunFast();
		md.cpuThread.clock = now;
	}
	return true;
}

// Fast: nor for the VDP's status and counters, nor for setting a register to what it was just set to: the VDP is
// where it was at its last event, the next one is still to come, and the ports work out the place in the line.
static bool vdpAgain;  // (cpuWrite: this write is the last one again)
static inline bool catchUpNot(u32 address, bool read) {
	return arq_genMode == MODE_FAST && !mdC2 && (address & 0xe700e0) == 0xc00000 &&
	       (read ? (address & 0x1c) == 0x04 || (address & 0x1c) == 0x08 : vdpAgain);
}

static inline void catchUpFor(u32 address, bool read) {
	if (catchAt && address >= (mdC2 ? 0x840000u : 0xa00000u) && address <= 0xdfffff && md.active == MD_ACTIVE_CPU &&
	    !(md.mega32X && address >= 0xa15100 && address <= 0xa153ff) && !catchUpNot(address, read) && !catchUpZ80(address)) {
		u64 now = md.cpuThread.clock;
		md.cpuThread.clock = mdSoundDue = waited;
		mcdFlagComing = !read && md.megaCD && address >= 0xa12000 && address <= 0xa120ff;
		catchUp();
		mcdFlagComing = false;
		md.cpuThread.clock = now;
		catchAt = 0;  // and the waits in the access too
	}
	// The Mega CD's word RAM, reached for the first time since the 68000 last looked at the gate array: the
	// sub 68000 brought up to this one first. It hands the RAM over (or swaps its halves) a few
	// instructions after it lowers the flag the main one waits on, and the main one reads at once: a
	// European BIOS copies a disc's first program that way, and got the half from before the swap.
	if (md.megaCD && arq_genMode != MODE_EXACT && md.active == MD_ACTIVE_CPU) {
		if (address >= 0xa12000 && address <= 0xa120ff) {
			mcdAsked = true;
		} else if (mcdAsked && address >= (md.cart.rom ? 0x600000u : 0x200000u) && address <= (md.cart.rom ? 0x7fffffu : 0x3fffffu)) {
			mcdAsked = false;
			if (mcd.thread.clock < md.cpuThread.clock) {
				mcdRun();
			}
		}
	}
}

// Fast: the 32X's SH-2s brought up to the 68000 before it reaches the 32X (its frame buffer or registers).
static inline void sync32x(u32 address) {
	if (arq_genMode != MODE_EXACT && md.mega32X && md.active == MD_ACTIVE_CPU &&
	    ((address >= 0x840000 && address <= 0x87ffff) || (address >= 0xa15100 && address <= 0xa153ff))) {
		m32xSync();
	}
}

static void mdBankSwitched(void);
static void mdRvSwitched(void);

static inline int busRefresh(u32 address) {
	// (compiled code's access: its refresh was looked at where the word is read, jit68Refreshes)
	return jit68Refresh && md.active == MD_ACTIVE_CPU ? 0 : mdBusRefreshBegin(address);
}

u16 mdBusRead(unsigned upper, unsigned lower, u32 address, u16 data) {
	catchUpFor(address, true);
	sync32x(address);
	int clocks = busRefresh(address);
	if (clocks) {
		mdCpuWait((u32) clocks);
		mdBusRefreshEnd(address);
	}
	return mdBusAccessRead(upper, lower, address, data);
}

// Whether a write to the cartridge can move what the 68000 reads its code from only by a ROM bank. (An SVP's
// never does: it has no banks, and none of it is in the table. Its one game writes to it over 2,000 times a frame.)
static inline bool cartKeepsPages(void) {
	return (md.cart.board == MD_BOARD_STANDARD || md.cart.board == MD_BOARD_SVP) && !md.megaCD && !md.cart.replayRom && !md.cart.upmem && !md.megasd.open && !md.megasd.disc;
}

void mdBusWrite(unsigned upper, unsigned lower, u32 address, u16 data) {
	// (A Mega CD's program and word RAM, there, are never in the table: only the 68000's RAM is, so its
	// writes, a game's all the time, change nothing the table or the compiled code read from.)
	const bool cart = address <= 0x3fffff || (address >= 0xa13000 && address <= 0xa130ff);
	if (cart && cartKeepsPages()) {
		// (Its save RAM, or the switches for it: games write these many times a frame. Only a ROM bank moves
		// what the table and the compiled code read from; the save RAM's own pages are never in the table.)
		u8 banks[sizeof(md.cart.romBank)];
		memcpy(banks, md.cart.romBank, sizeof(banks));
		catchUpFor(address, false);
		sync32x(address);
		int clocks = busRefresh(address);
		if (clocks) {
			mdCpuWait((u32) clocks);
			mdBusRefreshEnd(address);
		}
		mdBusAccessWrite(upper, lower, address, data);
		if (memcmp(banks, md.cart.romBank, sizeof(banks))) {
			mdPagesLost();
		}
		return;
	}
	if ((address <= 0x3fffff && !(md.megaCD && !md.mega32X)) || (address >= 0xa13000 && address <= 0xa130ff) ||
	    (address >= 0xa14000 && address <= 0xa14fff) || (md.megaCD && (address | 1) == 0xa12007)) {
		mdPagesLost();  // (a bank, the save RAM or the boot ROM may be switched)
	} else if (md.mega32X && address >= 0xa15100 && address <= 0xa15107) {
		// The 32X's mapping (the adapter, RV, the bank) changed: games write these registers often for the
		// frame buffer's owner and the SH-2s' interrupts, which change nothing the 68000 reads from.
		bool adapter = m32x.io.adapterEnable, rv = m32x.dreq.vram;
		u32 bank = m32x.io.romBank;
		catchUpFor(address, false);
		sync32x(address);
		int clocks = busRefresh(address);
		if (clocks) {
			mdCpuWait((u32) clocks);
			mdBusRefreshEnd(address);
		}
		mdBusAccessWrite(upper, lower, address, data);
		if (adapter != m32x.io.adapterEnable) {
			mdPagesLost();
		} else if (rv != m32x.dreq.vram) {
			mdRvSwitched();
		} else if (bank != m32x.io.romBank) {
			mdBankSwitched();
		}
		return;
	}
	catchUpFor(address, false);
	sync32x(address);
	int clocks = busRefresh(address);
	if (clocks) {
		mdCpuWait((u32) clocks);
		mdBusRefreshEnd(address);
	}
	mdBusAccessWrite(upper, lower, address, data);
}

// The 68000.

// The 68000's own RAM, and a plain cartridge's ROM, are reached straight: the same refresh waits as
// mdBusRead, without the rest of the bus. A plain cartridge is a standard board alone (no Mega CD, 32X,
// lock-on cartridge or Action Replay); its save memory, its banks past the ROM and the MD+ overlay
// still go the long way.
static bool plainCart;

static inline void ramRefresh(void) {
	if (jit68Refresh) {
		return;  // (as mdBusRefreshBegin)
	}
	while (md.cpu.refresh.ram >= 132) {
		md.cpu.refresh.ram -= 132;
	}
	if (md.cpu.refresh.ram >= 113) {
		int left = 132 - md.cpu.refresh.ram;
		cpuWait((u32) (left < 3 ? left : 3));
		md.cpu.refresh.ram = 0;
	}
}

static inline const u16* plainRom(u32 address) {
	const struct MdCart* c = &md.cart;
	if (c->board == MD_BOARD_SVP && md.cpu.io.romEnable && address <= 0x1fffff && address < c->romSize * 2 && !md.megaCD && !md.megasd.open) {
		return &c->rom[address >> 1 & c->romMask];
	}
	if (!plainCart || address > 0x3fffff || !md.cpu.io.romEnable || md.megasd.open || (address >= c->sramAddr && address < c->sramAddr + c->sramSize)) {
		return NULL;
	}
	u32 offset = (u32) c->romBank[address >> 19] << 19 | (address & 0x7ffff);
	return c->romBank[address >> 19] > 0x3f || offset >= c->romSize * 2 ? NULL : &c->rom[offset >> 1 & c->romMask];
}

// Balanced and Fast: where each 64 KiB of the 68000's space reads straight from (the RAM, a plain
// cartridge's ROM), or NULL for the long way. Made again after anything goes the long way to write
// (a bank, the save RAM or the boot ROM switched), or the game or a state is loaded.
static const u16* readPages[256];

// The cartridge's 64 KiB from a byte offset in its ROM, if the ROM has all of it (and no save RAM).
static const u16* romPage(u32 offset) {
	const struct MdCart* c = &md.cart;
	if (!c->rom || offset + 0x10000 > c->romSize * 2 || (offset >> 1 & c->romMask) + 0x7fff > c->romMask ||
	    (c->sramSize && offset < c->sramAddr + c->sramSize && offset + 0x10000 > c->sramAddr)) {
		return NULL;
	}
	return &c->rom[offset >> 1 & c->romMask];
}

// A 32X's: the RAM, and the cartridge where the 68000 sees it with the adapter on (at $880000 and the
// bank at $900000, or with RV set at $000000, past the vectors' 64 KiB).
static void makePages32x(void) {
	memset(readPages, 0, sizeof(readPages));
	for (u32 page = 0xe0; page < 256; ++page) {
		readPages[page] = md.cpu.ram;
	}
	if (!m32x.io.adapterEnable || md.cart.board != MD_BOARD_STANDARD) {
		return;
	}
	if (m32x.dreq.vram) {
		for (u32 page = 1; page < 0x40; ++page) {
			readPages[page] = romPage(page << 16);
		}
		return;
	}
	for (u32 page = 0x88; page < 0x90; ++page) {
		readPages[page] = romPage((page - 0x88) << 16);
	}
	for (u32 page = 0x90; page < 0xa0; ++page) {
		readPages[page] = romPage(m32x.io.romBank * 0x100000u + ((page - 0x90) << 16));
	}
}

// A Mega CD's boot ROM where the 68000 sees its first 64 KiB: the H-interrupt vector (at $70) is the
// Mega CD's register there.
static u16 mcdBiosPage[0x8000];

// With a Mega CD and no cartridge: its boot ROM, at $000000 and its mirrors to $1fffff.
static void makePagesMcd(void) {
	if (!md.megaCD || md.mega32X || md.cart.rom || !md.cpu.io.romEnable) {
		return;
	}
	memcpy(mcdBiosPage, mcd.bios, sizeof(mcdBiosPage));
	mcdBiosPage[0x70 >> 1] = (u16) (mcd.io.vectorLevel4 >> 16);
	mcdBiosPage[0x72 >> 1] = (u16) mcd.io.vectorLevel4;
	for (u32 page = 0; page < 0x20; ++page) {
		u32 address = page << 16 & ~0x1c0000u;
		readPages[page] = address == 0 ? mcdBiosPage : address == 0x10000 ? &mcd.bios[0x8000] : NULL;
	}
}

static void makePages(void) {
	pagesMade = true;
	if (arq_genMode == MODE_EXACT) {
		return;  // (the table stays empty: every read the long way)
	}
	if (md.mega32X) {
		makePages32x();
		return;
	}
	for (u32 page = 0; page < 256; ++page) {
		u32 address = page << 16;
		const u16* first = NULL;
		if (address >= 0xe00000) {
			first = md.cpu.ram;
		} else if (address <= 0x3fffff && md.cart.sramSize && address < md.cart.sramAddr + md.cart.sramSize && address + 0x10000 > md.cart.sramAddr) {
			first = NULL;
		} else if ((first = plainRom(address)) && plainRom(address + 0xfffe) != first + 0x7fff) {
			first = NULL;
		}
		readPages[page] = first;
	}
	makePagesMcd();
}

// The table emptied, to be made again at the next read the long way.
static void jit68Lost(void);
static void jit68BankSwitched(void);
static void jit68RvSwitched(void);

// Exact: whether that was done with nothing made since (Exact makes no pages and compiles nothing, and a
// change of mode comes here): a Mega CD's 68000 writes its program RAM all the time.
static bool pagesGone;

void mdPagesLost(void) {
	pagesMade = false;
	if (pagesGone && arq_genMode == MODE_EXACT) {
		return;
	}
	memset(readPages, 0, sizeof(readPages));
	jit68Lost();
	pagesGone = arq_genMode == MODE_EXACT;
}

// The 32X's ROM bank switched: only its pages made again, and only the code from them gone.
static void mdBankSwitched(void) {
	if (pagesMade) {
		makePages();
	}
	jit68BankSwitched();
}

// The 32X's RV switched: the pages made again, and only the links to the cartridge's code gone.
static void mdRvSwitched(void) {
	if (pagesMade) {
		makePages();
	}
	jit68RvSwitched();
}


// Balanced and Fast: the 68000's writes, and its reads past its RAM and a plain cartridge, counted for the
// idle loops (idleWatch). Reads of the 32X's communication registers counted apart: a loop waiting on
// them waits on the SH-2s, which catch up at the next read (sync32x), so it's skipped as one on RAM is.
// Each pass otherwise left the compiled code and ran the SH-2s a few dozen clocks.
static u32 idleWrites, idleReads, idleComm;
// Fast: the last write to the VDP's ports. The same one again, if it sets a register, changes nothing: a loop
// that waits for an interrupt and sets one each time round is idle too.
static u32 idleVdp;
// Fast: and the VDP's status, which reads the same until idleUntil: rounds are skipped up to there.
static u64 idleUntil;

// At the end of an access past the page table's: whether the block leaves after it. In Fast it goes on unless the
// rest has to catch up at once (catchAt: something reached that may bring an event) or the mapping changed;
// what else asks for it (an event met on the way, code written over, a bank switched) set jit68Stop itself.
// The waits in the access came off the time left too.
static inline void jit68Access(void) {
	if (!jit68Stays || !pagesMade || md.bus.acquired || md.cpu.state.interruptPending || catchAt <= md.cpuThread.clock) {
		jit68Stop = 1;
		return;
	}
	u64 ahead = (catchAt - md.cpuThread.clock) / md.cpuThread.scalar;
	u32 whole = irqNear ? JIT68_WHOLE : 0;
	ahead = ahead < 0x10000 ? ahead : 0x10000;
	jit68Limit = ahead < whole ? 0 : (u32) ahead - whole;
}

static u16 cpuReadPast(unsigned upper, unsigned lower, u32 address);

static NOINLINE u16 cpuReadSlow(unsigned upper, unsigned lower, u32 address) {
	u16 data = cpuReadPast(upper, lower, address);
	if (arq_genMode == MODE_FAST && !mdC2 && (address & 0xe700fc) == 0xc00004) {
		u64 until = mdVdpStatusUntil(data);
		if (until) {
			idleReads--;
			idleUntil = until < idleUntil ? until : idleUntil;
		}
	}
	jit68Access();
	return data;
}

static inline u16 cpuReadPast(unsigned upper, unsigned lower, u32 address) {
	cpuPay();
	if (md.mega32X && (address & 0xfffff0) == 0xa15120) {
		idleComm++;
		jit68Stop = 1;  // (a loop on them is the run loop's to skip)
	} else {
		idleReads++;
	}
	if (arq_genMode != MODE_EXACT && !pagesMade) {
		makePages();
	}
	while (md.bus.acquired) {
		mdCpuWait(1);
	}
	address &= 0xffffff;
	if (address >= 0xe00000) {
		ramRefresh();
		return md.cpu.ram[address >> 1 & 0x7fff];
	}
	const u16* rom = plainRom(address);
	if (rom) {
		while (md.cpu.refresh.external >= 128 && !jit68Refresh) {
			md.cpu.refresh.external -= 128;
		}
		if (md.cpu.refresh.external >= 121 && !jit68Refresh) {
			int left = 128 - md.cpu.refresh.external;
			cpuWait((u32) (left < 2 ? left : 2));
			md.cpu.refresh.external -= 128;
		}
		return *rom;
	}
	// An open bus leaves the word last prefetched.
	return mdBusRead(upper, lower, address, md.cpu.m68k.r.irc);
}

// (Balanced and Fast: straight from the page table, unless a refresh falls on the read: the RAM's every
// 132 clocks, the cartridge's every 128 below $800000, which takes in the 32X's view of the cartridge at
// $880000 on.)
static inline u16 cpuRead(unsigned upper, unsigned lower, u32 address) {
	const u16* page = readPages[address >> 16 & 0xff];
	if (page && !md.bus.acquired) {
		if ((address & 0xffffff) >= 0xe00000) {
			if (md.cpu.refresh.ram + (int) owed < 113) {
				return page[address >> 1 & 0x7fff];
			}
		} else if (md.cpu.refresh.external + (int) owed < 121 || (address & 0x800000)) {
			return page[address >> 1 & 0x7fff];
		}
	}
	return cpuReadSlow(upper, lower, address);
}

// Balanced and Fast: the 16-byte pieces of RAM the recompiler has code from (m68kjit.inc).
enum { JIT68_PIECES = 0x10000 >> 4 };
static u8 jit68RamCode[JIT68_PIECES];
static void jit68RamWritten(u32 piece);

static inline void cpuWrite(unsigned upper, unsigned lower, u32 address, u16 data) {
	idleWrites++;
	if ((address & 0xffffff) < 0xe00000) {
		if ((address & 0xffffff) >= 0xc00000) {
			u32 const what = (address & 0x1c) << 16 | data;
			if (what == idleVdp && (what & 0x1cc000) == 0x048000 && upper && lower && arq_genMode == MODE_FAST) {
				idleWrites--;
				vdpAgain = true;
				jit68Stop = 1;
			}
			idleVdp = upper && lower ? what : 0;
		}
	} else if (jit68RamCode[address >> 4 & (JIT68_PIECES - 1)]) {
		jit68RamWritten(address >> 4 & (JIT68_PIECES - 1));
	}
	if ((address & 0xffffff) < 0xe00000 || md.cpu.refresh.ram + (int) owed >= 113 || md.bus.acquired) {
		cpuPay();
	}
	while (md.bus.acquired) {
		mdCpuWait(1);
	}
	address &= 0xffffff;
	if (address >= 0xe00000) {
		ramRefresh();
		u16* word = &md.cpu.ram[address >> 1 & 0x7fff];
		*word = upper && lower ? data : upper ? (u16) ((*word & 0x00ff) | (data & 0xff00)) : (u16) ((*word & 0xff00) | (data & 0x00ff));
		return;
	}
	mdBusWrite(upper, lower, address, data);
	vdpAgain = false;
	jit68Access();
}

#define m68k md.cpu.m68k
#define M68K_IDLE(clocks) cpuOwe((clocks), false)
#define M68K_WAIT(clocks) cpuOwe((clocks), true)
#define M68K_READ(upper, lower, address, data) cpuRead((upper), (lower), (address))
#define M68K_WRITE(upper, lower, address, data) cpuWrite((upper), (lower), (address), (data))
// The bus lock doesn't work on a Mega Drive, so TAS doesn't write.
#define M68K_LOCKABLE false
#include "m68k.inc"
#include "m68kjit.inc"

// A cheat changed the cartridge, or changes a word of RAM (which can be code).
void mdRomChanged(void) {
	mdPagesLost();
	m32xRomChanged();
}

void mdRamPoke(u32 address, u16 word) {
	u16* ram = &md.cpu.ram[address >> 1 & 0x7fff];
	if (*ram == word) {
		return;
	}
	*ram = word;
	if (jit68RamCode[address >> 4 & (JIT68_PIECES - 1)]) {
		jit68RamWritten(address >> 4 & (JIT68_PIECES - 1));
	}
}

static void cpuMain(void) {
	if (md.trace) {
		md.trace(m68k.r.pc, m68k.r.d[0] ^ m68k.r.a[7] ^ (u32) m68k.r.irc << 16 ^ md.cpu.state.interruptPending << 8);
	}
	if (md.cpu.state.interruptPending) {
		u32 held = mdVdpIrqHeld();
		mdVdpSync();
		if (mdCpuLower(MD_IRQ_RESET)) {
			u32 high = cpuRead(1, 1, 0);
			m68k.r.a[7] = high << 16 | cpuRead(1, 1, 2);
			high = cpuRead(1, 1, 4);
			m68k.r.pc = high << 16 | cpuRead(1, 1, 6);
			m_prefetch();
			m_prefetch();
		}
		if (6 > m68k.r.i && mdCpuLower(MD_IRQ_INT)) {
			m68kInterrupt(Vector_Level6, 6);
			return;
		}
		if (6 > m68k.r.i && !mdC2 && !(held >> MD_IRQ_VBLANK & 1) && mdCpuLower(MD_IRQ_VBLANK)) {
			mdVdpIrqAcknowledge(6);
			m68kInterrupt(Vector_Level6, 6);
			return;
		}
		// (The VDP's line interrupt is level 4, and on a Pico level 5.)
		if ((mdPico ? 5 : 4) > m68k.r.i && !(held >> MD_IRQ_HBLANK & 1) && mdCpuLower(MD_IRQ_HBLANK)) {
			mdVdpIrqAcknowledge(4);
			m68kInterrupt(mdPico ? Vector_Level5 : Vector_Level4, mdPico ? 5 : 4);
			return;
		}
		if (3 > m68k.r.i && mdCpuLower(MD_IRQ_PICO)) {
			m68kInterrupt(Vector_Level3, 3);  // (the Pico's speech FIFO run dry)
			return;
		}
		if (2 > m68k.r.i && mdCpuLower(MD_IRQ_EXTERNAL)) {
			mdVdpIrqAcknowledge(2);
			m68kInterrupt(Vector_Level2, 2);
			return;
		}
		if (2 > m68k.r.i && md.cpu.state.interruptPending >> MD_IRQ_FM & 1) {
			m68kInterrupt(Vector_Level2, 2);  // (it stays until the game clears the timer: c2Irq)
			return;
		}
	} else if (m68k.r.stop && arq_genMode != MODE_EXACT && md.cpuThread.clock < catchAt && md.cpu.state.stolenMcycles < 7) {
		// Stopped until an interrupt, which only an event brings: the clocks to the last before it at once.
		u64 clocks = (catchAt - 1 - md.cpuThread.clock) / md.cpuThread.scalar;
		cpuStep(clocks < 0x10000 ? (u32) clocks : 0x10000);
		waited = md.cpuThread.clock;
	}
	m68kInstruction();
}

// Balanced and Fast: idle loops, as arqGBA's recompiler finds them. A short loop back that goes round once
// to its head with every register and flag as they were, having written nothing and read only its RAM
// and ROM, goes round the same way until something else runs: nothing else reaches that RAM before the
// next event (catchAt), so the rounds before it are skipped, their clocks counted at once.
static struct {
	bool watching;
	u8 steps;
	u32 head, writes, reads;
	u64 clock;
	u32 d[8], a[8];
	bool c, v, z, n, x;
	u8 i;
	bool s;
} idle;

static void idleWatch(u32 from) {
	u32 next = m68k.r.pc - 4;
	if (!idle.watching) {
		if (next <= from && from - next <= 16 && catchAt && !m68k.r.stop) {
			idle.watching = true, idle.steps = 0, idle.head = next;
			idleUntil = ~(u64) 0;
			idle.writes = idleWrites, idle.reads = idleReads, idle.clock = md.cpuThread.clock;
			memcpy(idle.d, m68k.r.d, sizeof(idle.d)), memcpy(idle.a, m68k.r.a, sizeof(idle.a));
			idle.c = m68k.r.c, idle.v = m68k.r.v, idle.z = m68k.r.z, idle.n = m68k.r.n, idle.x = m68k.r.x, idle.i = m68k.r.i, idle.s = m68k.r.s;
		}
		return;
	}
	if (next < idle.head || next > idle.head + 16 || ++idle.steps > 8 || idle.writes != idleWrites || idle.reads != idleReads) {
		idle.watching = false;
		return;
	}
	if (next != idle.head) {
		return;
	}
	idle.watching = false;
	if (memcmp(idle.d, m68k.r.d, sizeof(idle.d)) || memcmp(idle.a, m68k.r.a, sizeof(idle.a)) || idle.c != m68k.r.c || idle.v != m68k.r.v ||
	    idle.z != m68k.r.z || idle.n != m68k.r.n || idle.x != m68k.r.x || idle.i != m68k.r.i || idle.s != m68k.r.s || md.cpu.state.interruptPending) {
		return;
	}
	u64 round = md.cpuThread.clock - idle.clock;
	u64 until = idleUntil < catchAt ? idleUntil : catchAt;
	if (!round || until <= md.cpuThread.clock) {
		return;
	}
	u64 rounds = (until - md.cpuThread.clock) / round;
	if (rounds > 1) {
		cpuStep((u32) ((rounds - 1) * round / md.cpuThread.scalar));  // (short of the event: the last rounds run)
	}
}

// Frames run ahead of a save (run-ahead, a netplay catch-up) are played again from later saves: while
// saves of that kind are made, every frame begins at such a point, saved there or not.
static u32 replayFrames;    // frames that still do
static bool replayStarted;  // the frame to come has it already

// A point play may go on from twice (a state saved that may be loaded again, or loaded): what isn't saved
// that runs depend on, put the same way at both: the idle loop watched, and the recompilers' links and
// what decides them (jit68Replay), so the code compiled before changes nothing.
static void replayPoint(bool loaded) {
	(void) loaded;
	replayStarted = true;
	idle.watching = false;
	idleVdp = 0;
	if (arq_genMode != MODE_EXACT) {
		catchAt = 0;
		irqNear = false;
		waited = mdSoundDue = md.cpuThread.clock;
	}
	jit68Replay();
	if (md.mega32X) {
		m32xReplayPoint();
	}
}

#if defined(__aarch64__) || defined(__x86_64__)
// Whether an interrupt waits that the 68000 takes now, as cpuMain takes them. (One its mask holds off
// doesn't keep blocks from running: nothing compiled changes the mask, so the run loop looks again after
// the instruction that does.)
static inline bool interruptDue(void) {
	u32 p = md.cpu.state.interruptPending;
	return (p >> MD_IRQ_RESET & 1) || (p >> (mdC2 ? MD_IRQ_INT : MD_IRQ_VBLANK) & 1 && m68k.r.i < 6) || (p >> MD_IRQ_HBLANK & 1 && m68k.r.i < (mdPico ? 5 : 4))
	       || (p >> MD_IRQ_PICO & 1 && m68k.r.i < 3) || (p >> MD_IRQ_EXTERNAL & 1 && m68k.r.i < 2) || (p >> MD_IRQ_FM & 1 && m68k.r.i < 2);
}

// The 68000's clocks before the next event.
static u32 clocksAhead(void) {
	u64 ahead = catchAt > md.cpuThread.clock ? (catchAt - md.cpuThread.clock) / md.cpuThread.scalar : 0;
	return ahead < 0x10000 ? (u32) ahead : 0x10000;
}

// Balanced and Fast: the recompiler's block at the 68000's next instruction, compiled if it isn't yet; NULL
// for the interpreter (an interrupt to take first, or nothing there the recompiler knows, or a block that
// would run past an interrupt about to come: a game that waits for the blanking's flag may count on the
// interrupt within a few instructions of it).
static const a64ins* jit68Block(u32 from) {
	if (!m68kJitOn || interruptDue() || m68k.r.stop || m68k.r.t || md.trace || !pagesMade) {
		return NULL;
	}
	struct Jit68Block* b = &jit68Table[(from & 0xffffff) >> 1 & ((1 << JIT68_TABLE_BITS) - 1)];  // (the PC's 32 bits kept)
	jit68Entered(b, from);
	return irqNear && b->clocks > clocksAhead() ? NULL : b->code;
}

// ARQ_GEN_JITCHECK: a block run on the interpreter too, from the same state, when it touched only RAM and
// the cartridge (one block at a time: no links taken); what differs said.
static void jit68Checked(const a64ins* code, u32 from) {
	struct Jit68Block* b = &jit68Table[(from & 0xffffff) >> 1 & ((1 << JIT68_TABLE_BITS) - 1)];
	struct M68000 before = m68k;
	static u16 ram[0x8000], compiledRam[0x8000];
	memcpy(ram, md.cpu.ram, sizeof(ram));
	u32 reads = idleReads, comm = idleComm, writes = idleWrites, owedBefore = owed;
	u64 clockBefore = md.cpuThread.clock;
	int externalBefore = md.cpu.refresh.external, ramBefore = md.cpu.refresh.ram;
	((void (*)(void)) (void*) code)();
	if (idleReads != reads || idleComm != comm || md.cpuThread.clock < clockBefore) {
		return;  // (it reached past memory, or a frame ended: not run again)
	}
	struct M68000 compiled = m68k;
	memcpy(compiledRam, md.cpu.ram, sizeof(ram));
	bool early = jit68Stop;
	m68k = before;
	memcpy(md.cpu.ram, ram, sizeof(ram));
	owed = owedBefore;
	md.cpuThread.clock = clockBefore;
	md.cpu.refresh.external = externalBefore, md.cpu.refresh.ram = ramBefore;
	idleWrites = writes;
	// (the whole block, unless the compiled run left early after an access: then as far as it went)
	for (u8 n = 0; n < b->count && (!early || !n || m68k.r.pc != compiled.r.pc); ++n) {
		m68kInstruction();
	}
	bool same = !memcmp(compiled.r.d, m68k.r.d, sizeof(m68k.r.d)) && !memcmp(compiled.r.a, m68k.r.a, sizeof(m68k.r.a)) &&
	            compiled.r.pc == m68k.r.pc && compiled.r.ir == m68k.r.ir && compiled.r.irc == m68k.r.irc && compiled.r.c == m68k.r.c &&
	            compiled.r.v == m68k.r.v && compiled.r.z == m68k.r.z && compiled.r.n == m68k.r.n && compiled.r.x == m68k.r.x &&
	            !memcmp(compiledRam, md.cpu.ram, sizeof(ram));
	static unsigned reported;
	if (!same && reported++ < 40) {
		fprintf(stderr, "jit %06x (%u instructions, first %04x) DIFFERS", from, b->count, before.r.ir);
		for (int n = 0; n < 8; ++n) {
			if (compiled.r.d[n] != m68k.r.d[n]) fprintf(stderr, " d%d %08x/%08x", n, compiled.r.d[n], m68k.r.d[n]);
			if (compiled.r.a[n] != m68k.r.a[n]) fprintf(stderr, " a%d %08x/%08x", n, compiled.r.a[n], m68k.r.a[n]);
		}
		fprintf(stderr, " pc %06x/%06x ccr %d%d%d%d%d/%d%d%d%d%d%s\n", compiled.r.pc, m68k.r.pc, compiled.r.x, compiled.r.n, compiled.r.z, compiled.r.v,
		        compiled.r.c, m68k.r.x, m68k.r.n, m68k.r.z, m68k.r.v, m68k.r.c, memcmp(compiledRam, md.cpu.ram, sizeof(ram)) ? " ram" : "");
	}
}

static void jit68Run(const a64ins* code, u32 from, bool checking) {
	jit68Stop = 0;
	jit68LinkSite = NULL;
	// (linked blocks run on until the next event, or where an interrupt may come with it, while any block
	// ends before it; checking, one block at a time)
	u32 ahead = clocksAhead(), whole = irqNear ? JIT68_LINKED : 0;
	jit68Limit = checking || ahead < whole ? 0 : ahead - whole;
	jit68Limit -= jit68Limit / 40;  // (the refreshes to come)
	jit68Refresh = mdC2 ? 0 : jit68RefreshAt(from);
	jit68Stays = arq_genMode == MODE_FAST && !checking && !md.megaCD && !md.trace;
	if (checking) {
		jit68Checked(code, from);
	} else {
		((void (*)(void)) (void*) code)();
	}
	cpuPay();
	jit68Refresh = 0;
	jit68LinkMade();
}
#else
typedef u32 a64ins;
static const a64ins* jit68Block(u32 from) {
	(void) from;
	return NULL;
}
static void jit68Run(const a64ins* code, u32 from, bool checking) {
	(void) code, (void) from, (void) checking;
}
#endif

void mdRunFrame(void) {
	if (replayFrames) {
		--replayFrames;
		if (!replayStarted) {
			replayPoint(false);
		}
	}
	replayStarted = false;
	static int checking = -1;
	if (checking < 0) {
		checking = getenv("ARQ_GEN_JITCHECK") != NULL;
	}
	if (arq_genMode == MODE_BALANCED) {
		mdRenderSoundStart();  // (from a frame's start: no samples made yet this frame)
	}
	while (!md.pending) {
		u32 from = m68k.r.pc - 4;
		const a64ins* code = arq_genMode != MODE_EXACT ? jit68Block(from) : NULL;
		if (code) {
			jit68Run(code, from, checking);
		} else {
			cpuMain();
		}
		cpuPay();
		if (arq_genMode != MODE_EXACT) {
			idleWatch(from);
		}
	}
	if (catchAt) {
		// Balanced: the frame's sound made up to the 68000's last wait, as Exact has it.
		if (md.opn2Thread.clock < waited) {
			mdOpn2RunTo(waited);
		}
		if (md.psgThread.clock < waited) {
			mdPsgRunTo(waited);
		}
	}
	if (mdPico) {
		picoRunTo(md.cpuThread.clock);  // (the frame's speech all made)
	}
	if (mdC2) {
		c2RunTo(md.cpuThread.clock);
		c2Frame();
	}
	if (mdRenderFm()) {
		mdRenderFence();  // (the FM samples made on the thread in the frame's sound before it's mixed)
	}
	// The oldest frame not yet returned.
	md.shown = md.heldAt < md.heldCount ? md.held[md.heldAt++] : md.picture;
	md.pending--;
}

void mdPower(bool reset) {
	catchAt = 0;
	irqNear = false;
	waited = mdSoundDue = 0;
	plainCart = !md.megaCD && !md.mega32X && md.cart.board == MD_BOARD_STANDARD && !md.cart.replayRom && !md.cart.upmem;
	mdPagesLost();
	cartPower();
	if (!reset && md.cart.replayRom) {
		replayPatch(false);
		memset(md.cart.replayRegs, 0, sizeof(md.cart.replayRegs));
		md.cart.replayGame = 0;
	}
	mdMegasdPower();
	if (md.mega32X) {
		m32xPower(reset);
	}
	if (md.megaCD) {
		mcdPower(reset);
	}
	md.bus.acquired = 0;

	m68kPower();
	threadCpuClock(&md.cpuThread, md.frequency / mdCpuDivider(), md.cpuClock);
	for (int n = 0; n < 1024; ++n) {
		md.cpu.tmss[n] = tmssRom ? (u16) (tmssRomBytes[n * 2] << 8 | tmssRomBytes[n * 2 + 1]) : 0xffff;
	}
	if (!reset) {
		memset(md.cpu.ram, 0xff, sizeof(md.cpu.ram));
	}
	md.cpu.io.version = tmss;
	md.cpu.io.romEnable = !tmss || mdPico;  // (a Pico has no boot ROM)
	md.cpu.io.vdpEnable[0] = !tmss;
	md.cpu.io.vdpEnable[1] = !tmss;
	memset(&md.cpu.refresh, 0, sizeof(md.cpu.refresh));
	memset(&md.cpu.state, 0, sizeof(md.cpu.state));
	mdCpuRaise(MD_IRQ_RESET);

	mdApuPower(reset);
	if (!reset) {
		mdVdpPower(reset);
		memset(md.canvas, 0, sizeof(u32) * MD_SCREEN_WIDTH * md.rows);
		memset(md.picture, 0, sizeof(u32) * MD_SCREEN_WIDTH * md.rows);
	}

	if (!reset) {
		for (int n = 0; n < 3; ++n) {
			md.ports[n].control = 0x00;
			md.ports[n].dataLatch = 0x7f;
			md.ports[n].dataLines = 0x7f;
			md.ports[n].serialControl = 0x00;
			md.ports[n].serialTxBuffer = 0xff;
			md.ports[n].serialRxBuffer = 0x00;
		}
		for (int n = 0; n < 4; ++n) {
			md.taps[n] = (struct MdPort) {.device = MD_PAD_CONTROL, .select = 1};
		}
		md.wayLatch = 0;
	}

	// Each part's clock starts at its place in ares's scheduler: the cartridge's is first, then the timers
	// of any six-button pads (made when they are plugged in, before the power is on).
	md.threadCount = 0;
	if (md.cart.rom) {
		// A cartridge's place is made when it is plugged in, before anything else.
		md.threads[md.threadCount++] = md.cart.board == MD_BOARD_SVP ? &md.cartThread : NULL;
	}
	for (int n = 0; n < 2; ++n) {
		if (md.ports[n].device == MD_PAD_FIGHTING || md.ports[n].device == MD_PAD_MOUSE) {
			threadFrequency(&md.padThread[n], md.ports[n].device == MD_PAD_MOUSE ? 2000000 : 1000000);
			md.threads[md.threadCount++] = &md.padThread[n];
		}
	}
	if (!md.cart.rom) {
		// With none plugged in, its place is made only now.
		md.threads[md.threadCount++] = NULL;
	}
	if (md.mega32X) {
		md.threads[md.threadCount++] = &m32x.thread;
		md.threads[md.threadCount++] = &m32x.pwm.thread;
	}
	if (md.megaCD) {
		md.threads[md.threadCount++] = &mcd.thread;
	}
	md.threads[md.threadCount++] = &md.cpuThread;
	md.threads[md.threadCount++] = &md.apuThread;
	md.threads[md.threadCount++] = &md.opn2Thread;
	md.threads[md.threadCount++] = &md.vdpThread;
	md.threads[md.threadCount++] = &md.psgThread;
	if (mdPico) {
		picoPower();
		md.threads[md.threadCount++] = &pico.thread;
	}
	if (mdPicoKeyboard) {
		picoKeyboardPower();
	}
	if (mdC2) {
		c2Power();
		md.threads[md.threadCount++] = &c2.thread;
	}
	for (u32 n = 0; n < md.threadCount; ++n) {
		if (md.threads[n]) {
			md.threads[n]->clock = n;
		}
	}
	if (md.cart.board == MD_BOARD_SVP) {
		md.cartThread.clock += md.cartThread.scalar * mdSvpBootClocks();
	}
	md.vdpDue = md.vdpUntil = md.vdpHorizon = 0;
	md.drawnFirst = ~0u, md.drawnLast = 0;
	md.vdpLazy = !md.mega32X && !md.megaCD && md.cart.board != MD_BOARD_SVP && !mdGun(md.ports[0].device) && !mdGun(md.ports[1].device);
	md.active = MD_ACTIVE_CPU;
}

// What ares's mia makes of a game: its header, and for the games it knows by their SHA-256, its table.

static const struct MdGame {
	u8 sha256[32];
	u8 ramMode;
	u32 ramSize;
	u8 ramEnable, eeprom;
	u32 eepromSize;
	u8 rsda, wsda, wscl, jcart, realtec;
} mdGames[] = {
#include "games.inc"
};

static bool hashIs(const u8* data, size_t size, const char* hex) {
	u8 digest[32];
	arqSha256(data, size, digest);
	for (int n = 0; n < 32; ++n) {
		unsigned byte;
		sscanf(hex + n * 2, "%2x", &byte);
		if (digest[n] != byte) {
			return false;
		}
	}
	return true;
}

static int identifyRegion(const u8* rom, size_t size, const char* name) {
	u32 offset = 0;
	if (!memcmp(&rom[0x180], "GM MK-1563 -00", 14) && size == 4 << 20) {
		offset = 0x200000;  // a 1994 lock-on platformer dumped with the game it locks onto: that game's header
	}
	// The field as ares's mia takes it: all sixteen bytes whatever they are (nothing, if the first is
	// zero), less the spaces at the end.
	const char* region = (const char*) &rom[0x1f0 + offset];
	size_t count = region[0] ? 16 : 0;
	while (count && region[count - 1] == ' ') {
		--count;
	}
	bool j = false, u = false, e = false;
	// A Pico's starts with the regions' bits as a digit ("8F": Europe, the French one).
	if (mdPico && count && region[0] >= '1' && region[0] <= '9') {
		count = 1;
	}
	// (Compared as C strings, so a zero ends it.)
	if (count >= 5 && !memcmp(region, "JAPAN", 5) && (count == 5 || !region[5])) {
		j = true;
	}
	if (count >= 6 && !memcmp(region, "EUROPE", 6) && (count == 6 || !region[6])) {
		e = true;
	}
	if (!j && !u && !e) {
		j = memchr(region, 'J', count) || memchr(region, 'K', count);
		u = memchr(region, 'U', count) != NULL;
		e = memchr(region, 'E', count) != NULL;
	}
	if (!j && !u && !e && count == 1) {
		int bits = region[0] >= '0' && region[0] <= '9' ? region[0] - '0' : region[0] >= 'A' && region[0] <= 'F' ? region[0] - 'A' + 10 : 0;
		j = bits & 1;
		u = bits & 4;
		e = bits & 8;
	}
	if (!j && !u && !e) {
		j = u = e = true;
	}
	// Many PAL games have wrong headers, so the name decides.
	if (name) {
		for (const char* at = name; *at; ++at) {
			if (!strncasecmp(at, "(Europe)", 8) || !strncasecmp(at, "(PAL)", 5)) {
				return MD_PAL;
			}
		}
	}
	// As ares's frontend picks by default.
	return u ? MD_NTSC_U : j ? MD_NTSC_J : MD_PAL;
}

static u8 svpRomBytes[2048];
static const u8* svpRom;

void mdSetSvpRom(const u8* rom) {
	svpRom = NULL;
	if (rom) {
		memcpy(svpRomBytes, rom, sizeof(svpRomBytes));
		svpRom = svpRomBytes;
	}
}

// The save memory and the board; a few games' ROMs are rearranged as their cartridges have them
// (*rom is a copy with 4 MiB of room).
static void identifyStorage(u8* rom, size_t* length) {
	struct MdCart* c = &md.cart;
	size_t size = *length;
	u8 digest[32];
	arqSha256(rom, size, digest);
	u32 offset = 0;
	if (!memcmp(&rom[0x180], "GM MK-1563 -00", 14) && size == 4 << 20) {
		offset = 0x200000;
	}
	u32 mode = 0, bytes = 0, address = 0x200000, enable = 0;
	if (rom[0x1b0 + offset] == 'R' && rom[0x1b1 + offset] == 'A') {
		const u8* at = &rom[0x1b4 + offset];
		u32 from = (u32) at[0] << 24 | at[1] << 16 | at[2] << 8 | at[3];
		u32 to = (u32) at[4] << 24 | at[5] << 16 | at[6] << 8 | at[7];
		if (!(from & 1) && !(to & 1)) {
			mode = 2;
			bytes = (to - from + 2) >> 1;
		}
		if ((from & 1) && (to & 1)) {
			mode = 3;
			bytes = (to - from + 2) >> 1;
		}
		if (!(from & 1) && (to & 1)) {
			mode = 1;
			bytes = to - from + 1;
		}
		address = from & ~1u;
	}
	const struct MdGame* game = NULL;
	for (size_t n = 0; n < sizeof(mdGames) / sizeof(mdGames[0]); ++n) {
		if (!memcmp(mdGames[n].sha256, digest, 32)) {
			game = &mdGames[n];
		}
	}
	if (game && game->ramMode) {
		mode = game->ramMode;
		bytes = game->ramSize;
	}
	if (game && game->ramEnable) {
		enable = 1;
	}

	// Two editions of a mid-1990s baseball game: 2 MiB of ROM, 32 KiB of RAM at $200001, and 1 MiB of ROM at $300000.
	static const char* const ramBetweenRoms[2][3] = {
		{"GM T-172026-04", "2712d5233e7e8f50a5a0ed954c404c16dd4bc20321ac19035bc8d3b07be10b72", "a912d184412f764cef828e36aa44868b1515bfa1730327acbe480c8b95179225"},
		{"GM T-172116-00", "979531ead09319a57ec6e3a892128782aa9713369ba4e400414ba0d26e6053cf", "306cfa0e742cf6ee5adc1d544fccb2ef3ed3c19716055a4daceb25a2ad5aadcf"},
	};
	for (int n = 0; n < 2; ++n) {
		if (!memcmp(&rom[0x180], ramBetweenRoms[n][0], 14) && size >= 3 << 20 && hashIs(rom, 2 << 20, ramBetweenRoms[n][1])) {
			if (hashIs(&rom[2 << 20], 1 << 20, ramBetweenRoms[n][2])) {
				if (size < 4 << 20) {
					memset(&rom[size], 0, (4 << 20) - size);
				}
				size = 4 << 20;
				memcpy(&rom[3 << 20], &rom[2 << 20], 1 << 20);
				enable = 1;
			} else if (size == 4 << 20 && hashIs(&rom[3 << 20], 1 << 20, ramBetweenRoms[n][2])) {
				enable = 1;
			}
		}
	}
	// A 1991 platformer (the World release, revision A): 512 KiB wired without A18 and A19, A20 as A19: each
	// half four times over.
	if (hashIs(rom, *length, "44c96f106b966d55131473ea6554522279953c73cf33e2ad34abc73f1bcc465d")) {
		size = 2 << 20;
		for (int n = 0; n < 4; ++n) {
			memcpy(&rom[(1 << 20) + n * (256 << 10)], &rom[256 << 10], 256 << 10);
		}
		for (int n = 1; n < 4; ++n) {
			memcpy(&rom[n * (256 << 10)], &rom[0], 256 << 10);
		}
	}
	// An unlicensed Taiwanese platformer: past its protection.
	if (hashIs(rom, *length, "e0a310c89961d781432715f71ce92d2d559fc272a7b46ea7b77383365b27ce21")) {
		rom[0x0123e4] = 0x60;
		rom[0x0123e5] = 0x2a;
	}
	*length = size;

	c->board = game && game->realtec ? MD_BOARD_REALTEC : game && game->jcart ? MD_BOARD_JCART : MD_BOARD_STANDARD;
	// The SVP cartridge (a 1994 racing game, the one game made for the chip), by the CRC-32 of the name in its
	// header (control characters as spaces, runs of spaces as one).
	char title[49] = {0};
	int titleLength = 0;
	for (int n = 0; n < 48; ++n) {
		char ch = rom[0x150 + n] < 0x20 || rom[0x150 + n] > 0x7e ? ' ' : (char) rom[0x150 + n];
		if (ch == ' ' && (titleLength == 0 || title[titleLength - 1] == ' ')) {
			continue;
		}
		title[titleLength++] = ch;
	}
	while (titleLength && title[titleLength - 1] == ' ') {
		--titleLength;
	}
	title[titleLength] = 0;
	if (titleLength == 13 && arqCrc32(title, 13) == 0x80edc4d5) {
		c->board = MD_BOARD_SVP;
		md.svp.haveRom = svpRom != NULL;
		for (int n = 0; svpRom && n < 1024; ++n) {
			md.svp.srom[n] = (u16) (svpRom[n * 2] << 8 | svpRom[n * 2 + 1]);
		}
		return;
	}
	if (c->board == MD_BOARD_REALTEC) {
		return;
	}
	if (!memcmp(&rom[0x183], "T-5740", 6)) {
		c->board = MD_BOARD_T5740;
		return;
	}
	// Another edition of a football game the table has, on the same board: it stops at a coloured screen
	// when nothing answers it at $200001.
	static const struct MdGame football = {.eeprom = M24C_M24C02, .eepromSize = 256, .rsda = 0, .wsda = 0, .wscl = 8};
	if (!game && !memcmp(&rom[0x183], "T-081276", 8)) {
		game = &football;
	}
	if (game && game->eeprom && game->eepromSize) {
		// An EEPROM comes before any RAM, and never below $200000. (One header gives 200001 in decimal, which is
		// inside the ROM: the game then fails its own checksum.)
		c->sramAddr = address < 0x200000 ? 0x200000 : address;
		c->sramSize = 1;
		// (The table's type 13, the X24C02, is read and written as an M24C02 is.)
		c->m24c = calloc(1, sizeof(struct M24c));
		m24cLoad(c->m24c, game->eeprom <= M24C_M24C512 ? game->eeprom : M24C_M24C02);
		c->rsda = game->rsda;
		c->wsda = game->wsda;
		c->wscl = game->wscl;
	} else if (mode && bytes) {
		c->ramMode = (u8) mode;
		c->sramAddr = address;
		c->sramSize = bytes << 1;
		c->ramSize = mode == 1 ? bytes >> 1 : bytes;
		c->ramEnable = (u8) enable;
	}
}

// A 32X game's region and save memory, as ares's mia works them out (its own rules, not the Mega Drive's).

static int identifyRegion32x(const u8* rom, size_t size) {
	const char* region = (const char*) &rom[0x1f0];
	size_t count = region[0] ? 16 : 0;
	while (count && region[count - 1] == ' ') {
		--count;
	}
	// One game uses the single letter that means both Europe and America.
	if (count && region[0] == 'E' && hashIs(rom, size, "2f9b6017258fbb1c37d81df07c68d5255495d3bf76d9c7b680ff66bccf665750")) {
		return MD_NTSC_U;
	}
	bool j = memchr(region, 'J', count) != NULL, u = memchr(region, 'U', count) != NULL, e = memchr(region, 'E', count) != NULL;
	if (!j && !u && !e && count == 1) {
		int bits = region[0] >= '0' && region[0] <= '9' ? region[0] - '0' : region[0] >= 'A' && region[0] <= 'F' ? region[0] - 'A' + 10 : 0;
		j = bits & 1;
		u = bits & 4;
		e = bits & 8;
	}
	if (!j && !u && !e) {
		j = u = e = true;
	}
	return u ? MD_NTSC_U : j ? MD_NTSC_J : MD_PAL;
}

static void identifyStorage32x(const u8* rom, size_t size) {
	struct MdCart* c = &md.cart;
	int eeprom = hashIs(rom, size, "092ad8896ea7784d2feb7f17b1a348562588a361c50de6ade722a5c5cce698d5")   ? M24C_M24C02
	             : hashIs(rom, size, "7f7e1059671a99405e3782cd9b4e5d4025ee4bb122a89357b95b0fcac512f74f") ? M24C_M24C04
	                                                                                                      : 0;
	u32 mode = 0, bytes = 0, address = 0;
	if (rom[0x1b0] == 'R' && rom[0x1b1] == 'A') {
		const u8* at = &rom[0x1b4];
		u32 from = (u32) at[0] << 24 | at[1] << 16 | at[2] << 8 | at[3];
		u32 to = (u32) at[4] << 24 | at[5] << 16 | at[6] << 8 | at[7];
		if (!(from & 1) && !(to & 1)) {
			mode = 2;
			bytes = (to - from + 2) >> 1;
		}
		if ((from & 1) && (to & 1)) {
			mode = 3;
			bytes = (to - from + 2) >> 1;
		}
		if (!(from & 1) && (to & 1)) {
			mode = 1;
			bytes = to - from + 1;
		}
		address = from & ~1u;
	}
	if (eeprom) {
		c->sramAddr = 0x200000;
		c->sramSize = 1;
		c->m24c = calloc(1, sizeof(struct M24c));
		m24cLoad(c->m24c, eeprom);
		c->rsda = 0;
		c->wsda = 0;
		c->wscl = 8;
	} else if (mode && bytes) {
		c->ramMode = (u8) mode;
		c->sramAddr = address;
		c->sramSize = bytes << 1;
		c->ramSize = mode == 1 ? bytes >> 1 : bytes;
	}
}

static int padTypes[2] = {MD_PAD_CONTROL, MD_PAD_CONTROL};

// The pads that keep time of their own (six buttons, the mouse) in the threads, and no others.
static void padThreads(void) {
	for (int port = 0; port < 2; ++port) {
		struct Thread* t = &md.padThread[port];
		int device = md.ports[port].device;
		bool listed = false;
		for (u32 n = 0; n < md.threadCount; ++n) {
			listed |= md.threads[n] == t;
			md.threads[n] = md.threads[n] == t && device != MD_PAD_FIGHTING && device != MD_PAD_MOUSE ? NULL : md.threads[n];
		}
		if ((device == MD_PAD_FIGHTING || device == MD_PAD_MOUSE) && !listed && md.threadCount < sizeof(md.threads) / sizeof(md.threads[0])) {
			threadFrequency(t, device == MD_PAD_MOUSE ? 2000000 : 1000000);
			t->clock = md.cpuThread.clock;
			md.threads[md.threadCount++] = t;
		}
	}
}

bool mdActionReplay(const u8* rom, size_t size) {
	struct MdCart* c = &md.cart;
	if (size != 32 << 10 || memcmp(&rom[0x120], "ACTION REPLAY   ", 16) || c->board != MD_BOARD_STANDARD || md.mega32X || md.megaCD) {
		return false;
	}
	c->replayRom = malloc(sizeof(u16) * (16 << 10));
	for (u32 n = 0; n < 16 << 10; ++n) {
		c->replayRom[n] = (u16) (rom[n * 2] << 8 | rom[n * 2 + 1]);
	}
	mdPower(false);
	return true;
}

void mdActionReplaySwitch(bool on) {
	struct MdCart* c = &md.cart;
	c->replaySwitch = on;
	if (c->replayGame) {
		replayPatch(on);
	}
}

bool mdLockOn(const u8* top, size_t topSize, const u8* chip, size_t chipSize) {
	struct MdCart* c = &md.cart;
	if (topSize != 2 << 20 || c->board != MD_BOARD_STANDARD || c->romSize > 1 << 20 || md.mega32X || md.megaCD) {
		return false;
	}
	u16* rom = malloc(sizeof(u16) * (2 << 20));
	for (u32 n = 0; n < 1 << 20; ++n) {
		rom[n] = (u16) (top[n * 2] << 8 | top[n * 2 + 1]);
		rom[(1 << 20) + n] = c->rom[n & c->romMask];
	}
	free(c->rom);
	c->rom = rom;
	c->romSize = 2 << 20, c->romMask = (2 << 20) - 1;
	if (chip && chipSize == 256 << 10) {
		c->upmem = malloc(sizeof(u16) * (128 << 10));
		for (u32 n = 0; n < 128 << 10; ++n) {
			c->upmem[n] = (u16) (chip[n * 2] << 8 | chip[n * 2 + 1]);
		}
	}
	mdPower(false);
	return true;
}

// A mouse as it is when it is plugged in: its lines high and the first nibbles it sends.
static void plugMice(void) {
	static const u8 status[10] = {0x0, 0xb, 0xf, 0xf};
	for (int n = 0; n < 2; ++n) {
		struct MdPort* port = &md.ports[n];
		port->th = port->tr = port->tl = 1;
		port->index = 0;
		port->timeout = 0;
		memcpy(port->status, status, sizeof(status));
	}
}
static bool loading32x;
static bool ramCart;  // for Mega CD games loaded from now on

void mdPlug(int port, int device) {
	struct MdPort* p = &md.ports[port & 1];
	if (p->device == device) {
		return;
	}
	// the 4-Way Play takes both ports; taking it out of one leaves a pad in the other
	int other = md.ports[~port & 1].device;
	if (device == MD_PAD_4WAY_PLAY || other == MD_PAD_4WAY_PLAY) {
		md.ports[port & 1].device = (u8) device;
		mdPlug(~port & 1, device == MD_PAD_4WAY_PLAY ? MD_PAD_4WAY_PLAY : MD_PAD_CONTROL);
		p->device = MD_PAD_NONE;
	}
	u8 control = p->control, dataLatch = p->dataLatch, dataLines = p->dataLines;
	u8 serialControl = p->serialControl, serialTxBuffer = p->serialTxBuffer, serialRxBuffer = p->serialRxBuffer;
	memset(p, 0, sizeof(*p));
	p->control = control, p->dataLatch = dataLatch, p->dataLines = dataLines;
	p->serialControl = serialControl, p->serialTxBuffer = serialTxBuffer, p->serialRxBuffer = serialRxBuffer;
	p->device = (u8) device;
	p->select = 1;
	if (device == MD_PAD_MOUSE) {
		static const u8 status[10] = {0x0, 0xb, 0xf, 0xf};
		p->th = p->tr = p->tl = 1;
		memcpy(p->status, status, sizeof(status));
	}
	if (device == MD_PAD_TEAM_PLAYER) {
		p->th = p->tr = 1;
	}
	if (device == MD_PAD_XE1AP) {
		p->th = 1, p->counter = 11;
		memset(md.xeAxis[port & 1], 128, 3);
	}
	padThreads();
	// a light gun's pulse comes from the VDP at its own time: no running ahead of it
	md.vdpLazy = md.vdpLazy && !mdGun(device);
}



u8* mdSaveMemory(size_t* size) {
	const struct MdCart* c = &md.cart;
	if (mdC2) {
		*size = sizeof(md.cpu.ram);  // (the board's RAM has a battery)
		return (u8*) md.cpu.ram;
	}
	if (c->m24c) {
		*size = m24cSize(c->m24c);
		return c->m24c->memory;
	}
	if (c->ram) {
		*size = (size_t) (c->ramMask + 1) * (c->ramMode == 1 ? 2 : 1);
		return c->ram;
	}
	*size = 0;
	return NULL;
}

void mdSetCpuClock(int quarters) {
	md.cpuClock = (u8) (quarters < 1 ? 1 : quarters > 16 ? 16 : quarters);
	threadCpuClock(&md.cpuThread, md.frequency / mdCpuDivider(), md.cpuClock);
}

void mdSetRamCart(bool on) {
	ramCart = on;
}

u8* mdRamCart(size_t* size) {
	*size = md.megaCD && mcd.cartRamId ? sizeof(mcd.cartRam) : 0;
	return *size ? mcd.cartRam : NULL;
}

u8* mdBackupRam(size_t* size) {
	*size = md.megaCD ? sizeof(mcd.bram) : 0;
	return md.megaCD ? mcd.bram : NULL;
}

// A state: a header, the structs as they are, an SH-2's "waiting on" as an index, then the save memory.
// What points somewhere (the ROM, the save memory, the disc, the pictures, the frontend's functions)
// stays as the game loaded now has it.
struct StateHeader {
	char magic[8];
	u32 size, mega32X, megaCD, ram;
};

static u32 cartRamBytes(void) {
	size_t size;
	return mdC2 ? 0 : md.cart.m24c ? (u32) sizeof(struct M24c) : mdSaveMemory(&size) ? (u32) size : 0;
}

// The rows of the picture being drawn that a state keeps: those drawn on since the frame began.
static u32 drawnRows(void) {
	return md.drawnFirst <= md.drawnLast ? md.drawnLast - md.drawnFirst + 1 : 0;
}

// The finished pictures not yet returned (the 68000 held up while the VDP finished more than one frame):
// the newest, and the older ones queued.
static u32 waitingPictures(u32 pending, u32 heldCount, u32 heldAt) {
	return pending ? 1 + (heldCount - heldAt) : 0;
}

// What a state holds before its pictures: the header, the structs and the save memory.
static size_t stateBase(void) {
	size_t size = sizeof(struct StateHeader) + sizeof(md) + cartRamBytes();
	if (md.megaCD) {
		size += sizeof(mcd);
	}
	if (md.mega32X) {
		size += m32xStateSize();
	}
	if (mdPico) {
		size += sizeof(pico);
	}
	if (mdPicoKeyboard) {
		size += sizeof(picoKeyboard);
	}
	if (mdC2) {
		size += sizeof(c2);
	}
	return size;
}

// The pictures in a state (the rows drawn since the frame began, then those finished and waiting) are run
// length coded into a reserve of fixed size, so a state is as long all game as when the game loaded: a
// frontend sizes its buffers once (netplay's rollback, for one), while a long DMA can hold the 68000 up
// for frames as the VDP finishes picture after picture. The reserve: the words coded, what it keeps
// (STATE_ROWS, STATE_PICTURES), then the code, a word each: a run along a row, its length (up to a row's)
// over the pixel's 21 bits (the canvas holds colour numbers, not colours); or with no length, CODE_SAME
// (a waiting picture the same as the one before it), CODE_REPEAT and a count (the row before, over
// again), CODE_RUN with a length and a pixel (a run of a pixel too wide). What doesn't fit is left out,
// its pixels black after a load: the console itself is all there still, only a frame or two shown are
// wrong.
enum { STATE_RESERVE = 256 * 1024, STATE_ROWS = 1, STATE_PICTURES = 2 };
enum { CODE_PIXEL = 21, CODE_SAME = 0, CODE_REPEAT = 1, CODE_RUN = 2 };
static u32 stateCode[STATE_RESERVE / sizeof(u32)];
// The reserve's last words: what runs depend on that isn't in the structs. A state from before it was kept has
// zeros there. (Nothing of it needs keeping in Exact.)
struct StateMore {
	u32 mark;
	u32 mcdAsked;
	u32 owing[4];      // the sub 68000's clocks (mcdCpuOwing), and one spare
	u64 lineBusy[5];   // the VDP's (mdVdpLineBusy)
};
enum { STATE_MORE = sizeof(struct StateMore) / sizeof(u32) };
static const u32 stateMoreMark = 0x4d4f5245;
#define STATE_CODE_END (stateCode + sizeof(stateCode) / sizeof(u32) - STATE_MORE)

// Words put at *at, up to end: false if they don't fit.
static bool codePut(u32** at, u32* end, u32 a, u32 b, u32 c, int count) {
	if (end - *at < count) {
		return false;
	}
	u32 const words[3] = {a, b, c};
	memcpy(*at, words, sizeof(u32) * (size_t) count);
	*at += count;
	return true;
}

// A picture's rows coded at *at, up to end (before: the picture coded before it, or NULL): false if they
// don't fit.
static bool codeRows(u32** at, u32* end, const u32* rows, u32 count, const u32* before) {
	if (before && count && !memcmp(rows, before, (size_t) count * MD_SCREEN_WIDTH * sizeof(u32))) {
		return codePut(at, end, CODE_SAME, 0, 0, 1);
	}
	for (u32 y = 0; y < count; ++y) {
		const u32* row = rows + (size_t) y * MD_SCREEN_WIDTH;
		if (y && !memcmp(row, row - MD_SCREEN_WIDTH, MD_SCREEN_WIDTH * sizeof(u32))) {
			u32 n = 1;
			while (y + n < count && !memcmp(row + (size_t) n * MD_SCREEN_WIDTH, row - MD_SCREEN_WIDTH, MD_SCREEN_WIDTH * sizeof(u32))) {
				++n;
			}
			if (!codePut(at, end, CODE_REPEAT, n, 0, 2)) {
				return false;
			}
			y += n - 1;
			continue;
		}
		for (u32 x = 0; x < MD_SCREEN_WIDTH;) {
			u32 n = 1;
			while (x + n < MD_SCREEN_WIDTH && row[x + n] == row[x]) {
				++n;
			}
			if (!(row[x] >> CODE_PIXEL ? codePut(at, end, CODE_RUN, n, row[x], 3) : codePut(at, end, n << CODE_PIXEL | row[x], 0, 0, 1))) {
				return false;
			}
			x += n;
		}
	}
	return true;
}

// Rows decoded from *at, up to end, into rows (NULL: only checked; before: the picture decoded before
// it, if one was): false if the code is wrong.
static bool decodeRows(const u32** at, const u32* end, u32* rows, u32 count, bool hasBefore, const u32* before) {
	if (hasBefore && count && *at < end && **at == CODE_SAME) {
		++*at;
		if (rows) {
			memcpy(rows, before, (size_t) count * MD_SCREEN_WIDTH * sizeof(u32));
		}
		return true;
	}
	for (u32 y = 0; y < count; ++y) {
		if (*at < end && **at == CODE_REPEAT) {
			if (end - *at < 2) {
				return false;
			}
			u32 const n = (*at)[1];
			if (!y || !n || n > count - y) {
				return false;
			}
			*at += 2;
			for (u32 k = 0; k < n && rows; ++k) {
				memcpy(rows + (size_t) (y + k) * MD_SCREEN_WIDTH, rows + (size_t) (y - 1) * MD_SCREEN_WIDTH, MD_SCREEN_WIDTH * sizeof(u32));
			}
			y += n - 1;
			continue;
		}
		for (u32 x = 0; x < MD_SCREEN_WIDTH;) {
			if (*at >= end) {
				return false;
			}
			u32 n = **at >> CODE_PIXEL, pixel = **at & ((1u << CODE_PIXEL) - 1);
			if (n) {
				++*at;
			} else if (**at == CODE_RUN && end - *at >= 3) {
				n = (*at)[1], pixel = (*at)[2];
				*at += 3;
			} else {
				return false;
			}
			if (!n || n > MD_SCREEN_WIDTH - x) {
				return false;
			}
			for (u32 k = 0; k < n && rows; ++k) {
				rows[(size_t) y * MD_SCREEN_WIDTH + x + k] = pixel;
			}
			x += n;
		}
	}
	return true;
}

// The pictures coded into stateCode: what it keeps.
static u32 codePictures(void) {
	u32* const end = STATE_CODE_END;
	u32* at = stateCode + 2;
	u32 keeps = 0;
	if (codeRows(&at, end, md.canvas + (size_t) (drawnRows() ? md.drawnFirst : 0) * MD_SCREEN_WIDTH, drawnRows(), NULL)) {
		keeps = STATE_ROWS;
		u32* const rowsEnd = at;
		bool fits = !md.pending || codeRows(&at, end, md.picture, md.rows, NULL);
		for (u32 n = md.heldAt; fits && md.pending && n < md.heldCount; ++n) {
			fits = codeRows(&at, end, md.held[n], md.rows, n == md.heldAt ? md.picture : md.held[n - 1]);
		}
		if (fits) {
			keeps |= STATE_PICTURES;
		} else {
			at = rowsEnd;
		}
	} else {
		at = stateCode + 2;
	}
	stateCode[0] = (u32) (at - stateCode - 2), stateCode[1] = keeps;
	memset(at, 0, (size_t) (end - at) * sizeof(u32));
	struct StateMore more = {.mark = stateMoreMark, .mcdAsked = mcdAsked};
	mcdCpuOwing(more.owing, false);
	mdVdpLineBusy(more.lineBusy, false);
	memcpy(end, &more, sizeof(more));
	return keeps;
}

size_t mdStateSize(void) {
	return stateBase() + STATE_RESERVE;
}

bool mdSavesReplay = true;

void mdStateSave(u8* state) {
	mdRenderFence();  // the canvas drawn
	if (md.cart.board == MD_BOARD_SVP) {
		mdSvpSync();
	}
	if (mdSavesReplay) {
		replayPoint(false);  // (what a load puts afresh, put so here too: see md.h)
		replayFrames = 60;
	}
	struct StateHeader h = {"armGEN2", (u32) mdStateSize(), md.mega32X, md.megaCD, cartRamBytes()};
	memcpy(state, &h, sizeof(h));
	u8* at = state + sizeof(h);
	memcpy(at, &md, sizeof(md));
	at += sizeof(md);
	if (md.megaCD) {
		memcpy(at, &mcd, sizeof(mcd));
		at += sizeof(mcd);
	}
	if (md.mega32X) {
		m32xStateSave(at);
		at += m32xStateSize();
	}
	if (mdPico) {
		memcpy(at, &pico, sizeof(pico));
		at += sizeof(pico);
	}
	if (mdPicoKeyboard) {
		memcpy(at, &picoKeyboard, sizeof(picoKeyboard));
		at += sizeof(picoKeyboard);
	}
	if (mdC2) {
		memcpy(at, &c2, sizeof(c2));
		at += sizeof(c2);
	}
	size_t size;
	if (md.cart.m24c) {
		memcpy(at, md.cart.m24c, sizeof(struct M24c));
	} else if (md.cart.ram && mdSaveMemory(&size)) {
		memcpy(at, md.cart.ram, size);
	}
	at += cartRamBytes();
	codePictures();
	memcpy(at, stateCode, sizeof(stateCode));
}

bool mdStateLoad(const u8* state, size_t size) {
	mdRenderFence();  // nothing left drawing on the canvas
	struct StateHeader h;
	if (size < sizeof(h)) {
		return false;
	}
	memcpy(&h, state, sizeof(h));
	// (a state from arqGEN 1.0: its pictures as they are, its length theirs)
	bool const coded = !memcmp(h.magic, "armGEN2", 8);
	if ((!coded && memcmp(h.magic, "armGEN", 7)) || h.size != size || size < sizeof(h) + sizeof(md) || h.mega32X != md.mega32X || h.megaCD != md.megaCD) {
		return false;
	}
	// (a state from before the game's EEPROM was known has none)
	bool const noEeprom = md.cart.m24c && !h.ram;
	if (h.ram != cartRamBytes() && !noEeprom) {
		return false;
	}
	const u8* at = state + sizeof(h);
	u32 first, last;
	memcpy(&first, at + offsetof(struct Md, drawnFirst), sizeof(first));
	memcpy(&last, at + offsetof(struct Md, drawnLast), sizeof(last));
	size_t rows = first <= last ? last - first + 1 : 0;
	u32 pending, heldCount, heldAt;
	memcpy(&pending, at + offsetof(struct Md, pending), sizeof(pending));
	memcpy(&heldCount, at + offsetof(struct Md, heldCount), sizeof(heldCount));
	memcpy(&heldAt, at + offsetof(struct Md, heldAt), sizeof(heldAt));
	u32 const pictureRows = md.rows;  // (the pictures' size, from the game loaded)
	size_t const picture = (size_t) MD_SCREEN_WIDTH * pictureRows * sizeof(u32);
	u32 const pictures = heldAt <= heldCount ? waitingPictures(pending, heldCount, heldAt) : 0;
	size_t const base = stateBase() - (noEeprom ? cartRamBytes() : 0);
	if (heldAt > heldCount || pictures > 64 || size != base + (coded ? STATE_RESERVE : rows * MD_SCREEN_WIDTH * sizeof(u32) + pictures * picture)
	    || (rows && (u64) last * MD_SCREEN_WIDTH >= (u64) MD_SCREEN_WIDTH * md.rows)) {
		return false;
	}
	u32 keeps = STATE_ROWS | STATE_PICTURES;
	if (coded) {
		memcpy(stateCode, state + base, sizeof(stateCode));
		const u32* code = stateCode + 2;
		const u32* const end = code + (stateCode[0] <= sizeof(stateCode) / sizeof(u32) - 2 ? stateCode[0] : 0);
		keeps = stateCode[1];
		bool ok = stateCode[0] <= sizeof(stateCode) / sizeof(u32) - 2 && !(keeps & ~(STATE_ROWS | STATE_PICTURES)) && (keeps & STATE_ROWS || !(keeps & STATE_PICTURES));
		ok = ok && (!(keeps & STATE_ROWS) || decodeRows(&code, end, NULL, (u32) rows, false, NULL));
		for (u32 n = 0; ok && keeps & STATE_PICTURES && n < pictures; ++n) {
			ok = decodeRows(&code, end, NULL, pictureRows, n > 0, NULL);
		}
		if (!ok || code != end) {
			return false;
		}
	}
	catchAt = 0;
	irqNear = false;
	mdVdpUnsettle();
	replayPatch(false);  // the ROM as it was, for the state's own patches
	struct Md live = md;
	u64 rates[THREADS];
	threadRates(live.threads, live.threadCount, rates);
	memcpy(&md, at, sizeof(md));
	at += sizeof(md);
	md.cart.rom = live.cart.rom, md.cart.ram = live.cart.ram, md.cart.m24c = live.cart.m24c, md.cart.upmem = live.cart.upmem, md.cart.replayRom = live.cart.replayRom;
	// What the cartridge is, from the one plugged in (the same in any state it saved): its memories'
	// sizes and masks, where its save RAM sits and how, and its board. The SPI EEPROM's address and page
	// to its 4 KiB and 32 bytes, and its bit counts to a byte's.
	md.cart.romSize = live.cart.romSize, md.cart.romMask = live.cart.romMask;
	md.cart.ramSize = live.cart.ramSize, md.cart.ramMask = live.cart.ramMask, md.cart.ramMode = live.cart.ramMode;
	md.cart.sramAddr = live.cart.sramAddr, md.cart.sramSize = live.cart.sramSize, md.cart.board = live.cart.board;
	md.cart.spi.address &= SPI_SIZE - 1;
	md.cart.spi.pageCount = md.cart.spi.pageCount < 32 ? md.cart.spi.pageCount : 32;
	md.cart.spi.inBits &= 7, md.cart.spi.outBits &= 7;
	bool const patched = md.cart.replayPatched && md.cart.replayRom;
	md.cart.replayPatched = 0;
	if (patched) {
		replayPatch(true);
	}
	md.megasd.disc = live.megasd.disc;
	md.canvas = live.canvas, md.picture = live.picture, md.shown = live.shown;
	md.held = live.held, md.heldCount = live.heldCount, md.heldAt = live.heldAt, md.heldCapacity = live.heldCapacity;
	memcpy(md.threads, live.threads, sizeof(md.threads));
	md.threadCount = live.threadCount;
	// What is attached and the picture's size, from the console as it is (the same in any state it saved).
	md.megaCD = live.megaCD, md.mega32X = live.mega32X, md.rows = live.rows;
	if (!frequencyFits(md.frequency, live.frequency) || (md.region == MD_PAL) != (live.region == MD_PAL)) {
		md.frequency = live.frequency, md.region = live.region;  // (a PAL picture has more rows than the others' memory)
	}
	mdVdpLoaded();
	md.cpu.minCyclesBetweenSyncs = live.cpu.minCyclesBetweenSyncs;
	md.cpu.cyclesUntilFullSync = md.cpu.cyclesUntilFullSync > 1 << 16 ? 0 : md.cpu.cyclesUntilFullSync;
	threadsLoaded(live.threads, live.threadCount, rates);  // (and again below, for the parts not read yet)
	// (what the VDP was last asked to run to may be just behind a frame's start, so just under 0)
	if (md.vdpHorizon > THREAD_FAR || md.vdpDue + THREAD_FAR > 2 * THREAD_FAR || md.vdpUntil + THREAD_FAR > 2 * THREAD_FAR) {
		md.vdpHorizon = 0, md.vdpDue = md.vdpUntil = md.vdpThread.clock;
	}
	if (md.cpu.state.stolenMcycles < 0 || md.cpu.state.stolenMcycles > 1 << 24) {
		md.cpu.state.stolenMcycles = 0;
	}
	if (!(md.megasd.counter >= 0 && md.megasd.counter < md.frequency)) {
		md.megasd.counter = 0;
	}
	for (unsigned n = 0; n < 7; ++n) {
		struct MdPort* port = n < 3 ? &md.ports[n] : &md.taps[n - 3];
		port->index = port->index < sizeof(port->status) ? port->index : 0;
	}
	padThreads();  // for the devices in the state
	md.trace = live.trace, md.psgSample = live.psgSample, md.opn2Sample = live.opn2Sample, md.megasdSample = live.megasdSample;
	memcpy(md.pads, live.pads, sizeof(md.pads));
	m68kLoaded();
	mdApuLoaded();
	// The bus is the VDP's only while a transfer from it goes on, and the Z80's only within a read or write of
	// its own (the VDP's FIFO's too, while it waits there): held by nobody, it would never be let go.
	if (!(md.vdp.command.pending && !md.vdp.dma.wait && md.vdp.dma.mode <= 1)) {
		md.bus.acquired &= ~(u32) MD_BUS_VDPDMA;
	}
	bool const theZ80s = md.bus.acquired & MD_BUS_APU && md.apu.running && md.apu.stage >= 3;  // (apuLoop has it let go at the latest)
	md.bus.acquired &= theZ80s ? MD_BUS_APU | MD_BUS_VDPFIFO | MD_BUS_VDPDMA : MD_BUS_VDPDMA;
	sn76489Loaded(&md.vdp.psg.chip);
	ym2612Loaded(&md.opn2.chip);
	struct StateMore more = {.mcdAsked = 1};  // (an older state: the sub 68000 is brought up once more than need be)
	if (coded && STATE_CODE_END[0] == stateMoreMark) {
		memcpy(&more, STATE_CODE_END, sizeof(more));
	}
	mcdAsked = more.mcdAsked;
	mcdCpuOwing(more.owing, true);
	mdVdpLineBusy(more.lineBusy, true);
	if (md.megaCD) {
		struct CompactDisc* disc = mcd.disc;
		void (*trace)(u32, u32) = mcd.trace;
		void (*pcmSample)(double, double) = mcd.pcmSample;
		void (*cddSample)(double, double) = mcd.cddSample;
		memcpy(&mcd, at, sizeof(mcd));
		at += sizeof(mcd);
		mcd.disc = disc, mcd.trace = trace, mcd.pcmSample = pcmSample, mcd.cddSample = cddSample;
		mcdStateLoaded();
		mcdCpuLoaded();
		mcdCdcLineSettle();
	}
	if (md.mega32X) {
		m32xStateLoad(at);
		at += m32xStateSize();
	}
	if (mdPico) {
		u8 buttons = pico.buttons;
		u16 x = pico.penX, y = pico.penY;
		memcpy(&pico, at, sizeof(pico));
		at += sizeof(pico);
		pico.buttons = buttons, pico.penX = x, pico.penY = y;  // (the player's hands stay where they are)
		struct PicoPcm* p = &pico.pcm;
		p->fifoRead &= 63, p->fifoWrite &= 63, p->audioClock &= 31;
		p->step = p->step < 0 ? 0 : p->step > 15 ? 15 : p->step;
		p->rate = p->rate ? p->rate : 1, p->clocks = p->clocks > 0 ? p->clocks : 4;
	}
	if (mdPicoKeyboard) {
		memcpy(&picoKeyboard, at, sizeof(picoKeyboard));
		at += sizeof(picoKeyboard);
	}
	if (mdC2) {
		memcpy(&c2, at, sizeof(c2));
		at += sizeof(c2);
		c2Loaded();
	}
	if (noEeprom) {
		m24cPower(md.cart.m24c);  // (what it holds stays)
		md.cart.rsda = live.cart.rsda, md.cart.wsda = live.cart.wsda, md.cart.wscl = live.cart.wscl;
		md.cart.eepromEnable = md.cart.wscl != 8;
	} else if (md.cart.m24c) {
		memcpy(md.cart.m24c, at, sizeof(struct M24c));
	} else if (md.cart.ram) {
		memcpy(md.cart.ram, at, h.ram);
	}
	at += h.ram;
	memset(md.canvas, 0, sizeof(u32) * MD_SCREEN_WIDTH * md.rows);
	const u32* code = stateCode + 2;
	const u32* const end = stateCode + sizeof(stateCode) / sizeof(u32);
	if (drawnRows() && keeps & STATE_ROWS) {
		u32* const rowsAt = md.canvas + (size_t) md.drawnFirst * MD_SCREEN_WIDTH;
		if (coded) {
			decodeRows(&code, end, rowsAt, drawnRows(), false, NULL);
		} else {
			memcpy(rowsAt, at, (size_t) drawnRows() * MD_SCREEN_WIDTH * sizeof(u32));
			at += (size_t) drawnRows() * MD_SCREEN_WIDTH * sizeof(u32);
		}
	}
	md.heldAt = md.heldCount = 0;
	for (u32 n = 0; n < pictures; ++n) {
		if (n && md.heldCount == md.heldCapacity) {
			md.held = realloc(md.held, sizeof(u32*) * ++md.heldCapacity);
			md.held[md.heldCount] = malloc(picture);
		}
		u32* const into = n ? md.held[md.heldCount++] : md.picture;
		const u32* const before = n == 1 ? md.picture : n ? md.held[md.heldCount - 2] : NULL;
		if (!coded) {
			memcpy(into, at, picture);
			at += picture;
		} else if (keeps & STATE_PICTURES) {
			decodeRows(&code, end, into, pictureRows, n > 0, before);
		} else {
			memset(into, 0, picture);
		}
	}
	threadsLoaded(live.threads, live.threadCount, rates);
	// The chips' rates come from the console's clock, or are their own. (The 68000's is the CPU Clock option's.)
	threadFrequency(&md.vdpThread, md.frequency);
	threadFrequency(&md.psgThread, md.frequency / 15.0);
	threadFrequency(&md.apuThread, md.frequency / 15.0);
	threadFrequency(&md.opn2Thread, md.frequency / 7.0);
	if (md.cart.board == MD_BOARD_SVP) {
		threadFrequency(&md.cartThread, 23000000);
		mdSvpUntil = 0;
	}
	if (md.megaCD) {
		threadFrequency(&mcd.thread, 12500000);
	}
	if (md.mega32X) {
		threadFrequency(&m32x.thread, md.frequency / 7.0 * 3.0);
		threadFrequency(&m32x.pwm.thread, md.frequency / 7.0 * 3.0);
	}
	mdRenderSync();
	waited = mdSoundDue = md.cpuThread.clock;
	// The page table made for what the state maps: the cartridge's compiled code kept if that is what it
	// was (the RAM's goes), else all of it.
	const u16* before[256];
	bool made = pagesMade;
	memcpy(before, readPages, sizeof(before));
	makePages();
	if (!made || memcmp(before, readPages, sizeof(before))) {
		jit68Lost();
	}
	replayPoint(true);
	if (mdSavesReplay) {
		replayFrames = 60;  // (as the machine that saved it went on)
	}
	return true;
}

void mdSetPads(int first, int second) {
	padTypes[0] = first;
	padTypes[1] = second;
}

static u32 roundUp(u32 size) {
	u32 rounded = 1;
	while (rounded < size) {
		rounded <<= 1;
	}
	return rounded;
}

// Whether a game is a Pico one: 0 by its header, 1 always, 2 never.
static int picoMode, picoKeyboardMode;

void mdSetPico(int mode) {
	picoMode = mode;
}

void mdSetPicoKeyboard(int mode) {
	picoKeyboardMode = mode;
}

static bool loadingC2;
static double c2Crystal;

bool mdLoad(const u8* rom, size_t size, const char* name, int region) {
	void (*psgSample)(double) = md.psgSample;
	void (*opn2Sample)(double, double) = md.opn2Sample;
	void (*trace)(u32, u32) = md.trace;
	void (*megasdSample)(double, double) = md.megasdSample;
	mdUnload();
	md.trace = trace;
	md.megasdSample = megasdSample;
	md.psgSample = psgSample;
	md.opn2Sample = opn2Sample;
	if (size < 0x800) {
		return false;
	}
	// (The one game whose region the rearranged ROM would change isn't one of those rearranged.)
	md.mega32X = loading32x;
	mdC2 = loadingC2;
	mdPico = !mdC2 && !md.mega32X && (picoMode == 1 || (!picoMode && picoIdentify(rom, size)));
	mdPicoKeyboard = mdPico && (picoKeyboardMode == 1 || (!picoKeyboardMode && picoKeyboardIdentify(rom, size)));
	md.region = (u8) (region >= 0 ? region : md.mega32X ? identifyRegion32x(rom, size) : identifyRegion(rom, size, name));
	md.frequency = mdC2 && c2Crystal ? c2Crystal : md.region == MD_PAL ? 4433618.75 * 12.0 : 315.0 / 88.0 * 1000000.0 * 15.0;
	// With a 32X the 68000 lets the parts it doesn't talk to all the time catch up less often.
	md.cpu.minCyclesBetweenSyncs = md.mega32X ? 14 : 0;

	struct MdCart* c = &md.cart;
	u8* image = malloc(size > 4 << 20 ? size : 4 << 20);
	memcpy(image, rom, size);
	if (md.mega32X) {
		identifyStorage32x(image, size);
	} else if (!mdC2) {
		identifyStorage(image, &size);
	}
	c->romSize = (u32) (size >> 1);
	c->romMask = roundUp(c->romSize) - 1;
	// (64 KiB at least: what the SH-2s' fetches are mapped by.)
	const size_t words = c->romMask + 1 > 0x8000 ? c->romMask + 1 : 0x8000;
	c->rom = malloc(sizeof(u16) * words);
	memset(c->rom, 0xff, sizeof(u16) * words);
	for (u32 n = 0; n < c->romSize; ++n) {
		c->rom[n] = (u16) (image[n * 2] << 8 | image[n * 2 + 1]);
	}
	free(image);
	if (c->board == MD_BOARD_T5740) {
		c->ramMask = SPI_SIZE - 1;
		c->ram = malloc(SPI_SIZE);
		memset(c->ram, 0xff, SPI_SIZE);
	} else if (c->ramMode) {
		c->ramMask = roundUp(c->ramSize) - 1;
		size_t bytes = (size_t) (c->ramMask + 1) * (c->ramMode == 1 ? 2 : 1);
		c->ram = malloc(bytes);
		memset(c->ram, 0xff, bytes);
	}

	md.rows = (md.region == MD_PAL ? 294 : 243) * 2;
	md.canvas = calloc(MD_SCREEN_WIDTH * md.rows, sizeof(u32));
	md.picture = calloc(MD_SCREEN_WIDTH * md.rows, sizeof(u32));
	md.ports[0].device = (u8) padTypes[0];
	md.ports[1].device = (u8) padTypes[1];
	md.ports[0].select = md.ports[1].select = 1;
	plugMice();
	mdPower(false);
	return true;
}

bool mdLoadC2(const u8* rom, size_t size, double crystal) {
	loadingC2 = true, c2Crystal = crystal;
	bool const ok = mdLoad(rom, size, "", MD_NTSC_U);
	loadingC2 = false;
	return ok;
}

bool mdLoad32x(const u8* rom, size_t size, const char* name, const u8* vectors, const u8* master, const u8* slave, int region) {
	m32xLoad(vectors, master, slave);
	loading32x = true;
	bool loaded = mdLoad(rom, size, name, region);
	loading32x = false;
	return loaded;
}

// Whether a disc is one for the Mega CD with a 32X: its header or its volume says 32X, or the 32X's
// start-up code is in its first file (one disc has it only there). Its first 64 sectors are looked through.
bool mdDiscWants32x(struct CompactDisc* disc) {
	for (unsigned t = 1; disc && t <= 99; ++t) {
		if (!discTrackValid(&disc->session.tracks[t]) || !discTrackIsData(&disc->session.tracks[t])) {
			continue;
		}
		enum { SECTORS = 64, HEAD = 32 * 2048 };
		static const char startup[] = "32X Initial Program";
		u8* data = calloc(SECTORS, 2048);
		u8 sector[2352] = {0};
		for (int n = 0; data && n < SECTORS; ++n) {
			discRead(disc, disc->session.tracks[t].indices[1].lba + n, sector);
			memcpy(data + n * 2048, sector + 16, 2048);
		}
		bool wants = false;
		for (u32 n = 0; data && !wants && n + sizeof(startup) - 1 <= SECTORS * 2048; ++n) {
			wants = (n + 3 <= HEAD && !memcmp(data + n, "32X", 3)) || !memcmp(data + n, startup, sizeof(startup) - 1);
		}
		free(data);
		return wants;
	}
	return false;
}

static bool loadingCd32x;

bool mdLoadCd32x(const u8* bios, size_t size, struct CompactDisc* disc, int region, const u8* vectors, const u8* master, const u8* slave) {
	m32xLoad(vectors, master, slave);
	loadingCd32x = true;
	bool loaded = mdLoadCd(bios, size, disc, region);
	loadingCd32x = false;
	return loaded;
}

bool mdLoadCd(const u8* bios, size_t size, struct CompactDisc* disc, int region) {
	void (*psgSample)(double) = md.psgSample;
	void (*opn2Sample)(double, double) = md.opn2Sample;
	void (*trace)(u32, u32) = md.trace;
	mdUnload();
	md.psgSample = psgSample;
	md.opn2Sample = opn2Sample;
	md.trace = trace;
	if (region < 0) {
		// As ares's mia: by which region's boot code the disc starts with; any, if it isn't one it knows.
		region = MD_NTSC_U;
		u8 sector[2352] = {0};
		for (unsigned t = 1; disc && t <= 99; ++t) {
			if (discTrackValid(&disc->session.tracks[t]) && discTrackIsData(&disc->session.tracks[t])) {
				discRead(disc, disc->session.tracks[t].indices[1].lba, sector);
				break;
			}
		}
		const u8* data = sector + 16;
		if (!memcmp(data, "SEGA", 4) && (!memcmp(data + 4, "DISCSYSTEM  ", 12) || !memcmp(data + 4, "BOOTDISC    ", 12))) {
			if (arqCrc32(data + 0x200, 340) == 0x4571f623) {
				region = MD_NTSC_J;
			} else if (arqCrc32(data + 0x200, 1390) == 0x6ffb4732) {
				region = MD_PAL;
			}
		}
	}
	md.region = (u8) region;
	md.megaCD = true;
	md.mega32X = loadingCd32x;  // (a 32X on the console too, with no cartridge in it)
	md.frequency = md.region == MD_PAL ? 4433618.75 * 12.0 : 315.0 / 88.0 * 1000000.0 * 15.0;
	md.cpu.minCyclesBetweenSyncs = md.mega32X ? 14 : 0;
	mcdLoad(bios, size, disc);
	if (ramCart) {
		// blank, and formatted as the BIOS formats one: the directory's last 64 bytes, with the blocks free
		static const u8 format[64] = {
			'_', '_', '_', '_', '_', '_', '_', '_', '_', '_', '_', 0, 0, 0, 0, 0x40,
			[32] = 'S', 'E', 'G', 'A', '_', 'C', 'D', '_', 'R', 'O', 'M', 0, 1, 0, 0, 0,
			'R', 'A', 'M', '_', 'C', 'A', 'R', 'T', 'R', 'I', 'D', 'G', 'E', '_', '_', '_',
		};
		u8* end = mcd.cartRam + sizeof(mcd.cartRam) - 64;
		memcpy(end, format, 64);
		u16 blocks = (u16) (sizeof(mcd.cartRam) / 64 - 3);
		for (int n = 0; n < 4; ++n) {
			end[16 + 2 * n] = (u8) (blocks >> 8), end[17 + 2 * n] = (u8) blocks;
		}
		mcd.cartRamId = 6;
		mcd.cartRamWritable = 1;
	}

	md.rows = (md.region == MD_PAL ? 294 : 243) * 2;
	md.canvas = calloc(MD_SCREEN_WIDTH * md.rows, sizeof(u32));
	md.picture = calloc(MD_SCREEN_WIDTH * md.rows, sizeof(u32));
	md.ports[0].device = (u8) padTypes[0];
	md.ports[1].device = (u8) padTypes[1];
	md.ports[0].select = md.ports[1].select = 1;
	plugMice();
	mdPower(false);
	return true;
}

bool mdLoadCartCd(const u8* rom, size_t size, const char* name, const u8* bios, size_t biosSize, struct CompactDisc* disc, int region) {
	if (!mdLoad(rom, size, name, region)) {
		compactDiscClose(disc);
		return false;
	}
	md.megaCD = true;
	mcdLoad(bios, biosSize, disc);
	mdPower(false);
	return true;
}

bool mdLoadCartMdPlus(const u8* rom, size_t size, const char* name, struct CompactDisc* disc, int region) {
	if (!mdLoad(rom, size, name, region)) {
		compactDiscClose(disc);
		return false;
	}
	md.megasd.disc = disc;
	mdMegasdPower();
	return true;
}

void mdUnload(void) {
	mdRenderStop();
	mdPico = mdPicoKeyboard = false;
	c2Unload();
	if (md.megasd.disc && !(md.megaCD && mcd.disc == md.megasd.disc)) {
		compactDiscClose(md.megasd.disc);
	}
	md.megasd.disc = NULL;
	if (md.megaCD) {
		compactDiscClose(mcd.disc);
		mcd.disc = NULL;
	}
	free(md.cart.rom);
	free(md.cart.upmem);
	free(md.cart.replayRom);
	free(md.cart.ram);
	free(md.cart.m24c);
	free(md.canvas);
	free(md.picture);
	for (u32 n = 0; n < md.heldCapacity; ++n) {
		free(md.held[n]);
	}
	free(md.held);
	memset(&md, 0, sizeof(md));
}

u32 mdColor(u32 index) {
	static const u8 lookup[4][8] = {
		{0, 29, 52, 70, 87, 101, 116, 130},        // shadow
		{0, 52, 87, 116, 144, 172, 206, 255},      // normal
		{130, 144, 158, 172, 187, 206, 228, 255},  // highlight
		{0},
	};
	if (index >= 1 << 15) {
		// a 32X pixel: five bits each of red, green and blue
		u32 r = index & 31, g = index >> 5 & 31, b = index >> 10 & 31;
		return (r << 3 | r >> 2) << 16 | (g << 3 | g >> 2) << 8 | (b << 3 | b >> 2);
	}
	u32 mode = index >> 9 & 3;
	return (u32) lookup[mode][index & 7] << 16 | (u32) lookup[mode][index >> 3 & 7] << 8 | lookup[mode][index >> 6 & 7];
}
