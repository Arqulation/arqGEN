/* Copyright (c) 2004-2025 ares team, Near et al
 * Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Ported from ares (ISC); see LICENSES/ISC-ares.txt. */
#include "md.h"

#include <string.h>

// The SVP cartridge: a Samsung SSP1601 signal processor with the game's ROM, 128 KiB
// of RAM it shares with the 68000, and a small ROM and RAM of its own. ares's
// (ares/md/cartridge/board/svp.cpp and component/processor/ssp1601).
//
// It keeps a clock like the other parts. In ares it runs when the 68000's passes it and can hand back at
// each word it reads of its program, part way through an instruction. Here it is left behind until
// something could tell: the 68000 (or a DMA) at its RAM or ports, its interrupt line changing, a state
// saved (mdSvpSync). Nothing it does reaches the rest by itself, so that changes nothing. It stops where
// ares's does: the last instructions of a run are done in stages (svpRun), the ones before whole (svpFast).

#define s md.svp

u64 mdSvpUntil;
// Whether any of its memories were written since svpFast last looked.
static bool wrote;

enum { SSP_PMC_HAVE_ADDRESS = 1, SSP_PMC_SET = 2 };

#define AH (s.A >> 16)
#define AL (s.A & 0xffff)
#define RPL (s.ST & 7)
#define USR0 BIT(s.ST, 5)
#define USR1 BIT(s.ST, 6)
#define IE BIT(s.ST, 7)
#define OP BIT(s.ST, 8)
#define MACS BIT(s.ST, 9)
#define FC BIT(s.ST, 12)
#define FZ BIT(s.ST, 13)
#define FV BIT(s.ST, 14)
#define FN BIT(s.ST, 15)

static inline void flag(unsigned bit, bool value) {
	s.ST = (u16) ((s.ST & ~(1u << bit)) | (u32) value << bit);
}

static inline void setAH(u16 v) {
	s.A = (s.A & 0xffff) | (u32) v << 16;
}

static inline void setAL(u16 v) {
	s.A = (s.A & 0xffff0000) | v;
}

static inline u16 romWord(u32 address) {
	return md.cart.rom[address & md.cart.romMask];
}

// A word of its program: its own RAM, its own ROM, or the game's. True if the 68000 must run before it
// goes on (the word is in s.value either way).
static bool programRead(u16 address) {
	u32 clocks;
	if (address <= 0x03ff) {
		s.value = s.iram[address];
		clocks = 1;
	} else if (address >= 0xfc00) {
		s.value = s.srom[address & 0x3ff];
		clocks = 1;
	} else {
		s.value = romWord(address);
		clocks = 4;
	}
	md.cartThread.clock += md.cartThread.scalar * clocks;
	return mdSvpUntil < md.cartThread.clock;
}

// The external registers: the programmable memory ports.

static i32 getIncrement(u16 mode) {
	i32 increment = mode >> 11 & 7;
	if (increment == 0) {
		return 0;
	}
	if (increment != 7) {
		increment--;
	}
	increment = 1 << increment;
	if (mode & 0x8000) {
		increment = -increment;
	}
	return increment;
}

static void overwrite(u16* d, u16 v) {
	if (v & 0xf000) {
		*d = (u16) ((*d & ~0xf000) | (v & 0xf000));
	}
	if (v & 0x0f00) {
		*d = (u16) ((*d & ~0x0f00) | (v & 0x0f00));
	}
	if (v & 0x00f0) {
		*d = (u16) ((*d & ~0x00f0) | (v & 0x00f0));
	}
	if (v & 0x000f) {
		*d = (u16) ((*d & ~0x000f) | (v & 0x000f));
	}
}

