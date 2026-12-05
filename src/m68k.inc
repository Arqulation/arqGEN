/* Copyright (c) 2004-2025 ares team, Near et al
 * Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Ported from ares (ISC); see LICENSES/ISC-ares.txt. */

// Motorola MC68000, ares's (component/processor/m68000), for the machine that includes this. Before
// it, the includer defines:
//   m68k                                     its struct M68000 (an lvalue)
//   M68K_IDLE(clocks), M68K_WAIT(clocks)     the clock moved on
//   M68K_READ(upper, lower, address, data)   a word from its bus (data: what an open bus leaves)
//   M68K_WRITE(upper, lower, address, data)
//   M68K_LOCKABLE                            whether TAS can write (its bus lock works)
// and gets m68kPower, m68kInstruction, m68kInterrupt and the m_ helpers (m_prefetch, m_readSR, ...).

typedef i8 s8;
typedef i16 s16;
typedef i32 s32;
typedef i64 s64;
enum { Byte, Word, Long };
enum { Reverse = 1, Extend = 1, Hold = 1, Fast = 1 };
enum {
	DataRegisterDirect, AddressRegisterDirect, AddressRegisterIndirect, AddressRegisterIndirectWithPostIncrement,
	AddressRegisterIndirectWithPreDecrement, AddressRegisterIndirectWithDisplacement, AddressRegisterIndirectWithIndex,
	AbsoluteShortIndirect, AbsoluteLongIndirect, ProgramCounterIndirectWithDisplacement, ProgramCounterIndirectWithIndex, Immediate,
};
enum { Exception_Illegal, Exception_DivisionByZero, Exception_BoundsCheck, Exception_Overflow, Exception_Unprivileged, Exception_Trap, Exception_Interrupt };
enum {
	Vector_ResetSP = 0, Vector_ResetPC = 1, Vector_BusError = 2, Vector_AddressError = 3, Vector_IllegalInstruction = 4, Vector_DivisionByZero = 5,
	Vector_BoundsCheck = 6, Vector_Overflow = 7, Vector_Unprivileged = 8, Vector_Trace = 9, Vector_IllegalLineA = 10, Vector_IllegalLineF = 11,
	Vector_Spurious = 24, Vector_Level1 = 25, Vector_Level2, Vector_Level3, Vector_Level4, Vector_Level5, Vector_Level6, Vector_Level7,
	Vector_Trap = 32,
};

struct M68kDr {
	u8 number;
};
struct M68kAr {
	u8 number;
};
// An operand: its mode (7's five kinds as 7 to 11) and register, and once worked out, where it is.
struct M68kEa {
	u8 mode, reg;
	bool valid;
	u32 address;
};
struct M68kOp {
	u16 handler, a, b;
	u16 fast;  // its case in m68kExecuteFast (m68k-fast.inc)
};
static struct M68kOp m68kOps[65536];

#define auto __auto_type
#define swap(a, b) do { __auto_type swapped = (a); (a) = (b); (b) = swapped; } while (0)
#define ALWAYS static inline __attribute__((always_inline))

static struct M68kEa m_ea(u32 mode, u32 reg) {
	return (struct M68kEa) { (u8) (mode == 7 ? mode + reg : mode), (u8) reg, false, 0 };
}

static u16 m_packEa(struct M68kEa ea) {
	return (u16) (ea.mode << 3 | ea.reg);
}

ALWAYS struct M68kEa m_unpackEa(u32 packed) {
	return (struct M68kEa) { (u8) (packed >> 3), (u8) (packed & 7), false, 0 };
}

static void m68kBind(u32 opcode, u32 handler, u32 a, u32 b) {
	m68kOps[opcode & 0xffff] = (struct M68kOp) { (u16) handler, (u16) a, (u16) b, 0 };
}

// traits.cpp

