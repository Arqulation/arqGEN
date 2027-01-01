/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// Balanced and Fast: the 68000's recompiler, modelled on arqGBA's, with the emitter the SH-2s' uses
// (AArch64, or its operations as x86-64 code).
//
// A block is the instructions from a PC that it knows (m68k-jitkinds.inc: the ones games run most) up to a
// branch, or to one it doesn't, which the interpreter then runs. Each instruction's clocks, from the
// 68000's timing tables, go to the clocks owed (md.c's owed) before its accesses, so a read of anything but
// RAM and ROM sees the time it is made; memory goes through cpuRead and cpuWrite. A block leaves the PC and
// the prefetch as the interpreter would (jit68Exit).
//
// Links: a branch to a known address jumps straight to its target block, once that is compiled, while
// there is time before the next event (owed below jit68Limit). Events inside a block: an access past RAM
// and the cartridge (md.c's jit68Stop: what can raise an interrupt or bring an event) makes the block
// leave after that instruction. Code that changes: code is read through the page table as it is compiled;
// a block from RAM is checked by its 16-byte pieces' write counts, and a write to a piece holding compiled
// code takes back the links into its blocks; the page table made again (a bank switched) drops them all.
// (Pieces that small let code that patches itself drop only the block it wrote to.)
// A short loop back to a block's own start isn't linked: the run loop looks at it for an idle loop
// (md.c's idleWatch).
//
// ARQ_GEN_JITCHECK=1 runs each block that touches only RAM and the cartridge on the interpreter too, from
// the same state, and says where the two differ.

#include "../m68k-jitkinds.inc"

#if defined(__aarch64__) || defined(__x86_64__)

#if defined(__x86_64__)
// x0-x30 (-1: a slot): x0-x2 for calls of C, x9-x12 scratch, x19 the registers, x22 x24 x25 x28 kept.
#define A64X64_MAP { RDI, RSI, RDX, -1, -1, -1, -1, -1, -1, RAX, RCX, R8, R9, -1, -1, -1, -1, -1, -1, RBX, -1, -1, R12, -1, RBP, R13, -1, -1, R14, R15, -1 }
#include "x64a64.h"
#else
#include "a64emit.h"
#endif

// JIT68_ROUND: how much is compiled before every block goes (jit68Entered), in instructions, a block's entry
// and exit counted as JIT68_AROUND of them. JIT68_LINKED: the most clocks in a block that is linked to.
// JIT68_CODE holds two such rounds of either machine's code.
enum { JIT68_MAX = 48, JIT68_TABLE_BITS = 16, JIT68_CODE = 24 << 20, JIT68_LINKS = 1 << 15, JIT68_ROUND = 1 << 16, JIT68_AROUND = 4, JIT68_LINKED = JIT68_WHOLE };

struct Jit68Block {
	u32 address;
	u32 generation;  // jit68Rom's when it was compiled (from the cartridge): older is gone
	a64ins* code;    // NULL: the interpreter's (nothing it knows there)
	a64ins* body;    // past the entry's saving of registers: where links jump to
	u8 count;        // instructions
	u16 clocks;      // and their clocks (each way's, where they branch; not the waits for memory)
	// From RAM: its pieces, and their writes (jit68PieceWrites) summed when it was compiled.
	bool ram;
	u16 firstPiece, lastPiece;
	u32 pieceWrites;
	// From the 32X's ROM bank ($900000-$9fffff): the bank it was compiled from (the ROM doesn't change, so
	// it is current whenever that bank is switched in again).
	bool banked;
	u32 bank;
	bool rv;  // from the cartridge: the 32X's RV then, which changes where the 68000 sees it
	u32 entered;  // jit68Replays when the run loop last entered it (a link is made only to one entered since)
};

struct Jit68Link {
	a64ins* site;
	struct Jit68Block* to;
};

static struct Jit68Block jit68Table[1 << JIT68_TABLE_BITS];
// Kept by what they go to (the cartridge, RAM, the 32X's bank): a write to code in RAM, or a bank switched,
// looks only through the links that can go.
enum { JIT68_TO_ROM, JIT68_TO_RAM, JIT68_TO_BANK, JIT68_LISTS, JIT68_ALL = 7 };
static struct Jit68Link jit68Links[JIT68_LISTS][JIT68_LINKS];
static u32 jit68LinkCount[JIT68_LISTS];
static a64ins *jit68Code, *jit68Next, *jit68End;
static u32 jit68Rom = 1;
static u32 jit68PieceWrites[JIT68_PIECES];
static a64ins* jit68LinkSite;  // an exit not linked yet, taken: the run loop links it to jit68LinkTo
static u32 jit68Replays = 1;  // replay points since power on (jit68Replay)
static u32 jit68Spent;        // this round's instructions so far
static u32 jit68LinkTo;
bool m68kJitOn = true;


#define R68(field) ((u32) offsetof(struct M68000, r.field))
#define D68(n) (R68(d) + 4 * (n))
#define A68(n) (R68(a) + 4 * (n))

// Links taken back.

static void jit68UnlinkSite(a64ins* site) {
#if defined(__x86_64__)
	static const u8 nop5[5] = { 0x0F, 0x1F, 0x44, 0x00, 0x00 };
	memcpy(site, nop5, sizeof(nop5));
#else
	codeMemWrite();
	*site = 0xD503201F;
	codeMemRun();
	codeMemFlush((char*) site, (char*) (site + 1));
#endif
}

static unsigned jit68ListOf(const struct Jit68Block* b) {
	return b->ram ? JIT68_TO_RAM : b->banked ? JIT68_TO_BANK : JIT68_TO_ROM;
}

// The links in the lists (a bit each) to blocks gone takes back.
static void jit68Unlink(unsigned lists, bool (*gone)(const struct Jit68Block*, u32), u32 arg) {
	for (unsigned list = 0; list < JIT68_LISTS; list++) {
		if (!(lists >> list & 1)) {
			continue;
		}
		struct Jit68Link* links = jit68Links[list];
		u32 kept = 0;
		for (u32 n = 0; n < jit68LinkCount[list]; n++) {
			if (gone(links[n].to, arg)) {
				jit68UnlinkSite(links[n].site);
			} else {
				links[kept++] = links[n];
			}
		}
		jit68LinkCount[list] = kept;
	}
}

static bool jit68Any(const struct Jit68Block* b, u32 arg) {
	(void) b, (void) arg;
	return true;
}

static bool jit68OnPiece(const struct Jit68Block* b, u32 piece) {
	return b->ram && piece >= b->firstPiece && piece <= b->lastPiece;
}

static bool jit68Is(const struct Jit68Block* b, u32 index) {
	return b == &jit68Table[index];
}

// A RAM piece with compiled code written (md.c's cpuWrite): its blocks go, and the links into them. The
// block running leaves after the instruction too: it may be the code it wrote over.
static void jit68RamWritten(u32 piece) {
	jit68Stop = 1;
	jit68RamCode[piece] = 0;
	jit68PieceWrites[piece]++;
	jit68Unlink(1 << JIT68_TO_RAM, jit68OnPiece, piece);
}

// The page table made again (a bank switched, a state loaded): every block goes.
static void jit68Lost(void) {
	jit68Rom++;
	jit68Unlink(JIT68_ALL, jit68Any, 0);
	for (u32 piece = 0; piece < JIT68_PIECES; piece++) {
		if (jit68RamCode[piece]) {
			jit68RamCode[piece] = 0;
			jit68PieceWrites[piece]++;
		}
	}
}

// The 32X's ROM bank switched (a 68000 write, the page table made again): the links into blocks from it
// go, and the blocks wait for their bank; the rest stay. (Games switch it many times a frame, some running
// code from it.) The block running leaves after the instruction, as for a write to code.
static void jit68BankSwitched(void) {
	jit68Stop = 1;
	jit68Unlink(1 << JIT68_TO_BANK, jit68Any, 0);
}

// The 32X's RV switched (a game sets it around each DMA from the cartridge, some many times a frame, from
// code in RAM): the same for all the cartridge's code, which waits for its RV; the RAM's stays.
static void jit68RvSwitched(void) {
	jit68Stop = 1;
	jit68Unlink(1 << JIT68_TO_ROM | 1 << JIT68_TO_BANK, jit68Any, 0);
}