// 0xffffffff if the port isn't in use and the register itself is read.
static u32 readPM(unsigned reg) {
	if (s.STATUS & SSP_PMC_SET) {
		s.PMAC[0][reg] = s.PMC;
		s.STATUS &= ~(u32) SSP_PMC_SET;
		return 0;
	}
	if (s.STATUS & SSP_PMC_HAVE_ADDRESS) {
		s.STATUS &= ~(u32) SSP_PMC_HAVE_ADDRESS;
	}
	if (reg == 4 || (s.ST & 0x60)) {
		u16 address = (u16) s.PMAC[0][reg];
		u16 mode = (u16) (s.PMAC[0][reg] >> 16);
		u16 d;
		if ((mode & 0xfff0) == 0x0800) {
			s.PMAC[0][reg]++;
			d = romWord(address | (u32) (mode & 15) << 16);
		} else if ((mode & 0x47ff) == 0x0018) {
			i32 increment = getIncrement(mode);
			d = s.dram[address];
			s.PMAC[0][reg] += (u32) increment;
		} else {
			d = 0;
		}
		s.PMC = s.PMAC[0][reg];
		return d;
	}
	return 0xffffffff;
}

static u32 writePM(unsigned reg, u16 d) {
	if (s.STATUS & SSP_PMC_SET) {
		s.PMAC[1][reg] = s.PMC;
		s.STATUS &= ~(u32) SSP_PMC_SET;
		return 0;
	}
	if (s.STATUS & SSP_PMC_HAVE_ADDRESS) {
		s.STATUS &= ~(u32) SSP_PMC_HAVE_ADDRESS;
	}
	if (reg == 4 || (s.ST & 0x60)) {
		u16 address = (u16) s.PMAC[1][reg];
		u16 mode = (u16) (s.PMAC[1][reg] >> 16);
		wrote = true;
		if ((mode & 0x43ff) == 0x0018) {
			i32 increment = getIncrement(mode);
			if (mode & 0x0400) {
				overwrite(&s.dram[address], d);
			} else {
				s.dram[address] = d;
			}
			s.PMAC[1][reg] += (u32) increment;
		} else if ((mode & 0xfbff) == 0x4018) {
			if (mode & 0x0400) {
				overwrite(&s.dram[address], d);
			} else {
				s.dram[address] = d;
			}
			s.PMAC[1][reg] += (address & 1) ? 31 : 1;
		} else if ((mode & 0x47ff) == 0x001c) {
			i32 increment = getIncrement(mode);
			s.iram[address & 0x3ff] = d;
			s.PMAC[1][reg] += (u32) increment;
		}
		s.PMC = s.PMAC[1][reg];
		return d;
	}
	return 0xffffffff;
}

static u16 readEXT(unsigned r) {
	u32 d;
	switch (r) {
	case 0:
		d = readPM(0);
		if (d != 0xffffffff) {
			return (u16) d;
		}
		d = s.PM0;
		s.PM0 &= ~2;
		return (u16) d;
	case 1:
		d = readPM(1);
		return d != 0xffffffff ? (u16) d : s.PM1;
	case 2:
		d = readPM(2);
		return d != 0xffffffff ? (u16) d : s.PM2;
	case 3:
		d = readPM(3);
		return d != 0xffffffff ? (u16) d : s.XST;
	case 4:
		d = readPM(4);
		return d != 0xffffffff ? (u16) d : s.PM4;
	case 6:
		if (s.STATUS & SSP_PMC_HAVE_ADDRESS) {
			s.STATUS |= SSP_PMC_SET;
			s.STATUS &= ~(u32) SSP_PMC_HAVE_ADDRESS;
			return (u16) ((s.PMC << 4 & 0xfff0) | (s.PMC >> 4 & 0x000f));
		}
		s.STATUS |= SSP_PMC_HAVE_ADDRESS;
		return (u16) s.PMC;
	case 7:
		s.STATUS &= ~(u32) SSP_PMC_HAVE_ADDRESS;
		s.STATUS &= ~(u32) SSP_PMC_SET;
		return 0;
	}
	return 0;
}

static void writeEXT(unsigned r, u16 d) {
	switch (r) {
	case 0:
		if (writePM(0, d) == 0xffffffff) {
			s.PM0 = d;
		}
		return;
	case 1:
		if (writePM(1, d) == 0xffffffff) {
			s.PM1 = d;
		}
		return;
	case 2:
		if (writePM(2, d) == 0xffffffff) {
			s.PM2 = d;
		}
		return;
	case 3:
		if (writePM(3, d) == 0xffffffff) {
			s.PM0 |= 1;
			s.XST = d;
		}
		return;
	case 4:
		if (writePM(4, d) == 0xffffffff) {
			s.PM4 = d;
		}
		return;
	case 6:
		if (s.STATUS & SSP_PMC_HAVE_ADDRESS) {
			s.STATUS |= SSP_PMC_SET;
			s.STATUS &= ~(u32) SSP_PMC_HAVE_ADDRESS;
			s.PMC = (s.PMC & 0xffff) | (u32) d << 16;
		} else {
			s.STATUS |= SSP_PMC_HAVE_ADDRESS;
			s.PMC = (s.PMC & 0xffff0000) | d;
		}
		return;
	}
}