ALWAYS u32 m_bytes(u32 Size) { return Size == Byte ? 1 : Size == Word ? 2 : 4; }
ALWAYS u32 m_bits(u32 Size) { return Size == Byte ? 8 : Size == Word ? 16 : 32; }
ALWAYS u32 m_lsb(u32 Size) { (void) Size; return 1; }
ALWAYS u32 m_msb(u32 Size) { return Size == Byte ? 0x80 : Size == Word ? 0x8000 : 0x80000000; }
ALWAYS u32 m_mask(u32 Size) { return Size == Byte ? 0xff : Size == Word ? 0xffff : 0xffffffff; }
ALWAYS u32 m_clip(u32 Size, u32 data) { return Size == Byte ? (u8) data : Size == Word ? (u16) data : data; }
ALWAYS s32 m_sign(u32 Size, u32 data) { return Size == Byte ? (s8) data : Size == Word ? (s16) data : (s32) data; }

// conditions.cpp

ALWAYS bool m_condition(u32 condition) {
	switch (condition & 15) {
	case 0: return true;                                    // T
	case 1: return false;                                   // F
	case 2: return !m68k.r.c && !m68k.r.z;                  // HI
	case 3: return m68k.r.c || m68k.r.z;                    // LS
	case 4: return !m68k.r.c;                               // CC, HS
	case 5: return m68k.r.c;                                // CS, LO
	case 6: return !m68k.r.z;                               // NE
	case 7: return m68k.r.z;                                // EQ
	case 8: return !m68k.r.v;                               // VC
	case 9: return m68k.r.v;                                // VS
	case 10: return !m68k.r.n;                              // PL
	case 11: return m68k.r.n;                               // MI
	case 12: return m68k.r.n == m68k.r.v;                   // GE
	case 13: return m68k.r.n != m68k.r.v;                   // LT
	case 14: return m68k.r.n == m68k.r.v && !m68k.r.z;      // GT
	default: return m68k.r.n != m68k.r.v || m68k.r.z;       // LE
	}
}

// registers.cpp. The CCR's and SR's unused bits can't be set and read as 0.

ALWAYS u32 m_readDr(u32 Size, int hold, int fast, struct M68kDr reg) {
	(void) hold, (void) fast;
	return m_clip(Size, m68k.r.d[reg.number]);
}

ALWAYS void m_writeDr(u32 Size, int hold, struct M68kDr reg, u32 data) {
	(void) hold;
	u32 const mask = m_mask(Size);
	m68k.r.d[reg.number] = (m68k.r.d[reg.number] & ~mask) | (data & mask);
}

ALWAYS u32 m_readAr(u32 Size, int hold, int fast, struct M68kAr reg) {
	(void) hold, (void) fast;
	return (u32) m_sign(Size, m68k.r.a[reg.number]);
}

ALWAYS void m_writeAr(u32 Size, int hold, struct M68kAr reg, u32 data) {
	(void) hold;
	m68k.r.a[reg.number] = (u32) m_sign(Size, data);
}

ALWAYS u8 m_readCCR(void) {
	return (u8) (m68k.r.c << 0 | m68k.r.v << 1 | m68k.r.z << 2 | m68k.r.n << 3 | m68k.r.x << 4);
}

ALWAYS u16 m_readSR(void) {
	return (u16) (m68k.r.c << 0 | m68k.r.v << 1 | m68k.r.z << 2 | m68k.r.n << 3 | m68k.r.x << 4 | m68k.r.i << 8 | m68k.r.s << 13 | m68k.r.t << 15);
}

ALWAYS void m_writeCCR(u32 ccr) {
	m68k.r.c = BIT(ccr, 0);
	m68k.r.v = BIT(ccr, 1);
	m68k.r.z = BIT(ccr, 2);
	m68k.r.n = BIT(ccr, 3);
	m68k.r.x = BIT(ccr, 4);
}

ALWAYS void m_writeSR(u32 sr) {
	m_writeCCR(sr);
	// Entering or leaving supervisor mode swaps SSP and USP into A7.
	if (m68k.r.s != BIT(sr, 13)) {
		swap(m68k.r.a[7], m68k.r.sp);
	}
	m68k.r.i = BITS(sr, 8, 10);
	m68k.r.s = BIT(sr, 13);
	m68k.r.t = BIT(sr, 15);
}

