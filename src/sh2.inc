/* Copyright (c) 2004-2025 ares team, Near et al
 * Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Ported from ares (ISC); see LICENSES/ISC-ares.txt. */

// The SH-2 interpreter and the SH7604's cache, DMA controller, timers, serial port and interrupt
// controller (ares/component/processor/sh2), as ares runs them with its recompiler off: an instruction
// is one clock, and the rest of the time passes in the bus. Address errors aren't raised.
//
// The includer defines, before including this:
//   SH2_STEP(S, clocks)                        time passes
//   SH2_BUS_READ_BYTE/WORD/LONG(S, address)    the bus outside the chip
//   SH2_BUS_WRITE_BYTE/WORD/LONG(S, address, data)
//   SH2_OBSERVE(S, expression)                 a u64 read of anything but the registers
//   SH2_ONCE(S, statement)                     a change to anything but the registers
// A processor that can stop in the middle of an instruction and run it again from the start (as the
// 32X's two do, src/md/m32x.c) gives the last two a log: on the way back through, SH2_OBSERVE returns
// what was seen the first time and SH2_ONCE does nothing. Anything else makes them plain code. Only
// S->regs and S->exceptions may be read and written directly here.

#include "sh2.h"

// Optional: a line of the cache (0-255) changed, by a fill or a write (the 32X's recompiler unlinks the
// code it holds).
#ifndef SH2_LINE_CHANGED
#define SH2_LINE_CHANGED(S, index) ((void) 0)
#endif

#define R (S->regs.R)
#define SP (R[15])
#define PC (S->regs.PC)
#define PR (S->regs.PR)
#define GBR (S->regs.GBR)
#define VBR (S->regs.VBR)
#define MAC (S->regs.MAC)
#define MACL (S->regs.MACL)
#define MACH (S->regs.MACH)
#define SR (S->regs.SR)
#define PPC (S->regs.PPC)
#define PPM (S->regs.PPM)
#define ET (S->regs.ET)
#define ID (S->regs.ID)

enum { SH2_BYTE, SH2_WORD, SH2_LONG };
enum { SH2_FROM_CPU, SH2_FROM_DMA }; // ares's Bus::Cache and Bus::Internal
enum { SH2_AREA_CACHED = 0, SH2_AREA_UNCACHED = 1, SH2_AREA_PURGE = 2, SH2_AREA_ADDRESS = 3, SH2_AREA_DATA = 6, SH2_AREA_IO = 7 };
enum { SH2_WAY0 = 0 * 64, SH2_WAY1 = 1 * 64, SH2_WAY2 = 2 * 64, SH2_WAY3 = 3 * 64, SH2_INVALID = 1 << 19 };

#define IO_SET(data, lo, hi, value) ((data) = (u8) (((data) & ~(((1u << ((hi) - (lo) + 1)) - 1) << (lo))) | ((u32) (value) & ((1u << ((hi) - (lo) + 1)) - 1)) << (lo)))
#define IO_BYTE(x, n, value) ((x) = (__typeof__(x)) (((x) & ~((u32) 0xff << (n) * 8)) | (u32) (u8) (value) << (n) * 8))

// The division unit (after Mednafen's, sh2.c: DIVU_S32_S32, DIVU_S64_S32): on an overflow (a divisor of
// zero, or a quotient that doesn't fit 32 bits) it stops after 6 steps, DVDNTH holding their partial
// result and DVDNTL the quotient saturated, or the partial result too when OVFIE is set (the manual's
// "Handling of Overflows").
static u64 shDividePartial(u64 dividend, u32 divisor) {
	bool m = divisor >> 31, q = dividend >> 63;
	for (int n = 0; n < 3; n++) {
		dividend = !(q ^ m) ? dividend - ((u64) divisor << 32) : dividend + ((u64) divisor << 32);
		q = dividend >> 63;
		dividend = dividend << 1 | (u64) (q ^ 1 ^ m);
	}
	return dividend;
}