// The SSP1601.

static inline u32 updateP(void) {
	return s.P = (u32) ((i32) (i16) s.X * (i32) (i16) s.Y) << !MACS;
}

static inline u16 readGR(unsigned r) {
	switch (r) {
	case 0:
		return 0xffff;
	case 1:
		return s.X;
	case 2:
		return s.Y;
	case 3:
		return (u16) AH;
	case 4:
		return s.ST;
	case 5:
		if ((i16) --s.STACK < 0) {
			s.STACK = 5;
		}
		return s.FRAME[s.STACK];
	case 6:
		return s.PC;
	case 7:
		return (u16) (updateP() >> 16);
	case 15:
		readEXT(7);
		return (u16) AL;
	default:
		return readEXT(r & 7);
	}
}

static inline void writeGR(unsigned r, u16 v) {
	switch (r) {
	case 0:
	case 7:
		return;  // read-only
	case 1:
		s.X = v;
		return;
	case 2:
		s.Y = v;
		return;
	case 3:
		setAH(v);
		return;
	case 4:
		s.ST = v;
		return;
	case 5:
		if (s.STACK >= 6) {
			s.STACK = 0;
		}
		s.FRAME[s.STACK++] = v;
		wrote = true;
		return;
	case 6:
		s.PC = v;
		return;
	case 15:
		writeEXT(7, v);
		setAL(v);
		return;
	default:
		writeEXT(r & 7, v);
		return;
	}
}

static inline u16 readPR1(unsigned r, unsigned bank, unsigned mode) {
	r &= 3, bank &= 1, mode &= 3;
	u16* p = &s.RAM[bank << 8];
	u8* i = &s.R[bank << 2];
	if (r == 3) {
		return p[mode];
	}
	if (mode == 0) {
		return p[i[r]];
	}
	if (mode == 1) {
		return p[i[r]++];
	}
	u16 v = p[i[r]];
	u32 mask = (1u << RPL) - 1;
	if (mode == 2) {
		if (!RPL) {
			i[r]--;
			return v;
		}
		i[r] = (u8) ((i[r] & ~mask) | ((i[r] - 1) & mask));
	}
	if (mode == 3) {
		if (!RPL) {
			i[r]++;
			return v;
		}
		i[r] = (u8) ((i[r] & ~mask) | ((i[r] + 1) & mask));
	}
	return v;
}

static inline u16 readPR1op(u16 op) {
	return readPR1(op, op >> 8, op >> 2);
}

static inline void writePR1(u16 op, u16 v) {
	unsigned r = op & 3, bank = op >> 8 & 1, mode = op >> 2 & 3;
	u16* p = &s.RAM[bank << 8];
	u8* i = &s.R[bank << 2];
	wrote = true;
	if (r == 3) {
		p[mode] = v;
	} else if (mode == 0) {
		p[i[r]] = v;
	} else if (mode == 2) {
		p[i[r]--] = v;
	} else {
		p[i[r]++] = v;
	}
}

static inline bool test(u16 op) {
	bool want = BIT(op, 8);
	switch (op >> 4 & 7) {
	case 0:
		return 0 == want;  // always, or never
	case 1:
		return 0;  // unsupported
	case 2:
		return USR0 == want;
	case 3:
		return USR1 == want;
	case 4:
		return FC == want;
	case 5:
		return FZ == want;
	case 6:
		return FV == want;
	default:
		return FN == want;
	}
}

static inline void flagsZN(void) {
	s.ST = (u16) ((s.ST & 0x5fff) | (u32) (s.A == 0) << 13 | s.A >> 31 << 15);
}