// Whether a block is still the code where it was compiled from.
static bool jit68Current(const struct Jit68Block* b) {
	if (!b->ram) {
		return b->generation == jit68Rom && b->rv == m32x.dreq.vram && (!b->banked || b->bank == m32x.io.romBank);
	}
	u32 sum = 0;
	for (u32 piece = b->firstPiece; piece <= b->lastPiece; piece++) {
		sum += jit68PieceWrites[piece];
	}
	return sum == b->pieceWrites;
}

// The helpers compiled code calls.

static u32 jit68Read8(u32 address, u32 note) {
	jit68Note = note, jit68SpotsAt = address;
	address &= 0xffffff;
	u16 word = cpuRead(!(address & 1), address & 1, address & ~1u);
	return address & 1 ? word & 0xff : word >> 8;
}

static u32 jit68Read16(u32 address, u32 note) {
	jit68Note = note, jit68SpotsAt = address;
	return cpuRead(1, 1, address & 0xfffffe);
}

static u32 jit68Read32(u32 address, u32 note) {
	jit68Note = note, jit68SpotsAt = address;
	u32 hi = cpuRead(1, 1, address & 0xfffffe);
	return hi << 16 | cpuRead(1, 1, (address + 2) & 0xfffffe);
}

static void jit68Write8(u32 address, u32 data, u32 note) {
	jit68Note = note, jit68SpotsAt = address;
	address &= 0xffffff;
	cpuWrite(!(address & 1), address & 1, address & ~1u, (u16) ((data & 0xff) << 8 | (data & 0xff)));
}

static void jit68Write16(u32 address, u32 data, u32 note) {
	jit68Note = note, jit68SpotsAt = address;
	cpuWrite(1, 1, address & 0xfffffe, (u16) data);
}

static void jit68Write32(u32 address, u32 data, u32 note) {
	jit68Note = note, jit68SpotsAt = address;
	cpuWrite(1, 1, address & 0xfffffe, (u16) (data >> 16));
	cpuWrite(1, 1, (address + 2) & 0xfffffe, (u16) data);
}

// The PC and the prefetch as the interpreter leaves them before the instruction at next.
static u16 jit68ExitWord(u32 address) {
	address &= 0xffffff;
	const u16* page = readPages[address >> 16];
	return jit68Refresh && page && !md.bus.acquired ? page[address >> 1 & 0x7fff] : cpuRead(1, 1, address);
}

static void jit68Exit(u32 next, u32 note) {
	jit68Note = note;
	// (A refresh begun is looked at by the end of the block it began in. The two words are the last the
	// instruction fetched, already in its clocks.)
	if (jit68Refresh && (jit68Refresh == 1 ? md.cpu.refresh.ram + (int) owed >= 113 : md.cpu.refresh.external + (int) owed >= 121)) {
		cpuPay();
	}
	m68k.r.pc = next + 4;  // (all 32 bits, as the interpreter keeps them)
	m68k.r.ir = jit68ExitWord(next);
	m68k.r.irc = jit68ExitWord(next + 2);
}

// (The x86-64 emitter passes three arguments: one more would be read as whatever was in its register.)
#define JIT68_FITS(f) _Static_assert(_Generic(&(f), u32 (*)(u32, u32): 1, void (*)(u32, u32): 1, void (*)(u32, u32, u32): 1, default: 0), #f " takes more than compiled code passes")
JIT68_FITS(jit68Read8);
JIT68_FITS(jit68Read16);
JIT68_FITS(jit68Read32);
JIT68_FITS(jit68Write8);
JIT68_FITS(jit68Write16);
JIT68_FITS(jit68Write32);
JIT68_FITS(jit68Exit);

static const void* const jit68Reads[3] = { (const void*) jit68Read8, (const void*) jit68Read16, (const void*) jit68Read32 };
static const void* const jit68Writes[3] = { (const void*) jit68Write8, (const void*) jit68Write16, (const void*) jit68Write32 };

// Compiling.

struct Jit68Ctx {
	struct A64 e;
	u32 pc;         // the next word of code
	u32 start;      // the block's first instruction
	bool ram;       // code from RAM, on these pieces
	u16 firstPiece, lastPiece;
	bool banked;    // code from the 32X's ROM bank
	bool fail;      // a word of code that can't be read
	bool accessed;  // the instruction reached memory (and may have reached past it)
	u32 clocks;     // the block's so far
	u32 owing;      // clocks not yet added to owed: added before anything reads it or the code branches
	u32 fetched;    // when it last fetched a word: bit n, one read 2n clocks ago
	u32 readAt, writeAt;  // how long before the instruction's end the last word of its operand is begun
	u32 spots;      // the words the next call reaches, as fetched (0: worked out from those)
	u8 kind, size, am, bm;  // the instruction's
};

// A word of code read at address: from RAM, its piece marked (a write there takes the block back).
static void jit68NoteRam(struct Jit68Ctx* x, u32 address) {
	if (address >= 0xe00000) {
		u16 at = address >> 4 & (JIT68_PIECES - 1);
		x->firstPiece = x->ram && x->firstPiece < at ? x->firstPiece : at;
		x->lastPiece = x->ram && x->lastPiece > at ? x->lastPiece : at;
		x->ram = true;
		jit68RamCode[at] = 1;
	}
}

static u16 jit68Word(struct Jit68Ctx* x) {
	u32 address = x->pc & 0xffffff;  // (the bus's 24 bits; the PC keeps all 32)
	const u16* page = readPages[address >> 16];
	x->pc += 2;
	if (!page || (address & 1)) {
		x->fail = true;
		return 0;
	}
	x->banked |= md.mega32X && address >= 0x900000 && address <= 0x9fffff;
	jit68NoteRam(x, address);
	return page[address >> 1 & 0x7fff];
}

// The prefetch as the 68000 has it when it reads an operand: the code's next word, which is what a read of
// nothing answers with. (A Mega CD game waiting for word RAM it hasn't been handed back compares what it
// reads there with a word of the instruction itself, which the prefetch left from the block's start was.)
static void jit68Prefetch(struct Jit68Ctx* x) {
	u32 address = x->pc & 0xffffff;
	const u16* page = readPages[address >> 16];
	if (!page || (address & 1)) {
		return;
	}
	jit68NoteRam(x, address);
	a64_mov_w_imm(&x->e, 9, page[address >> 1 & 0x7fff]);
	a64_strh_w(&x->e, 9, 19, R68(irc));
}

// The clocks the instructions so far took, added to owed: before a call (memory, the exit) reads it,
// before the code branches (each way would need them), and before it leaves.
static void jit68Owe(struct Jit68Ctx* x) {
	while (x->owing) {
		u32 clocks = x->owing < 4095 ? x->owing : 4095;
		x->owing -= clocks;
		a64_mov_x_imm(&x->e, 10, (uintptr_t) &owed);
		a64_ldr_w(&x->e, 9, 10, 0);
		a64_add_w_imm(&x->e, 9, 9, clocks);
		a64_str_w(&x->e, 9, 10, 0);
	}
}

// A word begun so many clocks ago (4 or more), as its bit: the refresh is looked at when its 4 clocks are over,
// as the interpreter does, or one would be missed wherever the two take turns.
#define AGO(clocks) ((clocks) < 68 ? 1u << (((clocks) - 4) >> 1) : 0)
// Where the two are in the table, filled in order so that code compiled together has its own together (they
// are read at every refresh); the index by their hash is only for here. Few pairs differ; were it ever full,
// the last place serves.
static u32 jit68NoteOf(u32 fetched, u32 spots) {
	static u16 index[0x10000];
	static u32 count = 1;  // (0: none)
	u32 at = (fetched * 0x9e3779b1u ^ spots * 0x85ebca6bu) >> 16;
	for (; index[at]; at = (at + 1) & 0xffff) {
		if (jit68Notes[index[at]].fetched == fetched && jit68Notes[index[at]].spots == spots) {
			return index[at];
		}
	}
	if (count == JIT68_NOTES) {
		return count - 1;
	}
	jit68Notes[count].fetched = fetched, jit68Notes[count].spots = spots;
	index[at] = (u16) count;
	return count++;
}