static void shDivide32(struct SH2* S) {
	u32 divisor = S->divu.dvsr, dividend = S->divu.dvdntl;
	if (!divisor) {
		S->divu.dvcr.ovf = 1;
		S->divu.dvdnth = (u32) ((i32) dividend >> 29);
		S->divu.dvdntl = S->divu.dvcr.ovfie ? dividend << 3 | ((u32) ((i32) ~dividend >> 31) & 7) : 0x7fffffffu + ((i32) dividend < 0);
	} else if (divisor == 0xffffffff && dividend == 0x80000000) {
		S->divu.dvdnth = 0;
		S->divu.dvdntl = 0x80000000;
	} else {
		S->divu.dvdnth = (u32) ((i32) dividend % (i32) divisor);
		S->divu.dvdntl = (u32) ((i32) dividend / (i32) divisor);
	}
}

static void shDivide64(struct SH2* S) {
	i32 divisor = (i32) S->divu.dvsr;
	i64 dividend = (i64) ((u64) S->divu.dvdnth << 32 | S->divu.dvdntl);
	if (divisor && !((u64) dividend == 1ull << 63 && divisor == -1)) {
		i64 quotient = dividend / divisor;
		if ((quotient >= -2147483647 && quotient <= 2147483647) || (quotient == 2147483648 && divisor < 0 && !(dividend % divisor))) {
			S->divu.dvdnth = (u32) (dividend % divisor);
			S->divu.dvdntl = (u32) quotient;
			return;
		}
	}
	S->divu.dvcr.ovf = 1;
	u64 partial = shDividePartial((u64) dividend, (u32) divisor);
	S->divu.dvdnth = (u32) (partial >> 32);
	S->divu.dvdntl = S->divu.dvcr.ovfie ? (u32) partial : 0x7fffffffu + ((i32) ((u32) ((u64) dividend >> 32) ^ (u32) divisor) < 0);
}

// The serial port: a byte goes straight to the other processor's receiver.
static void shSciRun(struct SH2* S) {
	struct SH2* link = S->link;
	if (!link || !link->sci.scr.re || S->sci.ssr.tdre) {
		return;
	}
	link->sci.rdr = S->sci.tdr;
	link->sci.ssr.rdrf = 1;
	S->sci.ssr.tdre = 1;
	if (S->sci.scr.tie) {
		S->sci.pendingTransmitEmptyIRQ = 1;
	}
	if (link->sci.scr.rie) {
		link->sci.pendingReceiveFullIRQ = 1;
	}
}

static void shCachePurge(struct SH2* S, unsigned ways) {
	memset(S->cache.lrus, 0, sizeof(S->cache.lrus));
	S->cache.changes++;
	for (unsigned index = 0; index < 64 * ways; ++index) {
		S->cache.tags[index] |= SH2_INVALID;
	}
}

#include "sh7604-io.inc"

// The timers, by the clocks that passed.
static void shFrtRun(struct SH2* S, u32 cycles) {
	static const u8 shifts[4] = { 3, 5, 7, 0 }; // a count every 8, 32, 128 or 1 clocks
	unsigned shift = shifts[S->frt.tcr.cks];
	S->frt.counter += cycles;
	u32 increments = S->frt.counter >> shift;
	if (!increments) {
		return;
	}
	S->frt.counter &= (1u << shift) - 1;
	u16 prevFrc = S->frt.frc;
	S->frt.frc = (u16) (S->frt.frc + increments);
	S->frt.ftcsr.ovf |= S->frt.frc < prevFrc;
	S->frt.ftcsr.ocfa |= (u32) (S->frt.ocra - 1 - prevFrc) < increments;
	S->frt.ftcsr.ocfb |= (u32) (S->frt.ocrb - 1 - prevFrc) < increments;
	S->frt.pendingOutputIRQ |= (S->frt.tier.ovie & S->frt.ftcsr.ovf) | (S->frt.tier.ociae & S->frt.ftcsr.ocfa) | (S->frt.tier.ocibe & S->frt.ftcsr.ocfb);
	if (S->frt.ftcsr.cclra && S->frt.ftcsr.ocfa) {
		S->frt.frc = 0;
	}
}