static inline void flagsCV(u32 carry, u32 overflow) {
	s.ST = (u16) ((s.ST & 0xafff) | carry >> 31 << 12 | overflow >> 31 << 14);
}

static void add(u32 source) {
	u32 result = s.A + source;
	u32 carries = s.A ^ source ^ result;
	u32 overflow = (s.A ^ result) & (source ^ result);
	flagsCV(carries ^ overflow, overflow);
	s.A = (!OP || !FV) ? result : 0x7fffffff;
	flagsZN();
}

static void sub(u32 source) {
	u32 result = s.A - source;
	u32 carries = s.A ^ source ^ result;
	u32 overflow = (s.A ^ result) & (source ^ s.A);
	flagsCV(carries ^ overflow, overflow);
	s.A = (!OP || !FV) ? result : 0x80000000;
	flagsZN();
}

static void cmp(u32 source) {
	u32 result = s.A - source;
	u32 carries = s.A ^ source ^ result;
	u32 overflow = (s.A ^ result) & (source ^ s.A);
	flagsCV(carries ^ overflow, overflow);
	flag(13, result == 0);
	flag(15, result >> 31);
}

static inline void alu(unsigned kind, u32 v) {
	switch (kind) {
	case 1:
		sub(v);
		break;
	case 3:
		cmp(v);
		break;
	case 4:
		add(v);
		break;
	case 5:
		s.A &= v;
		flagsZN();
		break;
	case 6:
		s.A |= v;
		flagsZN();
		break;
	case 7:
		s.A ^= v;
		flagsZN();
		break;
	}
}

// Whether the instruction reads a second word of the program, and from where. What comes before that
// read in ares is done here (the pointer it goes through moves on).
static inline bool second(u16 op, u16* address) {
	switch (op >> 9) {
	case 0x04: case 0x06: case 0x24: case 0x26:                // ldi d,imm; ldi (ri),imm; call; bra
	case 0x14: case 0x34: case 0x44: case 0x54: case 0x64: case 0x74:  // alu a,imm
		*address = s.PC++;
		return true;
	case 0x25:  // ld d,(a)
		*address = (u16) AH;
		return true;
	case 0x05:  // ld d,((ri))
	case 0x15: case 0x35: case 0x45: case 0x55: case 0x65: case 0x75: {  // alu a,((ri))
		unsigned r = op & 3, bank = op >> 8 & 1, mode = op >> 2 & 3;
		u16* p = &s.RAM[bank << 8];
		u8* i = &s.R[bank << 2];
		if (r == 3) {
			wrote = true;
			*address = p[mode]++;
			return true;
		}
		if (mode == 0) {
			wrote = true;
			*address = p[i[r]]++;
			return true;
		}
		s.value = 0;
		return false;
	}
	}
	return false;
}