static void jit68Call(struct Jit68Ctx* x, const void* function) {
	jit68Owe(x);
	if (function == (const void*) jit68Read8 || function == (const void*) jit68Read16 || function == (const void*) jit68Read32) {
		jit68Prefetch(x);
	}
	bool write = function == (const void*) jit68Write8 || function == (const void*) jit68Write16 || function == (const void*) jit68Write32;
	// (Code from where no refresh is waited for says nothing: jit68Refresh is 0, and the note isn't read.)
	if (!mdC2 && jit68RefreshAt(x->start)) {
		u32 at = write ? x->writeAt : x->readAt, spots = 0;
		if (function != (const void*) jit68Exit) {
			bool isLong = function == (const void*) jit68Read32 || function == (const void*) jit68Write32;
			spots = x->spots ? x->spots : AGO(at) | (isLong ? AGO(at + 4) : 0);
		}
		a64_mov_w_imm(&x->e, write ? 2 : 1, jit68NoteOf(x->fetched, spots));
	}
	a64_mov_x_imm(&x->e, 9, (uintptr_t) function);
	a64_call_c(&x->e, 9);
	x->accessed |= function != (const void*) jit68Exit;
}

// An instruction's clocks, and in them the words it fetched: each begun so long before its end.
static void jit68CyclesOf(struct Jit68Ctx* x, u32 clocks, u32 fetched) {
	x->fetched = (clocks < 64 ? x->fetched << (clocks >> 1) : 0) | fetched;
	x->owing += clocks;
	x->clocks += clocks;
	x->readAt = x->writeAt = 8;  // (the next instruction's word after it)
	x->spots = 0;
}

// The same for an instruction that doesn't branch, in the interpreter's order (m68k-ops.inc): the words of
// its immediate and source, the source read, the words of its destination, and the next instruction's
// before what it writes back to where it read and before its last idle clocks.
static void jit68Cycles(struct Jit68Ctx* x, u32 clocks) {
	static const u8 words[12] = { 0, 0, 0, 0, 0, 1, 1, 1, 2, 1, 1, 1 };
	bool isLong = x->size == 2, reg = x->am <= 1;
	u32 write = isLong ? 8 : 4, first = 0, second = 0, tail = 0;
	switch (x->kind) {
	case JK_MOVE_EE:
		first = words[x->am] + (isLong && x->am == 11);
		second = words[x->bm];
		tail = x->bm == 4 ? write : 0;
		break;
	case JK_ADDQ_IE:
	case JK_SUBQ_IE:
		first = words[x->bm];
		tail = x->bm == 0 ? clocks - 4 : write;
		break;
	case JK_CMPI_E:
	case JK_ANDI_E:
	case JK_ORI_E:
		first = (isLong ? 2 : 1) + words[x->am];
		tail = reg ? clocks - 4 - 4 * first : x->kind == JK_CMPI_E ? 0 : write;
		break;
	case JK_CLR_E:
		first = words[x->am];
		tail = reg ? clocks - 4 : write;
		break;
	case JK_BTST_E:
		first = 1 + words[x->am];
		tail = reg ? clocks - 8 : 0;
		break;
	case JK_ADD_ED:
	case JK_SUB_ED:
	case JK_AND_ED:
	case JK_OR_ED:
		first = words[x->am] + (isLong && x->am == 11);
		tail = !isLong ? 0 : reg || x->am == 11 ? 4 : 2;
		break;
	case JK_ADDA_EA:
	case JK_SUBA_EA:
		first = words[x->am] + (isLong && x->am == 11);
		tail = !isLong || reg || x->am == 11 ? 4 : 2;
		break;
	case JK_CMP_ED:
		first = words[x->am] + (isLong && x->am == 11);
		tail = isLong ? 2 : 0;
		break;
	case JK_CMPA_EA:
		first = words[x->am] + (isLong && x->am == 11);
		tail = 2;
		break;
	case JK_TST_E:
	case JK_MOVEA_EA:
		first = words[x->am] + (isLong && x->am == 11);
		break;
	case JK_LEA_EA:
		first = words[x->am];
		break;
	case JK_LINK_A:
		first = 1;
		break;
	case JK_MOVEM_TO_MEM_E:
	case JK_MOVEM_TO_REG_E:
		first = 1 + words[x->am];
		break;
	case JK_ADDQ_IA:
	case JK_SUBQ_IA:
	case JK_LSL_ID:
	case JK_LSR_ID:
	case JK_ASR_ID:
		tail = clocks - 4;
		break;
	default:
		break;  // (one word, its last four clocks)
	}
	u32 fetched = AGO(tail + 4);
	for (u32 n = 0; n < first; n++) {
		fetched |= AGO(clocks - 4 * n);
	}
	for (u32 n = 0; n < second; n++) {
		fetched |= AGO(tail + 4 + (x->bm == 4 ? 0 : write) + 4 * (second - n));
	}
	jit68CyclesOf(x, clocks, fetched);
	if (x->kind == JK_MOVE_EE) {
		x->writeAt = x->bm == 4 ? 4 : 8;
		x->readAt = 8 + (x->bm > 1 ? write : 0) + 4 * second;
	}
}

// A value cut to its size: zero-extended.
static void jit68Zero(struct Jit68Ctx* x, int reg, unsigned size) {
	if (size == 0) {
		a64_uxtb_w(&x->e, reg, reg);
	} else if (size == 1) {
		a64_uxth_w(&x->e, reg, reg);
	}
}

static void jit68Sign(struct Jit68Ctx* x, int reg, unsigned size) {
	if (size == 0) {
		a64_sxtb_w(&x->e, reg, reg);
	} else if (size == 1) {
		a64_sxth_w(&x->e, reg, reg);
	}
}

static const u32 jit68Bits[3] = { 8, 16, 32 };

// An effective address's clocks (the 68000's tables): byte and word, and long.
static u32 jit68EaClocks(unsigned mode, unsigned size) {
	static const u8 short_[12] = { 0, 0, 4, 4, 6, 8, 10, 8, 12, 8, 10, 4 };
	static const u8 long_[12] = { 0, 0, 8, 8, 10, 12, 14, 12, 16, 12, 14, 8 };
	return size == 2 ? long_[mode] : short_[mode];
}

// The address of a memory operand into w25 (its extension words read; (An)+ and -(An) moved on).
static void jit68Address(struct Jit68Ctx* x, unsigned mode, unsigned reg, unsigned size) {
	struct A64* e = &x->e;
	u32 step = size == 2 ? 4 : size == 1 || reg == 7 ? 2 : 1;
	switch (mode) {
	case 2:
		a64_ldr_w(e, 25, 19, A68(reg));
		break;
	case 3:
		a64_ldr_w(e, 25, 19, A68(reg));
		a64_add_w_imm(e, 9, 25, step);
		a64_str_w(e, 9, 19, A68(reg));
		break;
	case 4:
		a64_ldr_w(e, 9, 19, A68(reg));
		a64_sub_w_imm(e, 25, 9, step);
		a64_str_w(e, 25, 19, A68(reg));
		break;
	case 5: {
		u32 d = (u32) (s16) jit68Word(x);
		a64_ldr_w(e, 25, 19, A68(reg));
		a64_mov_w_imm(e, 9, d);
		a64_add_w(e, 25, 25, 9);
		break;
	}
	case 6:
	case 10: {
		u32 base = x->pc;
		u16 ext = jit68Word(x);
		if (mode == 6) {
			a64_ldr_w(e, 25, 19, A68(reg));
		} else {
			a64_mov_w_imm(e, 25, base);
		}
		a64_ldr_w(e, 9, 19, ext & 0x8000 ? A68(ext >> 12 & 7) : D68(ext >> 12 & 7));
		if (!(ext & 0x800)) {
			a64_sxth_w(e, 9, 9);
		}
		a64_add_w(e, 25, 25, 9);
		a64_mov_w_imm(e, 9, (u32) (s8) ext);
		a64_add_w(e, 25, 25, 9);
		break;
	}
	case 7:
		a64_mov_w_imm(e, 25, (u32) (s16) jit68Word(x));
		break;
	case 8: {
		u32 hi = jit68Word(x);
		a64_mov_w_imm(e, 25, hi << 16 | jit68Word(x));
		break;
	}
	case 9: {
		u32 base = x->pc;
		a64_mov_w_imm(e, 25, base + (u32) (s16) jit68Word(x));
		break;
	}
	}
}

