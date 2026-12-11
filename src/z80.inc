/* Copyright (c) 2004-2025 ares team, Near et al
 * Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Ported from ares (ISC); see LICENSES/ISC-ares.txt. */

// Zilog Z80, ares's (component/processor/z80), for the machine that includes this. Before it, the
// includer defines:
//   z80                      its struct Z80 (an lvalue)
//   Z80_STEP(clocks)         the clock moved on and the other parts caught up
//   Z80_READ(address), Z80_FETCH(address), Z80_WRITE(address, data), Z80_IN(address),
//   Z80_OUT(address, data)   its bus
// and gets z80Power, z80Reset, z80Irq, z80Nmi, z80Instruction, z80PackFlags and z80UnpackFlags, and
// z80Loaded to call after a save state is put back into z80 (a crafted one checked, a saved one
// unchanged).

#define AF z80.af.word
#define BC z80.bc.word
#define DE z80.de.word
#define HL (*(z80.prefix == PREFIX_IX ? &z80.ix.word : z80.prefix == PREFIX_IY ? &z80.iy.word : &z80.hl.word))
#define A z80.af.byte.hi
#define F z80.af.byte.lo
#define B z80.bc.byte.hi
#define C z80.bc.byte.lo
#define D z80.de.byte.hi
#define E z80.de.byte.lo
#define H (*(z80.prefix == PREFIX_IX ? &z80.ix.byte.hi : z80.prefix == PREFIX_IY ? &z80.iy.byte.hi : &z80.hl.byte.hi))
#define L (*(z80.prefix == PREFIX_IX ? &z80.ix.byte.lo : z80.prefix == PREFIX_IY ? &z80.iy.byte.lo : &z80.hl.byte.lo))
// The true HL, whatever the prefix.
#define _HL z80.hl.word
#define _H z80.hl.byte.hi
#define _L z80.hl.byte.lo
#define AF_ z80.af_.word
#define BC_ z80.bc_.word
#define DE_ z80.de_.word
#define HL_ z80.hl_.word
#define IX z80.ix.word
#define IY z80.iy.word
#define WZ z80.wz.word
#define WZH z80.wz.byte.hi
#define WZL z80.wz.byte.lo
#define I z80.ir.byte.hi
#define R z80.ir.byte.lo
#define SP z80.sp
#define PC z80.pc
#define CF z80.cf
#define NF z80.nf
#define PF z80.pf
#define VF z80.pf
#define XF z80.xf
#define HF z80.hf
#define YF z80.yf
#define ZF z80.zf
#define SF z80.sf
#define EI z80.ei
#define P z80.p
#define Q z80.q
#define HALT z80.halt
#define IFF1 z80.iff1
#define IFF2 z80.iff2
#define IM z80.im
#define mosfet z80.mosfet
#define auto __auto_type
#define swap(a, b) do { __auto_type swapped = (a); (a) = (b); (b) = swapped; } while (0)
#define displace(r, clocks) displace_(&(r), (clocks))

static void z80PackFlags(void) {
	F = (u8) (CF | NF << 1 | PF << 2 | XF << 3 | HF << 4 | YF << 5 | ZF << 6 | SF << 7);
}

static void z80UnpackFlags(void) {
	CF = BIT(F, 0), NF = BIT(F, 1), PF = BIT(F, 2), XF = BIT(F, 3), HF = BIT(F, 4), YF = BIT(F, 5), ZF = BIT(F, 6), SF = BIT(F, 7);
}

static bool zparity(u8 value) {
	value ^= value >> 4;
	value ^= value >> 2;
	value ^= value >> 1;
	return !(value & 1);
}

// memory.cpp

static void zwait(u32 clocks) {
	Z80_STEP(clocks);
}

static u8 zopcode(void) {
	Z80_STEP(4);
	return Z80_FETCH(PC++);
}

static u8 zoperand(void) {
	Z80_STEP(3);
	return Z80_READ(PC++);
}

static u16 zoperands(void) {
	u16 data = zoperand();
	return (u16) (data | zoperand() << 8);
}