// memory.cpp: internal accesses as bus accesses. A1-A23 go to the bus; a word drives both /UDS and
// /LDS; a byte drives /UDS at an even address (D8-D15) and /LDS at an odd one (D0-D7).

ALWAYS void m_idle(u32 clocks) {
	M68K_IDLE(clocks);
}

ALWAYS void m_wait(u32 clocks) {
	M68K_WAIT(clocks);
}

ALWAYS u16 m_bus(bool upper, bool lower, u32 address) {
	return M68K_READ(upper, lower, (address & 0xffffff), 0);
}

ALWAYS void m_busWrite(bool upper, bool lower, u32 address, u32 data) {
	M68K_WRITE(upper, lower, (address & 0xffffff), ((u16) data));
}

ALWAYS u32 m_readMem(u32 Size, int hold, int fast, u32 address) {
	(void) hold, (void) fast;
	m_wait(4);
	if (Size == Byte) {
		if (address & 1) {
			return m_bus(0, 1, address & ~1u) & 0xff;  // /LDS
		}
		return m_bus(1, 0, address & ~1u) >> 8;        // /UDS
	}
	if (Size == Word) {
		return m_bus(1, 1, address & ~1u);
	}
	u32 data = (u32) m_bus(1, 1, (address + 0) & ~1u) << 16;
	m_wait(4);
	return data | m_bus(1, 1, (address + 2) & ~1u);
}

// order: a long's low word first.
ALWAYS void m_writeMem(u32 Size, int order, u32 address, u32 data) {
	m_wait(4);
	if (Size == Byte) {
		m_busWrite(!(address & 1), address & 1, address & ~1u, data << 8 | (u8) data);
	} else if (Size == Word) {
		m_busWrite(1, 1, address & ~1u, data);
	} else if (!order) {
		m_busWrite(1, 1, (address + 0) & ~1u, data >> 16);
		m_wait(4);
		m_busWrite(1, 1, (address + 2) & ~1u, data >> 0);
	} else {
		m_busWrite(1, 1, (address + 2) & ~1u, data >> 0);
		m_wait(4);
		m_busWrite(1, 1, (address + 0) & ~1u, data >> 16);
	}
}

ALWAYS u16 m_prefetch(void) {
	m_wait(4);
	m68k.r.ir = m68k.r.irc;
	m68k.r.irc = m_bus(1, 1, m68k.r.pc & ~1u);
	m68k.r.pc += 2;
	return m68k.r.ir;
}

// The prefetched value taken without loading another, as JMP and JSR do.
ALWAYS u16 m_prefetched(void) {
	m68k.r.ir = m68k.r.irc;
	m68k.r.irc = 0x0000;
	m68k.r.pc += 2;
	return m68k.r.ir;
}

ALWAYS u32 m_extension(u32 Size) {
	if (Size == Long) {
		u32 hi = m_prefetch();
		u32 lo = m_prefetch();
		return hi << 16 | lo;
	}
	u16 ir = m_prefetch();
	return Size == Byte ? (u8) ir : ir;
}

ALWAYS u32 m_pop(u32 Size) {
	u32 data = m_readMem(Size, 0, 0, m68k.r.a[7]);
	m68k.r.a[7] += m_bytes(Size);
	return data;
}

ALWAYS void m_push(u32 Size, u32 data) {
	m68k.r.a[7] -= m_bytes(Size);
	m_writeMem(Size, Reverse, m68k.r.a[7], data);
}

// effective-address.cpp