// An operand's value into w24, zero-extended.
static void jit68Read(struct Jit68Ctx* x, unsigned mode, unsigned reg, unsigned size) {
	struct A64* e = &x->e;
	if (mode == 0 || mode == 1) {
		a64_ldr_w(e, 24, 19, mode ? A68(reg) : D68(reg));
		jit68Zero(x, 24, size);
	} else if (mode == 11) {
		u32 value = jit68Word(x);
		if (size == 2) {
			value = value << 16 | jit68Word(x);
		}
		a64_mov_w_imm(e, 24, size == 0 ? value & 0xff : value);
	} else {
		jit68Address(x, mode, reg, size);
		a64_mov_w(e, 0, 25);
		jit68Call(x, jit68Reads[size]);
		a64_mov_w(e, 24, 0);
	}
}

// Dn's low byte, word or all of it set to a register's value.
static void jit68SetD(struct Jit68Ctx* x, unsigned reg, unsigned size, int value) {
	struct A64* e = &x->e;
	if (size == 2) {
		a64_str_w(e, value, 19, D68(reg));
		return;
	}
	a64_ldr_w(e, 9, 19, D68(reg));
	a64_mov_w_imm(e, 10, size ? 0xffff0000u : 0xffffff00u);
	a64_and_w(e, 9, 9, 10);
	a64_mov_w(e, 11, value);
	jit68Zero(x, 11, size);
	a64_orr_w(e, 9, 9, 11);
	a64_str_w(e, 9, 19, D68(reg));
}

// w24 to an operand (a memory one's address already in w25 when known is set).
static void jit68Write(struct Jit68Ctx* x, unsigned mode, unsigned reg, unsigned size, bool known) {
	struct A64* e = &x->e;
	if (mode == 0) {
		jit68SetD(x, reg, size, 24);
		return;
	}
	if (!known) {
		jit68Address(x, mode, reg, size);
	}
	a64_mov_w(e, 0, 25);
	a64_mov_w(e, 1, 24);
	jit68Call(x, jit68Writes[size]);
}

static void jit68Flag(struct Jit68Ctx* x, u32 field, int cond) {
	a64_cset_w(&x->e, 12, cond);
	a64_strb_w(&x->e, 12, 19, field);
}

// N and Z from w24 at its size, V and C cleared (a move, a test, a logical operation).
static void jit68Logic(struct Jit68Ctx* x, unsigned size) {
	struct A64* e = &x->e;
	a64_mov_w(e, 9, 24);
	if (size < 2) {
		a64_lsl_w_imm(e, 9, 9, 32 - (int) jit68Bits[size]);
	}
	a64_cmp_w_imm(e, 9, 0);
	jit68Flag(x, R68(z), A64_EQ);
	jit68Flag(x, R68(n), A64_MI);
	a64_strb_w(e, WZR, 19, R68(v));
	a64_strb_w(e, WZR, 19, R68(c));
}

// w11 - w24 (subtract) or w11 + w24 at a size, its flags set (X too unless compare), the result in w24.
static void jit68Arith(struct Jit68Ctx* x, unsigned size, bool add, bool compare) {
	struct A64* e = &x->e;
	int shift = 32 - (int) jit68Bits[size];
	a64_lsl_w_imm(e, 9, 11, shift);
	a64_lsl_w_imm(e, 10, 24, shift);
	if (add) {
		a64_adds_w(e, 9, 9, 10);
	} else {
		a64_subs_w(e, 9, 9, 10);
	}
	jit68Flag(x, R68(z), A64_EQ);
	jit68Flag(x, R68(n), A64_MI);
	jit68Flag(x, R68(v), A64_VS);
	jit68Flag(x, R68(c), add ? A64_HS : A64_LO);
	if (!compare) {
		a64_strb_w(e, 12, 19, R68(x));
	}
	if (shift) {
		a64_lsr_w_imm(e, 24, 9, shift);
	} else {
		a64_mov_w(e, 24, 9);
	}
}

// A condition (the 68000's 0-15) from the flags, into w9 (1 when it holds).
static void jit68Condition(struct Jit68Ctx* x, unsigned test) {
	struct A64* e = &x->e;
	a64_ldrb_w(e, 9, 19, R68(c));
	a64_ldrb_w(e, 10, 19, R68(v));
	a64_ldrb_w(e, 11, 19, R68(z));
	a64_ldrb_w(e, 12, 19, R68(n));
	switch (test & 15) {
	case 0: a64_mov_w_imm(e, 9, 1); break;
	case 1: a64_mov_w_imm(e, 9, 0); break;
	case 2: a64_orr_w(e, 9, 9, 11); a64_eor_w_imm(e, 9, 9, 1); break;  // HI
	case 3: a64_orr_w(e, 9, 9, 11); break;                             // LS
	case 4: a64_eor_w_imm(e, 9, 9, 1); break;                          // CC
	case 5: break;                                                     // CS
	case 6: a64_eor_w_imm(e, 9, 11, 1); break;                         // NE
	case 7: a64_mov_w(e, 9, 11); break;                                // EQ
	case 8: a64_eor_w_imm(e, 9, 10, 1); break;                         // VC
	case 9: a64_mov_w(e, 9, 10); break;                                // VS
	case 10: a64_eor_w_imm(e, 9, 12, 1); break;                        // PL
	case 11: a64_mov_w(e, 9, 12); break;                               // MI
	case 12: a64_eor_w(e, 9, 12, 10); a64_eor_w_imm(e, 9, 9, 1); break;  // GE
	case 13: a64_eor_w(e, 9, 12, 10); break;                           // LT
	case 14: a64_eor_w(e, 9, 12, 10); a64_orr_w(e, 9, 9, 11); a64_eor_w_imm(e, 9, 9, 1); break;  // GT
	default: a64_eor_w(e, 9, 12, 10); a64_orr_w(e, 9, 9, 11); break;  // LE
	}
}

// Back to the run loop (the PC and the prefetch already left by jit68Exit).
static void jit68Return(struct Jit68Ctx* x) {
	a64_ldr_x(&x->e, 28, SP, 48);
	a64_ldp_x(&x->e, 24, 25, SP, 32);
	a64_ldp_x(&x->e, 19, 22, SP, 16);
	a64_ldp_x_post(&x->e, 29, 30, SP, 64);
	a64_ret(&x->e);
}

// Leaves for the instruction at the address in w0.
static void jit68LeaveTo(struct Jit68Ctx* x) {
	jit68Call(x, (const void*) jit68Exit);
	a64_ldr_x(&x->e, 28, SP, 48);
	a64_ldp_x(&x->e, 24, 25, SP, 32);
	a64_ldp_x(&x->e, 19, 22, SP, 16);
	a64_ldp_x_post(&x->e, 29, 30, SP, 64);
	a64_ret(&x->e);
}

static void jit68Leave(struct Jit68Ctx* x, u32 next) {
	a64_mov_w_imm(&x->e, 0, next);
	jit68LeaveTo(x);
}

// A branch's target in a plain cartridge's ROM: its two words, which the page table gives as long as the
// block is current (a mapping changed drops every block, and the access that changes it stops the block).
static bool jit68RomWords(u32 address, u16* ir, u16* irc) {
	address &= 0xffffff;
	if (!plainCart || address > 0x3ffffc || (address & 1)) {
		return false;
	}
	const u16 *first = readPages[address >> 16], *second = readPages[(address + 2) >> 16];
	if (!first || !second) {
		return false;
	}
	*ir = first[address >> 1 & 0x7fff];
	*irc = second[(address + 2) >> 1 & 0x7fff];
	return true;
}

