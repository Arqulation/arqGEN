/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

// Fast: the SH-2s' recompiler, with the emitter arqSAT's uses (AArch64, or its operations as x86-64 code).
// A block is the instructions from a PC to the first branch and its delay slot (or that can't be
// compiled), done one after another as the interpreter's units would, without what runs between units:
// interrupts, the timers and the DMA controller are looked at before each block (a block runs only when
// none of them has anything to do) and the timers move on by its clocks after it. Instruction fetches
// don't go through the cache. The common instructions are native code; the others that touch only the
// registers are the interpreter's own (shExecute); memory goes through shRead and shWrite, except an
// access that would wait on the 68000 (the ROM in its DMA, the palette while a line is drawn), where the
// block stops before the instruction and leaves it to the interpreter.

#if defined(__aarch64__) || defined(__x86_64__)

#if defined(__x86_64__)
// x0-x30 (-1: a slot): x0-x2 for calls of C, x9-x12 scratch, x19 the SH-2.
#define A64X64_MAP { RDI, RSI, RDX, -1, -1, -1, -1, -1, -1, RAX, RCX, R8, R9, -1, -1, -1, -1, -1, -1, RBX, -1, -1, R12, -1, RBP, R13, -1, -1, R14, R15, -1 }
#include "x64a64.h"
#else
#include "a64emit.h"
#endif

enum { JIT_MAX = 32, JIT_TABLE_BITS = 14, JIT_CODE = 16 << 20, JIT_INCOMING = 6 };
enum { JIT_EMPTY, JIT_NATIVE, JIT_INTERPRETED };

struct JitBlock {
	u32 address;
	u8 kind;
	bool loop;  // its branch goes back to its start (where a poll is looked for)
	// A wait it is (parked): a countdown of register wait (dt: turns of it while that's above 1; tst: while
	// above 0) or, wait 16, a "bra" to itself; per: a turn's clocks. 0: none.
	u8 wait, waitReg, waitPer;
	u8 bytes;            // of code that can change (the data array): source, and a copy in jitCopy
	u16 sdramPage;       // code from SDRAM: its first 256 bytes' (it may run into the next), and their
	u32 sdramWrites;     // writes when it was compiled (m32xSdramWrites), summed; else sdramPage is 0xffff
	u8 sdramBytes;       // and its code's, a copy of them in jitCopy (compared when those writes change)
	u32 fetched;         // the cache's changes when its fetches last left its lines there
	a64ins* code;  // its entry, run through jitEnter
	const void* source;
	// Links: the jumps in other blocks straight into it (put back to their stubs when it goes), as arqGBA's
	// recompiler has them.
	a64ins* incoming[JIT_INCOMING];
	u8 incomingCount;
};

static struct JitBlock jitTable[2][1 << JIT_TABLE_BITS];
static u8 jitCopy[2][1 << JIT_TABLE_BITS][2 * (JIT_MAX + 1)];
static a64ins *jitCode, *jitNext, *jitEnd;
static u8 jitBail;           // an access not made: the block stops before its instruction
static u32 jitClocks;        // the clocks the block took (left in memory: x0 isn't x86's result register)
bool m32xJitOn = true;

#define OFF(field) ((u32) offsetof(struct SH2, field))
#define OFF_R(n) (OFF(regs.R) + 4 * (n))

// Blocks run one after another in compiled code, linked (as arqGBA's are): a block's direct branch, once
// its target has been compiled, jumps straight to it while the budget the run loop gave lasts. The run loop
// enters through jitEnter (x0 the SH-2, x1 the block) and comes back through jitLeaveCode with the clocks
// of every block run added up in jitClocks. A stub after an unlinked jump notes it in jitLinkSite, so the
// run loop links it when its target is compiled. A memory helper that reaches past plain memory (what the
// run loop must look at before more runs) ends the budget.
static i32 jitBudget;
static a64ins* jitLinkSite;
static a64ins* jitLeaveCode;

// A jump to a target known only as it runs (rts, jsr, jmp, braf, bsrf) is linked to the target it went to
// last, its guess: it jumps there while the target is the same, and back to the run loop when it isn't,
// which links it again (jitGuessSite names it) up to JIT_RELINKS times; one with more targets than that
// always goes back.
enum { JIT_GUESSES = 1 << 16, JIT_RELINKS = 16 };
static u32 jitGuess[JIT_GUESSES];
static u8 jitGuessLinks[JIT_GUESSES];
static u32 jitGuessCount;
static u32 jitGuessSite;  // (the guess whose jump stopped, or ~0)
static void (*jitEnter)(struct SH2* S, const a64ins* code);

static void jitShared(void) {
	struct A64 e = { .p = jitNext, .end = jitEnd };
	a64ins* enter = e.p;
	a64_stp_x_pre(&e, 29, 30, SP, -48);
	a64_stp_x(&e, 19, 20, SP, 16);
	a64_stp_x(&e, 21, 22, SP, 32);
	a64_mov_x(&e, 19, 0);
	a64_br(&e, 1);
	jitLeaveCode = e.p;
	a64_ldp_x(&e, 19, 20, SP, 16);
	a64_ldp_x(&e, 21, 22, SP, 32);
	a64_ldp_x_post(&e, 29, 30, SP, 48);
	a64_ret(&e);
	__builtin___clear_cache((char*) enter, (char*) e.p);
	jitEnter = (void (*)(struct SH2*, const a64ins*)) (void*) enter;
	jitNext = e.p;
}

// A link site back to the no-op a64_link_site wrote (on into its stub).
static void jitUnlinkSite(a64ins* site) {
#if defined(__x86_64__)
	static const u8 nop5[5] = { 0x0F, 0x1F, 0x44, 0x00, 0x00 };
	memcpy(site, nop5, sizeof(nop5));
#else
	*site = 0xD503201F;
	__builtin___clear_cache((char*) site, (char*) (site + 1));
#endif
}

static void jitUnlink(struct JitBlock* b) {
	for (u8 n = 0; n < b->incomingCount; n++) {
		jitUnlinkSite(b->incoming[n]);
	}
	b->incomingCount = 0;
}

// The SDRAM blocks linked to, by their pages, unlinked when a page is written (m32xSdramCode): a jump
// straight to one never passes the run loop's check of its code.
enum { JIT_PAGE_BLOCKS = 64 };  // (a 256-byte page holds about twenty blocks of a dozen bytes)
static struct JitBlock* jitPageBlocks[1024][JIT_PAGE_BLOCKS];
static u8 jitPageCount[1024];

// The 16-byte parts of an SDRAM page a block's code is in (m32xSdramCode).
static u16 jitPageParts(const struct JitBlock* b, u32 page) {
	u32 from = (u32) ((const u8*) b->source - (const u8*) m32x.sdram), to = from + b->sdramBytes;
	u32 base = page << 8;
	if (page < (from >> 8)) {
		base += 0x40000;  // (a block over SDRAM's end goes round to its start)
	}
	u16 parts = 0;
	for (u32 n = 0; n < 16; n++) {
		u32 at = base + 16 * n;
		parts |= (u16) ((at + 16 > from && at < to) << n);
	}
	return parts;
}

// A write to SDRAM where blocks linked to have code: those its word falls in are unlinked; the others on
// the page (data is often kept beside code) stay linked.
void m32xSdramCodeWritten(u32 address) {
	u32 page = address >> 8 & 1023, at = address & 0x3fffe;
	u8 kept = 0;
	u16 parts = 0;
	for (u8 n = 0; n < jitPageCount[page]; n++) {
		struct JitBlock* b = jitPageBlocks[page][n];
		u32 from = (u32) ((const u8*) b->source - (const u8*) m32x.sdram);
		if (b->sdramPage == 0xffff || (at >= from && at < from + b->sdramBytes) || (at + 0x40000 >= from && at + 0x40000 < from + b->sdramBytes)) {
			jitUnlink(b);
		} else {
			jitPageBlocks[page][kept++] = b;
			parts |= jitPageParts(b, page);
		}
	}
	jitPageCount[page] = kept;
	m32xSdramCode[page] = parts;
}

// The blocks in the cache's data array (code a CPU keeps there as RAM) linked to, by CPU: unlinked when a
// line of theirs changes (SH2_LINE_CHANGED: a fill or a write).
enum { JIT_DATA_BLOCKS = 64 };
static struct JitBlock* jitDataBlocks[2][JIT_DATA_BLOCKS];
static u8 jitDataCount[2];

static void jitDataLines(const struct JitBlock* b, u32* first, u32* last) {
	*first = b->address >> 4 & 255;
	*last = (b->address + b->bytes - 1) >> 4 & 255;
}