static void shWdtRun(struct SH2* S, u32 cycles) {
	static const u8 shifts[8] = { 1, 6, 7, 8, 9, 10, 12, 13 }; // a count every 2 to 8192 clocks
	// the watchdog mode (wtit) isn't there in ares
	if (!S->wdt.wtcsr.tme || S->wdt.wtcsr.wtit) {
		return;
	}
	unsigned shift = shifts[S->wdt.wtcsr.cks];
	S->wdt.counter += cycles;
	u32 increments = S->wdt.counter >> shift;
	if (!increments) {
		return;
	}
	S->wdt.counter &= (1u << shift) - 1;
	u8 prevWtcnt = S->wdt.wtcnt;
	S->wdt.wtcnt = (u8) (S->wdt.wtcnt + increments);
	if (S->wdt.wtcnt < prevWtcnt) {
		S->wdt.wtcsr.ovf = 1;
		S->wdt.pendingIRQ = 1;
	}
}

// The cache: 64 entries of four ways, each a line of 16 bytes kept in the bus's byte order.

static inline u32 shLineRead(const union SH2CacheLine* line, unsigned size, u32 address) {
	if (size == SH2_BYTE) {
		return line->bytes[address & 15];
	}
	if (size == SH2_WORD) {
		return __builtin_bswap16(line->words[address >> 1 & 7]);
	}
	return __builtin_bswap32(line->longs[address >> 2 & 3]);
}

static inline void shLineWrite(union SH2CacheLine* line, unsigned size, u32 address, u32 data) {
	if (size == SH2_BYTE) {
		line->bytes[address & 15] = (u8) data;
	} else if (size == SH2_WORD) {
		line->words[address >> 1 & 7] = __builtin_bswap16((u16) data);
	} else {
		line->longs[address >> 2 & 3] = __builtin_bswap32(data);
	}
}

#define SH2_LOOKUP_OFF (1ull << 32) // the cache is off
#define SH2_LOOKUP_PAST (2ull << 32) // a miss that isn't to be filled
#define SH2_LOOKUP_FILL (3ull << 32) // a miss: fill the line in the low bits

// A read through the cache: the value on a hit, or what to do instead.
static u64 shCacheLookup(struct SH2* S, unsigned size, u32 address) {
	struct SH2Cache* c = &S->cache;
	if (!c->enable) {
		return SH2_LOOKUP_OFF;
	}
	u32 entry = address >> 4 & 63;
	u32 tag = address >> 10 & 0x7ffff;
	u8 lru = c->lrus[entry];
	for (int way = 3; way >= 0; --way) {
		if (c->tags[way << 6 | entry] == tag) {
			c->lrus[entry] = c->lruUpdate[way][lru];
			return shLineRead(&c->lines[way << 6 | entry], size, address);
		}
	}
	if ((c->disableCode && address == PC - 4) || (c->disableData && address != PC - 4)) {
		return SH2_LOOKUP_PAST;
	}
	u32 way = c->lruSelect[lru] | c->twoWay;
	u32 index = way << 6 | entry;
	c->lrus[entry] = c->lruUpdate[way][lru];
	c->tags[index] = tag;
	c->changes++;
	return SH2_LOOKUP_FILL | index;
}

// The way that has address, or -1; nothing changes, as a read would (shCacheLookup) on a hit.
static inline int shCachePeek(const struct SH2* S, u32 address) {
	const struct SH2Cache* c = &S->cache;
	if (!c->enable) {
		return -1;
	}
	u32 entry = address >> 4 & 63;
	u32 tag = address >> 10 & 0x7ffff;
	for (int way = 3; way >= 0; --way) {
		if (c->tags[way << 6 | entry] == tag) {
			return way;
		}
	}
	return -1;
}

static void shCacheWrite(struct SH2* S, unsigned size, u32 address, u32 data) {
	struct SH2Cache* c = &S->cache;
	if (!c->enable) {
		return;
	}
	u32 entry = address >> 4 & 63;
	u32 tag = address >> 10 & 0x7ffff;
	u8 lru = c->lrus[entry];
	for (int way = 3; way >= 0; --way) {
		if (c->tags[way << 6 | entry] == tag) {
			c->lrus[entry] = c->lruUpdate[way][lru];
			shLineWrite(&c->lines[way << 6 | entry], size, address, data);
			SH2_LINE_CHANGED(S, way << 6 | entry);
			return;
		}
	}
}