// jit68Exit for such a target made in place when its reads would be cpuRead's straight ones: no stop
// asked (a mapping may have changed), the bus not taken and no refresh falling on them. Else (and the
// label returned is where it goes) the call. The way on, jumped to, takes nothing in a register.
static a64ins* jit68ExitKnown(struct Jit68Ctx* x, u32 next, u16 ir, u16 irc) {
	struct A64* e = &x->e;
	jit68Owe(x);
	a64_mov_x_imm(e, 10, (uintptr_t) &jit68Stop);
	a64_ldrb_w(e, 9, 10, 0);
	a64ins* stopped = a64_cbnz_w(e, 9);
	a64_mov_x_imm(e, 10, (uintptr_t) &md.bus.acquired);
	a64_ldr_w(e, 9, 10, 0);
	a64ins* taken = a64_cbnz_w(e, 9);
	a64_mov_x_imm(e, 10, (uintptr_t) &owed);
	a64_ldr_w(e, 9, 10, 0);
	a64_mov_x_imm(e, 10, (uintptr_t) &md.cpu.refresh.external);
	a64_ldr_w(e, 10, 10, 0);
	a64_add_w(e, 9, 9, 10);
	a64_cmp_w_imm(e, 9, 121);
	a64ins* refresh = a64_bcond(e, A64_GE);
	a64_mov_w_imm(e, 9, next + 4);
	a64_str_w(e, 9, 19, R68(pc));
	a64_mov_w_imm(e, 9, ir);
	a64_strh_w(e, 9, 19, R68(ir));
	a64_mov_w_imm(e, 9, irc);
	a64_strh_w(e, 9, 19, R68(irc));
	a64ins* on = a64_b(e);
	a64_patch(stopped, e->p);
	a64_patch(taken, e->p);
	a64_patch(refresh, e->p);
	a64_mov_w_imm(e, 0, next);
	jit68Call(x, (const void*) jit68Exit);
	return on;
}

// Leaves for a known address: on into its block, linked, while there is time before the next event and
// nothing asked to stop; else back to the run loop (noting the link to be made). A short loop back to the
// block's own start isn't linked: the run loop looks at it for an idle loop. The prefetch is made either
// way (its reads can meet a refresh), so a link changes nothing but the way there: the same clocks whether
// the target was compiled yet or not, which a state loaded (all links gone) relies on.
static void jit68LeaveLinked(struct Jit68Ctx* x, u32 next) {
	struct A64* e = &x->e;
	u16 ir, irc;
	if (jit68RefreshAt(next) != jit68RefreshAt(x->start)) {
		jit68Leave(x, next);  // (the clocks so far paid with the refreshes of where they were spent)
		return;
	}
	bool known = jit68RomWords(next, &ir, &irc);
	if (next <= x->start && x->start - next <= 16) {
		if (known) {
			// (in two steps: e->p read as an argument beside the call may be read before the call emits)
			a64ins* on = jit68ExitKnown(x, next, ir, irc);
			a64_patch(on, e->p);
			jit68Return(x);
		} else {
			jit68Leave(x, next);
		}
		return;
	}
	a64ins* made = NULL;
	if (known) {
		made = jit68ExitKnown(x, next, ir, irc);
	} else {
		a64_mov_w_imm(e, 0, next);
		jit68Call(x, (const void*) jit68Exit);
	}
	a64_mov_x_imm(e, 10, (uintptr_t) &jit68Stop);
	a64_ldrb_w(e, 9, 10, 0);
	a64ins* stop = a64_cbnz_w(e, 9);
	if (made) {
		a64_patch(made, e->p);  // (no stop asked: on to the time left)
	}
	a64_mov_x_imm(e, 10, (uintptr_t) &owed);
	a64_ldr_w(e, 9, 10, 0);
	a64_mov_x_imm(e, 10, (uintptr_t) &jit68Limit);
	a64_ldr_w(e, 10, 10, 0);
	a64_cmp_w(e, 9, 10);
	a64ins* late = a64_bcond(e, A64_HS);
	a64ins* site = a64_link_site(e);
	a64_mov_x_imm(e, 10, (uintptr_t) &jit68LinkSite);
	a64_mov_x_imm(e, 9, (uintptr_t) site);
	a64_str_x(e, 9, 10, 0);
	a64_mov_x_imm(e, 10, (uintptr_t) &jit68LinkTo);
	a64_mov_w_imm(e, 9, next);
	a64_str_w(e, 9, 10, 0);
	a64_patch(stop, e->p);
	a64_patch(late, e->p);
	jit68Return(x);
}

// After an instruction that reached memory: if that reached past it (an event or an interrupt may be
// due), the block leaves before the next instruction.
static void jit68StopCheck(struct Jit68Ctx* x) {
	struct A64* e = &x->e;
	jit68Owe(x);
	a64_mov_x_imm(e, 10, (uintptr_t) &jit68Stop);
	a64_ldrb_w(e, 9, 10, 0);
	a64ins* go = a64_cbz_w(e, 9);
	jit68Leave(x, x->pc);
	a64_patch(go, e->p);
}

static void jit68Push(struct Jit68Ctx* x, u32 value) {
	struct A64* e = &x->e;
	a64_ldr_w(e, 25, 19, A68(7));
	a64_sub_w_imm(e, 25, 25, 4);
	a64_str_w(e, 25, 19, A68(7));
	a64_mov_w(e, 0, 25);
	a64_mov_w_imm(e, 1, value);
	jit68Call(x, (const void*) jit68Write32);
}