static void m32xDataCodeWritten(struct SH2* S, u32 index) {
	unsigned w = CPU(S) == &m32x.shs;
	u8 kept = 0;
	memset(m32xDataCode[w], 0, sizeof(m32xDataCode[w]));
	for (u8 n = 0; n < jitDataCount[w]; n++) {
		struct JitBlock* b = jitDataBlocks[w][n];
		u32 first, last;
		jitDataLines(b, &first, &last);
		// (its code changed: data beside it in its lines is written far more often)
		if (index >= first && index <= last && memcmp(b->source, jitCopy[w][b - jitTable[w]], b->bytes)) {
			jitUnlink(b);
			continue;
		}
		jitDataBlocks[w][kept++] = b;
		for (u32 line = first; line <= last; line++) {
			m32xDataCode[w][line] = 1;
		}
	}
	jitDataCount[w] = kept;
}

// A link to a data-array block noted; false if there is no room.
static bool jitDataNote(unsigned w, struct JitBlock* b) {
	if (!b->bytes) {
		return true;
	}
	for (u8 n = 0; n < jitDataCount[w]; n++) {
		if (jitDataBlocks[w][n] == b) {
			return true;
		}
	}
	if (jitDataCount[w] >= JIT_DATA_BLOCKS) {
		return false;
	}
	jitDataBlocks[w][jitDataCount[w]++] = b;
	u32 first, last;
	jitDataLines(b, &first, &last);
	for (u32 line = first; line <= last; line++) {
		m32xDataCode[w][line] = 1;
	}
	return true;
}

// A link to an SDRAM block noted on its pages; false if a page has no room.
static bool jitPageNote(struct JitBlock* b) {
	if (b->sdramPage == 0xffff) {
		return true;
	}
	u32 pages[2] = { b->sdramPage, (b->sdramPage + 1u) & 1023 };
	for (int k = 0; k < 2; k++) {
		bool listed = false;
		for (u8 n = 0; n < jitPageCount[pages[k]]; n++) {
			listed |= jitPageBlocks[pages[k]][n] == b;
		}
		if (!listed && jitPageCount[pages[k]] >= JIT_PAGE_BLOCKS) {
			return false;
		}
	}
	for (int k = 0; k < 2; k++) {
		bool listed = false;
		for (u8 n = 0; n < jitPageCount[pages[k]]; n++) {
			listed |= jitPageBlocks[pages[k]][n] == b;
		}
		if (!listed) {
			jitPageBlocks[pages[k]][jitPageCount[pages[k]]++] = b;
		}
		m32xSdramCode[pages[k]] |= jitPageParts(b, pages[k]);
	}
	return true;
}

// Code memory emptied this many times: a link noted before it is no longer a place to patch.
static u32 jitResets;

// The block (its PC) that read one last in this run, and the clocks taken before it: a block back at such a
// read in the same run is a loop on it, a poll perhaps, which the run loop looks at (pollSkip).
static u32 jitQuietPC, jitQuietClocks;

// A block's fetches are left out while its mark is the cache's changes mixed with a key the replay points
// change (w9): a mark made before one never matches after it.
static u32 jitReplayKey;

static void jitReset(void) {
	jitResets++;
	jitGuessCount = 0;
	memset(jitDataCount, 0, sizeof(jitDataCount));
	memset(m32xDataCode, 0, sizeof(m32xDataCode));
	memset(jitTable, 0, sizeof(jitTable));
	memset(jitPageCount, 0, sizeof(jitPageCount));
	memset(m32xSdramCode, 0, sizeof(m32xSdramCode));
	jitNext = jitCode;
	jitFlush = false;
	if (jitCode) {
		jitShared();
	}
}

void m32xJitFlush(void) {
	jitFlush = true;
}

// A replay point (a state saved that may be loaded again, or loaded): the blocks kept, but put as they
// were compiled afresh, since what the run loop does between blocks (polls looked for, the 68000 caught up
// with) it doesn't do inside a linked run: every link goes, the guesses and the notes made for links start
// again, and every block fetches its code once more. Loaded, SDRAM's code is compared again before it runs.
void m32xJitReplay(bool loaded) {
	for (unsigned w = 0; w < 2; w++) {
		for (u32 n = 0; n < 1u << JIT_TABLE_BITS; n++) {
			if (jitTable[w][n].incomingCount) {
				jitUnlink(&jitTable[w][n]);
			}
		}
	}
	memset(jitGuess, 0, sizeof(jitGuess));
	memset(jitGuessLinks, 0, sizeof(jitGuessLinks));
	memset(jitDataCount, 0, sizeof(jitDataCount));
	memset(m32xDataCode, 0, sizeof(m32xDataCode));
	memset(jitPageCount, 0, sizeof(jitPageCount));
	memset(m32xSdramCode, 0, sizeof(m32xSdramCode));
	jitQuietPC = 0;
	jitReplayKey = jitReplayKey * 1664525u + 1013904223u;
	if (loaded) {
		for (u32 page = 0; page < 1024; page++) {
			m32xSdramWrites[page]++;
		}
	}
}

// Whether an access would wait on the 68000 (stall).
static bool jitWaits(u32 address) {
	if (address >> 29 > SH2_AREA_UNCACHED) {
		return false;
	}
	address &= 0x1fffffff;
	if (address >= 0x02000000 && address <= 0x03ffffff) {
		return m32x.dreq.vram;
	}
	return address >= 0x4200 && address <= 0x43ff && m32x.vdp.framebufferAccess && paletteEngaged();
}

// Whether an access reaches registers (the SH-2's own, the 32X's system registers), which can raise an
// interrupt or change what the run loop does next: the blocks linked after it don't run on.
static inline bool jitRegisters(u32 address) {
	return address >> 29 == SH2_AREA_IO || (address >> 29 <= SH2_AREA_UNCACHED && (address & 0x1fffffff) >= 0x4000 && (address & 0x1fffffff) <= 0x43ff);
}

// Whether reading a register changes nothing and reads what only another part's run can change, so the
// blocks after it run on: the comm registers, the H count, the PWM's queues, and the VDP's status while
// no fill counts down (it changes at the 68000's line events).
static inline bool jitQuietRead(u32 address) {
	address &= 0x1fffffff;
	return (address >= 0x4020 && address <= 0x402f) || address == 0x4004 || address == 0x4005 || (address >= 0x4034 && address <= 0x4039)
	       || ((address == 0x410a || address == 0x410b) && m32x.vdp.framebufferWait <= 0);
}


// (what isn't plain memory, apart: the quick ways in jitRead stay lean)
static NOINLINE u32 jitReadSlow(struct SH2* S, u32 address, unsigned size) {
	if (jitWaits(address)) {
		jitBail = 1;
		return 0;
	}
	CPU(S)->at = CPU(S)->done = 0;
	if (jitRegisters(address)) {
		if (address >> 29 == SH2_AREA_IO || !jitQuietRead(address) || (S->regs.PC == jitQuietPC && jitClocks != jitQuietClocks)) {
			jitBudget = 0;  // (the run loop looks again before more runs)
		} else {
			jitQuietPC = S->regs.PC;
			jitQuietClocks = jitClocks;
		}
	}
	return shRead(S, size, SH2_FROM_CPU, address);
}

static u32 jitRead(struct SH2* S, u32 address, unsigned size) {
	// SDRAM read past the cache, and a hit in the cache, straight away: as the bus and shCacheLookup do them,
	// without the log the interpreter's units keep (each access here starts it again).
	u32 area = address >> 29;
	if (area == SH2_AREA_UNCACHED && (address & 0x1fffffff) >= 0x06000000 && (address & 0x1fffffff) <= 0x0603ffff) {
		struct M32xCpu* c = CPU(S);
		u32 a = address & 0x1fffffff;
		if (size == SH2_LONG) {
			a &= ~3u;
			pollRead(c, a);
			pollRead(c, a + 2);
			const u16* w = &m32x.sdram[a >> 1 & 0x1ffff];
			return (u32) w[0] << 16 | w[1];
		}
		pollRead(c, a & ~1u);
		u16 w = m32x.sdram[a >> 1 & 0x1ffff];
		return size == SH2_WORD ? w : a & 1 ? w & 0xffu : (u32) w >> 8;
	}
	if (area == SH2_AREA_CACHED) {
		int way = shCachePeek(S, address);
		if (way >= 0) {
			struct SH2Cache* k = &S->cache;
			u32 entry = address >> 4 & 63;
			k->lrus[entry] = k->lruUpdate[way][k->lrus[entry]];
			return shLineRead(&k->lines[(u32) way << 6 | entry], size, address);
		}
	}
	return jitReadSlow(S, address, size);
}

static u32 jitRead8(struct SH2* S, u32 address) {
	return (u32) (s8) jitRead(S, address, SH2_BYTE);
}

static u32 jitRead16(struct SH2* S, u32 address) {
	return (u32) (s16) jitRead(S, address, SH2_WORD);
}

static u32 jitRead32(struct SH2* S, u32 address) {
	return jitRead(S, address, SH2_LONG);
}