static u32 shCacheReadAddress(struct SH2* S, u32 address) {
	u32 entry = address >> 4 & 63;
	u32 tag = S->cache.tags[S->cache.waySelect << 6 | entry];
	// (the manual's 8.4.9: the tag in bits 28-10, the LRU bits in 9-4, V in bit 2; ares shifted none of the tag
	// and put V in bit 1)
	return (tag & 0x7ffffu) << 10 | (u32) S->cache.lrus[entry] << 4 | (u32) !(tag & SH2_INVALID) << 2;
}

static void shCacheWriteAddress(struct SH2* S, u32 address, u32 data) {
	u32 invalid = (address >> 2 & 1) ^ 1;
	u32 entry = address >> 4 & 63;
	u32 tag = address >> 10 & 0x7ffff;
	S->cache.lrus[entry] = data >> 4 & 63;  // (LRU from data bits 9-4; ares took 11-6)
	S->cache.tags[S->cache.waySelect << 6 | entry] = tag | invalid << 19;
	S->cache.changes++;
}

static void shCachePurgeLine(struct SH2* S, u32 address) {
	u32 entry = address >> 4 & 63;
	u32 tag = address >> 10 & 0x7ffff;
	for (unsigned way = 0; way < 4; ++way) {
		if (S->cache.tags[way << 6 | entry] == tag) {
			S->cache.tags[way << 6 | entry] |= SH2_INVALID;
			S->cache.changes++;
		}
	}
}

static void shCachePower(struct SH2* S) {
	struct SH2Cache* c = &S->cache;
	c->changes++;
	for (unsigned n = 0; n < 64; ++n) {
		if (BIT(n, 5) == 1 && BIT(n, 4) == 1 && BIT(n, 3) == 1) {
			c->lruSelect[n] = 0;
		} else if (BIT(n, 5) == 0 && BIT(n, 2) == 1 && BIT(n, 1) == 1) {
			c->lruSelect[n] = 1;
		} else if (BIT(n, 4) == 0 && BIT(n, 2) == 0 && BIT(n, 0) == 1) {
			c->lruSelect[n] = 2;
		} else {
			// half of the entries match no rule: way 3
			c->lruSelect[n] = 3;
		}
		c->lruUpdate[0][n] = (u8) (n & ~0x38u);
		c->lruUpdate[1][n] = (u8) ((n | 0x20) & ~0x06u);
		c->lruUpdate[2][n] = (u8) ((n | 0x14) & ~0x01u);
		c->lruUpdate[3][n] = (u8) (n | 0x0b);
	}
}

// A read of the cached area by the processor.
static inline __attribute__((always_inline)) u32 shCachedRead(struct SH2* S, unsigned size, u32 address) {
	u64 found = SH2_OBSERVE(S, shCacheLookup(S, size, address));
	if (found < SH2_LOOKUP_OFF) {
		return (u32) found;
	}
	if (found < SH2_LOOKUP_FILL) {
		if (size == SH2_BYTE) {
			return SH2_BUS_READ_BYTE(S, address & 0x1fffffff);
		}
		if (size == SH2_WORD) {
			return SH2_BUS_READ_WORD(S, address & 0x1ffffffe);
		}
		return SH2_BUS_READ_LONG(S, address & 0x1ffffffc);
	}
	union SH2CacheLine line;
	line.longs[0] = __builtin_bswap32(SH2_BUS_READ_LONG(S, (address & 0x1ffffff0) | 0x0));
	line.longs[1] = __builtin_bswap32(SH2_BUS_READ_LONG(S, (address & 0x1ffffff0) | 0x4));
	line.longs[2] = __builtin_bswap32(SH2_BUS_READ_LONG(S, (address & 0x1ffffff0) | 0x8));
	line.longs[3] = __builtin_bswap32(SH2_BUS_READ_LONG(S, (address & 0x1ffffff0) | 0xc));
	SH2_ONCE(S, S->cache.lines[found & 0xff] = line);
	SH2_LINE_CHANGED(S, found & 0xff);
	SH2_STEP(S, 12);
	return shLineRead(&line, size, address);
}