// For JMP and JSR: the PC is sure to change, so no prefetch that isn't needed.
ALWAYS u32 m_prefetchedEa(struct M68kEa* ea) {
	if (ea->valid) {
		return ea->address;
	}
	ea->valid = true;
	switch (ea->mode) {
	case AddressRegisterIndirect:
		return ea->address = m68k.r.a[ea->reg];
	case AddressRegisterIndirectWithDisplacement:
		m_idle(2);
		return ea->address = m68k.r.a[ea->reg] + (u32) (s16) m_prefetched();
	case AddressRegisterIndirectWithIndex: {
		m_idle(6);
		u16 extension = m_prefetched();
		u32 index = extension & 0x8000 ? m68k.r.a[extension >> 12 & 7] : m68k.r.d[extension >> 12 & 7];
		if (!(extension & 0x800)) {
			index = (u32) (s16) index;
		}
		return ea->address = m68k.r.a[ea->reg] + index + (u32) (s8) extension;
	}
	case AbsoluteShortIndirect:
		m_idle(2);
		return ea->address = (u32) (s16) m_prefetched();
	case AbsoluteLongIndirect: {
		u32 hi = m_prefetch();
		u32 lo = m_prefetched();
		return ea->address = hi << 16 | lo;
	}
	case ProgramCounterIndirectWithDisplacement: {
		m_idle(2);
		u32 base = m68k.r.pc - 2;
		return ea->address = base + (u32) (s16) m_prefetched();
	}
	case ProgramCounterIndirectWithIndex: {
		m_idle(6);
		u32 base = m68k.r.pc - 2;
		u16 extension = m_prefetched();
		u32 index = extension & 0x8000 ? m68k.r.a[extension >> 12 & 7] : m68k.r.d[extension >> 12 & 7];
		if (!(extension & 0x800)) {
			index = (u32) (s16) index;
		}
		return ea->address = base + index + (u32) (s8) extension;
	}
	}
	return ea->address = 0;  // should never occur
}

ALWAYS u32 m_fetch(u32 Size, struct M68kEa* ea) {
	if (ea->valid) {
		return ea->address;
	}
	ea->valid = true;
	switch (ea->mode) {
	case DataRegisterDirect:
		return ea->address = m68k.r.d[ea->reg];
	case AddressRegisterDirect:
	case AddressRegisterIndirect:
	case AddressRegisterIndirectWithPostIncrement:
	case AddressRegisterIndirectWithPreDecrement:
		return ea->address = m68k.r.a[ea->reg];
	case AddressRegisterIndirectWithDisplacement:
		return ea->address = m68k.r.a[ea->reg] + (u32) (s16) m_extension(Word);
	case AddressRegisterIndirectWithIndex: {
		m_idle(2);
		u32 data = m_extension(Word);
		u32 index = data & 0x8000 ? m68k.r.a[data >> 12 & 7] : m68k.r.d[data >> 12 & 7];
		if (!(data & 0x800)) {
			index = (u32) (s16) index;
		}
		return ea->address = m68k.r.a[ea->reg] + index + (u32) (s8) data;
	}
	case AbsoluteShortIndirect:
		return ea->address = (u32) (s16) m_extension(Word);
	case AbsoluteLongIndirect:
		return ea->address = m_extension(Long);
	case ProgramCounterIndirectWithDisplacement: {
		u32 base = m68k.r.pc - 2;
		return ea->address = base + (u32) (s16) m_extension(Word);
	}
	case ProgramCounterIndirectWithIndex: {
		m_idle(2);
		u32 base = m68k.r.pc - 2;
		u32 data = m_extension(Word);
		u32 index = data & 0x8000 ? m68k.r.a[data >> 12 & 7] : m68k.r.d[data >> 12 & 7];
		if (!(data & 0x800)) {
			index = (u32) (s16) index;
		}
		return ea->address = base + index + (u32) (s8) data;
	}
	case Immediate:
		return ea->address = m_extension(Size);
	}
	return ea->address = 0;  // should never occur
}

// A7 stays even: a byte through it moves it by two.
ALWAYS u32 m_step(u32 Size, const struct M68kEa* ea) {
	return ea->reg == 7 && Size == Byte ? m_bytes(Word) : m_bytes(Size);
}