// Half a bus write to SDRAM or the framebuffer, as writeInternal does it, without the log.
static void jitWriteHalf(struct M32xCpu* c, unsigned upper, unsigned lower, u32 address, u16 data) {
	if (!quietWrite) {
		c->touches++;
		wakeAt(c == &m32x.shm ? &m32x.shs : &m32x.shm, c->thread.clock, address, false);
	}
	if (address >= 0x06000000) {
		writeSdram(upper, lower, address, data);
		return;
	}
	address &= 0x0403ffff;
	bool overwrite = address >= 0x04020000;
	if (!m32x.vdp.framebufferAccess || framebufferEngaged()) {
		return;
	}
	if (!overwrite && !data && (!upper || !lower)) {
		return;  // a zero byte doesn't go through
	}
	// (its wait counted with the run's clocks, which are added up after it, not the timers moved on now:
	// nothing looks at them before the run ends)
	jitClocks += 4;
	jitBudget -= 4;
	writeFramebuffer(upper, lower, address, data, overwrite);
}

static NOINLINE void jitWriteSlow(struct SH2* S, u32 address, u32 data, unsigned size) {
	if (jitWaits(address)) {
		jitBail = 1;
		return;
	}
	if (jitRegisters(address)) {
		jitBudget = 0;
	}
	shWrite(S, size, SH2_FROM_CPU, address, data);
}

static void jitWrite(struct SH2* S, u32 address, u32 data, unsigned size) {
	CPU(S)->at = CPU(S)->done = 0;
	// SDRAM and the framebuffer straight away, as shWrite and the bus do them, without the log the
	// interpreter's units keep.
	u32 a = address & 0x1fffffff;
	if (address >> 29 <= SH2_AREA_UNCACHED && ((a >= 0x06000000 && a <= 0x0603ffff) || (a >= 0x04000000 && a <= 0x05ffffff))) {
		struct M32xCpu* c = CPU(S);
		S->accesses++;
		if (address >> 29 == SH2_AREA_CACHED) {
			shCacheWrite(S, size, address, data);
		}
		if (size == SH2_BYTE) {
			sdramSame(c, a, data, 1);
			jitWriteHalf(c, !(a & 1), a & 1, a & ~1u, (u16) (data << 8 | (u8) data));
		} else if (size == SH2_WORD) {
			sdramSame(c, a & ~1u, data, 2);
			jitWriteHalf(c, 1, 1, a & ~1u, (u16) data);
		} else {
			sdramSame(c, a & ~3u, data, 4);
			jitWriteHalf(c, 1, 1, (a & ~3u) | 0, (u16) (data >> 16));
			jitWriteHalf(c, 1, 1, (a & ~3u) | 2, (u16) data);
		}
		if (!quietWrite) {
			// (for a poll that counts its turns, all its writes to one word: pollSkip; 3 for more than one)
			c->pollWriteSize = c->pollWrites++ && (c->pollWriteAt != address || c->pollWriteSize != size) ? 3 : size;
			c->pollWriteAt = address, c->pollWriteData = data;
		}
		quietWrite = false;
		return;
	}
	jitWriteSlow(S, address, data, size);
}

// mac.w @Rm+,@Rn+ (4nmf) and mac.l (0nmf), as the interpreter does them: both reads made before anything
// changes, so the block leaves before the instruction if either isn't (jitBail).
static void jitMac(struct SH2* S, u32 op) {
	unsigned n = op >> 8 & 15, m = op >> 4 & 15;
	bool word = op & 0x4000;
	u32 size = word ? 2 : 4;
	u32 rn = S->regs.R[n], rm = S->regs.R[m] + (m == n ? size : 0);
	s32 a = word ? (s32) (s16) jitRead(S, rn, SH2_WORD) : (s32) jitRead(S, rn, SH2_LONG);
	if (jitBail) {
		return;
	}
	s32 b = word ? (s32) (s16) jitRead(S, rm, SH2_WORD) : (s32) jitRead(S, rm, SH2_LONG);
	if (jitBail) {
		return;
	}
	S->regs.R[n] += size;
	S->regs.R[m] += size;
	if (word) {
		if (!S->regs.SR.S) {
			S->regs.MAC += (u64) ((s64) a * (s64) b);
		} else {
			s64 p = (s64) (s32) S->regs.MACL + (s64) a * (s64) b;
			s64 clamped = p > INT32_MAX ? INT32_MAX : p < INT32_MIN ? INT32_MIN : p;
			if (p != clamped) {
				S->regs.MACH |= 1;
			}
			S->regs.MACL = (u32) clamped;
		}
	} else {
		u64 sum = S->regs.MAC + (u64) ((s64) a * (s64) b);
		if (S->regs.SR.S && sum > 0x00007fffffffffffull && sum < 0xffff800000000000ull) {
			sum = (s32) (a ^ b) < 0 ? 0xffff800000000000ull : 0x00007fffffffffffull;
		}
		S->regs.MAC = sum;
	}
}

static void jitWrite8(struct SH2* S, u32 address, u32 data) {
	jitWrite(S, address, data, SH2_BYTE);
}

static void jitWrite16(struct SH2* S, u32 address, u32 data) {
	jitWrite(S, address, data, SH2_WORD);
}

static void jitWrite32(struct SH2* S, u32 address, u32 data) {
	jitWrite(S, address, data, SH2_LONG);
}

// An instruction that touches only the registers, as the interpreter does it.
static void jitExecute(struct SH2* S, u32 opcode, u32 address) {
	CPU(S)->at = CPU(S)->done = 0;
	S->regs.PC = address + 4;
	S->regs.ID = 0;
	shExecute(S, (u16) opcode);
}

// The word of code at an address, from where the CPU reads it without the cache: false if it isn't
// from the boot ROM, the cartridge, SDRAM or the cache's data array. from: where in memory it is when it
// can change (SDRAM, the data array), else NULL.
static bool jitWord(struct M32xCpu* c, u32 address, u16* word, const void** from) {
	unsigned area = address >> 29;
	u32 physical = address & 0x1fffffff;
	*from = NULL;
	if (area == SH2_AREA_DATA) {
		*word = (u16) shLineRead(&c->sh.cache.lines[address >> 4 & 255], SH2_WORD, address);
		*from = &c->sh.cache.lines[address >> 4 & 255].bytes[address & 15];
		return (address & 0xfff) != 0xffe;  // (a block doesn't go round its end)
	}
	if (area > SH2_AREA_UNCACHED) {
		return false;
	}
	if (physical <= 0x3fff) {
		*word = c->boot[physical >> 1 & c->bootMask];
	} else if (physical >= 0x02000000 && physical <= 0x03ffffff) {
		*word = mdCartStandardRead(1, 1, physical & 0xffffff, 0);
	} else if (physical >= 0x06000000 && physical <= 0x0603fffd) {
		*word = m32x.sdram[physical >> 1 & 0x1ffff];
		*from = &m32x.sdram[physical >> 1 & 0x1ffff];
	} else {
		return false;
	}
	return true;
}

struct JitCtx {
	struct A64 e;
	bool inSlot;  // compiling a delay slot: an access not made leaves the branch still to take
	a64ins* exits[2 * JIT_MAX + 2];  // branches to the epilogue
	unsigned exitCount;
};

static void jitLoad(struct JitCtx* x, int reg, unsigned n) {
	a64_ldr_w(&x->e, reg, 19, OFF_R(n));
}

static void jitStore(struct JitCtx* x, int reg, unsigned n) {
	a64_str_w(&x->e, reg, 19, OFF_R(n));
}

static void jitSetT(struct JitCtx* x, int cond) {
	a64_cset_w(&x->e, 11, cond);
	a64_str_w(&x->e, 11, 19, OFF(regs.SR.T));
}

// Leaves the block with the instruction at address next and count clocks taken.
static void jitLeave(struct JitCtx* x, u32 address, u32 count) {
	a64_mov_w_imm(&x->e, 9, address + 4);
	a64_str_w(&x->e, 9, 19, OFF(regs.PC));
	a64_mov_w_imm(&x->e, 0, count);
	x->exits[x->exitCount++] = a64_b(&x->e);
}