// One instruction at address (x->pc just past its opcode); true if it ended the block (it left).
static bool jit68Instruction(struct Jit68Ctx* x, u32 address, u16 opcode) {
	struct A64* e = &x->e;
	const struct M68kOp* op = &m68kOps[opcode];
	unsigned kind = m68kJitKinds[op->handler][0], size = m68kJitKinds[op->handler][1];
	unsigned am = op->a >> 3, ar = op->a & 7, bm = op->b >> 3, br = op->b & 7;
	x->kind = (u8) kind, x->size = (u8) size, x->am = (u8) am, x->bm = (u8) bm;
	switch (kind) {
	case JK_BCC_II:
	case JK_BRA_I:
	case JK_BSR_I: {
		u32 disp = kind == JK_BCC_II ? op->b : op->a;
		u32 target = disp ? address + 2 + (u32) (s8) disp : address + 2 + (u32) (s16) jit68Word(x);
		u32 next = disp ? address + 2 : address + 4;
		if (kind == JK_BSR_I) {
			jit68CyclesOf(x, 18, AGO(8) | AGO(4));
			jit68Push(x, next);
			jit68LeaveLinked(x, target);
			return true;
		}
		if (kind == JK_BRA_I) {
			jit68CyclesOf(x, 10, AGO(8) | AGO(4));
			jit68LeaveLinked(x, target);
			return true;
		}
		jit68Owe(x);
		u32 before = x->fetched;
		jit68Condition(x, op->a);
		a64ins* not = a64_cbz_w(e, 9);
		jit68CyclesOf(x, 10, AGO(8) | AGO(4));
		jit68LeaveLinked(x, target);
		a64_patch(not, e->p);
		x->fetched = before;
		jit68CyclesOf(x, disp ? 8 : 12, disp ? AGO(4) : AGO(8) | AGO(4));
		jit68LeaveLinked(x, next);
		return true;
	}
	case JK_DBCC_ID: {
		u32 target = address + 2 + (u32) (s16) jit68Word(x), next = address + 4;
		jit68Owe(x);
		u32 before = x->fetched;
		jit68Condition(x, op->a);
		a64ins* held = a64_cbnz_w(e, 9);
		a64_ldr_w(e, 24, 19, D68(op->b));
		a64_sub_w_imm(e, 11, 24, 1);
		jit68SetD(x, op->b, 1, 11);
		a64_uxth_w(e, 11, 11);
		a64_mov_w_imm(e, 10, 0xffff);
		a64_cmp_w(e, 11, 10);
		a64ins* expired = a64_bcond(e, A64_EQ);
		jit68CyclesOf(x, 10, AGO(8) | AGO(4));
		jit68LeaveLinked(x, target);
		a64_patch(expired, e->p);
		x->fetched = before;
		jit68CyclesOf(x, 14, AGO(12) | AGO(8) | AGO(4));
		jit68LeaveLinked(x, next);
		a64_patch(held, e->p);
		x->fetched = before;
		jit68CyclesOf(x, 12, AGO(8) | AGO(4));
		jit68LeaveLinked(x, next);
		return true;
	}
	case JK_RTS:
		jit68CyclesOf(x, 16, AGO(8) | AGO(4));
		a64_ldr_w(e, 25, 19, A68(7));
		a64_add_w_imm(e, 9, 25, 4);
		a64_str_w(e, 9, 19, A68(7));
		a64_mov_w(e, 0, 25);
		jit68Call(x, (const void*) jit68Read32);
		jit68LeaveTo(x);
		return true;
	case JK_JSR_E:
	case JK_JMP_E: {
		static const u8 jsr[12] = { 0, 0, 16, 0, 0, 18, 22, 18, 20, 18, 22, 0 };
		static const u8 jmp[12] = { 0, 0, 8, 0, 0, 10, 14, 10, 12, 10, 14, 0 };
		u32 clocks = kind == JK_JSR_E ? jsr[am] : jmp[am];
		jit68CyclesOf(x, clocks, (kind == JK_JSR_E ? AGO(16) | AGO(4) : AGO(8) | AGO(4)) | (am == 8 ? AGO(clocks) : 0));
		// (an absolute or PC-relative target is known as it is compiled: linked)
		bool fixed = am == 7 || am == 8 || am == 9;
		u32 known = 0;
		if (fixed) {
			u32 at = x->pc;
			u32 word = jit68Word(x);
			known = am == 7 ? (u32) (s16) word : am == 8 ? word << 16 | jit68Word(x) : at + (u32) (s16) word;
		} else {
			jit68Address(x, am, ar, 2);
		}
		if (kind == JK_JSR_E) {
			a64_mov_w(e, 22, 25);
			jit68Push(x, x->pc);
			a64_mov_w(e, 25, 22);
		}
		if (fixed) {
			jit68LeaveLinked(x, known);
			return true;
		}
		a64_mov_w(e, 0, 25);
		jit68LeaveTo(x);
		return true;
	}
	case JK_TST_E:
		jit68Cycles(x, 4 + jit68EaClocks(am, size));
		jit68Read(x, am, ar, size);
		jit68Logic(x, size);
		return false;
	case JK_CMP_ED:
	case JK_CMPA_EA:
		jit68Cycles(x, (size == 2 || kind == JK_CMPA_EA ? 6 : 4) + jit68EaClocks(am, size));
		jit68Read(x, am, ar, size);
		if (kind == JK_CMPA_EA) {
			jit68Sign(x, 24, size);
			a64_ldr_w(e, 11, 19, A68(br));
			size = 2;
		} else {
			a64_ldr_w(e, 11, 19, D68(br));
		}
		jit68Arith(x, size, false, true);
		return false;
	case JK_CMPI_E: {
		u32 value = jit68Word(x);
		if (size == 2) {
			value = value << 16 | jit68Word(x);
		}
		jit68Cycles(x, am == 0 ? (size == 2 ? 14 : 8) : (size == 2 ? 12 : 8) + jit68EaClocks(am, size));
		jit68Read(x, am, ar, size);
		a64_mov_w(e, 11, 24);
		a64_mov_w_imm(e, 24, size == 0 ? value & 0xff : value);
		jit68Arith(x, size, false, true);
		return false;
	}
	case JK_MOVE_EE: {
		static const u8 dstShort[12] = { 0, 0, 4, 4, 4, 8, 10, 8, 12, 0, 0, 0 };
		static const u8 dstLong[12] = { 0, 0, 8, 8, 8, 12, 14, 12, 16, 0, 0, 0 };
		jit68Cycles(x, 4 + jit68EaClocks(am, size) + (size == 2 ? dstLong[bm] : dstShort[bm]));
		jit68Read(x, am, ar, size);
		jit68Logic(x, size);
		jit68Write(x, bm, br, size, false);
		return false;
	}
	case JK_MOVEA_EA:
		jit68Cycles(x, 4 + jit68EaClocks(am, size));
		jit68Read(x, am, ar, size);
		jit68Sign(x, 24, size);
		a64_str_w(e, 24, 19, A68(br));
		return false;
	case JK_MOVEQ_ID:
		jit68Cycles(x, 4);
		a64_mov_w_imm(e, 24, (u32) (s8) op->a);
		a64_str_w(e, 24, 19, D68(op->b));
		jit68Logic(x, 2);
		return false;
	case JK_ADD_ED:
	case JK_SUB_ED:
	case JK_AND_ED:
	case JK_OR_ED:
		jit68Cycles(x, (size == 2 ? (am <= 1 || am == 11 ? 8 : 6) : 4) + jit68EaClocks(am, size));
		jit68Read(x, am, ar, size);
		a64_ldr_w(e, 11, 19, D68(br));
		if (kind == JK_AND_ED || kind == JK_OR_ED) {
			if (kind == JK_AND_ED) {
				a64_and_w(e, 24, 24, 11);
			} else {
				a64_orr_w(e, 24, 24, 11);
			}
			jit68Zero(x, 24, size);
			jit68Logic(x, size);
		} else {
			jit68Arith(x, size, kind == JK_ADD_ED, false);
		}
		jit68SetD(x, br, size, 24);
		return false;
	case JK_ADDQ_IE:
	case JK_SUBQ_IE: {
		u32 n = op->a ? op->a : 8;
		bool add = kind == JK_ADDQ_IE;
		if (bm == 0) {
			jit68Cycles(x, size == 2 ? 8 : 4);
			a64_ldr_w(e, 11, 19, D68(br));
			a64_mov_w_imm(e, 24, n);
			jit68Arith(x, size, add, false);
			jit68SetD(x, br, size, 24);
			return false;
		}
		jit68Cycles(x, (size == 2 ? 12 : 8) + jit68EaClocks(bm, size));
		jit68Address(x, bm, br, size);
		a64_mov_w(e, 0, 25);
		jit68Call(x, jit68Reads[size]);
		a64_mov_w(e, 11, 0);
		a64_mov_w_imm(e, 24, n);
		jit68Arith(x, size, add, false);
		jit68Write(x, bm, br, size, true);
		return false;
	}
	case JK_ADDQ_IA:
	case JK_SUBQ_IA: {
		u32 n = op->a ? op->a : 8;
		jit68Cycles(x, 8);
		a64_ldr_w(e, 9, 19, A68(op->b & 7));
		a64_mov_w_imm(e, 10, n);
		if (kind == JK_ADDQ_IA) {
			a64_add_w(e, 9, 9, 10);
		} else {
			a64_sub_w(e, 9, 9, 10);
		}
		a64_str_w(e, 9, 19, A68(op->b & 7));
		return false;
	}
	case JK_ADDA_EA:
	case JK_SUBA_EA:
		jit68Cycles(x, (size == 2 ? (am <= 1 || am == 11 ? 8 : 6) : 8) + jit68EaClocks(am, size));
		jit68Read(x, am, ar, size);
		jit68Sign(x, 24, size);
		a64_ldr_w(e, 9, 19, A68(br));
		if (kind == JK_ADDA_EA) {
			a64_add_w(e, 9, 9, 24);
		} else {
			a64_sub_w(e, 9, 9, 24);
		}
		a64_str_w(e, 9, 19, A68(br));
		return false;
	case JK_ANDI_E:
	case JK_ORI_E: {
		u32 value = jit68Word(x);
		if (size == 2) {
			value = value << 16 | jit68Word(x);
		}
		value = size == 0 ? value & 0xff : value;
		bool and = kind == JK_ANDI_E;
		if (am == 0) {
			jit68Cycles(x, size == 2 ? (and ? 14 : 16) : 8);
			a64_ldr_w(e, 24, 19, D68(ar));
		} else {
			jit68Cycles(x, (size == 2 ? 20 : 12) + jit68EaClocks(am, size));
			jit68Address(x, am, ar, size);
			a64_mov_w(e, 0, 25);
			jit68Call(x, jit68Reads[size]);
			a64_mov_w(e, 24, 0);
		}
		a64_mov_w_imm(e, 10, value);
		if (and) {
			a64_and_w(e, 24, 24, 10);
		} else {
			a64_orr_w(e, 24, 24, 10);
		}
		jit68Zero(x, 24, size);
		jit68Logic(x, size);
		jit68Write(x, am, ar, size, true);
		return false;
	}
	case JK_LEA_EA: {
		static const u8 lea[12] = { 0, 0, 4, 0, 0, 8, 12, 8, 12, 8, 12, 0 };
		jit68Cycles(x, lea[am]);
		jit68Address(x, am, ar, 2);
		a64_str_w(e, 25, 19, A68(br));
		return false;
	}
	case JK_EXT_D:
		jit68Cycles(x, 4);
		a64_ldr_w(e, 24, 19, D68(ar));
		if (size == 1) {
			a64_sxtb_w(e, 24, 24);
			jit68SetD(x, ar, 1, 24);
			jit68Zero(x, 24, 1);
		} else {
			a64_sxth_w(e, 24, 24);
			a64_str_w(e, 24, 19, D68(ar));
		}
		jit68Logic(x, size);
		return false;
	case JK_SWAP_D:
		jit68Cycles(x, 4);
		a64_ldr_w(e, 24, 19, D68(ar));
		a64_ror_w_imm(e, 24, 24, 16);
		a64_str_w(e, 24, 19, D68(ar));
		jit68Logic(x, 2);
		return false;
	case JK_NOP:
		jit68Cycles(x, 4);
		return false;
	case JK_LSL_ID:
	case JK_LSR_ID:
	case JK_ASR_ID: {
		u32 n = op->a ? op->a : 8, bits = jit68Bits[size];
		unsigned reg = op->b & 7;
		jit68Cycles(x, (size == 2 ? 8 : 6) + 2 * n);
		a64_ldr_w(e, 24, 19, D68(reg));
		if (kind == JK_ASR_ID) {
			jit68Sign(x, 24, size);
		} else {
			jit68Zero(x, 24, size);
		}
		// C (and X): the last bit shifted out.
		if (kind == JK_LSL_ID) {
			a64_lsr_w_imm(e, 9, 24, (int) (bits - n));
			a64_lsl_w_imm(e, 24, 24, (int) n);
		} else {
			a64_lsr_w_imm(e, 9, 24, (int) (n - 1));
			if (kind == JK_ASR_ID) {
				a64_asr_w_imm(e, 24, 24, (int) n);
			} else {
				a64_lsr_w_imm(e, 24, 24, (int) n);
			}
		}
		a64_and_w_imm(e, 22, 9, 1);
		a64_strb_w(e, 22, 19, R68(x));
		jit68Zero(x, 24, size);
		jit68Logic(x, size);
		a64_strb_w(e, 22, 19, R68(c));
		jit68SetD(x, reg, size, 24);
		return false;
	}
	case JK_BTST_E: {
		// (Z only; the bit's number from the extension word, taken modulo the size: 32 for a register, 8 for
		// memory.)
		u32 index = jit68Word(x) & (jit68Bits[size] - 1);
		jit68Cycles(x, am == 0 ? 10 : 8 + jit68EaClocks(am, 0));
		jit68Read(x, am, ar, size);
		if (index) {
			a64_lsr_w_imm(e, 9, 24, (int) index);
			a64_and_w_imm(e, 9, 9, 1);
		} else {
			a64_and_w_imm(e, 9, 24, 1);
		}
		a64_cmp_w_imm(e, 9, 0);
		jit68Flag(x, R68(z), A64_EQ);
		return false;
	}
	case JK_LINK_A: {
		// (An pushed, An = SP, SP += the displacement; A7 itself isn't taken.)
		u32 disp = (u32) (s16) jit68Word(x);
		jit68Cycles(x, 16);
		a64_ldr_w(e, 25, 19, A68(7));
		a64_sub_w_imm(e, 25, 25, 4);
		a64_str_w(e, 25, 19, A68(7));
		a64_mov_w(e, 0, 25);
		a64_ldr_w(e, 1, 19, A68(ar));
		jit68Call(x, (const void*) jit68Write32);
		a64_ldr_w(e, 25, 19, A68(7));
		a64_str_w(e, 25, 19, A68(ar));
		a64_mov_w_imm(e, 10, disp);
		a64_add_w(e, 25, 25, 10);
		a64_str_w(e, 25, 19, A68(7));
		return false;
	}
	case JK_UNLK_A:
		// (SP = An, then An popped.)
		jit68Cycles(x, 12);
		a64_ldr_w(e, 25, 19, A68(ar));
		a64_add_w_imm(e, 9, 25, 4);
		a64_str_w(e, 9, 19, A68(7));
		a64_mov_w(e, 0, 25);
		jit68Call(x, (const void*) jit68Read32);
		a64_str_w(e, 0, 19, A68(ar));
		return false;
	case JK_MOVEM_TO_MEM_E:
	case JK_MOVEM_TO_REG_E: {
		// The list's registers in order (-(An): A7 down to D0, each below the last); the address in w25
		// across the calls. To memory, -(An) writes a long's low word first; from memory, one word more is
		// read past the last. The clocks are the interpreter's: 8 (to memory) or 12, the address's
		// extension, and 4 or 8 a register.
		static const u8 extra[12] = { 0, 0, 0, 0, 0, 4, 6, 4, 8, 4, 6, 0 };
		bool toMem = kind == JK_MOVEM_TO_MEM_E;
		u32 list = jit68Word(x), bytes = size == 2 ? 4 : 2, count = 0;
		for (u32 n = 0; n < 16; n++) {
			count += list >> n & 1;
		}
		jit68Cycles(x, (toMem ? 8 : 12) + extra[am] + count * (size == 2 ? 8 : 4));
		for (u32 n = 0; n < (size == 2 ? 2 * count : count) + !toMem; n++) {
			x->spots |= AGO(8 + 4 * n);
		}
		if (am == 3 || am == 4) {
			a64_ldr_w(e, 25, 19, A68(ar));
		} else {
			jit68Address(x, am, ar, size);
		}
		for (u32 n = 0; n < 16; n++) {
			if (!(list >> n & 1)) {
				continue;
			}
			u32 index = am == 4 ? 15 - n : n;
			int at = index < 8 ? D68(index) : A68(index & 7);
			if (am == 4) {
				a64_sub_w_imm(e, 25, 25, bytes);
			}
			if (toMem) {
				a64_ldr_w(e, 24, 19, at);
				if (size == 2 && am == 4) {
					a64_add_w_imm(e, 0, 25, 2);
					a64_mov_w(e, 1, 24);
					jit68Call(x, (const void*) jit68Write16);
					a64_mov_w(e, 0, 25);
					a64_lsr_w_imm(e, 1, 24, 16);
					jit68Call(x, (const void*) jit68Write16);
				} else {
					a64_mov_w(e, 0, 25);
					a64_mov_w(e, 1, 24);
					jit68Call(x, (const void*) (size == 2 ? jit68Write32 : jit68Write16));
				}
			} else {
				a64_mov_w(e, 0, 25);
				jit68Call(x, (const void*) (size == 2 ? jit68Read32 : jit68Read16));
				if (size == 1) {
					a64_sxth_w(e, 0, 0);
				}
				a64_str_w(e, 0, 19, at);
			}
			if (am != 4) {
				a64_add_w_imm(e, 25, 25, bytes);
			}
		}
		if (!toMem) {
			a64_mov_w(e, 0, 25);
			jit68Call(x, (const void*) jit68Read16);
		}
		x->spots = 0;
		if (am == 3 || am == 4) {
			a64_str_w(e, 25, 19, A68(ar));
		}
		return false;
	}
	case JK_CLR_E:
		jit68Cycles(x, am == 0 ? (size == 2 ? 6 : 4) : (size == 2 ? 12 : 8) + jit68EaClocks(am, size));
		a64_mov_w_imm(e, 24, 0);
		jit68Write(x, am, ar, size, false);
		jit68Logic(x, size);
		return false;
	}
	x->fail = true;  // (not one it knows)
	return false;
}