static inline __attribute__((always_inline)) u32 shRead(struct SH2* S, unsigned size, unsigned from, u32 address) {
	switch (address >> 29) {
	case SH2_AREA_CACHED:
		if (from == SH2_FROM_CPU) {
			return shCachedRead(S, size, address);
		}
		// fall through
	case SH2_AREA_UNCACHED:
		if (size == SH2_BYTE) {
			return SH2_BUS_READ_BYTE(S, address & 0x1fffffff);
		}
		if (size == SH2_WORD) {
			return SH2_BUS_READ_WORD(S, address & 0x1ffffffe);
		}
		return SH2_BUS_READ_LONG(S, address & 0x1ffffffc);
	case SH2_AREA_ADDRESS:
		if (from == SH2_FROM_CPU && size == SH2_LONG) {
			return (u32) SH2_OBSERVE(S, shCacheReadAddress(S, address));
		}
		break;
	case SH2_AREA_DATA:
		if (from == SH2_FROM_CPU) {
			return (u32) SH2_OBSERVE(S, shLineRead(&S->cache.lines[address >> 4 & 255], size, address));
		}
		break;
	case SH2_AREA_IO:
		S->accesses++;
		if (size == SH2_BYTE) {
			return (u32) SH2_OBSERVE(S, shInternalReadByte(S, address, 0));
		}
		if (size == SH2_WORD) {
			return (u32) SH2_OBSERVE(S, (u32) shInternalReadByte(S, (address & ~1u) | 0, 0) << 8 | shInternalReadByte(S, (address & ~1u) | 1, 0));
		}
		return (u32) SH2_OBSERVE(S, (u32) shInternalReadByte(S, (address & ~3u) | 0, 0) << 24 | (u32) shInternalReadByte(S, (address & ~3u) | 1, 0) << 16
		                            | (u32) shInternalReadByte(S, (address & ~3u) | 2, 0) << 8 | shInternalReadByte(S, (address & ~3u) | 3, 0));
	}
	return 0;
}

static inline void shInternalWrite(struct SH2* S, unsigned size, u32 address, u32 data) {
	if (size == SH2_BYTE) {
		shInternalWriteByte(S, address, (u8) data);
	} else if (size == SH2_WORD) {
		shInternalWriteByte(S, (address & ~1u) | 0, (u8) (data >> 8));
		shInternalWriteByte(S, (address & ~1u) | 1, (u8) data);
	} else {
		shInternalWriteByte(S, (address & ~3u) | 0, (u8) (data >> 24));
		shInternalWriteByte(S, (address & ~3u) | 1, (u8) (data >> 16));
		shInternalWriteByte(S, (address & ~3u) | 2, (u8) (data >> 8));
		shInternalWriteByte(S, (address & ~3u) | 3, (u8) data);
	}
}

static inline __attribute__((always_inline)) void shWrite(struct SH2* S, unsigned size, unsigned from, u32 address, u32 data) {
	S->accesses++;
	switch (address >> 29) {
	case SH2_AREA_CACHED:
		if (from == SH2_FROM_CPU) {
			SH2_ONCE(S, shCacheWrite(S, size, address, data));
		}
		// fall through
	case SH2_AREA_UNCACHED:
		if (size == SH2_BYTE) {
			SH2_BUS_WRITE_BYTE(S, address & 0x1fffffff, data);
		} else if (size == SH2_WORD) {
			SH2_BUS_WRITE_WORD(S, address & 0x1ffffffe, data);
		} else {
			SH2_BUS_WRITE_LONG(S, address & 0x1ffffffc, data);
		}
		return;
	case SH2_AREA_PURGE:
		if (from == SH2_FROM_CPU) {
			SH2_ONCE(S, shCachePurgeLine(S, address));
		}
		return;
	case SH2_AREA_ADDRESS:
		if (from == SH2_FROM_CPU && size == SH2_LONG) {
			SH2_ONCE(S, shCacheWriteAddress(S, address, data));
		}
		return;
	case SH2_AREA_DATA:
		if (from == SH2_FROM_CPU) {
			SH2_ONCE(S, shLineWrite(&S->cache.lines[address >> 4 & 255], size, address, data));
			SH2_LINE_CHANGED(S, address >> 4 & 255);
		}
		return;
	case SH2_AREA_IO:
		SH2_ONCE(S, shInternalWrite(S, size, address, data));
		return;
	}
}