ALWAYS u32 m_readEa(u32 Size, int hold, int fast, struct M68kEa* ea) {
	m_fetch(Size, ea);
	switch (ea->mode) {
	case DataRegisterDirect:
	case Immediate:
		return m_clip(Size, ea->address);
	case AddressRegisterDirect:
		return (u32) m_sign(Size, ea->address);
	case AddressRegisterIndirectWithPostIncrement: {
		u32 address = ea->address + m_step(Size, ea);
		u32 data = m_readMem(Size, 0, 0, ea->address);
		if (!hold) {
			m68k.r.a[ea->reg] = ea->address = address;
		}
		return data;
	}
	case AddressRegisterIndirectWithPreDecrement: {
		if (!fast) {
			m_idle(2);
		}
		u32 address = ea->address - m_step(Size, ea);
		u32 data = m_readMem(Size, 0, 0, address);
		if (!hold) {
			m68k.r.a[ea->reg] = ea->address = address;
		}
		return data;
	}
	default:
		return m_readMem(Size, 0, 0, ea->address);
	}
}

ALWAYS void m_writeEa(u32 Size, int hold, struct M68kEa* ea, u32 data) {
	m_fetch(Size, ea);
	switch (ea->mode) {
	case DataRegisterDirect:
		m_writeDr(Size, 0, (struct M68kDr) { ea->reg }, data);
		return;
	case AddressRegisterDirect:
		m_writeAr(Size, 0, (struct M68kAr) { ea->reg }, data);
		return;
	case AddressRegisterIndirectWithPostIncrement: {
		u32 address = ea->address + m_step(Size, ea);
		m_writeMem(Size, 0, ea->address, data);
		if (!hold) {
			m68k.r.a[ea->reg] = ea->address = address;
		}
		return;
	}
	case AddressRegisterIndirectWithPreDecrement: {
		u32 address = ea->address - m_step(Size, ea);
		m_writeMem(Size, Reverse, address, data);
		if (!hold) {
			m68k.r.a[ea->reg] = ea->address = address;
		}
		return;
	}
	case Immediate:
		return;
	default:
		m_writeMem(Size, 0, ea->address, data);
		return;
	}
}

// read<Size, Hold, Fast>(x) and write<Size, Hold>(x, data), by what x is.
#define m_read(Size, hold, fast, x) \
	_Generic((x), struct M68kEa*: m_readEa, struct M68kDr: m_readDr, struct M68kAr: m_readAr, default: m_readMem)((Size), (hold), (fast), (x))
#define m_write(Size, hold, x, data) \
	_Generic((x), struct M68kEa*: m_writeEa, struct M68kDr: m_writeDr, struct M68kAr: m_writeAr, default: m_writeMem)((Size), (hold), (x), (data))

// algorithms.cpp

ALWAYS u32 m_ADD(u32 Size, int extend, u32 source, u32 target) {
	target = m_clip(Size, target);
	source = m_clip(Size, source);
	u32 result = target + source + (extend ? m68k.r.x : 0);
	u32 carries = target ^ source ^ result;
	u32 overflow = (target ^ result) & (source ^ result);
	m68k.r.c = (carries ^ overflow) & m_msb(Size);
	m68k.r.v = overflow & m_msb(Size);
	m68k.r.z = m_clip(Size, result) ? 0 : (extend ? m68k.r.z : 1);
	m68k.r.n = m_sign(Size, result) < 0;
	m68k.r.x = m68k.r.c;
	return m_clip(Size, result);
}

ALWAYS u32 m_logic(u32 Size, u32 result) {
	m68k.r.c = 0;
	m68k.r.v = 0;
	m68k.r.z = m_clip(Size, result) == 0;
	m68k.r.n = m_sign(Size, result) < 0;
	return m_clip(Size, result);
}

ALWAYS u32 m_AND(u32 Size, u32 source, u32 target) { return m_logic(Size, target & source); }
ALWAYS u32 m_EOR(u32 Size, u32 source, u32 target) { return m_logic(Size, target ^ source); }
ALWAYS u32 m_OR(u32 Size, u32 source, u32 target) { return m_logic(Size, target | source); }