// Leaves for the instruction at address (its PC, address + 4, known now) with count clocks: on into its
// block, linked, while the budget lasts; else back to the run loop (noting the link to be made).
static void jitLeaveLinked(struct JitCtx* x, u32 address, u32 count) {
	struct A64* e = &x->e;
	a64_mov_w_imm(e, 9, address + 4);
	a64_str_w(e, 9, 19, OFF(regs.PC));
	a64_mov_x_imm(e, 10, (uintptr_t) &jitClocks);
	a64_ldr_w(e, 9, 10, 0);
	a64_add_w_imm(e, 9, 9, count);
	a64_str_w(e, 9, 10, 0);
	a64_mov_x_imm(e, 10, (uintptr_t) &jitBudget);
	a64_ldr_w(e, 9, 10, 0);
	a64_subs_w_imm(e, 9, 9, count);
	a64_str_w(e, 9, 10, 0);
	a64ins* more = a64_bcond(e, A64_GT);
	a64_patch(a64_b(e), jitLeaveCode);
	a64_patch(more, e->p);
	a64ins* site = a64_link_site(e);
	a64_mov_x_imm(e, 10, (uintptr_t) &jitLinkSite);
	a64_mov_x_imm(e, 9, (uintptr_t) site);
	a64_str_x(e, 9, 10, 0);
	a64_patch(a64_b(e), jitLeaveCode);
}

static void jitCall(struct JitCtx* x, const void* function) {
	a64_mov_x(&x->e, 0, 19);
	a64_mov_x_imm(&x->e, 9, (uintptr_t) function);
	a64_call_c(&x->e, 9);
}

// Leaves for the instruction in PPC (a jump known only as it runs) with count clocks: on into the block it
// jumped to last, linked, if it jumps there again and the budget lasts; else back to the run loop.
static void jitLeaveGuessed(struct JitCtx* x, u32 count) {
	struct A64* e = &x->e;
	if (jitGuessCount >= JIT_GUESSES) {
		a64_ldr_w(e, 9, 19, OFF(regs.PPC));
		a64_str_w(e, 9, 19, OFF(regs.PC));
		a64_mov_w_imm(e, 0, count);
		x->exits[x->exitCount++] = a64_b(e);
		return;
	}
	u32 guess = jitGuessCount++;
	jitGuess[guess] = 0;
	jitGuessLinks[guess] = 0;
	a64_ldr_w(e, 9, 19, OFF(regs.PPC));
	a64_str_w(e, 9, 19, OFF(regs.PC));
	a64_mov_x_imm(e, 10, (uintptr_t) &jitClocks);
	a64_ldr_w(e, 9, 10, 0);
	a64_add_w_imm(e, 9, 9, count);
	a64_str_w(e, 9, 10, 0);
	a64_mov_x_imm(e, 10, (uintptr_t) &jitBudget);
	a64_ldr_w(e, 9, 10, 0);
	a64_subs_w_imm(e, 9, 9, count);
	a64_str_w(e, 9, 10, 0);
	a64ins* more = a64_bcond(e, A64_GT);
	a64_patch(a64_b(e), jitLeaveCode);
	a64_patch(more, e->p);
	a64_ldr_w(e, 9, 19, OFF(regs.PC));
	a64_mov_x_imm(e, 10, (uintptr_t) &jitGuess[guess]);
	a64_ldr_w(e, 10, 10, 0);
	a64_cmp_w(e, 9, 10);
	a64ins* other = a64_bcond(e, A64_NE);
	a64ins* site = a64_link_site(e);
	a64_patch(other, e->p);
	a64_mov_x_imm(e, 10, (uintptr_t) &jitLinkSite);
	a64_mov_x_imm(e, 9, (uintptr_t) site);
	a64_str_x(e, 9, 10, 0);
	a64_mov_x_imm(e, 10, (uintptr_t) &jitGuessSite);
	a64_mov_w_imm(e, 9, guess);
	a64_str_w(e, 9, 10, 0);
	a64_patch(a64_b(e), jitLeaveCode);
}

// After a memory helper: the block left before the instruction if the access wasn't made.
static void jitBailCheck(struct JitCtx* x, u32 address, u32 count) {
	a64_mov_x_imm(&x->e, 10, (uintptr_t) &jitBail);
	a64_ldrb_w(&x->e, 10, 10, 0);
	a64ins* made = a64_cbz_w(&x->e, 10);
	if (x->inSlot) {
		// (as the interpreter is before a delay slot: the target in PPC, taken after the slot)
		a64_mov_w_imm(&x->e, 9, SH2_BRANCH_TAKE);
		a64_str_w(&x->e, 9, 19, OFF(regs.PPM));
	}
	jitLeave(x, address, count);
	a64_patch(made, x->e.p);
}

static const void* const jitReads[3] = { (const void*) jitRead8, (const void*) jitRead16, (const void*) jitRead32 };
static const void* const jitWrites[3] = { (const void*) jitWrite8, (const void*) jitWrite16, (const void*) jitWrite32 };

// A load into Rn from the address in w1 (size 0, 1, 2: byte, word, long), Rm then moved on by post.
static void jitLoadFrom(struct JitCtx* x, unsigned size, unsigned n, u32 address, u32 count, int post, unsigned m) {
	jitCall(x, jitReads[size]);
	a64_mov_w(&x->e, 12, 0);
	jitBailCheck(x, address, count);
	jitStore(x, 12, n);
	if (post && n != m) {
		jitLoad(x, 9, m);
		a64_add_w_imm(&x->e, 9, 9, (u32) post);
		jitStore(x, 9, m);
	}
}

// A store of w2 to the address in w1.
static void jitStoreTo(struct JitCtx* x, unsigned size, u32 address, u32 count) {
	jitCall(x, jitWrites[size]);
	jitBailCheck(x, address, count);
}

// The system register a stack load or store (4nx2, 4nx3, 4mx6, 4mx7) moves: mach, macl, pr, or gbr, vbr.
static u32 jitSystemReg(u16 op) {
	if (op & 1) {
		return (op & 0xf0) == 0x10 ? OFF(regs.GBR) : OFF(regs.VBR);
	}
	return (op & 0xf0) == 0x00 ? OFF(regs.MACH) : (op & 0xf0) == 0x10 ? OFF(regs.MACL) : OFF(regs.PR);
}

// Whether a native instruction sets ID (holds off interrupts until the next one starts), as these do.
static bool jitSetsID(u16 op) {
	u16 low = op & 0xf0ff;
	return low == 0x4002 || low == 0x4012 || low == 0x4022 || low == 0x4013 || low == 0x4023
	       || low == 0x4006 || low == 0x4016 || low == 0x4026 || low == 0x4017 || low == 0x4027;
}