// Whether the recompiler takes an instruction.
static bool jit68Knows(u16 opcode) {
	const struct M68kOp* op = &m68kOps[opcode];
	unsigned kind = m68kJitKinds[op->handler][0];
	if (kind == JK_NONE || kind == JK_ASL_ID) {
		return false;
	}
	unsigned am = op->a >> 3;
	if ((kind == JK_JSR_E || kind == JK_JMP_E || kind == JK_LEA_EA) && (am < 2 || am == 3 || am == 4 || am == 11)) {
		return false;
	}
	if ((kind == JK_LINK_A || kind == JK_UNLK_A) && (op->a & 7) == 7) {
		return false;
	}
	if (kind == JK_MOVEM_TO_MEM_E && !(am == 2 || am == 4 || am == 5 || am == 7 || am == 8)) {
		return false;
	}
	if (kind == JK_MOVEM_TO_REG_E && !(am == 2 || am == 3 || am == 5 || am == 7 || am == 8 || am == 9)) {
		return false;
	}
	if (kind == JK_BTST_E && (am == 1 || am == 11)) {
		return false;
	}
	if ((kind == JK_CLR_E || kind == JK_ANDI_E || kind == JK_ORI_E) && am == 1) {
		return false;
	}
	if (kind == JK_MOVE_EE && (op->b >> 3 == 1 || op->b >> 3 >= 9)) {
		return false;
	}
	if ((kind == JK_ADDQ_IE || kind == JK_SUBQ_IE) && op->b >> 3 >= 9) {
		return false;
	}
	return true;
}