ALWAYS u32 m_ASL(u32 Size, u32 result, u32 shift) {
	bool carry = false;
	u32 overflow = 0;
	for (u32 n = 0; n < shift; ++n) {
		carry = result & m_msb(Size);
		u32 before = result;
		result <<= 1;
		overflow |= before ^ result;
	}
	m68k.r.c = carry;
	m68k.r.v = m_sign(Size, overflow) < 0;
	m68k.r.z = m_clip(Size, result) == 0;
	m68k.r.n = m_sign(Size, result) < 0;
	if (shift) {
		m68k.r.x = m68k.r.c;
	}
	return m_clip(Size, result);
}

ALWAYS u32 m_ASR(u32 Size, u32 result, u32 shift) {
	bool carry = false;
	u32 overflow = 0;
	for (u32 n = 0; n < shift; ++n) {
		carry = result & m_lsb(Size);
		u32 before = result;
		result = (u32) (m_sign(Size, result) >> 1);
		overflow |= before ^ result;
	}
	m68k.r.c = carry;
	m68k.r.v = m_sign(Size, overflow) < 0;
	m68k.r.z = m_clip(Size, result) == 0;
	m68k.r.n = m_sign(Size, result) < 0;
	if (shift) {
		m68k.r.x = m68k.r.c;
	}
	return m_clip(Size, result);
}

ALWAYS u32 m_CMP(u32 Size, u32 source, u32 target) {
	target = m_clip(Size, target);
	source = m_clip(Size, source);
	u32 result = target - source;
	u32 carries = target ^ source ^ result;
	u32 overflow = (target ^ result) & (source ^ target);
	m68k.r.c = (carries ^ overflow) & m_msb(Size);
	m68k.r.v = overflow & m_msb(Size);
	m68k.r.z = m_clip(Size, result) == 0;
	m68k.r.n = m_sign(Size, result) < 0;
	return m_clip(Size, result);
}

// The flags a shift or rotate without overflow ends with.
ALWAYS u32 m_shifted(u32 Size, u32 result, bool carry) {
	m68k.r.c = carry;
	m68k.r.v = 0;
	m68k.r.z = m_clip(Size, result) == 0;
	m68k.r.n = m_sign(Size, result) < 0;
	return m_clip(Size, result);
}

ALWAYS u32 m_LSL(u32 Size, u32 result, u32 shift) {
	bool carry = false;
	for (u32 n = 0; n < shift; ++n) {
		carry = result & m_msb(Size);
		result <<= 1;
	}
	result = m_shifted(Size, result, carry);
	if (shift) {
		m68k.r.x = m68k.r.c;
	}
	return result;
}

ALWAYS u32 m_LSR(u32 Size, u32 result, u32 shift) {
	bool carry = false;
	for (u32 n = 0; n < shift; ++n) {
		carry = result & m_lsb(Size);
		result >>= 1;
	}
	result = m_shifted(Size, result, carry);
	if (shift) {
		m68k.r.x = m68k.r.c;
	}
	return result;
}

ALWAYS u32 m_ROL(u32 Size, u32 result, u32 shift) {
	bool carry = false;
	for (u32 n = 0; n < shift; ++n) {
		carry = result & m_msb(Size);
		result = result << 1 | carry;
	}
	return m_shifted(Size, result, carry);
}

ALWAYS u32 m_ROR(u32 Size, u32 result, u32 shift) {
	bool carry = false;
	for (u32 n = 0; n < shift; ++n) {
		carry = result & m_lsb(Size);
		result >>= 1;
		if (carry) {
			result |= m_msb(Size);
		}
	}
	return m_shifted(Size, result, carry);
}

ALWAYS u32 m_ROXL(u32 Size, u32 result, u32 shift) {
	bool carry = m68k.r.x;
	for (u32 n = 0; n < shift; ++n) {
		bool extend = carry;
		carry = result & m_msb(Size);
		result = result << 1 | extend;
	}
	result = m_shifted(Size, result, carry);
	m68k.r.x = m68k.r.c;
	return result;
}