static u8 zread(u16 address) {
	Z80_STEP(3);
	return Z80_READ(address);
}

static void zwrite(u16 address, u8 data) {
	Z80_STEP(3);
	Z80_WRITE(address, data);
}

static u8 zin(u16 address) {
	Z80_STEP(4);
	return Z80_IN(address);
}

static void zout(u16 address, u8 data) {
	Z80_STEP(4);
	Z80_OUT(address, data);
}

static void zpush(u16 x) {
	zwrite(--SP, (u8) (x >> 8));
	zwrite(--SP, (u8) (x >> 0));
}

static u16 zpop(void) {
	u16 data = zread(SP++);
	return (u16) (data | zread(SP++) << 8);
}

static u16 displace_(u16* x, u32 wclocks) {
	if (x != &z80.ix.word && x != &z80.iy.word) {
		return *x;
	}
	u8 d = zoperand();
	zwait(wclocks);
	WZ = (u16) (*x + (i8) d);
	return WZ;
}

// algorithms.cpp

static u8 aluADD(u8 x, u8 y, bool c) {
	u16 z = (u16) (x + y + c);
	CF = BIT(z, 8);
	NF = 0;
	VF = BIT((u8) (~(x ^ y) & (x ^ z)), 7);
	XF = BIT(z, 3);
	HF = BIT((u8) (x ^ y ^ z), 4);
	YF = BIT(z, 5);
	ZF = (u8) z == 0;
	SF = BIT(z, 7);
	return (u8) z;
}

static u8 aluAND(u8 x, u8 y) {
	u8 z = x & y;
	CF = 0;
	NF = 0;
	PF = zparity(z);
	XF = BIT(z, 3);
	HF = 1;
	YF = BIT(z, 5);
	ZF = z == 0;
	SF = BIT(z, 7);
	return z;
}

static u8 aluBIT(unsigned bit, u8 x) {
	u8 z = (u8) (x & 1 << bit);
	NF = 0;
	PF = zparity(z);
	XF = BIT(x, 3);
	HF = 1;
	YF = BIT(x, 5);
	ZF = z == 0;
	SF = BIT(z, 7);
	return x;
}

static void aluCP(u8 x, u8 y) {
	u16 z = (u16) (x - y) & 0x1ff;
	CF = BIT(z, 8);
	NF = 1;
	VF = BIT((u8) ((x ^ y) & (x ^ z)), 7);
	XF = BIT(y, 3);
	HF = BIT((u8) (x ^ y ^ z), 4);
	YF = BIT(y, 5);
	ZF = (u8) z == 0;
	SF = BIT(z, 7);
}

static u8 aluDEC(u8 x) {
	u8 z = (u8) (x - 1);
	NF = 1;
	VF = z == 0x7f;
	XF = BIT(z, 3);
	HF = BITS(z, 0, 3) == 0x0f;
	YF = BIT(z, 5);
	ZF = z == 0;
	SF = BIT(z, 7);
	return z;
}

static u8 aluIN(u8 x) {
	NF = 0;
	PF = zparity(x);
	XF = BIT(x, 3);
	HF = 0;
	YF = BIT(x, 5);
	ZF = x == 0;
	SF = BIT(x, 7);
	return x;
}

static u8 aluINC(u8 x) {
	u8 z = (u8) (x + 1);
	NF = 0;
	VF = z == 0x80;
	XF = BIT(z, 3);
	HF = BITS(z, 0, 3) == 0x00;
	YF = BIT(z, 5);
	ZF = z == 0;
	SF = BIT(z, 7);
	return z;
}

static u8 aluOR(u8 x, u8 y) {
	u8 z = x | y;
	CF = 0;
	NF = 0;
	PF = zparity(z);
	XF = BIT(z, 3);
	HF = 0;
	YF = BIT(z, 5);
	ZF = z == 0;
	SF = BIT(z, 7);
	return z;
}

static u8 aluRES(unsigned bit, u8 x) {
	x &= (u8) ~(1 << bit);
	return x;
}