// One instruction as native code; false if it isn't one done so.
static bool jitNative(struct JitCtx* x, u16 op, u32 address, u32 count) {
	struct A64* e = &x->e;
	unsigned n = op >> 8 & 15, m = op >> 4 & 15, low = op & 15;
	u32 imm = op & 0xff;
	if ((op & 0xb00f) == 0x000f) {  // mac.l, mac.w @Rm+,@Rn+
		a64_mov_w_imm(e, 1, op);
		jitCall(x, (const void*) jitMac);
		jitBailCheck(x, address, count);
		return true;
	}
	switch (op >> 12) {
	case 0x0:
		if (op == 0x0009) {
			return true;
		}
		if (op == 0x0008 || op == 0x0018) {
			a64_mov_w_imm(e, 9, op == 0x0018);
			a64_str_w(e, 9, 19, OFF(regs.SR.T));
			return true;
		}
		if ((op & 0xff) == 0x29) {  // movt
			a64_ldr_w(e, 9, 19, OFF(regs.SR.T));
			jitStore(x, 9, n);
			return true;
		}
		if (low >= 4 && low <= 6) {  // mov.x Rm,@(R0,Rn)
			jitLoad(x, 1, 0);
			jitLoad(x, 9, n);
			a64_add_w(e, 1, 1, 9);
			jitLoad(x, 2, m);
			jitStoreTo(x, low - 4, address, count);
			return true;
		}
		if (low >= 0xc && low <= 0xe) {  // mov.x @(R0,Rm),Rn
			jitLoad(x, 1, 0);
			jitLoad(x, 9, m);
			a64_add_w(e, 1, 1, 9);
			jitLoadFrom(x, low - 0xc, n, address, count, 0, m);
			return true;
		}
		return false;
	case 0x1:  // mov.l Rm,@(disp,Rn)
		jitLoad(x, 1, n);
		a64_add_w_imm(e, 1, 1, low * 4);
		jitLoad(x, 2, m);
		jitStoreTo(x, 2, address, count);
		return true;
	case 0x2:
		switch (low) {
		case 0x0: case 0x1: case 0x2:  // mov.x Rm,@Rn
			jitLoad(x, 1, n);
			jitLoad(x, 2, m);
			jitStoreTo(x, low, address, count);
			return true;
		case 0x4: case 0x5: case 0x6:  // mov.x Rm,@-Rn
			jitLoad(x, 2, m);
			jitLoad(x, 1, n);
			a64_sub_w_imm(e, 1, 1, 1u << (low - 4));
			jitStoreTo(x, low - 4, address, count);
			jitLoad(x, 9, n);
			a64_sub_w_imm(e, 9, 9, 1u << (low - 4));
			jitStore(x, 9, n);
			return true;
		case 0x8:  // tst
			jitLoad(x, 9, n);
			jitLoad(x, 10, m);
			a64_tst_w(e, 9, 10);
			jitSetT(x, A64_EQ);
			return true;
		case 0x9: case 0xa: case 0xb:  // and, xor, or
			jitLoad(x, 9, n);
			jitLoad(x, 10, m);
			if (low == 0x9) {
				a64_and_w(e, 9, 9, 10);
			} else if (low == 0xa) {
				a64_eor_w(e, 9, 9, 10);
			} else {
				a64_orr_w(e, 9, 9, 10);
			}
			jitStore(x, 9, n);
			return true;
		}
		return false;
	case 0x3: {
		static const int conds[16] = { A64_EQ, -1, A64_HS, A64_GE, -1, -1, A64_HI, A64_GT, -1, -1, -1, -1, -1, -1, -1, -1 };
		if (conds[low] >= 0) {  // cmp/eq, cmp/hs, cmp/ge, cmp/hi, cmp/gt
			jitLoad(x, 9, n);
			jitLoad(x, 10, m);
			a64_cmp_w(e, 9, 10);
			jitSetT(x, conds[low]);
			return true;
		}
		if (low == 0x8 || low == 0xc) {  // sub, add
			jitLoad(x, 9, n);
			jitLoad(x, 10, m);
			if (low == 0x8) {
				a64_sub_w(e, 9, 9, 10);
			} else {
				a64_add_w(e, 9, 9, 10);
			}
			jitStore(x, 9, n);
			return true;
		}
		return false;
	}
	case 0x4:
		switch (op & 0xff) {
		case 0x00: case 0x20:  // shll, shal
			jitLoad(x, 9, n);
			a64_lsr_w_imm(e, 10, 9, 31);
			a64_lsl_w_imm(e, 9, 9, 1);
			break;
		case 0x01: case 0x21:  // shlr, shar
			jitLoad(x, 9, n);
			a64_and_w_imm(e, 10, 9, 1);
			if (op & 0x20) {
				a64_asr_w_imm(e, 9, 9, 1);
			} else {
				a64_lsr_w_imm(e, 9, 9, 1);
			}
			break;
		case 0x08: case 0x18: case 0x28:  // shll2, shll8, shll16
		case 0x09: case 0x19: case 0x29: {  // shlr2, shlr8, shlr16
			static const u8 shifts[3] = { 2, 8, 16 };
			jitLoad(x, 9, n);
			if (op & 1) {
				a64_lsr_w_imm(e, 9, 9, shifts[(op >> 4) & 3]);
			} else {
				a64_lsl_w_imm(e, 9, 9, shifts[(op >> 4) & 3]);
			}
			jitStore(x, 9, n);
			return true;
		}
		case 0x10:  // dt
			jitLoad(x, 9, n);
			a64_subs_w_imm(e, 9, 9, 1);
			a64_cset_w(e, 10, A64_EQ);
			break;
		case 0x11: case 0x15:  // cmp/pz, cmp/pl
			jitLoad(x, 9, n);
			a64_cmp_w_imm(e, 9, 0);
			jitSetT(x, op & 4 ? A64_GT : A64_GE);
			return true;
		case 0x02: case 0x12: case 0x22: case 0x13: case 0x23:  // sts.l mach/macl/pr, stc.l gbr/vbr,@-Rn
			a64_ldr_w(e, 2, 19, jitSystemReg(op));
			jitLoad(x, 1, n);
			a64_sub_w_imm(e, 1, 1, 4);
			jitStoreTo(x, 2, address, count);
			jitLoad(x, 9, n);
			a64_sub_w_imm(e, 9, 9, 4);
			jitStore(x, 9, n);
			a64_mov_w_imm(e, 9, 1);
			a64_str_w(e, 9, 19, OFF(regs.ID));
			return true;
		case 0x06: case 0x16: case 0x26: case 0x17: case 0x27:  // lds.l @Rm+,mach/macl/pr, ldc.l @Rm+,gbr/vbr (m in n's place)
			jitLoad(x, 1, n);
			jitCall(x, jitReads[2]);
			a64_mov_w(e, 12, 0);
			jitBailCheck(x, address, count);
			a64_str_w(e, 12, 19, jitSystemReg(op));
			jitLoad(x, 9, n);
			a64_add_w_imm(e, 9, 9, 4);
			jitStore(x, 9, n);
			a64_mov_w_imm(e, 9, 1);
			a64_str_w(e, 9, 19, OFF(regs.ID));
			return true;
		default:
			return false;
		}
		jitStore(x, 9, n);
		a64_str_w(e, 10, 19, OFF(regs.SR.T));
		return true;
	case 0x5:  // mov.l @(disp,Rm),Rn
		jitLoad(x, 1, m);
		a64_add_w_imm(e, 1, 1, low * 4);
		jitLoadFrom(x, 2, n, address, count, 0, m);
		return true;
	case 0x6:
		switch (low) {
		case 0x0: case 0x1: case 0x2:  // mov.x @Rm,Rn
			jitLoad(x, 1, m);
			jitLoadFrom(x, low, n, address, count, 0, m);
			return true;
		case 0x3:  // mov
			jitLoad(x, 9, m);
			jitStore(x, 9, n);
			return true;
		case 0x4: case 0x5: case 0x6:  // mov.x @Rm+,Rn
			jitLoad(x, 1, m);
			jitLoadFrom(x, low - 4, n, address, count, 1 << (low - 4), m);
			return true;
		case 0x7:  // not
			jitLoad(x, 9, m);
			a64_mvn_w(e, 9, 9);
			jitStore(x, 9, n);
			return true;
		case 0xb:  // neg
			jitLoad(x, 9, m);
			a64_neg_w(e, 9, 9);
			jitStore(x, 9, n);
			return true;
		case 0xc: case 0xd: case 0xe: case 0xf:  // extu.b, extu.w, exts.b, exts.w
			jitLoad(x, 9, m);
			if (low == 0xc) {
				a64_uxtb_w(e, 9, 9);
			} else if (low == 0xd) {
				a64_uxth_w(e, 9, 9);
			} else if (low == 0xe) {
				a64_sxtb_w(e, 9, 9);
			} else {
				a64_sxth_w(e, 9, 9);
			}
			jitStore(x, 9, n);
			return true;
		}
		return false;
	case 0x7:  // add #imm,Rn
		jitLoad(x, 9, n);
		if (imm & 0x80) {
			a64_sub_w_imm(e, 9, 9, 0x100 - imm);
		} else {
			a64_add_w_imm(e, 9, 9, imm);
		}
		jitStore(x, 9, n);
		return true;
	case 0x8:
		switch (n) {
		case 0x0: case 0x1:  // mov.b/w R0,@(disp,Rn): n is m's place here
			jitLoad(x, 1, m);
			a64_add_w_imm(e, 1, 1, low << n);
			jitLoad(x, 2, 0);
			jitStoreTo(x, n, address, count);
			return true;
		case 0x4: case 0x5:  // mov.b/w @(disp,Rm),R0
			jitLoad(x, 1, m);
			a64_add_w_imm(e, 1, 1, low << (n - 4));
			jitLoadFrom(x, n - 4, 0, address, count, 0, m);
			return true;
		case 0x8:  // cmp/eq #imm,R0
			jitLoad(x, 9, 0);
			a64_mov_w_imm(e, 10, (u32) (s8) imm);
			a64_cmp_w(e, 9, 10);
			jitSetT(x, A64_EQ);
			return true;
		}
		return false;
	case 0x9:  // mov.w @(disp,PC),Rn
		a64_mov_w_imm(e, 1, address + 4 + imm * 2);
		jitLoadFrom(x, 1, n, address, count, 0, n);
		return true;
	case 0xc:
		switch (n) {
		case 0x0: case 0x1: case 0x2:  // mov.x R0,@(disp,GBR)
			a64_ldr_w(e, 1, 19, OFF(regs.GBR));
			a64_add_w_imm(e, 1, 1, imm << n);
			jitLoad(x, 2, 0);
			jitStoreTo(x, n, address, count);
			return true;
		case 0x4: case 0x5: case 0x6:  // mov.x @(disp,GBR),R0
			a64_ldr_w(e, 1, 19, OFF(regs.GBR));
			a64_add_w_imm(e, 1, 1, imm << (n - 4));
			jitLoadFrom(x, n - 4, 0, address, count, 0, 0);
			return true;
		case 0x7:  // mova
			a64_mov_w_imm(e, 9, ((address + 4) & ~3u) + imm * 4);
			jitStore(x, 9, 0);
			return true;
		case 0x8: case 0x9: case 0xa: case 0xb:  // tst, and, xor, or #imm,R0
			jitLoad(x, 9, 0);
			a64_mov_w_imm(e, 10, imm);
			if (n == 0x8) {
				a64_tst_w(e, 9, 10);
				jitSetT(x, A64_EQ);
				return true;
			}
			if (n == 0x9) {
				a64_and_w(e, 9, 9, 10);
			} else if (n == 0xa) {
				a64_eor_w(e, 9, 9, 10);
			} else {
				a64_orr_w(e, 9, 9, 10);
			}
			jitStore(x, 9, 0);
			return true;
		}
		return false;
	case 0xd:  // mov.l @(disp,PC),Rn
		a64_mov_w_imm(e, 1, ((address + 4) & ~3u) + imm * 4);
		jitLoadFrom(x, 2, n, address, count, 0, n);
		return true;
	case 0xe:  // mov #imm,Rn
		a64_mov_w_imm(e, 9, (u32) (s8) imm);
		jitStore(x, 9, n);
		return true;
	}
	return false;
}