// The instruction, its second word (if it has one) in "word".
static inline __attribute__((always_inline)) void execute(u16 op, u16 word) {
	unsigned code = op >> 9;
	switch (code) {
	case 0x00: {  // ld d,s
		if (op == 0) {
			break;  // nop
		}
		unsigned from = op & 15, to = op >> 4 & 15;
		if (from == 7 && to == 3) {
			s.A = updateP();
		} else {
			writeGR(to, readGR(from));
		}
		break;
	}
	case 0x01:  // ld d,(ri)
		writeGR(op >> 4 & 15, readPR1op(op));
		break;
	case 0x02:  // ld (ri),s
		writePR1(op, readGR(op >> 4 & 15));
		break;
	case 0x03:  // ld a,addr
		setAH(s.RAM[op & 0x1ff]);
		break;
	case 0x04:  // ldi d,imm
	case 0x05:  // ld d,((ri))
	case 0x25:  // ld d,(a)
		writeGR(op >> 4 & 15, word);
		break;
	case 0x06:  // ldi (ri),imm
		writePR1(op, word);
		break;
	case 0x07:  // ld addr,a
		s.RAM[op & 0x1ff] = (u16) AH;
		wrote = true;
		break;
	case 0x09:  // ld d,ri
		writeGR(op >> 4 & 15, s.R[(op & 3) | (op >> 6 & 4)]);
		break;
	case 0x0a:  // ld ri,s
		s.R[(op & 3) | (op >> 6 & 4)] = (u8) readGR(op >> 4 & 15);
		break;
	case 0x0c: case 0x0d: case 0x0e: case 0x0f:  // ldi ri,simm
		s.R[op >> 8 & 7] = (u8) op;
		break;
	case 0x24:  // call cond,addr
		if (!test(op)) {
			break;
		}
		if (s.STACK >= 6) {
			s.STACK = 0;
		}
		s.FRAME[s.STACK++] = s.PC;
		wrote = true;
		s.PC = word;
		break;
	case 0x26:  // bra cond,addr
		if (!test(op)) {
			break;
		}
		s.PC = word;
		break;
	case 0x48:  // mod cond,op
		if (!test(op)) {
			break;
		}
		switch (op & 7) {
		case 2:
			s.A = (u32) ((i32) s.A >> 1);
			flagsZN();
			break;
		case 3:
			s.A <<= 1;
			flagsZN();
			break;
		case 6:
			s.A = 0 - s.A;
			flagsZN();
			break;
		case 7:
			if ((i32) s.A < 0) {
				s.A = 0 - s.A;
			}
			flagsZN();
			break;
		}
		break;
	case 0x1b:  // mpys
	case 0x4b:  // mpya (rj),(ri),b
	case 0x5b:  // mld (rj),(ri),b
		if (code == 0x1b) {
			s.A -= updateP();
			flagsZN();
		} else if (code == 0x4b) {
			s.A += updateP();
			flagsZN();
		} else {
			s.A = 0;
			flag(12, 0), flag(13, 1), flag(14, 0), flag(15, 0);
		}
		s.X = readPR1(op >> 0, 0, op >> 2);
		s.Y = readPR1(op >> 4, 1, op >> 6);
		break;
	case 0x10: case 0x30: case 0x40: case 0x50: case 0x60: case 0x70: {  // alu a,s
		unsigned r = op & 15;
		u32 v = r == 3 ? s.A : r == 7 ? updateP() : (u32) readGR(r) << 16;
		alu(code >> 4, v);
		break;
	}
	case 0x11: case 0x31: case 0x41: case 0x51: case 0x61: case 0x71:  // alu a,(ri)
		alu(code >> 4, (u32) readPR1op(op) << 16);
		break;
	case 0x13: case 0x33: case 0x43: case 0x53: case 0x63: case 0x73:  // alu a,addr
		alu(code >> 4, (u32) s.RAM[op & 0x1ff] << 16);
		break;
	case 0x14: case 0x34: case 0x44: case 0x54: case 0x64: case 0x74:  // alu a,imm
	case 0x15: case 0x35: case 0x45: case 0x55: case 0x65: case 0x75:  // alu a,((ri))
		alu(code >> 4, (u32) word << 16);
		break;
	case 0x19: case 0x39: case 0x49: case 0x59: case 0x69: case 0x79:  // alu a,ri
		alu(code >> 4, (u32) s.R[(op & 3) | (op >> 6 & 4)] << 16);
		break;
	case 0x1c: case 0x3c: case 0x4c: case 0x5c: case 0x6c: case 0x7c:  // alu simm
		alu(code >> 4, (u32) (op & 0xff) << 16);
		break;
	}
	updateP();
}

// A word of its program for svpFast, and its clocks.
static inline u16 programWord(u16 address, u32* clocks) {
	if (address <= 0x03ff) {
		*clocks += 1;
		return s.iram[address];
	}
	if (address >= 0xfc00) {
		*clocks += 1;
		return s.srom[address & 0x3ff];
	}
	*clocks += 4;
	return romWord(address);
}

// What an instruction can change besides its memories, to tell a loop that only waits.
struct Seen {
	u16 X, Y, ST, STACK, PM0, PM1, PM2, XST, PM4;
	u32 A, PMC, STATUS;
	u8 R[8];
	u32 PMAC[2][6];
};

static void see(struct Seen* seen) {
	memset(seen, 0, sizeof(*seen));
	seen->X = s.X, seen->Y = s.Y, seen->ST = s.ST, seen->STACK = s.STACK;
	seen->PM0 = s.PM0, seen->PM1 = s.PM1, seen->PM2 = s.PM2, seen->XST = s.XST, seen->PM4 = s.PM4;
	seen->A = s.A, seen->PMC = s.PMC, seen->STATUS = s.STATUS;
	memcpy(seen->R, s.R, sizeof(seen->R));
	memcpy(seen->PMAC, s.PMAC, sizeof(seen->PMAC));
}