// Every block and link goes.
static void jit68Flush(void) {
	jit68Next = jit68Code;
	jit68Spent = 0;
	jit68Lost();
	memset(jit68LinkCount, 0, sizeof(jit68LinkCount));
	memset(jit68Table, 0, sizeof(jit68Table));
}

// A replay point (a state saved that may be loaded again, or loaded over the same mapping): the
// cartridge's blocks kept, but where linked runs end put as they were compiled afresh. A run ends where
// the run loop takes over, and that pays the 68000's clocks (the sound is made up to there), so it has
// to be the same however much was compiled before: every link goes, a link is made only to a block the
// run loop has entered since (as a block compiled afresh is), and the code from RAM goes with the marks
// of its pieces (a write to one ends a run).
static void jit68Replay(void) {
	jit68Replays++;
	jit68Unlink(JIT68_ALL, jit68Any, 0);
	for (u32 piece = 0; piece < JIT68_PIECES; piece++) {
		if (jit68RamCode[piece]) {
			jit68RamCode[piece] = 0;
			jit68PieceWrites[piece]++;
		}
	}
	jit68Spent = 0;
	if (jit68Code && jit68End - jit68Next < (jit68End - jit68Code) / 2) {
		jit68Flush();  // (room for a whole round: here it changes nothing, the links being gone)
	}
}

// The run loop at a block, compiled if it isn't yet or its code changed. After JIT68_ROUND instructions'
// worth of blocks entered for the first time since the last flush or replay point, everything compiled
// goes, to make room. That takes the links, and so moves where runs end and what the sound is made up to:
// so it goes by the game's instructions, not by the bytes they became, which differ between ARM and x86,
// nor by what was compiled before a replay point.
static void jit68Compile(struct Jit68Block* b, u32 start);
static void jit68Entered(struct Jit68Block* b, u32 from) {
	bool stale = b->address != from || !jit68Current(b);
	if (stale || b->entered != jit68Replays) {
		if (jit68Spent >= JIT68_ROUND) {
			jit68Flush();
			stale = true;
		}
		if (stale) {
			jit68Compile(b, from);
		}
		jit68Spent += b->count + JIT68_AROUND;
	}
	b->entered = jit68Replays;
}

static void jit68Compile(struct Jit68Block* b, u32 start) {
	if (b->code) {
		jit68Unlink(1u << jit68ListOf(b), jit68Is, (u32) (b - jit68Table));  // (what jumped to the code here before)
	}
	b->address = start;
	b->generation = jit68Rom;
	b->rv = m32x.dreq.vram;
	b->code = NULL;
	b->count = 0;
	b->ram = false;
	b->banked = false;
	if (!jit68Code) {
		jit68Code = a64_code_alloc(JIT68_CODE);
		if (!jit68Code) {
			m68kJitOn = false;
			return;
		}
		jit68Next = jit68Code;
		jit68End = jit68Code + JIT68_CODE / sizeof(a64ins);
	}
	if (jit68End - jit68Next < (ptrdiff_t) (32 << 10)) {
		jit68Flush();  // (a round too big for the memory: not known to happen)
		b->address = start;
		b->generation = jit68Rom;
		b->rv = m32x.dreq.vram;
	}
	struct Jit68Ctx x = { .e = { .p = jit68Next, .end = jit68End }, .pc = start, .start = start };
	u16 first = jit68Word(&x);
	if (x.fail || !jit68Knows(first)) {
		return;
	}
	x.pc = start;
	x.ram = false;
	codeMemWrite();
	a64ins* entry = x.e.p;
	a64_stp_x_pre(&x.e, 29, 30, SP, -64);
	a64_stp_x(&x.e, 19, 22, SP, 16);
	a64_stp_x(&x.e, 24, 25, SP, 32);
	a64_str_x(&x.e, 28, SP, 48);
	a64ins* body = x.e.p;
	a64_mov_x_imm(&x.e, 19, (uintptr_t) &m68k.r);
	u32 count = 0;
	bool left = false;
	while (count < JIT68_MAX) {
		u32 address = x.pc;
		u16 opcode = jit68Word(&x);
		if (x.fail || !jit68Knows(opcode)) {
			x.fail = false;
			x.pc = address;
			break;
		}
		count++;
		x.accessed = false;
		left = jit68Instruction(&x, address, opcode);
		if (x.fail) {
			codeMemRun();
			return;  // (an extension word it couldn't read: nothing kept)
		}
		if (left) {
			break;
		}
		if (x.accessed) {
			jit68StopCheck(&x);
		}
	}
	if (!left) {
		jit68LeaveLinked(&x, x.pc);  // (on in the interpreter, or the next block)
	}
	codeMemRun();
	if (x.e.full) {
		jit68Flush();
		return;
	}
	codeMemFlush((char*) entry, (char*) x.e.p);
	jit68Next = x.e.p;
	b->code = entry;
	b->body = body;
	b->count = (u8) count;
	b->clocks = (u16) (x.clocks < 0xffff ? x.clocks : 0xffff);
	b->ram = x.ram;
	b->firstPiece = x.firstPiece, b->lastPiece = x.lastPiece;
	b->banked = x.banked;
	b->bank = m32x.io.romBank;
	b->pieceWrites = 0;
	for (u32 piece = x.firstPiece; x.ram && piece <= x.lastPiece; piece++) {
		b->pieceWrites += jit68PieceWrites[piece];
	}
}

// A link noted by the blocks that ran (jit68LinkSite) made, if its target is compiled and current.
static void jit68LinkMade(void) {
	a64ins* site = jit68LinkSite;
	jit68LinkSite = NULL;
	if (!site) {
		return;
	}
	struct Jit68Block* to = &jit68Table[(jit68LinkTo & 0xffffff) >> 1 & ((1 << JIT68_TABLE_BITS) - 1)];
	if (to->address != jit68LinkTo || !to->code || to->clocks > JIT68_LINKED || !jit68Current(to) || to->entered != jit68Replays) {
		return;
	}
	unsigned list = jit68ListOf(to);
	if (jit68LinkCount[list] >= JIT68_LINKS) {
		return;
	}
	a64_link(site, to->body);
	jit68Links[list][jit68LinkCount[list]++] = (struct Jit68Link) { site, to };
}

#else

bool m68kJitOn;

static void jit68RamWritten(u32 piece) {
	jit68RamCode[piece] = 0;
}

static void jit68Lost(void) {
}

static void jit68Replay(void) {
}

static void jit68BankSwitched(void) {
}

static void jit68RvSwitched(void) {
}

#endif