static bool jitIsBranch(u16 op) {
	return kinds[op] == SH2_KIND_REGISTERS_OUTSIDE_SLOT;
}

// The kinds of branch with a delay slot.
static bool jitDelayed(u16 op) {
	unsigned top = op >> 12;
	return top == 0xa || top == 0xb || (op & 0xff00) == 0x8d00 || (op & 0xff00) == 0x8f00
	       || (op & 0xf0ff) == 0x0023 || (op & 0xf0ff) == 0x0003 || (op & 0xf0ff) == 0x402b || (op & 0xf0ff) == 0x400b || op == 0x000b
	       || op == 0x002b;
}

// The fetches of count instructions from address on (in one cache line), as the interpreter makes them:
// through the cache, or the bus when the code isn't cached.
static void jitFetch(struct SH2* S, u32 address, u32 count) {
	if (jitWaits(address)) {
		jitBail = 1;
		return;
	}
	CPU(S)->at = CPU(S)->done = 0;
	if (address >> 29 == SH2_AREA_CACHED && S->cache.enable && !S->cache.disableCode) {
		count = 1;  // (the rest of the line's fetches find it as the first left it)
	}
	for (u32 n = 0; n < count; n++) {
		shRead(S, SH2_WORD, SH2_FROM_CPU, address + 2 * n);
	}
}


static void jitFetchMark(struct A64* e) {
	a64_ldr_w(e, 9, 19, OFF(cache.changes));
	a64_mov_x_imm(e, 11, (uintptr_t) &jitReplayKey);
	a64_ldr_w(e, 11, 11, 0);
	a64_eor_w(e, 9, 9, 11);
}

static void jitFetchCall(struct JitCtx* x, u32 address, u32 count, u32 done) {
	a64_mov_x(&x->e, 0, 19);
	a64_mov_w_imm(&x->e, 1, address);
	a64_mov_w_imm(&x->e, 2, count);
	a64_mov_x_imm(&x->e, 9, (uintptr_t) jitFetch);
	a64_call_c(&x->e, 9);
	jitBailCheck(x, address, done);
}

// The block's branch and its delay slot as native code: the branch's target in PPC (computed before the
// slot, as the interpreter does; it leaves it there too), the slot, then PC. done: the clocks before it.
static void jitBranchNative(struct JitCtx* x, u16 op, u32 address, u16 slot, u32 done, bool* id) {
	struct A64* e = &x->e;
	unsigned m = op >> 8 & 15;
	a64ins* notTaken = NULL;
	switch (op >> 12) {
	case 0x8: {  // bt, bf, bt/s, bf/s
		u32 target = address + 8 + (u32) (i32) (s8) op * 2;
		bool onTrue = !(op & 0x0200), delayed = op & 0x0400;
		a64_ldr_w(e, 9, 19, OFF(regs.SR.T));
		notTaken = onTrue ? a64_cbz_w(e, 9) : a64_cbnz_w(e, 9);
		a64_mov_w_imm(e, 9, target);
		a64_str_w(e, 9, 19, OFF(regs.PPC));
		if (!delayed) {
			jitLeaveLinked(x, target - 4, done + 1);
			a64_patch(notTaken, e->p);
			jitLeaveLinked(x, address + 2, done + 1);
			return;
		}
		break;
	}
	case 0xa: case 0xb:  // bra, bsr
		if (op >> 12 == 0xb) {
			a64_mov_w_imm(e, 9, address + 4);
			a64_str_w(e, 9, 19, OFF(regs.PR));
		}
		a64_mov_w_imm(e, 9, address + 8 + (u32) ((i32) ((u32) op << 20) >> 20) * 2);
		a64_str_w(e, 9, 19, OFF(regs.PPC));
		break;
	case 0x0:  // rts, braf, bsrf, rte
		if (op == 0x002b) {
			// rte: the PC, then SR, from the stack, as the interpreter reads them (an access not made leaves
			// before it, to be made again there)
			jitLoad(x, 1, 15);
			jitCall(x, jitReads[2]);
			a64_mov_w(e, 12, 0);
			jitBailCheck(x, address, done);
			a64_add_w_imm(e, 12, 12, 4);
			a64_str_w(e, 12, 19, OFF(regs.PPC));
			jitLoad(x, 1, 15);
			a64_add_w_imm(e, 1, 1, 4);
			jitCall(x, jitReads[2]);
			a64_mov_w(e, 12, 0);
			jitBailCheck(x, address, done);
			a64_and_w_imm(e, 9, 12, 1);
			a64_str_w(e, 9, 19, OFF(regs.SR.T));
			a64_lsr_w_imm(e, 9, 12, 1);
			a64_and_w_imm(e, 9, 9, 1);
			a64_str_w(e, 9, 19, OFF(regs.SR.S));
			a64_lsr_w_imm(e, 9, 12, 4);
			a64_and_w_imm(e, 9, 9, 15);
			a64_str_w(e, 9, 19, OFF(regs.SR.I));
			a64_lsr_w_imm(e, 9, 12, 8);
			a64_and_w_imm(e, 9, 9, 1);
			a64_str_w(e, 9, 19, OFF(regs.SR.Q));
			a64_lsr_w_imm(e, 9, 12, 9);
			a64_and_w_imm(e, 9, 9, 1);
			a64_str_w(e, 9, 19, OFF(regs.SR.M));
			jitLoad(x, 9, 15);
			a64_add_w_imm(e, 9, 9, 8);
			jitStore(x, 9, 15);
			// (counted as the interpreter's reads count them: the run loop then looks for an interrupt the
			// mask now lets through, before the next block)
			a64_ldr_w(e, 9, 19, OFF(accesses));
			a64_add_w_imm(e, 9, 9, 2);
			a64_str_w(e, 9, 19, OFF(accesses));
			a64_ldr_w(e, 9, 19, OFF(regs.PPC));  // (stored again below)
		} else if (op == 0x000b) {
			a64_ldr_w(e, 9, 19, OFF(regs.PR));
			a64_add_w_imm(e, 9, 9, 4);
		} else {
			a64_ldr_w(e, 9, 19, OFF_R(m));
			a64_mov_w_imm(e, 10, address + 8);
			a64_add_w(e, 9, 9, 10);
			if ((op & 0xff) == 0x03) {
				a64_mov_w_imm(e, 10, address + 4);
				a64_str_w(e, 10, 19, OFF(regs.PR));
			}
		}
		a64_str_w(e, 9, 19, OFF(regs.PPC));
		break;
	default:  // jmp, jsr
		a64_ldr_w(e, 9, 19, OFF_R(m));
		a64_add_w_imm(e, 9, 9, 4);
		a64_str_w(e, 9, 19, OFF(regs.PPC));
		if ((op & 0xff) == 0x0b) {
			a64_mov_w_imm(e, 10, address + 4);
			a64_str_w(e, 10, 19, OFF(regs.PR));
		}
		break;
	}
	if (*id) {
		a64_str_w(e, WZR, 19, OFF(regs.ID));
		*id = false;
	}
	x->inSlot = true;
	bool native = jitNative(x, slot, address + 2, done + 1);
	x->inSlot = false;
	if (!native) {
		a64_mov_x(e, 0, 19);
		a64_mov_w_imm(e, 1, slot);
		a64_mov_w_imm(e, 2, address + 2);
		a64_mov_x_imm(e, 9, (uintptr_t) jitExecute);
		a64_call_c(e, 9);
	}
	u32 kind = op >> 12;
	if (op == 0x002b) {
		// (not linked on: the run loop takes what the mask now lets through)
		a64_ldr_w(e, 9, 19, OFF(regs.PPC));
		a64_str_w(e, 9, 19, OFF(regs.PC));
		a64_mov_w_imm(e, 0, done + 2);
		x->exits[x->exitCount++] = a64_b(e);
	} else if (kind == 0xa || kind == 0xb || kind == 0x8) {
		// (a target known as it is compiled)
		u32 target = kind == 0x8 ? address + 8 + (u32) (i32) (s8) op * 2 : address + 8 + (u32) ((i32) ((u32) op << 20) >> 20) * 2;
		jitLeaveLinked(x, target - 4, done + 2);
	} else {
		jitLeaveGuessed(x, done + 2);
	}
	if (notTaken) {
		a64_patch(notTaken, e->p);
		jitLeaveLinked(x, address + 2, done + 1);
	}
}