// Whole instructions, while each is sure to end before the clock it is to stop at. Nothing from outside
// reaches it in that time: a loop that comes back to a jump with everything as it was does so until the
// end, and its rounds are only counted.
enum { SVP_LONGEST = 8 };  // clocks: two words of the game's ROM
static u32 waitsAt = ~0u;  // where the last such loop jumped to: looked at from its first round on
static void svpFast(void) {
	u64 const left = (mdSvpUntil - md.cartThread.clock) / md.cartThread.scalar;
	u32 const end = (u32) (left < 1u << 30 ? left : 1u << 30) - SVP_LONGEST;
	u32 clocks = 0, lastClocks = 0, lastA = 0;
	u32 target = ~0u;  // of the last jump back; no memory written since
	bool have = false;
	struct Seen seen;
	while (clocks < end && !(IE && s.IRQ)) {
		u16 const at = s.PC++;
		u16 const op = programWord(at, &clocks);
		u16 address;
		s.value = op;
		s.op = op;
		if (second(op, &address)) {
			s.value = programWord(address, &clocks);
		}
		execute(op, s.value);
		if (s.PC <= at) {
			bool const same = s.PC == target && !wrote && s.A == lastA;
			if (same || s.PC == waitsAt) {
				struct Seen now;
				see(&now);
				if (same && have && clocks < end && !memcmp(&now, &seen, sizeof(now))) {
					u32 const round = clocks - lastClocks;
					clocks += (end - clocks) / round * round;
					waitsAt = s.PC;
				}
				seen = now;
				have = true;
			} else {
				have = false;
			}
			target = s.PC;
			wrote = false;
			lastA = s.A;
			lastClocks = clocks;
		}
	}
	md.cartThread.clock += md.cartThread.scalar * clocks;
}

// Until it is ahead of where the 68000 was. Stages: 0 an interrupt?, 1 its vector read, 2 the instruction's
// first word to read, 3 that word read, 4 its second word (if any) read.
static void svpRun(void) {
	u16 address;
	while (true) {
		switch (s.stage) {
		case 0:
			if (mdSvpUntil - md.cartThread.clock > (SVP_LONGEST + 1) * md.cartThread.scalar) {
				svpFast();
			}
			s.stage = 2;
			if (IE && s.IRQ) {
				flag(7, 0);
				if (s.STACK >= 6) {
					s.STACK = 0;
				}
				s.FRAME[s.STACK++] = s.PC;
				for (s.irqBit = 0; !BIT(s.IRQ, s.irqBit); ++s.irqBit) {
				}
				s.stage = 1;
				if (programRead((u16) (0xfffc + s.irqBit))) {
					return;
				}
			}
			break;
		case 1:
			s.PC = s.value;
			s.IRQ &= (u8) ~(1u << s.irqBit);
			if (s.irqBit == 0) {
				s.STACK = 0;  // reset
			}
			s.stage = 2;
			break;
		case 2:
			s.stage = 3;
			if (programRead(s.PC++)) {
				return;
			}
			break;
		case 3:
			s.op = s.value;
			s.stage = 4;
			if (second(s.op, &address) && programRead(address)) {
				return;
			}
			break;
		case 4:
			execute(s.op, s.value);
			s.stage = 0;
			break;
		}
	}
}

void mdSvpSync(void) {
	if (md.cartThread.clock < mdSvpUntil) {
		svpRun();
	}
}

// The 68000's side.

// (Balanced and Fast: it runs on alone to the VDP's next event, and is ahead of when the rest last caught up.)
static void reached(void) {
	if (arq_genMode != MODE_EXACT && md.active == MD_ACTIVE_CPU && md.cpuThread.clock > mdSvpUntil) {
		mdSvpUntil = md.cpuThread.clock;
	}
	mdSvpSync();
}