ALWAYS u32 m_ROXR(u32 Size, u32 result, u32 shift) {
	bool carry = m68k.r.x;
	for (u32 n = 0; n < shift; ++n) {
		bool extend = carry;
		carry = result & m_lsb(Size);
		result >>= 1;
		if (extend) {
			result |= m_msb(Size);
		}
	}
	result = m_shifted(Size, result, carry);
	m68k.r.x = m68k.r.c;
	return result;
}

// (As ares has it, the result isn't clipped.)
ALWAYS u32 m_SUB(u32 Size, int extend, u32 source, u32 target) {
	target = m_clip(Size, target);
	source = m_clip(Size, source);
	u32 result = target - source - (extend ? m68k.r.x : 0);
	u32 carries = target ^ source ^ result;
	u32 overflow = (target ^ result) & (source ^ target);
	m68k.r.c = (carries ^ overflow) & m_msb(Size);
	m68k.r.v = overflow & m_msb(Size);
	m68k.r.z = m_clip(Size, result) ? 0 : (extend ? m68k.r.z : 1);
	m68k.r.n = m_sign(Size, result) < 0;
	m68k.r.x = m68k.r.c;
	return result;
}

// m68000.cpp

static void m_exception(u32 exception, u32 vector, u32 priority) {
	m68k.r.stop = false;
	// register setup (+6 cycles)
	m_idle(6);
	u32 pc = m68k.r.pc - 4;
	u32 sr = m_readSR();
	if (!m68k.r.s) {
		swap(m68k.r.a[7], m68k.r.sp);
	}
	m68k.r.s = 1;
	m68k.r.t = 0;
	// push pc low (+4 cycles)
	m_push(Word, pc & 0x0000ffff);
	if (exception == Exception_Interrupt) {
		// IACK vector number acquisition and justification, taken as autovectored (approximated for the Mega Drive)
		m_idle(14 + 4);
		m68k.r.i = (u8) (priority & 7);
	}
	// push pc high and sr (+8 cycles)
	m_push(Long, sr << 16 | pc >> 16);
	// read the vector address (+8 cycles)
	m68k.r.pc = m_readMem(Long, 0, 0, vector << 2);
	// prefetch (+8 cycles), with two dead cycles for an interrupt
	m_prefetch();
	if (exception == Exception_Interrupt) {
		m_idle(2);
	}
	m_prefetch();
}

static bool m_supervisor(void) {
	if (m68k.r.s) {
		return true;
	}
	m_exception(Exception_Unprivileged, Vector_Unprivileged, 0);
	return false;
}

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wparentheses"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wunused-variable"
#pragma GCC diagnostic ignored "-Wunused-but-set-variable"
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wunused-function"
#include "m68k-ops.inc"
#include "m68k-fast.inc"
#pragma GCC diagnostic pop

static void m68kInterrupt(u32 vector, u32 priority) {
	m_exception(Exception_Interrupt, vector, priority);
}

static void m68kInstruction(void) {
	if (!m68k.r.stop) {
		m68k.r.ird = m68k.r.ir;
		m68kExecuteFast(&m68kOps[m68k.r.ird]);
	} else {
		m_wait(1);
	}
}

static void m68kPower(void) {
	if (!m68kOps[0x4e71].handler) {
		m68kBuildTable();
		for (u32 n = 0; n < 65536; ++n) {
			m68kOps[n].fast = m68kFastOf(m68kOps[n].handler, m68kOps[n].a, m68kOps[n].b);
		}
	}
	memset(&m68k.r, 0, sizeof(m68k.r));
	m68k.r.i = 7;
	m68k.r.s = 1;
	m68k.r.irc = 0x4e71;  // nop
	m68k.r.ir = 0x4e71;
	m68k.r.ird = 0x4e71;
}

#undef auto
#undef swap
#undef ALWAYS