// Whether an instruction can be in a block (and isn't its branch): native, or one of the interpreter's
// that touch only the registers (not sleep, which stays where it is).
static bool jitCompilable(u16 op, u32 address) {
	static a64ins scratch[4096];
	struct JitCtx x = { .e = { .p = scratch, .end = scratch + sizeof(scratch) / sizeof(a64ins) } };
	return jitNative(&x, op, address, 0) || (kinds[op] == SH2_KIND_REGISTERS && op != 0x001b);
}

static void jitCompile(struct M32xCpu* c, u32 start, struct JitBlock* b) {
	b->sdramPage = 0xffff;
	b->bytes = 0;
	if (!jitCode) {
		jitCode = a64_code_alloc(JIT_CODE);
		if (!jitCode) {
			m32xJitOn = false;
			b->address = start;
			b->kind = JIT_INTERPRETED;
			return;
		}
		jitNext = jitCode;
		jitEnd = jitCode + JIT_CODE / sizeof(a64ins);
		jitShared();
	}
	if (jitEnd - jitNext < (ptrdiff_t) (64 << 10)) {
		jitReset();
	}
	jitUnlink(b);
	b->address = start;
	b->kind = JIT_INTERPRETED;
	b->loop = false;
	b->wait = 0;
	b->fetched = ~0u;
	// Which instructions: up to the first branch and its delay slot, or one that can't be in a block.
	u16 ops[JIT_MAX + 1];
	const void* source = NULL;
	u32 count = 0, slot = 0;
	bool branch = false, registersOnly = true;
	while (count < JIT_MAX) {
		u32 address = start + 2 * count;
		const void* from;
		if (!jitWord(c, address, &ops[count], &from) || (count && (from != NULL) != (source != NULL))) {
			break;
		}
		if (!count) {
			source = from;
		}
		u16 op = ops[count];
		if (jitIsBranch(op) || op == 0x002b) {
			const void* slotFrom;
			if (jitDelayed(op) && (!jitWord(c, address + 2, &ops[count + 1], &slotFrom) || (slotFrom != NULL) != (source != NULL)
			                       || !jitCompilable(ops[count + 1], address + 2) || jitIsBranch(ops[count + 1]) || (ops[count + 1] & 0xff00) == 0xc700)) {
				break;
			}
			// A loop of register instructions back to its start (a countdown, a wait for an interrupt) is
			// left to the interpreter, which parks it.
			b->loop = false;
			if ((op & 0xf000) != 0x0000 && (op & 0xf000) != 0x4000) {
				u32 target = (op >> 12) == 0xa || (op >> 12) == 0xb ? address + 4 + (u32) ((i32) ((u32) op << 20) >> 20) * 2
				                                                     : address + 4 + (u32) (i32) (s8) op * 2;
				b->loop = target == start;
				if (b->loop && registersOnly) {
					// Only the waits the interpreter would park: a countdown or a "bra" to itself.
					bool nops = true;
					for (u32 k = 0; k + 1 < count; k++) {
						nops &= ops[k] == 0x0009;
					}
					if (count && (op & 0xff00) == 0x8b00 && (ops[count - 1] & 0xf0ff) == 0x4010 && nops) {
						b->wait = 1, b->waitReg = ops[count - 1] >> 8 & 15, b->waitPer = (u8) (count + 1);
					} else if (count == 1 && (op & 0xff00) == 0x8f00 && (ops[0] & 0xf00f) == 0x2008 && (ops[0] >> 4 & 15) == (ops[0] >> 8 & 15)
					           && jitWord(c, address + 2, &ops[2], &from) && ops[2] == (0x70ff | (ops[0] & 0x0f00))) {
						b->wait = 2, b->waitReg = ops[0] >> 8 & 15, b->waitPer = 3;
					} else if (!count && op == 0xaffe && jitWord(c, address + 2, &ops[1], &from) && ops[1] == 0x0009) {
						b->wait = 16, b->waitPer = 2;
					}
					// (any other loop of register instructions is compiled: it goes round in compiled code,
					// linked to itself, for as long as the budget lasts)
				}
			}
			slot = jitDelayed(op);
			branch = true;
			count++;
			break;
		}
		if (!jitCompilable(op, address)) {
			break;
		}
		registersOnly &= kinds[op] == SH2_KIND_REGISTERS;
		count++;
	}
	if (!count) {
		return;
	}
	// Code that can change is compared with this copy before each run.
	u32 words = count + slot;
	b->source = source;
	b->bytes = (u8) (source ? words * 2 : 0);
	b->sdramPage = 0xffff;
	if (source && (const u8*) source >= (const u8*) m32x.sdram && (const u8*) source < (const u8*) m32x.sdram + sizeof(m32x.sdram)) {
		// (by its pages' write counts, not a comparison each time it runs)
		u32 page = (u32) ((const u8*) source - (const u8*) m32x.sdram) >> 8;
		b->sdramPage = (u16) page;
		b->sdramWrites = m32xSdramWrites[page] + m32xSdramWrites[(page + 1) & 1023];
		b->sdramBytes = b->bytes;
		memcpy(jitCopy[c == &m32x.shs][b - jitTable[c == &m32x.shs]], source, b->bytes);
		b->bytes = 0;
		source = NULL;
	}
	if (source) {
		memcpy(jitCopy[c == &m32x.shs][b - jitTable[c == &m32x.shs]], source, b->bytes);
	}
	bool fetched = start >> 29 <= SH2_AREA_UNCACHED;
	struct JitCtx x = { .e = { .p = jitNext, .end = jitEnd } };
	struct A64* e = &x.e;
	a64ins* entry = e->p;  // (entered through jitEnter, x19 the SH-2)
	// Its fetches are left out (x22 set) while the cache holds code as they last left it: no tag changed
	// since, and the cache on for code. (Its LRU bits then aren't moved as they would be.)
	u32 lastFetch = 0;
	if (fetched) {
		for (u32 n = 0; n < count; n++) {
			lastFetch = !n || !((start + 2 * n) & 15) ? n : lastFetch;
		}
		a64_mov_w_imm(e, 22, 0);
		a64_ldrh_w(e, 9, 19, OFF(cache.enable));
		a64_cmp_w_imm(e, 9, 1);
		a64ins* off = a64_bcond(e, A64_NE);
		jitFetchMark(e);
		a64_mov_x_imm(e, 10, (uintptr_t) &b->fetched);
		a64_ldr_w(e, 10, 10, 0);
		a64_cmp_w(e, 9, 10);
		a64_cset_w(e, 22, A64_EQ);
		a64_patch(off, e->p);
	}
	bool id = true;  // ID may be set, by the last instruction or before the block
	for (u32 n = 0; n < count; n++) {
		u32 address = start + 2 * n;
		u16 op = ops[n];
		if (fetched && (!n || !(address & 15))) {
			u32 inLine = 1;
			while (n + inLine < words && ((address + 2 * inLine) & 15)) {
				inLine++;
			}
			a64ins* skip = a64_cbnz_w(e, 22);
			jitFetchCall(&x, address, inLine, n);
			if (n == lastFetch) {
				jitFetchMark(e);
				a64_mov_x_imm(e, 10, (uintptr_t) &b->fetched);
				a64_str_w(e, 9, 10, 0);
			}
			a64_patch(skip, e->p);
		}
		if (branch && n == count - 1) {
			if (slot && fetched && !((address + 2) & 15)) {
				a64ins* skip = a64_cbnz_w(e, 22);
				jitFetchCall(&x, address + 2, 1, n);
				a64_patch(skip, e->p);
			}
			jitBranchNative(&x, op, address, ops[n + 1], n, &id);
			break;
		}
		if (id) {
			a64_str_w(e, WZR, 19, OFF(regs.ID));  // (each instruction clears it as it starts)
			id = false;
		}
		if (!jitNative(&x, op, address, n)) {
			a64_mov_x(e, 0, 19);
			a64_mov_w_imm(e, 1, op);
			a64_mov_w_imm(e, 2, address);
			a64_mov_x_imm(e, 9, (uintptr_t) jitExecute);
			a64_call_c(e, 9);
			id = true;
		} else if (jitSetsID(op)) {
			id = true;
		}
	}
	if (!branch) {
		// (on into the next block, linked, if it is one: the block was only as long as it may be)
		jitLeaveLinked(&x, start + 2 * count, count);
	}
	a64ins* epilogue = e->p;
	a64_mov_x_imm(e, 10, (uintptr_t) &jitClocks);
	a64_ldr_w(e, 9, 10, 0);
	a64_add_w(e, 9, 9, 0);
	a64_str_w(e, 9, 10, 0);
	a64_patch(a64_b(e), jitLeaveCode);
	for (unsigned i = 0; i < x.exitCount; i++) {
		a64_patch(x.exits[i], epilogue);
	}
	if (e->full) {
		jitReset();
		return;
	}
	__builtin___clear_cache((char*) entry, (char*) e->p);
	jitNext = e->p;
	b->code = entry;
	b->kind = JIT_NATIVE;
}