u16 mdSvpRead(u32 address, u16 data) {
	if (address <= 0x1fffff) {
		data = romWord(address >> 1);
	}
	if (address >= 0x300000 && address <= 0x3affff) {
		reached();
	}
	if (address >= 0x300000 && address <= 0x37ffff) {
		data = s.dram[address >> 1 & 0xffff];
	}
	if (address >= 0x390000 && address <= 0x39ffff) {
		address = (address & 0xe002) | ((address & 0x7c) << 6) | ((address & 0x1f80) >> 5);
		data = s.dram[address >> 1];
	}
	if (address >= 0x3a0000 && address <= 0x3affff) {
		address = (address & 0xf002) | ((address & 0x3c) << 6) | ((address & 0x0fc0) >> 4);
		data = s.dram[address >> 1];
	}
	if (address >= 0x3b0000 && address <= 0x3fffff) {
		data = 0xffff;
	}
	// A DMA from the SVP to video RAM answers one access late.
	if (md.vdp.dma.active) {
		u16 swapped = data;
		data = s.WRAM;
		s.WRAM = swapped;
	}
	return data;
}

void mdSvpWrite(unsigned upper, unsigned lower, u32 address, u16 data) {
	if (address >= 0x300000 && address <= 0x37ffff) {
		reached();
		u16* word = &s.dram[address >> 1 & 0xffff];
		if (upper) {
			*word = (u16) ((*word & 0x00ff) | (data & 0xff00));
		}
		if (lower) {
			*word = (u16) ((*word & 0xff00) | (data & 0x00ff));
		}
	}
}

u16 mdSvpReadIO(u32 address, u16 data) {
	reached();
	if (address == 0xa15000 || address == 0xa15002) {
		data = s.XST;
	}
	if (address == 0xa15004) {
		data = s.PM0;
		s.PM0 &= ~1;
	}
	return data;
}

void mdSvpWriteIO(u32 address, u16 data) {
	reached();
	if (address == 0xa15000 || address == 0xa15002) {
		s.XST = data;
		s.PM0 |= 2;
	}
}

void mdSvpHblank(bool line) {
	mdSvpSync();
	s.IRQ = (u8) ((s.IRQ & ~4) | line << 2);  // INT1
}

// The clocks its own ROM takes before the game's program starts, for when there is no copy of it.
u32 mdSvpBootClocks(void) {
	return s.haveRom ? 0 : 64;
}

void mdSvpPower(void) {
	mdSvpUntil = 0;
	threadFrequency(&md.cartThread, 23000000);
	memset(s.RAM, 0, sizeof(s.RAM));
	memset(s.FRAME, 0, sizeof(s.FRAME));
	s.X = s.Y = 0;
	s.A = 0;
	s.ST = 0;
	s.STACK = 0;
	s.PC = 0;
	s.P = 0;
	memset(s.R, 0, sizeof(s.R));
	flag(7, 1);
	s.IRQ = 1;
	memset(s.iram, 0xff, sizeof(s.iram));
	memset(s.dram, 0xff, sizeof(s.dram));
	s.PM0 = s.PM1 = s.PM2 = s.XST = s.PM4 = s.PM5 = 0;
	s.PMC = 0;
	memset(s.PMAC, 0, sizeof(s.PMAC));
	s.STATUS = 0;
	s.WRAM = 0;
	s.stage = 0;

	if (!s.haveRom) {
		// Without the chip's own ROM. Watched from outside on a real copy, that ROM runs once, from power
		// on: 46 instructions in 64 clocks, touching nothing the 68000 can see in that time, and then
		// the game's program starts at $400 with the chip as below. The game never goes back into
		// it (a minute of play on two versions), so that is all of it that is reproduced here: the
		// three pairs of words it leaves at the end of the chip's RAM jump back into it, and what it
		// would do then isn't known.
		flag(7, 0);
		s.IRQ = 0;
		s.PC = 0x0400;
		s.R[6] = 0xfc;
		s.PM0 = 0xe000;
		s.PMC = 0x080000e8;
		s.PMAC[0][4] = 0x080000e8;
		s.PMAC[1][4] = 0x081c8400;
		for (int n = 0x3fa; n < 0x400; n += 2) {
			s.iram[n] = 0x0860;
			s.iram[n + 1] = 0xfc04;
		}
		s.stage = 2;
	}
}