#define readByte(address) shRead(S, SH2_BYTE, SH2_FROM_CPU, address)
#define readWord(address) shRead(S, SH2_WORD, SH2_FROM_CPU, address)
#define readLong(address) shRead(S, SH2_LONG, SH2_FROM_CPU, address)
#define readByteInternal(address) shRead(S, SH2_BYTE, SH2_FROM_DMA, address)
#define writeByte(address, data) shWrite(S, SH2_BYTE, SH2_FROM_CPU, address, data)
#define writeWord(address, data) shWrite(S, SH2_WORD, SH2_FROM_CPU, address, data)
#define writeLong(address, data) shWrite(S, SH2_LONG, SH2_FROM_CPU, address, data)
#define srGet() (SR.T << 0 | SR.S << 1 | SR.I << 4 | SR.Q << 8 | SR.M << 9)
#define srSet(value) shSetSR(S, value)
#define inDelaySlot() (PPM != SH2_BRANCH_STEP)
#define jump(pc) (PC = (pc), PPM = SH2_BRANCH_STEP)
#define branch(pc) (PPC = (pc), PPM = SH2_BRANCH_TAKE)
#define delaySlot(pc) (PPC = (pc), PPM = SH2_BRANCH_SLOT)
#define push(data) shPush(S, data)
#define illegalInstruction() shIllegalInstruction(S)
#define illegalSlotInstruction() shIllegalSlotInstruction(S)
#define sclamp(bits, x) ((i64) (x) > (((i64) 1 << ((bits) - 1)) - 1) ? (((i64) 1 << ((bits) - 1)) - 1) : (i64) (x) < -((i64) 1 << ((bits) - 1)) ? -((i64) 1 << ((bits) - 1)) : (i64) (x))
#define i12(x) ((i32) ((u32) (x) << 20) >> 20)
typedef i8 s8;
typedef i16 s16;
typedef i32 s32;
typedef i64 s64;

static inline void shSetSR(struct SH2* S, u32 d) {
	SR.T = d >> 0 & 1;
	SR.S = d >> 1 & 1;
	SR.I = d >> 4 & 15;
	SR.Q = d >> 8 & 1;
	SR.M = d >> 9 & 1;
}

static void shPush(struct SH2* S, u32 data) {
	SP -= 4;
	writeLong(SP, data);
}

static void shInterrupt(struct SH2* S, u32 level, u32 vector) {
	push(srGet());
	push(PC - 4);
	jump(readLong(VBR + vector * 4) + 4);
	SR.I = level;
}

static void shIllegalSlotInstruction(struct SH2* S) {
	// ares reads the instruction again for a message, and that takes its time on the bus
	(void) SH2_BUS_READ_WORD(S, PC - 4);
	push(srGet());
	push(PPC - 4);
	branch(readLong(VBR + 0x06 * 4) + 4);  // (ares jumps, and the next PC then lands 2 past the handler)
}

static void shIllegalInstruction(struct SH2* S) {
	if (inDelaySlot()) {
		shIllegalSlotInstruction(S);
		return;
	}
	(void) SH2_BUS_READ_WORD(S, PC - 4);
	push(srGet());
	push(PC - 4);
	branch(readLong(VBR + 0x04 * 4) + 4);
}

#define op(id, name, ...) \
	case id: \
		sh##name(S, ##__VA_ARGS__); \
		return
#define br(id, name, ...) op(id, name, ##__VA_ARGS__)
#define kind(id, name, ...) \
	case id: \
		return SH2_KIND_##name
#define range16(lo, hi) lo ... hi
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpedantic"
#pragma GCC diagnostic ignored "-Wparentheses"
#pragma GCC diagnostic ignored "-Wsign-conversion"
#pragma GCC diagnostic ignored "-Wconversion"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#include "sh2-ops.inc"
#pragma GCC diagnostic pop
#undef op
#undef br
#undef range16

static void shExceptionHandler(struct SH2* S) {
	if (!S->exceptions || inDelaySlot()) {
		return;
	}
	if (S->exceptions & SH2_RESET_COLD) {
		S->exceptions &= ~(u32) SH2_RESET_COLD;
		PC = SH2_BUS_READ_LONG(S, 0x00 * 4) + 4;
		SP = SH2_BUS_READ_LONG(S, 0x01 * 4);
	}
	if (S->exceptions & SH2_RESET_WARM) {
		S->exceptions &= ~(u32) SH2_RESET_WARM;
		PC = SH2_BUS_READ_LONG(S, 0x02 * 4) + 4;
		SP = SH2_BUS_READ_LONG(S, 0x03 * 4);
	}
}