// The flags every rotate and shift ends with.
static u8 shifted(u8 x, bool c) {
	CF = c;
	NF = 0;
	PF = zparity(x);
	XF = BIT(x, 3);
	HF = 0;
	YF = BIT(x, 5);
	ZF = x == 0;
	SF = BIT(x, 7);
	return x;
}

static u8 aluRL(u8 x) {
	bool c = BIT(x, 7);
	return shifted((u8) (x << 1 | CF), c);
}

static u8 aluRLC(u8 x) {
	x = (u8) (x << 1 | x >> 7);
	return shifted(x, BIT(x, 0));
}

static u8 aluRR(u8 x) {
	bool c = BIT(x, 0);
	return shifted((u8) (x >> 1 | CF << 7), c);
}

static u8 aluRRC(u8 x) {
	x = (u8) (x >> 1 | x << 7);
	return shifted(x, BIT(x, 7));
}

static u8 aluSET(unsigned bit, u8 x) {
	x |= (u8) (1 << bit);
	return x;
}

static u8 aluSLA(u8 x) {
	bool c = BIT(x, 7);
	return shifted((u8) (x << 1), c);
}

static u8 aluSLL(u8 x) {
	bool c = BIT(x, 7);
	return shifted((u8) (x << 1 | 1), c);
}

static u8 aluSRA(u8 x) {
	bool c = BIT(x, 0);
	return shifted((u8) ((i8) x >> 1), c);
}

static u8 aluSRL(u8 x) {
	bool c = BIT(x, 0);
	return shifted((u8) (x >> 1), c);
}

static u8 aluSUB(u8 x, u8 y, bool c) {
	u16 z = (u16) (x - y - c) & 0x1ff;
	CF = BIT(z, 8);
	NF = 1;
	VF = BIT((u8) ((x ^ y) & (x ^ z)), 7);
	XF = BIT(z, 3);
	HF = BIT((u8) (x ^ y ^ z), 4);
	YF = BIT(z, 5);
	ZF = (u8) z == 0;
	SF = BIT(z, 7);
	return (u8) z;
}

static u8 aluXOR(u8 x, u8 y) {
	u8 z = x ^ y;
	CF = 0;
	NF = 0;
	PF = zparity(z);
	XF = BIT(z, 3);
	HF = 0;
	YF = BIT(z, 5);
	ZF = z == 0;
	SF = BIT(z, 7);
	return z;
}

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wparentheses"
#pragma GCC diagnostic ignored "-Wconversion"
#pragma GCC diagnostic ignored "-Wsign-conversion"
#pragma GCC diagnostic ignored "-Wunused-function"
#include "z80-ops.inc"
#pragma GCC diagnostic pop

// instruction.cpp

static void z80Instruction(void) {
	EI = 0;
	P = 0;
	if (HALT) {
		zwait(1);
		return;
	}
	u8 code;
	while (true) {
		R = (u8) ((R & 0x80) | ((R + 1) & 0x7f));
		code = zopcode();
		if (code == 0xdd) {
			z80.prefix = PREFIX_IX;
			continue;
		}
		if (code == 0xfd) {
			z80.prefix = PREFIX_IY;
			continue;
		}
		break;
	}
	if (code == 0xcb && z80.prefix != PREFIX_HL) {
		WZ = (u16) (HL + (i8) zoperand());
		// A pseudo opcode fetch (3 cycles); R is not incremented here.
		u8 opcd = zoperand();
		zwait(2);
		instructionCBdCode(WZ, opcd);
	} else if (code == 0xcb) {
		R = (u8) ((R & 0x80) | ((R + 1) & 0x7f));
		instructionCBCode(zopcode());
	} else if (code == 0xed) {
		R = (u8) ((R & 0x80) | ((R + 1) & 0x7f));
		instructionEDCode(zopcode());
	} else {
		instructionCode(code);
	}
	z80.prefix = PREFIX_HL;
}

// z80.cpp