// Whether a block can be jumped to straight from another: compiled, not from the cache's data array (from
// SDRAM, its pages note it: jitPageNote), and not a wait the run loop parks. (A loop goes round in compiled
// code while the budget lasts; the run loop looks for a poll in it when it enters it.)
static bool jitLinkable(const struct JitBlock* b) {
	return b->kind == JIT_NATIVE && !b->wait && (!b->bytes || b->address >> 29 == SH2_AREA_DATA);
}

static bool jitReady(struct M32xCpu* c) {
	struct SH2* S = &c->sh;
	return !c->nested && !c->stage && m32x.io.adapterReset && S->regs.PPM == SH2_BRANCH_STEP && !S->exceptions && fastResumable(S)
	       && (S->regs.ID || !irqPending(c));
}

// Fast's units from a CPU's next one on: blocks for as long as nothing between units has work (looked at
// again after a block touches memory) and no handover or timer's interrupt is due, their clocks counted
// together; polls parked (pollSkip), looked for as the interpreter's units are. False when it ran none (the
// interpreter takes the unit, the poll looked at first).
static bool fastUnits(struct M32xCpu* c) {
	struct SH2* S = &c->sh;
	if (!m32xJitOn || m32x.trace) {
		pollSkip(c);
		return false;
	}
	bool ran = false;
	u32 budget = 0, pending = 0, seen = ~0u;
	a64ins* linkFrom = NULL;  // a jump to link to the block at linkTo, once it is compiled (before any reset since)
	u32 linkGuess = ~0u;  // (its guess, if it is a jump known only as it runs)
	u32 linkResets = 0;
	u32 linkTo = 0;
	u64 gap = 0, room = 0;  // to the 68000's clock (pending counted in the thread's units against it: no division)
	while (true) {
		u32 touched = S->accesses + c->touches;
		if (touched != seen || pending >= budget || pending * c->thread.scalar > gap) {
			if (pending) {
				advance(c, pending);
				pending = 0;
				if (md.cpuThread.clock < c->thread.clock || c->cyclesUntilSh2Sync <= 0) {
					break;  // (a handover: fastHandover)
				}
			}
			if (!jitReady(c)) {
				break;
			}
			// (up to the 68000 or a handover, and short of the timers' interrupts: their counts aren't
			// looked at without an access that has the clocks counted first)
			gap = md.cpuThread.clock > c->thread.clock ? md.cpuThread.clock - c->thread.clock : 0;
			u32 sync = c->cyclesUntilSh2Sync > 1 ? (u32) c->cyclesUntilSh2Sync - 1 : 0;
			budget = timerBudget(c, sync, S->frt.tier.ovie | S->frt.tier.ociae | S->frt.tier.ocibe);
			// (and short of the PWM's next interrupt, which asks the SH-2s for samples: the PWM is brought up
			// to this CPU once it is there, and the interrupt is taken between units, not a sync later)
			u64 pwm = pwmNextInterrupt();
			if (pwm != ~0ull && pwm <= c->thread.clock && m32x.pwm.thread.clock <= c->thread.clock) {
				pwmRunTo(c->thread.clock);
				pwm = pwmNextInterrupt();
				if (!jitReady(c)) {
					break;
				}
			}
			// (clocks from the thread's units by a multiply by the scalar's reciprocal, not a division each
			// time; it may come out one short, which only ends a run a clock early)
			static u64 scalar, reciprocal;
			if (scalar != c->thread.scalar) {
				scalar = c->thread.scalar;
				reciprocal = ~0ull / scalar;
			}
			if (pwm != ~0ull && pwm > c->thread.clock) {
				u64 until = (u64) (((unsigned __int128) (pwm - c->thread.clock) * reciprocal) >> 64) + 1;
				budget = until < budget ? (u32) until : budget;
			}
			budget += !budget;
			gap = gap > c->thread.scalar ? gap : c->thread.scalar;  // (one block at least)
			room = (u64) (((unsigned __int128) gap * reciprocal) >> 64);
			seen = touched;
		}
		if (jitFlush) {
			jitReset();
		}
		u32 address = S->regs.PC - 4;
		u32 index = address >> 1 & ((1 << JIT_TABLE_BITS) - 1);
		struct JitBlock* b = &jitTable[c == &m32x.shs][index];
		bool stale = b->address != address || b->kind == JIT_EMPTY || (b->bytes && memcmp(b->source, jitCopy[c == &m32x.shs][index], b->bytes));
		if (!stale && b->sdramPage != 0xffff) {
			// (its pages written: the code itself compared, as arqGBA does, before it is compiled again; data
			// beside code is written far more often than the code)
			u32 writes = m32xSdramWrites[b->sdramPage] + m32xSdramWrites[(b->sdramPage + 1) & 1023];
			if (writes != b->sdramWrites) {
				if (memcmp(b->source, jitCopy[c == &m32x.shs][index], b->sdramBytes)) {
					stale = true;
				} else {
					b->sdramWrites = writes;
				}
			}
		}
		if (stale) {
			jitCompile(c, address, b);
		}
		if (b->kind != JIT_NATIVE) {
			if (!ran) {
				pollSkip(c);
			}
			break;
		}
		if (b->wait && !c->nested) {
			// Parked over the turns that don't end it, then (or if that can't be) run as it is.
			u32 r = S->regs.R[b->waitReg];
			u32 turns = b->wait == 16 ? ~0u : b->wait == 1 ? r - 1 : r;
			if (pending) {
				advance(c, pending);
				pending = 0;
			}
			if (turns && turns <= (b->wait == 1 ? ~1u : ~0u) && park(c, b->waitPer, turns, b->wait == 16 ? 16 : b->waitReg, false)) {
				ran = true;
				break;
			}
		} else if (S->regs.PC != c->pollHead && c->pollLeft > 1) {
			c->pollLeft--;  // (as pollSkip counts units away from the head of a poll)
		} else {
			// (back at the head of what may be a poll, a loop of blocks or one that calls a function, or
			// starting to look for one)
			if (pending) {
				advance(c, pending);
				pending = 0;
				if (md.cpuThread.clock < c->thread.clock || c->cyclesUntilSh2Sync <= 0) {
					break;
				}
			}
			pollSkip(c);
			if (c->parked || c->cyclesUntilSh2Sync <= 0) {
				break;
			}
		}
		if (linkFrom && linkResets == jitResets && linkTo == address && jitLinkable(b) && b->incomingCount < JIT_INCOMING
		    && (linkGuess == ~0u || jitGuessLinks[linkGuess] < JIT_RELINKS) && jitPageNote(b) && jitDataNote(c == &m32x.shs, b)) {
			if (linkGuess != ~0u) {
				jitGuess[linkGuess] = address + 4;
				jitGuessLinks[linkGuess]++;
			}
			a64_link(linkFrom, b->code);
			b->incoming[b->incomingCount++] = linkFrom;
		}
		linkFrom = NULL;
		linkGuess = ~0u;
		jitBail = 0;
		jitClocks = 0;
		jitLinkSite = NULL;
		jitGuessSite = ~0u;
		jitQuietPC = 0;
		// (as long as the run loop's own checks would let blocks run)
		u32 left = budget - pending, ahead = room > pending ? (u32) (room - pending) : 1;
		jitBudget = (i32) (left < ahead ? left : ahead);
		jitBudget = jitBudget > 0 ? jitBudget : 1;
		jitEnter(S, b->code);
		S->dmac.dreq[1] = 0;
		if (!jitClocks) {
			break;
		}
		pending += jitClocks;
		ran = true;
		if (jitLinkSite && !jitBail) {
			linkFrom = jitLinkSite, linkTo = S->regs.PC - 4, linkResets = jitResets, linkGuess = jitGuessSite;
		}
	}
	if (pending) {
		advance(c, pending);
	}
	return ran;
}

#else

void m32xSdramCodeWritten(u32 address) {
	m32xSdramCode[address >> 8 & 1023] = 0;
}

static void m32xDataCodeWritten(struct SH2* S, u32 index) {
	(void) S, (void) index;
}

bool m32xJitOn;

void m32xJitFlush(void) {
}

void m32xJitReplay(bool loaded) {
	(void) loaded;
}

static bool fastUnits(struct M32xCpu* c) {
	pollSkip(c);
	return false;
}

#endif