static inline void shNextPC(struct SH2* S) {
	switch (PPM) {
	case SH2_BRANCH_STEP:
		PC = PC + 2;
		break;
	case SH2_BRANCH_SLOT:
		PC = PC + 2;
		PPM = SH2_BRANCH_TAKE;
		break;
	case SH2_BRANCH_TAKE:
		PC = PPC;
		PPM = SH2_BRANCH_STEP;
		break;
	}
}

static void shInstruction(struct SH2* S) {
	SH2_STEP(S, 1);
	shExceptionHandler(S);
	ID = 0;
	u16 opcode = (u16) readWord(PC - 4);
	shExecute(S, opcode);
	shNextPC(S);
}

// The interrupt controller: the built-in peripherals' requests, after each instruction.
static void shIntcRun(struct SH2* S) {
	if (inDelaySlot()) {
		return;
	}
	if (!SH2_OBSERVE(S, S->frt.pendingOutputIRQ | S->dmac.pendingIRQ | S->wdt.pendingIRQ | S->sci.pendingTransmitEmptyIRQ | S->sci.pendingReceiveFullIRQ)) {
		return;
	}
	u32 level;
	if (SH2_OBSERVE(S, S->frt.pendingOutputIRQ) && SR.I < (level = (u32) SH2_OBSERVE(S, S->intc.iprb.frtip))) {
		shInterrupt(S, level, (u32) SH2_OBSERVE(S, S->intc.vcrc.focv));
		SH2_ONCE(S, S->frt.pendingOutputIRQ = 0);
	}
	u32 pending = (u32) SH2_OBSERVE(S, S->dmac.pendingIRQ);
	if (pending && SR.I < (level = (u32) SH2_OBSERVE(S, S->intc.ipra.dmacip))) {
		unsigned c = pending & 1 ? 0 : 1;
		shInterrupt(S, level, (u32) SH2_OBSERVE(S, S->dmac.vcrdma[c] & 0x7f));
		SH2_ONCE(S, S->dmac.pendingIRQ &= (u8) ~(1u << c));
	}
	if (SH2_OBSERVE(S, S->wdt.pendingIRQ) && SR.I < (level = (u32) SH2_OBSERVE(S, S->intc.ipra.wdtip))) {
		shInterrupt(S, level, (u32) SH2_OBSERVE(S, S->intc.vcrwdt.witv));
		SH2_ONCE(S, S->wdt.pendingIRQ = 0);
	}
	if (SH2_OBSERVE(S, S->sci.pendingTransmitEmptyIRQ) && SR.I < (level = (u32) SH2_OBSERVE(S, S->intc.iprb.sciip))) {
		shInterrupt(S, level, (u32) SH2_OBSERVE(S, S->intc.vcrb.stxv));
		SH2_ONCE(S, S->sci.pendingTransmitEmptyIRQ = 0);
	}
	if (SH2_OBSERVE(S, S->sci.pendingReceiveFullIRQ) && SR.I < (level = (u32) SH2_OBSERVE(S, S->intc.iprb.sciip))) {
		shInterrupt(S, level, (u32) SH2_OBSERVE(S, S->intc.vcra.srxv));
		SH2_ONCE(S, S->sci.pendingReceiveFullIRQ = 0);
	}
}

// The DMA controller: one transfer of the first channel that has one to make, after each instruction.