static void z80Power(int chip) {
	mosfet = (u8) chip;
	z80.prefix = PREFIX_HL;
	z80.af.word = 0xffff, z80.af_.word = 0x0000;
	z80.bc.word = 0x0000, z80.bc_.word = 0x0000;
	z80.de.word = 0x0000, z80.de_.word = 0x0000;
	z80.hl.word = 0x0000, z80.hl_.word = 0x0000;
	z80.ix.word = 0x0000;
	z80.iy.word = 0x0000;
	z80.ir.word = 0x0000;
	z80.wz.word = 0x0000;
	z80UnpackFlags();
	SP = 0xffff;
	PC = 0x0000;
	EI = 0;
	P = 0;
	Q = 0;
	HALT = 0;
	IFF1 = 0;
	IFF2 = 0;
	IM = 0;
}

static void z80Reset(void) {
	z80.prefix = PREFIX_HL;
	z80.ir.word = 0x0000;
	WZ = PC = 0x0000;
	EI = 0;
	HALT = 0;
	IFF1 = 0;
	IFF2 = 0;
	IM = 0;
}

// After a save state is put back into z80: what a crafted state could leave wrong is put right, and a
// state the CPU saved stays as it was. The flags are 0 or 1 (z80PackFlags shifts them into F). The
// prefix and the interrupt mode are one of their three: another prefix is HL's, as the macros take it,
// and another mode, which no instruction sets, is mode 0, as power and reset leave it. The chip is one
// of its two, the NMOS one otherwise.
static __attribute__((cold, unused)) void z80Loaded(void) {
	u8* const flags[] = { &CF, &NF, &PF, &XF, &HF, &YF, &ZF, &SF, &EI, &P, &Q, &HALT, &IFF1, &IFF2 };
	for (size_t n = 0; n < sizeof(flags) / sizeof(flags[0]); ++n) {
		*flags[n] = *flags[n] != 0;
	}
	if (z80.prefix > PREFIX_IY) {
		z80.prefix = PREFIX_HL;
	}
	if (IM > 2) {
		IM = 0;
	}
	if (mosfet > MOSFET_NMOS) {
		mosfet = MOSFET_NMOS;
	}
}

static bool z80Irq(u8 extbus) {
	// No maskable interrupts while disabled, or right after EI.
	if (!IFF1 || EI) {
		return false;
	}
	R = (u8) ((R & 0x80) | ((R + 1) & 0x7f));
	switch (IM) {
	case 1:
		extbus = 0xff;
		// fall through
	case 0:
		WZ = extbus;
		zwait(6);
		instructionCode((u8) WZ);
		break;
	case 2: {
		// The vector table, with the external data bus.
		u16 address = (u16) (I << 8 | extbus);
		WZL = zread((u16) (address + 0));
		WZH = zread((u16) (address + 1));
		zwait(7);
		zpush(PC);
		PC = WZ;
		break;
	}
	}
	IFF1 = 0;
	IFF2 = 0;
	HALT = 0;
	if (P) {
		PF = 0;
	}
	P = 0;
	Q = 0;
	return true;
}

static bool z80Nmi(void) {
	R = (u8) ((R & 0x80) | ((R + 1) & 0x7f));
	zpush(PC);
	WZ = 0x66;
	zwait(5);
	PC = WZ;
	IFF1 = 0;
	HALT = 0;
	if (P) {
		PF = 0;
	}
	P = 0;
	Q = 0;
	return true;
}

#undef AF
#undef BC
#undef DE
#undef HL
#undef A
#undef F
#undef B
#undef C
#undef D
#undef E
#undef H
#undef L
#undef _HL
#undef _H
#undef _L
#undef AF_
#undef BC_
#undef DE_
#undef HL_
#undef IX
#undef IY
#undef WZ
#undef WZH
#undef WZL
#undef I
#undef R
#undef SP
#undef PC
#undef CF
#undef NF
#undef PF
#undef VF
#undef XF
#undef HF
#undef YF
#undef ZF
#undef SF
#undef EI
#undef P
#undef Q
#undef HALT
#undef IFF1
#undef IFF2
#undef IM
#undef mosfet
#undef auto
#undef swap
#undef displace