// After a transfer of the size it began with; the size is read again here, as the transfer may have
// written the channel's own registers.
static void shDmacAfter(struct SH2* S, unsigned c, unsigned size) {
	struct DMAC* d = &S->dmac;
	static const u32 ssize[] = { 1, 2, 4, 0 }, dsize[] = { 1, 2, 4, 16 };
	if (size == 3) {
		d->sar[c] += 16; // whatever the source mode says
		d->tcr[c] = (d->tcr[c] - 3) & 0xffffff; // four at a time
	}
	if (d->chcr[c].sm == 1) {
		d->sar[c] += ssize[d->chcr[c].ts];
	}
	if (d->chcr[c].sm == 2) {
		d->sar[c] -= ssize[d->chcr[c].ts];
	}
	if (d->chcr[c].dm == 1) {
		d->dar[c] += dsize[d->chcr[c].ts];
	}
	if (d->chcr[c].dm == 2) {
		d->dar[c] -= dsize[d->chcr[c].ts];
	}
	d->tcr[c] = (d->tcr[c] - 1) & 0xffffff;
	if (!d->tcr[c]) {
		d->chcr[c].te = 1;
		if (d->chcr[c].ie) {
			d->pendingIRQ |= (u8) (1 << c);
		}
	}
}

static void shDmacTransfer(struct SH2* S, unsigned c) {
	unsigned ts = (unsigned) SH2_OBSERVE(S, S->dmac.chcr[c].ts);
	u32 data;
	switch (ts) {
	case 0:
		data = shRead(S, SH2_BYTE, SH2_FROM_DMA, (u32) SH2_OBSERVE(S, S->dmac.sar[c]));
		shWrite(S, SH2_BYTE, SH2_FROM_DMA, (u32) SH2_OBSERVE(S, S->dmac.dar[c]), data);
		break;
	case 1:
		data = shRead(S, SH2_WORD, SH2_FROM_DMA, (u32) SH2_OBSERVE(S, S->dmac.sar[c]));
		shWrite(S, SH2_WORD, SH2_FROM_DMA, (u32) SH2_OBSERVE(S, S->dmac.dar[c]), data);
		break;
	case 2:
		data = shRead(S, SH2_LONG, SH2_FROM_DMA, (u32) SH2_OBSERVE(S, S->dmac.sar[c]));
		shWrite(S, SH2_LONG, SH2_FROM_DMA, (u32) SH2_OBSERVE(S, S->dmac.dar[c]), data);
		break;
	case 3:
		// the addresses are read again for each long: a write may land on them
		for (u32 at = 0; at < 16; at += 4) {
			data = shRead(S, SH2_LONG, SH2_FROM_DMA, (u32) SH2_OBSERVE(S, S->dmac.sar[c]) + at);
			shWrite(S, SH2_LONG, SH2_FROM_DMA, (u32) SH2_OBSERVE(S, S->dmac.dar[c]) + at, data);
		}
		break;
	}
	SH2_ONCE(S, shDmacAfter(S, c, ts));
}

// What a channel does now: 0 nothing, 1 a transfer, 2 nothing, and the other channel waits too.
static unsigned shDmacReady(const struct SH2* S, unsigned c) {
	const struct DMAC* d = &S->dmac;
	if (!(d->chcr[c].de && !d->chcr[c].te && d->dmaor.dme && !d->dmaor.nmif && !d->dmaor.ae)) {
		return 0;
	}
	if (d->chcr[c].ar) {
		return 1;
	}
	if (d->drcr[c] == 0) {
		return d->dreq[c] ? 1 : 2;
	}
	// requests from the serial port aren't there in ares
	return d->drcr[c] == 3 ? 0 : 2;
}

static void shDmacRun(struct SH2* S) {
	for (unsigned c = 0; c < 2; ++c) {
		unsigned ready = (unsigned) SH2_OBSERVE(S, shDmacReady(S, c));
		if (ready == 1) {
			shDmacTransfer(S, c);
		}
		if (ready) {
			break;
		}
	}
}

static void shPower(struct SH2* S, bool reset) {
	struct SH2* link = reset ? S->link : NULL;
	memset(S, 0, sizeof(*S));
	SR.I = 15;
	S->exceptions = !reset ? SH2_RESET_COLD : SH2_RESET_WARM;
	S->link = link;
	S->sci.ssr.tend = 1;
	S->sci.ssr.tdre = 1;
	S->sci.brr = 0xff;
	S->sci.tdr = 0xff;
	shCachePower(S);
}

#undef R
#undef SP
#undef PC
#undef PR
#undef GBR
#undef VBR
#undef MAC
#undef MACL
#undef MACH
#undef SR
#undef PPC
#undef PPM
#undef ET
#undef ID
