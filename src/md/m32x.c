/* Copyright (c) 2004-2025 ares team, Near et al
 * Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Ported from ares (ISC); see LICENSES/ISC-ares.txt. */
#include "m32x.h"

#include "md.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

// Sega 32X (ares/md/m32x).
//
// In ares the two SH-2s are threads that hand over to each other every ten clocks or more and to the
// 68000 every fifty or more, wherever in an instruction that falls. Here the 68000 runs the show
// (m32xSync), and an SH-2 that has to hand over jumps out. When it is next run, the unit it was
// in (an instruction with what follows it, or an interrupt) starts again with the registers it began
// with: what it already did to the world isn't done again, what it already saw of the world is read back
// from a log, and the clock step it stopped in carries on from where it stopped. So everything outside
// the registers is reached through SH2_OBSERVE (seen once) and SH2_ONCE (done once), here and in the
// processor's own code (sh2.inc).

struct M32x m32x;

#define CPU(S) ((struct M32xCpu*) (S))

static inline u64 logged(struct M32xCpu* c, u64 value) {
	if (c->at >= M32X_LOG) {
		abort();
	}
	c->log[c->at] = value;
	c->done = ++c->at;
	return value;
}

static inline void step(struct M32xCpu* c, u32 clocks);
static u32 busReadByte(struct M32xCpu* c, u32 address);
static u32 busReadWord(struct M32xCpu* c, u32 address);
static u32 busReadLong(struct M32xCpu* c, u32 address);
static void busWriteByte(struct M32xCpu* c, u32 address, u32 data);
static void busWriteWord(struct M32xCpu* c, u32 address, u32 data);
static void busWriteLong(struct M32xCpu* c, u32 address, u32 data);
static void wake(struct M32xCpu* c, u64 t);
static void wakeAt(struct M32xCpu* c, u64 t, u32 address, bool always);
static void parkCountTo(struct M32xCpu* c, u32 turns);
static unsigned irqPending(const struct M32xCpu* c);
static bool jitFlush;  // all compiled code dropped before the next block (m32xjit.inc)
static void wakeBoth(u64 t);

#define SH2_OBSERVE(S, expression) (CPU(S)->at < CPU(S)->done ? CPU(S)->log[CPU(S)->at++] : logged(CPU(S), (u64) (expression)))
#define SH2_ONCE(S, statement) \
	do { \
		if (CPU(S)->at < CPU(S)->done) { \
			CPU(S)->at++; \
		} else { \
			statement; \
			CPU(S)->done = ++CPU(S)->at; \
		} \
	} while (0)
#define SH2_STEP(S, clocks) step(CPU(S), clocks)
#define SH2_BUS_READ_BYTE(S, address) busReadByte(CPU(S), address)
#define SH2_BUS_READ_WORD(S, address) busReadWord(CPU(S), address)
#define SH2_BUS_READ_LONG(S, address) busReadLong(CPU(S), address)
#define SH2_BUS_WRITE_BYTE(S, address, data) busWriteByte(CPU(S), address, data)
#define SH2_BUS_WRITE_WORD(S, address, data) busWriteWord(CPU(S), address, data)
#define SH2_BUS_WRITE_LONG(S, address, data) busWriteLong(CPU(S), address, data)
// A cache line changed that holds code blocks are linked to (m32xjit.inc): they are unlinked.
static u8 m32xDataCode[2][256];
static void m32xDataCodeWritten(struct SH2* S, u32 index);
#define SH2_LINE_CHANGED(S, index) \
	do { \
		if (m32xDataCode[CPU(S) == &m32x.shs][(index)]) { \
			m32xDataCodeWritten((S), (index)); \
		} \
	} while (0)
#include "../sh2.inc"

#define SET(data, lo, hi, value) ((data) = (u16) (((data) & ~(((1u << ((hi) - (lo) + 1)) - 1) << (lo))) | ((u32) (value) & ((1u << ((hi) - (lo) + 1)) - 1)) << (lo)))

// The queues: the 68000's words for an SH-2's DMA, and each sound channel's three samples.

static bool dreqEmpty(void) {
	return m32x.dreq.fifoCount == 0;
}

static bool dreqFull(void) {
	return m32x.dreq.fifoCount == 8;
}

static void dreqFlush(void) {
	m32x.dreq.fifoAt = m32x.dreq.fifoCount = 0;
}

static bool pwmEmpty(const struct M32xFifo* f) {
	return f->count == 0;
}

static bool pwmFull(const struct M32xFifo* f) {
	return f->count == 3;
}

static i16 pwmRead(struct M32xFifo* f) {
	if (f->count) {
		f->last = f->data[f->at];
		f->at = (f->at + 1) % 3;
		f->count--;
	}
	return f->last;
}

static void pwmWrite(struct M32xFifo* f, u16 latch) {
	if (pwmFull(f)) {
		pwmRead(f);  // the oldest goes
	}
	f->data[(f->at + f->count) % 3] = (i16) (((latch & 0xfff) ^ 0x800) - 0x800);
	f->count++;
}

// The frame buffers.

static void selectFramebuffer(unsigned select) {
	m32x.vdp.framebufferSelect = (u8) select;
	if (!m32x.vdp.vblank && m32x.vdp.latch.mode) {
		return;
	}
	m32x.vdp.framebufferActive = (u8) select;
	m32x.vdp.fbram = 0x10000 * (select == 0);
	m32x.vdp.bbram = 0x10000 * (select == 1);
}

// The one drawn on can't be reached while a swap is waiting for the vertical blank or a fill is going.
static bool framebufferEngaged(void) {
	return (m32x.vdp.latch.mode != 0 && m32x.vdp.framebufferSelect != m32x.vdp.framebufferActive) || m32x.vdp.framebufferWait > 0;
}

static bool paletteEngaged(void) {
	return !m32x.vdp.vblank && !m32x.vdp.hblank && (m32x.vdp.latch.mode & 1);
}

static void fill(void) {
	if (m32x.vdp.framebufferWait > 0) {
		return;
	}
	m32x.vdp.framebufferWait = 7 + 3 * (m32x.vdp.autofillLength + 1);
	for (u32 repeat = 0; repeat < 1u + m32x.vdp.autofillLength; ++repeat) {
		m32x.vdp.dram[m32x.vdp.bbram + m32x.vdp.autofillAddress] = m32x.vdp.autofillData;
		m32x.vdp.autofillAddress = (u16) ((m32x.vdp.autofillAddress & 0xff00) | ((m32x.vdp.autofillAddress + 1) & 0xff));
	}
}

// A line of the picture, over the Mega Drive's: dots of its own to a pixel (4, or 1 on a compact line).
// A pixel goes over the Mega Drive's backdrop always, and over the rest when its through bit says so
// (set: it shows, unless priority turns that round). Marked (bit 15) as the 32X's.
bool m32xLineDecode(u16* line, u32 y, u16* flip) {
	if (y >= (m32x.vdp.latch.lines ? 240u : 224u) || m32x.vdp.latch.mode == 0) {
		return false;
	}
	*flip = m32x.vdp.latch.priority ? 0x8000 : 0;
	const u16* fbram = &m32x.vdp.dram[m32x.vdp.fbram];
	const u16* cram = m32x.vdp.cram;
	u16 address = fbram[y];
	if (m32x.vdp.latch.mode == 1) {
		u32 shift = m32x.vdp.latch.dotshift;
		if (!shift && address <= 0x10000 - 160) {
			const u16* words = &fbram[address];
			for (u32 x = 0; x < 160; ++x) {
				u16 word = words[x];
				line[2 * x] = cram[word >> 8];
				line[2 * x + 1] = cram[word & 0xff];
			}
		} else {
			for (u32 x = 0; x < 320; ++x) {
				u16 word = fbram[(address + ((x + shift) >> 1)) & 0xffff];
				line[x] = cram[(x + shift) & 1 ? (u8) word : (u8) (word >> 8)];
			}
		}
	} else if (m32x.vdp.latch.mode == 2) {
		for (u32 x = 0; x < 320; ++x) {
			line[x] = fbram[(u16) (address + x)];
		}
	} else {
		for (u32 x = 0; x < 320;) {
			u16 word = fbram[address++];
			u32 length = word >> 8;
			u16 pixel = cram[word & 0xff];
			u32 count = length + 1 < 320 - x ? length + 1 : 320 - x;
			for (u32 end = x + count; x < end; ++x) {
				line[x] = pixel;
			}
		}
	}
	return true;
}

void m32xLineCompose(u32* pixels, const u16* line, u32 flip, int dots) {
	if (dots == 1) {
		for (u32 x = 0; x < 320; ++x) {
			u32 color = line[x], under = pixels[x];
			pixels[x] = ((color ^ flip) & 0x8000) | (under & 0x800) ? color | 0x8000 : under;
		}
	} else {
		for (u32 x = 0; x < 320; ++x) {
			u32 color = line[x], over = (color ^ flip) & 0x8000;
			for (int d = 0; d < dots; ++d) {
				u32 under = pixels[x * dots + d];
				pixels[x * dots + d] = over | (under & 0x800) ? color | 0x8000 : under;
			}
		}
	}
}

void m32xScanline(u32* pixels, u32 y, int dots) {
	u16 line[320], flip;
	if (m32xLineDecode(line, y, &flip)) {
		m32xLineCompose(pixels, line, flip, dots);
	}
}

void m32xVblank(bool line) {
	m32x.vdp.vblank = line;
	m32x.shm.vint.active = line;
	m32x.shs.vint.active = line;
	wakeBoth(md.cpuThread.clock);  // (the interrupt, and the VDP's status as a poll sees it)
	if (line) {
		selectFramebuffer(m32x.vdp.framebufferSelect);
	}
}

void m32xHblank(bool line) {
	if (m32x.vdp.hblank > line) {
		m32x.vdp.latch.mode = m32x.vdp.mode;
		m32x.vdp.latch.lines = m32x.vdp.lines;
		m32x.vdp.latch.priority = m32x.vdp.priority;
		m32x.vdp.latch.dotshift = m32x.vdp.dotshift;
	}
	m32x.vdp.hblank = line;
	m32x.shm.hint.active = 0;
	m32x.shs.hint.active = 0;
	if (line && (!m32x.vdp.vblank || m32x.io.hintVblank)) {
		if (m32x.io.hcounter++ >= m32x.io.hperiod) {
			m32x.io.hcounter = 0;
			m32x.shm.hint.active = 1;
			m32x.shs.hint.active = 1;
		}
	}
	// (a wait ends if it reads the VDP's status, with the blank bit, or the interrupt is taken)
	wakeAt(&m32x.shm, md.cpuThread.clock, 0x410a, irqPending(&m32x.shm));
	wakeAt(&m32x.shs, md.cpuThread.clock, 0x410a, irqPending(&m32x.shs));
}

// The sound: a sample from each queue every "cycle" clocks.

static double dcRemoval(double* filter, double in) {
	filter[0] = 0.999 * filter[0] + in - filter[1];
	filter[1] = in;
	return filter[0];
}

static void pwmRunTo(u64 until);

static void pwmRun(void) {
	pwmRunTo(md.cpuThread.clock);
}

// The PWM up to a clock (past it by part of a cycle at most).
static void pwmRunTo(u64 until) {
	do {
		u32 clocks = (m32x.pwm.cycle - 1u) & 0xfff;
		if (clocks == 0) {
			clocks++;
		}
		// (A cycle of 1 stops it, and so do the two modes that aren't one.)
		if (m32x.pwm.cycle != 1 && (((m32x.pwm.lmode ^ m32x.pwm.lmode >> 1) & 1) || ((m32x.pwm.rmode ^ m32x.pwm.rmode >> 1) & 1))) {
			u32 l = m32x.pwm.lfifo.count, r = m32x.pwm.rfifo.count;
			if (l == 3 || l == 1 || r == 3 || r == 1) {
				// (a queue no longer full, or now empty: a parked poll of them looks again from then)
				if (m32x.shm.parked && m32x.shm.parkPwm) {
					wake(&m32x.shm, m32x.pwm.thread.clock);
				}
				if (m32x.shs.parked && m32x.shs.parkPwm) {
					wake(&m32x.shs, m32x.pwm.thread.clock);
				}
			}
			m32x.pwm.lsample = pwmRead(&m32x.pwm.lfifo);
			m32x.pwm.rsample = pwmRead(&m32x.pwm.rfifo);
			if (m32x.pwm.periods++ == ((m32x.pwm.timer - 1u) & 15)) {
				m32x.pwm.periods = 0;
				m32x.shm.pwm.active = 1;
				m32x.shs.pwm.active = 1;
				wakeBoth(m32x.pwm.thread.clock);
				m32x.shm.sh.dmac.dreq[1] = m32x.pwm.dreqIRQ;
				m32x.shs.sh.dmac.dreq[1] = m32x.pwm.dreqIRQ;
			}
		}
		i32 outL = m32x.pwm.lmode == 1 ? m32x.pwm.lsample : m32x.pwm.lmode == 2 ? m32x.pwm.rsample : 0;
		i32 outR = m32x.pwm.rmode == 1 ? m32x.pwm.rsample : m32x.pwm.rmode == 2 ? m32x.pwm.lsample : 0;
		float left = (float) outL / (float) clocks;
		float right = (float) outR / (float) clocks;
		left = (float) dcRemoval(m32x.pwm.filter[0], left);
		right = (float) dcRemoval(m32x.pwm.filter[1], right);
		if (fabsf(left) > 1.0) {
			left /= fabsf(left);
		}
		if (fabsf(right) > 1.0) {
			right /= fabsf(right);
		}
		if (m32x.pwmSample) {
			m32x.pwmSample(left, right);
		}
		m32x.pwm.thread.clock += m32x.pwm.thread.scalar * clocks;
	} while (!(until < m32x.pwm.thread.clock));
}

// An SH-2's clock moves on, and it hands over to the other one or to the 68000 if they are behind and it
// is time to look. The stages are where it can stop.
// An SH-2's whole clocks in a span of the threads' time: a multiply by the scalar's reciprocal and a
// correction, not a division (several each unit of Fast's).
static inline u64 shClocks(const struct M32xCpu* c, u64 span) {
	static u64 scalar, reciprocal;
	if (scalar != c->thread.scalar) {
		scalar = c->thread.scalar;
		reciprocal = ~0ull / scalar;
	}
	#if defined(__SIZEOF_INT128__)
	u64 q = (u64) (((unsigned __int128) span * reciprocal) >> 64);
	#else
	u64 q = span / scalar;
	#endif
	while (span - q * scalar >= scalar) {
		q++;  // (it may come out up to two short)
	}
	return q;
}

static inline void advance(struct M32xCpu* c, u32 clocks) {
	shFrtRun(&c->sh, clocks);
	shWdtRun(&c->sh, clocks);
	c->thread.clock += c->thread.scalar * clocks;
	c->cyclesUntilSh2Sync -= (i32) clocks;
	c->cyclesUntilM68kSync -= (i32) clocks;
	m32x.vdp.framebufferWait -= (i32) clocks < m32x.vdp.framebufferWait ? (i32) clocks : m32x.vdp.framebufferWait;
}

enum { STEP_DONE, STEP_TO_OTHER, STEP_TO_M68K };

static bool catchUp(struct M32xCpu* o, struct M32xCpu* c);

// What the clock step comes to: done, or a handover to the other SH-2 or to the 68000, for which the
// caller leaves.
static int stepTry(struct M32xCpu* c, u32 clocks) {
	if (c->stage == 0) {
		advance(c, clocks);
		c->stage = 2;
		if (c->cyclesUntilSh2Sync <= 0) {
			c->cyclesUntilSh2Sync = arq_genMode != MODE_EXACT ? 1024 : 10;  // (Balanced and Fast: coarser, as in md.c)
			c->stage = 1;
		}
	}
	if (c->stage == 1) {
		// (A parked one is done up to its clock, unless a wake puts it back: it waits for the 68000, as in
		// fastHandover, and handing over to it would come straight back here.)
		struct M32xCpu* other = c == &m32x.shm ? &m32x.shs : &m32x.shm;
		if (other->thread.clock < c->thread.clock && !other->parked) {
			if (c->nested) {
				c->waiting = &other->thread;
				return STEP_TO_OTHER;
			}
			if (!catchUp(other, c)) {
				c->waiting = &other->thread;
				c->handedOver = true;
				return STEP_TO_OTHER;
			}
		}
		c->stage = 2;
	}
	if (c->stage == 2) {
		c->stage = 4;
		if (c->cyclesUntilM68kSync <= 0) {
			c->cyclesUntilM68kSync = arq_genMode != MODE_EXACT ? 256 : 50;
			c->stage = 3;
		}
	}
	if (c->stage == 3 && md.cpuThread.clock < c->thread.clock) {
		c->waiting = &md.cpuThread;
		return STEP_TO_M68K;
	}
	c->stage = 0;
	return STEP_DONE;
}

static void stepNow(struct M32xCpu* c, u32 clocks) {
	if (stepTry(c, clocks)) {
		YIELD_JUMP(c->yield);
	}
}

static inline void step(struct M32xCpu* c, u32 clocks) {
	if (c->at < c->done) {
		c->at++;
		return;
	}
	// no handover can come of it (Fast hands over only between units: see run)
	if ((c->stage == 0 && c->cyclesUntilSh2Sync > (i32) clocks && c->cyclesUntilM68kSync > (i32) clocks) || (arq_genMode != MODE_EXACT && c->stage == 0)) {
		advance(c, clocks);
	} else {
		stepNow(c, clocks);
	}
	c->done = ++c->at;
}

// A clock at a time for as long as something is in the way: the ROM while the 68000 has it for a DMA
// (palette false), or the palette while the picture is being drawn (true).
static void stall(struct M32xCpu* c, bool palette) {
	if (c->at < c->done) {
		c->at++;
		return;
	}
	while (c->stage != 0 || (palette ? paletteEngaged() : m32x.dreq.vram)) {
		u32 clocks = 1;
		if (arq_genMode != MODE_EXACT && c->stage == 0) {
			// (Balanced and Fast: only the 68000's side ends it, its write or the VDP's line, so on to the
			// 68000's clock at once, then over to it)
			if (md.cpuThread.clock > c->thread.clock) {
				u64 ahead = shClocks(c, md.cpuThread.clock - c->thread.clock);
				clocks = ahead > 1 ? (ahead < 0x10000 ? (u32) ahead : 0x10000) : 1;
			} else {
				c->cyclesUntilM68kSync = 0;
			}
		}
		stepNow(c, clocks);
	}
	c->done = ++c->at;
}

// The SH-2s' registers at $4000-$43ff.

static u16 readInternalRegister(struct M32xCpu* c, u32 address, u16 data) {
	if (address == 0x4000) {
		SET(data, 0, 0, c->pwm.enable);
		SET(data, 1, 1, c->cmd.enable);
		SET(data, 2, 2, c->hint.enable);
		SET(data, 3, 3, c->vint.enable);
		SET(data, 7, 7, m32x.io.hintVblank);
		SET(data, 8, 8, !md.cart.rom);  // 0: a cartridge is in (1 with a Mega CD's disc in its place)
		SET(data, 9, 9, m32x.io.adapterEnable);
		SET(data, 15, 15, m32x.vdp.framebufferAccess);
	}
	if (address == 0x4004) {
		SET(data, 0, 7, m32x.io.hperiod);
	}
	if (address == 0x4006) {
		SET(data, 0, 0, m32x.dreq.vram);
		SET(data, 1, 1, m32x.dreq.dma);
		SET(data, 2, 2, m32x.dreq.active);
		SET(data, 14, 14, dreqEmpty());
		SET(data, 15, 15, dreqFull());
	}
	if (address == 0x4008) {
		SET(data, 0, 7, m32x.dreq.source >> 16);
	}
	if (address == 0x400a) {
		data = (u16) m32x.dreq.source;
	}
	if (address == 0x400c) {
		SET(data, 0, 7, m32x.dreq.target >> 16);
	}
	if (address == 0x400e) {
		data = (u16) m32x.dreq.target;
	}
	if (address == 0x4010) {
		data = m32x.dreq.length;
	}
	if (address == 0x4012) {
		if (!dreqEmpty()) {
			data = m32x.dreq.fifo[m32x.dreq.fifoAt];
			m32x.dreq.fifoAt = (m32x.dreq.fifoAt + 1) & 7;
			m32x.dreq.fifoCount--;
		}
		m32x.shm.sh.dmac.dreq[0] = !dreqEmpty();
		m32x.shs.sh.dmac.dreq[0] = !dreqEmpty();
	}
	if (address >= 0x4020 && address <= 0x402f) {
		data = m32x.communication[address >> 1 & 7];
	}
	if (address == 0x4030) {
		SET(data, 0, 1, m32x.pwm.lmode);
		SET(data, 2, 3, m32x.pwm.rmode);
		SET(data, 4, 4, m32x.pwm.mono);
		SET(data, 7, 7, m32x.pwm.dreqIRQ);
		SET(data, 8, 11, m32x.pwm.timer);
	}
	if (address == 0x4032) {
		SET(data, 0, 11, m32x.pwm.cycle);
	}
	if (address == 0x4034) {
		SET(data, 0, 12, m32x.pwm.lfifoLatch);
		SET(data, 14, 14, pwmEmpty(&m32x.pwm.lfifo));
		SET(data, 15, 15, pwmFull(&m32x.pwm.lfifo));
	}
	if (address == 0x4036) {
		SET(data, 0, 12, m32x.pwm.rfifoLatch);
		SET(data, 14, 14, pwmEmpty(&m32x.pwm.rfifo));
		SET(data, 15, 15, pwmFull(&m32x.pwm.rfifo));
	}
	if (address == 0x4038) {
		SET(data, 0, 12, m32x.pwm.mfifoLatch);
		SET(data, 14, 14, pwmEmpty(&m32x.pwm.lfifo) && pwmEmpty(&m32x.pwm.rfifo));
		SET(data, 15, 15, pwmFull(&m32x.pwm.lfifo) || pwmFull(&m32x.pwm.rfifo));
	}
	if (address == 0x4100) {
		SET(data, 0, 1, m32x.vdp.mode);
		SET(data, 6, 6, m32x.vdp.lines);
		SET(data, 7, 7, m32x.vdp.priority);
		SET(data, 15, 15, md.region != MD_PAL);
	}
	if (address == 0x4102) {
		SET(data, 0, 0, m32x.vdp.dotshift);
	}
	if (address == 0x4104) {
		SET(data, 0, 7, m32x.vdp.autofillLength);
	}
	if (address == 0x4106) {
		data = m32x.vdp.autofillAddress;
	}
	if (address == 0x4108) {
		data = m32x.vdp.autofillData;
	}
	if (address == 0x410a) {
		SET(data, 0, 0, m32x.vdp.framebufferActive);
		SET(data, 1, 1, mdVdpRefreshing() || framebufferEngaged());
		SET(data, 13, 13, !paletteEngaged());
		SET(data, 14, 14, m32x.vdp.hblank);
		SET(data, 15, 15, m32x.vdp.vblank);
	}
	return data;
}

static u16 readInternalIO(struct M32xCpu* c, u32 address, u16 data) {
	struct SH2* S = &c->sh;
	step(c, 1);
	if (address >= 0x4200 && address <= 0x43ff) {
		if (!SH2_OBSERVE(S, m32x.vdp.framebufferAccess)) {
			return data;
		}
		stall(c, true);
		step(c, 4);
		return (u16) SH2_OBSERVE(S, m32x.vdp.cram[address >> 1 & 0xff]);
	}
	return (u16) SH2_OBSERVE(S, readInternalRegister(c, address, data));
}

static void writeInternalRegister(struct M32xCpu* c, unsigned upper, unsigned lower, u32 address, u16 data) {
	if (address == 0x4000) {
		if (lower) {
			c->pwm.enable = BIT(data, 0);
			c->cmd.enable = BIT(data, 1);
			c->hint.enable = BIT(data, 2);
			c->vint.enable = BIT(data, 3);
			m32x.io.hintVblank = BIT(data, 7);
		}
		if (upper) {
			m32x.vdp.framebufferAccess = BIT(data, 15);
		}
	}
	if (address == 0x4004 && lower) {
		m32x.io.hperiod = (u8) data;
		m32x.io.hcounter = 0;
	}
	// The interrupts' clears.
	if (address == 0x4014) {
		c->vres.active = 0;
	}
	if (address == 0x4016) {
		c->vint.active = 0;
	}
	if (address == 0x4018) {
		c->hint.active = 0;
	}
	if (address == 0x401a) {
		c->cmd.active = 0;
	}
	if (address == 0x401c) {
		c->pwm.active = 0;
	}
	if (address >= 0x4020 && address <= 0x402f) {
		u16* word = &m32x.communication[address >> 1 & 7];
		if (upper) {
			*word = (u16) ((*word & 0x00ff) | (data & 0xff00));
		}
		if (lower) {
			*word = (u16) ((*word & 0xff00) | (data & 0x00ff));
		}
	}
	if (address == 0x4030) {
		if (lower) {
			m32x.pwm.lmode = BITS(data, 0, 1);
			m32x.pwm.rmode = BITS(data, 2, 3);
			m32x.pwm.mono = BIT(data, 4);
			m32x.pwm.dreqIRQ = BIT(data, 7);
			if (!m32x.pwm.dreqIRQ) {
				m32x.shm.sh.dmac.dreq[1] = 0;
				m32x.shs.sh.dmac.dreq[1] = 0;
			}
		}
		if (upper) {
			m32x.pwm.timer = BITS(data, 8, 11);
			m32x.pwm.periods = 0;
		}
	}
	if (address == 0x4032) {
		if (lower) {
			m32x.pwm.cycle = (u16) ((m32x.pwm.cycle & 0xf00) | (data & 0x0ff));
		}
		if (upper) {
			m32x.pwm.cycle = (u16) ((m32x.pwm.cycle & 0x0ff) | (data & 0xf00));
		}
	}
	if (address == 0x4034) {
		if (upper) {
			m32x.pwm.lfifoLatch = (u16) ((m32x.pwm.lfifoLatch & ~0xf00) | (data & 0xf00));
		}
		if (lower) {
			m32x.pwm.lfifoLatch = (u16) ((m32x.pwm.lfifoLatch & 0xff00) | (data & 0xff));
			pwmWrite(&m32x.pwm.lfifo, m32x.pwm.lfifoLatch);
		}
	}
	if (address == 0x4036) {
		if (upper) {
			m32x.pwm.rfifoLatch = (u16) ((m32x.pwm.rfifoLatch & ~0xf00) | (data & 0xf00));
		}
		if (lower) {
			m32x.pwm.rfifoLatch = (u16) ((m32x.pwm.rfifoLatch & 0xff00) | (data & 0xff));
			pwmWrite(&m32x.pwm.rfifo, m32x.pwm.rfifoLatch);
		}
	}
	if (address == 0x4038) {
		if (upper) {
			m32x.pwm.mfifoLatch = (u16) ((m32x.pwm.mfifoLatch & ~0xf00) | (data & 0xf00));
		}
		if (lower) {
			m32x.pwm.mfifoLatch = (u16) ((m32x.pwm.mfifoLatch & 0xff00) | (data & 0xff));
			pwmWrite(&m32x.pwm.lfifo, m32x.pwm.mfifoLatch);
			pwmWrite(&m32x.pwm.rfifo, m32x.pwm.mfifoLatch);
		}
	}
	// The video registers are the SH-2s' only while they have the frame buffer.
	if (address >= 0x4100 && address <= 0x410a && !m32x.vdp.framebufferAccess) {
		return;
	}
	if (address == 0x4100 && lower) {
		m32x.vdp.mode = BITS(data, 0, 1);
		m32x.vdp.lines = BIT(data, 6);
		m32x.vdp.priority = BIT(data, 7);
	}
	if (address == 0x4102 && lower) {
		m32x.vdp.dotshift = BIT(data, 0);
	}
	if (address == 0x4104 && lower) {
		m32x.vdp.autofillLength = (u8) data;
	}
	if (address == 0x4106) {
		if (upper) {
			m32x.vdp.autofillAddress = (u16) ((m32x.vdp.autofillAddress & 0x00ff) | (data & 0xff00));
		}
		if (lower) {
			m32x.vdp.autofillAddress = (u16) ((m32x.vdp.autofillAddress & 0xff00) | (data & 0x00ff));
		}
	}
	if (address == 0x4108) {
		if (upper) {
			m32x.vdp.autofillData = (u16) ((m32x.vdp.autofillData & 0x00ff) | (data & 0xff00));
		}
		if (lower) {
			m32x.vdp.autofillData = (u16) ((m32x.vdp.autofillData & 0xff00) | (data & 0x00ff));
		}
		fill();
	}
	if (address == 0x410a && lower) {
		selectFramebuffer(BIT(data, 0));
	}
}

static void writePalette(unsigned upper, unsigned lower, u32 address, u16 data) {
	u16* word = &m32x.vdp.cram[address >> 1 & 0xff];
	if (upper) {
		*word = (u16) ((*word & 0x00ff) | (data & 0xff00));
	}
	if (lower) {
		*word = (u16) ((*word & 0xff00) | (data & 0x00ff));
	}
}

static void writeInternalIO(struct M32xCpu* c, unsigned upper, unsigned lower, u32 address, u16 data) {
	struct SH2* S = &c->sh;
	step(c, 1);
	if (address >= 0x4200 && address <= 0x43ff) {
		if (!SH2_OBSERVE(S, m32x.vdp.framebufferAccess)) {
			return;
		}
		stall(c, true);
		step(c, 4);
		SH2_ONCE(S, writePalette(upper, lower, address, data));
		return;
	}
	SH2_ONCE(S, writeInternalRegister(c, upper, lower, address, data));
}

// The SH-2s' bus.

static inline __attribute__((always_inline)) void writeFramebuffer(unsigned upper, unsigned lower, u32 address, u16 data, bool overwrite) {
	u16* word = &m32x.vdp.dram[m32x.vdp.bbram + (address >> 1 & 0xffff)];
	// (In the overwrite image a zero byte leaves what is there.)
	if (upper && (!overwrite || data >> 8)) {
		*word = (u16) ((*word & 0x00ff) | (data & 0xff00));
	}
	if (lower && (!overwrite || data & 0xff)) {
		*word = (u16) ((*word & 0xff00) | (data & 0x00ff));
	}
}

u32 m32xSdramWrites[1024];
u16 m32xSdramCode[1024];

static inline __attribute__((always_inline)) void writeSdram(unsigned upper, unsigned lower, u32 address, u16 data) {
	u16* word = &m32x.sdram[address >> 1 & 0x1ffff];
	m32xSdramWrites[address >> 8 & 1023]++;
	if (m32xSdramCode[address >> 8 & 1023] >> (address >> 4 & 15) & 1) {
		m32xSdramCodeWritten(address);
	}
	if (upper) {
		*word = (u16) ((*word & 0x00ff) | (data & 0xff00));
	}
	if (lower) {
		*word = (u16) ((*word & 0xff00) | (data & 0x00ff));
	}
}

// Balanced and Fast: a word a poll reads, so that only the other CPU's writes to it end its wait (see wake).
static inline void pollRead(struct M32xCpu* c, u32 address) {
	if (c->pollReadCount < 9) {
		u32 word = address >> 1;
		u32 k = 0;
		while (k < c->pollReadCount && c->pollReads[k] != word) {
			k++;
		}
		if (k == c->pollReadCount) {
			if (k < 8) {
				c->pollReads[k] = word;
			}
			c->pollReadCount++;
		}
	}
}

static u16 readInternal(struct M32xCpu* c, unsigned upper, unsigned lower, u32 address) {
	struct SH2* S = &c->sh;
	// (The VDP's status changes only at the 68000's line events, which wake a parked poll, and in Balanced and
	// Fast when a fill counting down ends, which a parked poll of it is held short of: see park. The H count
	// changes only by an SH-2's write, which wakes it: Chaotix's slave waits on a command byte there. The
	// PWM's queues change at its writes and as it takes samples, which wake a poll of them: pwmRunTo.)
	bool pwm = address >= 0x4034 && address <= 0x4038;
	bool polled = arq_genMode != MODE_EXACT && (address == 0x410a || address == 0x4004 || pwm);
	c->pollPwm |= pwm;
	if (address > 0x3fff && (address < 0x4020 || address > 0x402f) && (address < 0x06000000 || address > 0x0603ffff)
	    && (address != 0x410a || m32x.vdp.framebufferWait) && !polled) {
		c->touches++;
	} else if (arq_genMode != MODE_EXACT && address > 0x3fff) {
		pollRead(c, address);
	}
	if (address <= 0x00003fff) {
		step(c, 1);
		return c->boot[address >> 1 & c->bootMask];
	}
	if (address >= 0x00004000 && address <= 0x000043ff) {
		return readInternalIO(c, address, 0);
	}
	if (address >= 0x02000000 && address <= 0x03ffffff) {
		stall(c, false);
		step(c, 6);
		return (u16) SH2_OBSERVE(S, mdCartStandardRead(upper, lower, address & 0xffffff, 0));
	}
	if (address >= 0x04000000 && address <= 0x05ffffff) {
		if (SH2_OBSERVE(S, !m32x.vdp.framebufferAccess || framebufferEngaged())) {
			return 0;
		}
		step(c, 5);
		return (u16) SH2_OBSERVE(S, m32x.vdp.dram[m32x.vdp.bbram + (address >> 1 & 0xffff)]);
	}
	if (address >= 0x06000000 && address <= 0x0603ffff) {
		return (u16) SH2_OBSERVE(S, m32x.sdram[address >> 1 & 0x1ffff]);
	}
	return 0;
}

static bool quietWrite;  // (see sdramSame)

static void writeInternal(struct M32xCpu* c, unsigned upper, unsigned lower, u32 address, u16 data) {
	struct SH2* S = &c->sh;
	if (!quietWrite) {
		c->touches++;
		wakeAt(c == &m32x.shm ? &m32x.shs : &m32x.shm, c->thread.clock, address, false);
	}
	if (address >= 0x00004000 && address <= 0x000043ff) {
		writeInternalIO(c, upper, lower, address, data);
		return;
	}
	if (address >= 0x04000000 && address <= 0x05ffffff) {
		address &= 0x0403ffff;
		bool overwrite = address >= 0x04020000;
		if (SH2_OBSERVE(S, !m32x.vdp.framebufferAccess || framebufferEngaged())) {
			return;
		}
		if (!overwrite && !data && (!upper || !lower)) {
			return;  // a zero byte doesn't go through
		}
		step(c, 4);
		SH2_ONCE(S, writeFramebuffer(upper, lower, address, data, overwrite));
		return;
	}
	if (address >= 0x06000000 && address <= 0x0603ffff) {
		SH2_ONCE(S, writeSdram(upper, lower, address, data));
	}
}

static u32 busReadByte(struct M32xCpu* c, u32 address) {
	if (address & 1) {
		return readInternal(c, 0, 1, address & ~1u) & 0xff;
	}
	return readInternal(c, 1, 0, address & ~1u) >> 8;
}

static u32 busReadWord(struct M32xCpu* c, u32 address) {
	return readInternal(c, 1, 1, address & ~1u);
}

static u32 busReadLong(struct M32xCpu* c, u32 address) {
	u32 data = (u32) readInternal(c, 1, 1, (address & ~3u) | 0) << 16;
	return data | readInternal(c, 1, 1, (address & ~3u) | 2);
}

// Balanced and Fast: whether a write leaves SDRAM as it was (a stack pushed again with what it held, as a
// poll that calls a function does each turn). Nothing another part or a poll could see changes, so it isn't
// counted (see pollSkip) and doesn't wake the other CPU's wait. (The writer's cache, if it held older
// data, is brought to SDRAM's, which it would be by the next such write anyway.)
static bool sdramSame(struct M32xCpu* c, u32 address, u32 data, unsigned bytes) {
	if (arq_genMode == MODE_EXACT || address < 0x06000000 || address > 0x0603ffff) {
		return false;
	}
	const u16* word = &m32x.sdram[address >> 1 & 0x1ffff];
	bool same = bytes == 4 ? word[0] == (u16) (data >> 16) && word[1] == (u16) data
	            : bytes == 2 ? *word == (u16) data
	                         : (u8) (address & 1 ? *word : *word >> 8) == (u8) data;
	if (same) {
		c->sh.accesses--;  // (shWrite counted it)
		quietWrite = true;
	}
	return same;
}

static void busWriteByte(struct M32xCpu* c, u32 address, u32 data) {
	sdramSame(c, address, data, 1);
	writeInternal(c, !(address & 1), address & 1, address & ~1u, (u16) (data << 8 | (u8) data));
	quietWrite = false;
}

static void busWriteWord(struct M32xCpu* c, u32 address, u32 data) {
	sdramSame(c, address & ~1u, data, 2);
	writeInternal(c, 1, 1, address & ~1u, (u16) data);
	quietWrite = false;
}

static void busWriteLong(struct M32xCpu* c, u32 address, u32 data) {
	sdramSame(c, address & ~3u, data, 4);
	writeInternal(c, 1, 1, (address & ~3u) | 0, (u16) (data >> 16));
	writeInternal(c, 1, 1, (address & ~3u) | 2, (u16) data);
	quietWrite = false;
}

// The 32X's own interrupt asking now: 1 VRES, 2 VINT, 3 HINT, 4 CMD, 5 PWM.
static unsigned irqPending(const struct M32xCpu* c) {
	u32 mask = c->sh.regs.SR.I;
	if (c->vres.active && c->vres.enable) {
		return 1;
	}
	if (c->vint.active && c->vint.enable && mask < 12) {
		return 2;
	}
	if (c->hint.active && c->hint.enable && mask < 10) {
		return 3;
	}
	if (c->cmd.active && c->cmd.enable && mask < 8) {
		return 4;
	}
	if (c->pwm.active && c->pwm.enable && mask < 6) {
		return 5;
	}
	return 0;
}

// A unit: an interrupt taken, or an instruction with the built-in peripherals' turn after it.
static void unit(struct M32xCpu* c) {
	struct SH2* S = &c->sh;
	if (!SH2_OBSERVE(S, m32x.io.adapterReset)) {
		step(c, 1000);
		return;
	}
	if (!S->regs.ID) {
		static const u8 levels[] = { 0, 14, 12, 10, 8, 6 }, vectors[] = { 0, 71, 70, 69, 68, 67 };
		unsigned irq = (unsigned) SH2_OBSERVE(S, irqPending(c));
		if (irq && S->regs.PPM == SH2_BRANCH_STEP) {
			if (irq == 1) {
				SH2_ONCE(S, c->vres.active = 0);
			}
			S->regs.ET = 1;
			shInterrupt(S, levels[irq], vectors[irq]);
			return;
		}
	}
	shInstruction(S);
	shIntcRun(S);
	shDmacRun(S);
	SH2_ONCE(S, S->dmac.dreq[1] = 0);
}

static u8 kinds[65536];

// The rest of a lean unit after its clock.
static inline void leanFinish(struct SH2* S, unsigned way, u16 opcode) {
	u32 entry = (S->regs.PC - 4) >> 4 & 63;
	S->regs.ID = 0;
	S->cache.lrus[entry] = S->cache.lruUpdate[way][S->cache.lrus[entry]];
	shExecute(S, opcode);
	shNextPC(S);
	S->dmac.dreq[1] = 0;
}

// Whether the timers' next clock, if they count in it, gives them no interrupt to ask for: what shFrtRun
// and shWdtRun would find for a single count.
static inline bool timersQuiet(const struct SH2* S) {
	static const u8 frtShifts[4] = { 3, 5, 7, 0 }, wdtShifts[8] = { 1, 6, 7, 8, 9, 10, 12, 13 };
	u32 counts = (S->frt.counter + 1) >> frtShifts[S->frt.tcr.cks];
	if (counts > 1) {
		return false;
	}
	if (counts) {
		u32 next = (u32) S->frt.frc + 1;
		if ((S->frt.tier.ovie & (S->frt.ftcsr.ovf | (next == 0x10000))) | (S->frt.tier.ociae & (S->frt.ftcsr.ocfa | (S->frt.ocra == next)))
		    | (S->frt.tier.ocibe & (S->frt.ftcsr.ocfb | (S->frt.ocrb == next)))) {
			return false;
		}
	}
	if (S->wdt.wtcsr.tme && !S->wdt.wtcsr.wtit) {
		counts = (S->wdt.counter + 1) >> wdtShifts[S->wdt.wtcsr.cks];
		if (counts > 1 || (counts && S->wdt.wtcnt == 0xff)) {
			return false;
		}
	}
	return true;
}

// How many clocks can pass before one leads to a handover, or the timers count to anything more than
// their counts (a flag, an interrupt or a cleared counter, as shFrtRun and shWdtRun have it).
// (frt false: the free-running timer left out.)
static inline u32 timerBudget(const struct M32xCpu* c, u32 budget, bool frt) {
	static const u8 frtShifts[4] = { 3, 5, 7, 0 }, wdtShifts[8] = { 1, 6, 7, 8, 9, 10, 12, 13 };
	const struct SH2* S = &c->sh;
	i64 clocks;
	if (!frt) {
		goto wdt;
	}
	u32 frc = S->frt.frc, counts = 0x10000 - frc; // the counts before the next one that does more
	if ((S->frt.tier.ovie & S->frt.ftcsr.ovf) | (S->frt.tier.ociae & S->frt.ftcsr.ocfa) | (S->frt.tier.ocibe & S->frt.ftcsr.ocfb)
	    | (S->frt.ftcsr.cclra & S->frt.ftcsr.ocfa)) {
		counts = 1;
	}
	if (S->frt.ocra > frc && S->frt.ocra - frc < counts) {
		counts = S->frt.ocra - frc;
	}
	if (S->frt.ocrb > frc && S->frt.ocrb - frc < counts) {
		counts = S->frt.ocrb - frc;
	}
	// (a counter may be past a count if the rate was changed)
	clocks = ((i64) counts << frtShifts[S->frt.tcr.cks]) - S->frt.counter - 1;
	budget = clocks < budget ? (clocks > 0 ? (u32) clocks : 0) : budget;
wdt:
	if (S->wdt.wtcsr.tme && !S->wdt.wtcsr.wtit) {
		clocks = ((i64) (0x100 - S->wdt.wtcnt) << wdtShifts[S->wdt.wtcsr.cks]) - S->wdt.counter - 1;
		budget = clocks < budget ? (clocks > 0 ? (u32) clocks : 0) : budget;
	}
	return budget;
}

static inline u32 leanBudget(const struct M32xCpu* c) {
	if (arq_genMode != MODE_EXACT) {
		// (Fast: up to the 68000's clock, at which it hands back: see fastHandover)
		u64 m68k = md.cpuThread.clock > c->thread.clock ? shClocks(c, md.cpuThread.clock - c->thread.clock) : 0;
		u32 sync = c->cyclesUntilSh2Sync > 1 ? (u32) c->cyclesUntilSh2Sync - 1 : 0;
		return timerBudget(c, m68k < sync ? (u32) m68k : sync, true);
	}
	i32 sync = c->cyclesUntilSh2Sync < c->cyclesUntilM68kSync ? c->cyclesUntilSh2Sync : c->cyclesUntilM68kSync;
	return timerBudget(c, sync > 1 ? (u32) sync - 1 : 0, true);
}

// Fast: a wait that turns every per clocks with nothing changing, parked: on in whole turns, short of its
// timers' events and about a frame at most, then over to the part behind. Anything that could end the wait
// (wake: the other one's writes, the 68000's to the 32X, an interrupt asked for) puts it back to its first
// turn after. False if no turn fits.
static inline u64 pwmNextInterrupt(void);

static bool park(struct M32xCpu* c, u32 per, u32 turns, u32 reg, bool poll) {
	struct SH2* S = &c->sh;
	// (Only the timers' interrupts end the wait: their counts and flags aren't looked at in it.)
	u32 limit = timerBudget(c, 1 << 19, S->frt.tier.ovie | S->frt.tier.ociae | S->frt.tier.ocibe);
	if (arq_genMode != MODE_EXACT) {
		// (Balanced and Fast bring the PWM up only now and then: it is brought up to this CPU when its next
		// interrupt is due, which then ends the wait, and else the wait goes no further than that interrupt)
		u64 pwm = pwmNextInterrupt();
		if (pwm != ~0ull && pwm <= c->thread.clock && m32x.pwm.thread.clock <= c->thread.clock) {
			pwmRunTo(c->thread.clock);
			if (irqPending(c)) {
				return false;
			}
			pwm = pwmNextInterrupt();
		}
		if (pwm != ~0ull && pwm > c->thread.clock) {
			u64 until = shClocks(c, pwm - c->thread.clock) + 1;
			limit = until < limit ? (u32) until : limit;
		}
	}
	if (poll && m32x.vdp.framebufferWait > 0) {
		// (A fill counting down ends in its own time, not at a write: a poll of the VDP's status is parked up
		// to the turn that sees it end.)
		bool status = c->pollReadCount > 8;
		for (u32 k = 0; k < c->pollReadCount && k < 8; k++) {
			status |= c->pollReads[k] == 0x410a >> 1;
		}
		if (status) {
			u32 end = (u32) m32x.vdp.framebufferWait + per - 1;
			limit = end < limit ? end : limit;
		}
	}
	u32 fit = limit / per;
	u32 clocks = (turns < fit ? turns : fit) * per;
	if (!clocks) {
		return false;
	}
	c->parked = true;
	c->parkPer = per;
	c->parkTurns = clocks / per;
	c->parkReg = reg;
	// (a poll's reads, from its last turn; a countdown or a wait for an interrupt reads nothing, so no write
	// ends it: only an interrupt, whose wake is always)
	c->parkReadCount = poll ? c->pollReadCount : 0;
	c->parkPwm = poll && c->pollPwm;
	memcpy(c->parkReads, c->pollReads, sizeof(c->parkReads));
	c->parkCounts = poll && c->pollCountStep && c->pollWrites;
	if (c->parkCounts) {
		c->parkCountAt = c->pollCountAt, c->parkCountSize = c->pollCountSize;
		c->parkCountData = c->pollCountData, c->parkCountStep = c->pollCountStep;
		parkCountTo(c, c->parkTurns);  // (as all its turns leave it: see wake)
	}
	if (reg < 16) {
		c->parkCount = S->regs.R[reg];
		S->regs.R[reg] -= clocks / per;
	}
	c->parkClock = c->thread.clock;
	c->parkSh2Sync = c->cyclesUntilSh2Sync;
	c->parkFrt = S->frt;
	c->parkWdt = S->wdt;
	advance(c, clocks);
	c->cyclesUntilSh2Sync = 0;
	return true;
}

// A poll that counts its turns: its word as the turns parked over so far leave it, written as its own
// write would be (through its cache), without waking anything.
static void parkCountTo(struct M32xCpu* c, u32 turns) {
	u32 size = c->parkCountSize, at = c->parkCountAt;
	u32 data = c->parkCountData + turns * c->parkCountStep;
	data &= size == SH2_BYTE ? 0xffu : size == SH2_WORD ? 0xffffu : ~0u;
	if (at >> 29 == SH2_AREA_CACHED) {
		shCacheWrite(&c->sh, size, at, data);
	}
	at &= 0x1fffffff;
	if (size == SH2_BYTE) {
		writeSdram(!(at & 1), at & 1, at & ~1u, (u16) (data << 8 | data));
	} else if (size == SH2_WORD) {
		writeSdram(1, 1, at & ~1u, (u16) data);
	} else {
		writeSdram(1, 1, (at & ~3u) | 0, (u16) (data >> 16));
		writeSdram(1, 1, (at & ~3u) | 2, (u16) data);
	}
}

// Something at clock t that could end a parked CPU's wait.
static void wake(struct M32xCpu* c, u64 t) {
	if (!c->parked) {
		return;
	}
	c->parked = false;
	if (c->thread.clock <= t) {
		return;
	}
	u64 per = (u64) c->parkPer * c->thread.scalar;
	u64 turns = t > c->parkClock ? (t - c->parkClock + per - 1) / per : 0;
	if (turns >= c->parkTurns) {
		return;  // (after the turns parked over)
	}
	c->thread.clock = c->parkClock;
	c->cyclesUntilSh2Sync = c->parkSh2Sync;
	c->sh.frt = c->parkFrt;
	c->sh.wdt = c->parkWdt;
	if (c->parkReg < 16) {
		c->sh.regs.R[c->parkReg] = c->parkCount - (u32) turns;
	}
	if (c->parkCounts) {
		parkCountTo(c, (u32) turns);
	}
	advance(c, (u32) turns * c->parkPer);
}

// A change at clock t to a word of the bus (the other CPU's write, the VDP's status): it ends a parked poll
// only if the poll reads it, or always. (A poll sees SDRAM it has cached as its cache holds it, which the
// other's write doesn't change.)
static void wakeAt(struct M32xCpu* c, u64 t, u32 address, bool always) {
	if (c->parked && !always && c->parkReadCount <= 8) {
		u32 word = address >> 1;
		bool read = false;
		for (u32 k = 0; k < c->parkReadCount; k++) {
			read |= c->parkReads[k] == word;
		}
		if (!read) {
			return;
		}
	}
	wake(c, t);
}

static void wakeBoth(u64 t) {
	wake(&m32x.shm, t);
	wake(&m32x.shs, t);
}

void m32xClocksReduced(u64 reduce) {
	struct M32xCpu* const cpus[] = { &m32x.shm, &m32x.shs };
	for (int n = 0; n < 2; n++) {
		struct M32xCpu* c = cpus[n];
		u64 per = (u64) c->parkPer * c->thread.scalar;
		u64 turns = c->parked && c->parkClock < reduce ? (reduce - c->parkClock + per - 1) / per : 0;
		if (turns >= c->parkTurns) {
			c->parked = false;  // (the frame began after the turns parked over)
		} else if (turns) {
			// Still parked: from its first turn in the new frame instead.
			struct SH2* S = &c->sh;
			c->parkTurns -= (u32) turns;
			u32 clocks = (u32) turns * c->parkPer;
			struct FRT frt = S->frt;
			struct WDT wdt = S->wdt;
			S->frt = c->parkFrt;
			S->wdt = c->parkWdt;
			shFrtRun(S, clocks);
			shWdtRun(S, clocks);
			c->parkFrt = S->frt;
			c->parkWdt = S->wdt;
			S->frt = frt;
			S->wdt = wdt;
			c->parkClock += turns * per;
			c->parkCount -= (u32) turns;
			c->parkCountData += (u32) turns * c->parkCountStep;
			c->parkSh2Sync -= (i32) clocks;
		}
		c->parkClock = c->parkClock >= reduce ? c->parkClock - reduce : 0;
		if (c->pollClock < reduce) {
			c->pollLeft = 0;
		}
		c->pollClock = c->pollClock >= reduce ? c->pollClock - reduce : 0;
	}
}

// Whether the rest of a lean unit after its clock would be lean still: nothing for the exception handler,
// the interrupt controller or the DMA controller.
static inline bool leanResumable(const struct SH2* S) {
	return !S->exceptions && !shDmacReady(S, 0) && !shDmacReady(S, 1)
	       && !(S->frt.pendingOutputIRQ | S->dmac.pendingIRQ | S->wdt.pendingIRQ | S->sci.pendingTransmitEmptyIRQ | S->sci.pendingReceiveFullIRQ);
}

// A countdown loop about to branch back (at its bf or bf/s, T clear): "dt Rn; bf" after nops, or
// "tst Rn,Rn; bf/s; add #-1,Rn", all in one cache line. Each turn (per clocks, one an instruction) only
// counts Rn down by one: turns that leave it above zero can be done at once.
static bool countdown(const struct SH2* S, const union SH2CacheLine* l, u32 address, u16 opcode, u32* n, u32* per) {
	if (S->regs.SR.T || !(opcode & 0x80) || m32x.trace) {
		return false;
	}
	u32 head = address + 4 + (u32) (i32) (s8) opcode * 2;
	if ((head & ~15u) != (address & ~15u)) {
		return false;
	}
	*per = (address - head) / 2 + 1;
	if ((opcode >> 8) == 0x8b) {
		u16 dt = (u16) shLineRead(l, SH2_WORD, address - 2);
		if (head == address || (dt & 0xf0ff) != 0x4010) {
			return false;
		}
		for (u32 a = head; a < address - 2; a += 2) {
			if (shLineRead(l, SH2_WORD, a) != 0x0009) {
				return false;
			}
		}
		*n = dt >> 8 & 15;
		return true;
	}
	u16 tst = (u16) shLineRead(l, SH2_WORD, head);
	if (head + 2 != address || ((address + 2) & 15) == 0 || (tst & 0xf00f) != 0x2008 || (tst >> 4 & 15) != (tst >> 8 & 15)) {
		return false;
	}
	*n = tst >> 8 & 15;
	*per = 3;
	return shLineRead(l, SH2_WORD, address + 2) == (0x70ff | *n << 8);
}

// Waiting on an interrupt: "bra" to itself and a nop.
static bool braToItself(const union SH2CacheLine* l, u32 address, u16 opcode) {
	return opcode == 0xaffe && (address & 15) != 14 && !m32x.trace && shLineRead(l, SH2_WORD, address + 2) == 0x0009;
}

static int leanRun(struct M32xCpu* c);

// The other SH-2 (o), stopped in a lean unit's clock to let this one (c) catch up, now behind it: run
// here while c waits in its own clock step, for as long as it does only lean units, which nothing outside
// it sees. That is what switching to it would come to, without the switch. True when it hands back to
// c; false when it comes to more than lean units (it stops where it would have, and is run as itself).
static bool catchUp(struct M32xCpu* o, struct M32xCpu* c) {
	struct SH2* S = &o->sh;
	if (o->waiting != &c->thread || !o->running || !o->leanStep || !leanResumable(S)) {
		return false;
	}
	o->waiting = NULL;
	o->nested = true;
	u32 address = S->regs.PC - 4;
	int way = shCachePeek(S, address);
	u16 opcode = (u16) shLineRead(&S->cache.lines[(u32) way << 6 | (address >> 4 & 63)], SH2_WORD, address);
	int r = stepTry(o, 1);
	if (!r) {
		o->leanStep = false;
		o->running = false;
		leanFinish(S, (unsigned) way, opcode);
		r = leanRun(o);
	}
	o->nested = false;
	return r == STEP_TO_OTHER;
}

// Units that can't stop partway, done without the log, for as long as they come: instructions from the
// cache that touch only the registers, in clocks that lead to no handover, with no interrupt to take
// before them and nothing for the interrupt or DMA controllers to do after them. What else a unit looks
// at can't change while only these run. It comes to a unit that isn't lean (STEP_DONE), or, when it is
// run by the other SH-2 (nested), to a handover.
static int leanRun(struct M32xCpu* c) {
	struct SH2* S = &c->sh;
	if (!m32x.io.adapterReset || !leanResumable(S)) {
		return STEP_DONE;
	}
	u32 line = 1; // the cache line found last, and its way
	int way = -1;
	u32 mask = 16; // the interrupt mask irq was found for
	unsigned irq = 0;
	while (true) {
		// As many as the budget allows, with their clocks and the timers' counts all at once after.
		u32 budget = leanBudget(c), used = 0;
		for (; used < budget; ++used) {
			if (!S->regs.ID && S->regs.PPM == SH2_BRANCH_STEP) {
				if (S->regs.SR.I != mask) {
					mask = S->regs.SR.I;
					irq = irqPending(c);
				}
				if (irq) {
					break;
				}
			}
			u32 address = S->regs.PC - 4;
			if ((address & ~15u) != line) {
				way = address >> 29 == SH2_AREA_CACHED ? shCachePeek(S, address) : -1;
				if (way < 0) {
					break;
				}
				line = address & ~15u;
			}
			u16 opcode = (u16) shLineRead(&S->cache.lines[(u32) way << 6 | (address >> 4 & 63)], SH2_WORD, address);
			if (kinds[opcode] != SH2_KIND_REGISTERS && (kinds[opcode] != SH2_KIND_REGISTERS_OUTSIDE_SLOT || S->regs.PPM != SH2_BRANCH_STEP)) {
				break;
			}
			if (m32x.trace) {
				m32x.trace(c == &m32x.shs, S->regs.PC, S->regs.R[0] ^ S->regs.R[15] ^ S->regs.PR);
			}
			if ((opcode & 0xfb00) == 0x8b00 || opcode == 0xaffe) {
				const union SH2CacheLine* l = &S->cache.lines[(u32) way << 6 | (address >> 4 & 63)];
				u32 n = 16, per = 2;
				if (opcode == 0xaffe ? braToItself(l, address, opcode) : countdown(S, l, address, opcode, &n, &per)) {
					u32 turns = n < 16 ? S->regs.R[n] - 1 : ~0u;
					if (arq_genMode != MODE_EXACT && !c->nested && turns) {
						// (Fast: parked instead, on past the others)
						advance(c, used);
						used = 0;
						if (park(c, per, turns, n, false)) {
							return STEP_DONE;
						}
						budget = leanBudget(c);
						if (!budget) {
							return STEP_DONE;
						}
					}
					u32 fit = (budget - used - 1) / per;
					turns = turns < fit ? turns : fit;
					if (n < 16) {
						S->regs.R[n] -= turns;
					}
					used += turns * per;
				}
			}
			leanFinish(S, (unsigned) way, opcode);
		}
		if (used) {
			advance(c, used);
		}
		if (used < budget || (arq_genMode != MODE_EXACT && !budget)) {
			return STEP_DONE;
		}
		if (arq_genMode != MODE_EXACT) {
			continue;
		}
		// Then one at a time, the timers counting or a handover coming in its clock.
		if (!S->regs.ID && S->regs.PPM == SH2_BRANCH_STEP) {
			if (S->regs.SR.I != mask) {
				mask = S->regs.SR.I;
				irq = irqPending(c);
			}
			if (irq) {
				return STEP_DONE;
			}
		}
		if (!timersQuiet(S)) {
			return STEP_DONE;
		}
		u32 address = S->regs.PC - 4;
		if ((address & ~15u) != line) {
			way = address >> 29 == SH2_AREA_CACHED ? shCachePeek(S, address) : -1;
			if (way < 0) {
				return STEP_DONE;
			}
			line = address & ~15u;
		}
		u32 entry = address >> 4 & 63;
		u16 opcode = (u16) shLineRead(&S->cache.lines[(u32) way << 6 | entry], SH2_WORD, address);
		if (kinds[opcode] != SH2_KIND_REGISTERS && (kinds[opcode] != SH2_KIND_REGISTERS_OUTSIDE_SLOT || S->regs.PPM != SH2_BRANCH_STEP)) {
			return STEP_DONE;
		}
		if (m32x.trace) {
			m32x.trace(c == &m32x.shs, S->regs.PC, S->regs.R[0] ^ S->regs.R[15] ^ S->regs.PR);
		}
		if (c->cyclesUntilSh2Sync > 1 && c->cyclesUntilM68kSync > 1) {
			advance(c, 1);
		} else if (arq_genMode != MODE_EXACT) {
			return STEP_DONE;  // the handover, between units (run)
		} else {
			// A handover may come of the clock: the unit as run would leave it, with what it looked at.
			c->start = S->regs;
			c->startExceptions = S->exceptions;
			c->running = true;
			c->at = 0;
			logged(c, 1);
			if (!S->regs.ID) {
				logged(c, irqPending(c));
			}
			c->leanStep = true;
			int r = stepTry(c, 1);
			if (r) {
				if (c->nested) {
					return r;
				}
				YIELD_JUMP(c->yield);
			}
			c->leanStep = false;
			c->running = false;
		}
		leanFinish(S, (unsigned) way, opcode);
	}
}

// Fast: the handovers stepTry would have made in the unit's clocks, made after it, where nothing is left
// to run again.
static void fastHandover(struct M32xCpu* c) {
	// The 68000 first, as soon as it is passed: running on ahead of it, the SH-2s see its writes late (and
	// handing over to each other first, two of them could go on ahead of it for ever).
	if (md.cpuThread.clock < c->thread.clock) {
		c->waiting = &md.cpuThread;
		c->touches++;
		YIELD_JUMP(c->yield);
	}
	if (c->cyclesUntilSh2Sync <= 0) {
		c->cyclesUntilSh2Sync = 1024;
		struct M32xCpu* other = c == &m32x.shm ? &m32x.shs : &m32x.shm;
		if (other->thread.clock < c->thread.clock && !other->parked) {  // (a parked one waits for the 68000)
			c->waiting = &other->thread;
			c->handedOver = true;
			c->touches++;  // (what it polls may change meanwhile)
			YIELD_JUMP(c->yield);
		}
	}
	c->parked = false;  // (it runs on: what it parked over is done)
}

// Fast: whether nothing between units has work for the CPU, so a block can run or a poll be parked.
// (As leanResumable, but a DMA channel armed for a request that hasn't come, which moves nothing, doesn't
// count: the request comes between runs, from the PWM, whose next one ends a run or a wait, or the 68000,
// which wakes a wait.)
static bool fastResumable(const struct SH2* S) {
	return !S->exceptions && shDmacReady(S, 0) != 1 && shDmacReady(S, 1) != 1
	       && !(S->frt.pendingOutputIRQ | S->dmac.pendingIRQ | S->wdt.pendingIRQ | S->sci.pendingTransmitEmptyIRQ | S->sci.pendingReceiveFullIRQ);
}

// Whether two register files are alike (inline: a call of memcmp costs more than the compare).
static inline bool sameRegisters(const struct SH2Registers* a, const struct SH2Registers* b) {
	_Static_assert(sizeof(*a) % 8 == 0, "registers in words of 8 bytes");
	u64 differ = 0;
	for (size_t n = 0; n < sizeof(*a); n += 8) {
		u64 x, y;
		memcpy(&x, (const u8*) a + n, 8);
		memcpy(&y, (const u8*) b + n, 8);
		differ |= x ^ y;
	}
	return !differ;
}

// Fast: a poll of what only another part can change (the comm registers, SDRAM, the cache) reads the same
// until another part runs. A CPU back at a unit within 16 of it with the same registers, no other bus
// access or handover in between and nothing to take is in such a loop: it is parked, or hands over now to
// the part behind it.
static void pollSkip(struct M32xCpu* c) {
	struct SH2* S = &c->sh;
	if (S->regs.PC != c->pollHead) {
		if (c->pollLeft && --c->pollLeft) {
			return;
		}
	} else if (c->pollLeft && !m32x.trace && sameRegisters(&S->regs, &c->pollRegs) && fastResumable(S) && !irqPending(c)) {
		// (nothing touched in its turn, or only the word it counts its turns in: writes to one word of SDRAM,
		// the last of what it wrote the turn before by the same step as then, which no poll of the other CPU
		// reads)
		u32 moved = c->touches + S->accesses - c->pollTouches;
		bool counts = false;
		if (moved && c->pollWriteSize < 3 && moved == c->pollWrites * (c->pollWriteSize == SH2_LONG ? 3u : 2u) && c->pollCountStep
		    && c->pollWriteAt == c->pollCountAt && c->pollWriteSize == c->pollCountSize) {
			u32 mask = c->pollWriteSize == SH2_BYTE ? 0xffu : c->pollWriteSize == SH2_WORD ? 0xffffu : ~0u;
			struct M32xCpu* o = c == &m32x.shm ? &m32x.shs : &m32x.shm;
			bool read = o->parked && o->parkReadCount > 8;
			for (u32 k = 0; o->parked && k < o->parkReadCount && k < 8; k++) {
				read |= o->parkReads[k] >> 1 == (c->pollWriteAt & 0x1fffffff) >> 2;
			}
			counts = ((c->pollWriteData - c->pollCountData) & mask) == c->pollCountStep && !read;
			if (counts) {
				c->pollCountData = c->pollWriteData;
			}
		}
		u64 per = shClocks(c, c->thread.clock - c->pollClock);
		if ((moved && !counts) || !per || per > 256 || !park(c, (u32) per, ~0u, 16, true)) {
			if (!moved || counts) {
				c->cyclesUntilSh2Sync = 0;  // over to the one behind after this unit
			}
		}
	}
	// (the word its turn wrote, if one: the step from the turn before's)
	bool one = c->pollWrites && c->pollWriteSize < 3;
	if (one && c->pollWriteAt == c->pollCountAt && c->pollWriteSize == c->pollCountSize) {
		u32 mask = c->pollWriteSize == SH2_BYTE ? 0xffu : c->pollWriteSize == SH2_WORD ? 0xffffu : ~0u;
		c->pollCountStep = (c->pollWriteData - c->pollCountData) & mask;
	} else {
		c->pollCountStep = 0;
	}
	c->pollCountAt = one ? c->pollWriteAt : ~0u;
	c->pollCountSize = c->pollWriteSize;
	c->pollCountData = c->pollWriteData;
	c->pollWrites = 0;
	c->pollHead = S->regs.PC;
	c->pollLeft = 16;
	c->pollTouches = c->touches + S->accesses;
	c->pollClock = c->thread.clock;
	c->pollRegs = S->regs;
	c->pollReadCount = 0;
	c->pollPwm = false;
}

#include "m32xjit.inc"

// Units for ever: it leaves by a jump out, and comes back to the unit it left.
static NOINLINE void run(struct M32xCpu* c) {
	c->parked = false;
	while (true) {
		if (c->running && c->leanStep) {
			// Back to a lean unit's clock: the rest of it is lean too, unless what it looks at after the
			// clock changed while it was away.
			struct SH2* S = &c->sh;
			c->leanStep = false;
			if (leanResumable(S)) {
				int way = shCachePeek(S, S->regs.PC - 4);
				u16 opcode = (u16) shLineRead(&S->cache.lines[(u32) way << 6 | ((S->regs.PC - 4) >> 4 & 63)], SH2_WORD, S->regs.PC - 4);
				c->leanStep = true;
				stepNow(c, 1);
				c->leanStep = false;
				c->running = false;
				leanFinish(S, (unsigned) way, opcode);
				continue;
			}
		}
		if (c->running) {
			c->sh.regs = c->start;
			c->sh.exceptions = c->startExceptions;
		} else {
			if (arq_genMode != MODE_EXACT && fastUnits(c)) {
				fastHandover(c);
				continue;
			}
			leanRun(c);
			if (m32x.trace) {
				m32x.trace(c == &m32x.shs, c->sh.regs.PC, c->sh.regs.R[0] ^ c->sh.regs.R[15] ^ c->sh.regs.PR);
			}
			c->start = c->sh.regs;
			c->startExceptions = c->sh.exceptions;
			c->running = true;
			c->done = 0;
		}
		c->at = 0;
		unit(c);
		c->running = false;
		if (arq_genMode != MODE_EXACT) {
			fastHandover(c);
		}
	}
}

// What ares's scheduler does when the 68000 switches to an SH-2: it runs, perhaps the other one runs in
// its turn, and so on until one of them hands back to the 68000.
static void resume(struct M32xCpu* volatile c) {
	while (true) {
		if (c->waiting == &md.cpuThread) {
			if (md.cpuThread.clock < c->thread.clock) {
				return;
			}
		} else if (c->waiting) {
			struct M32xCpu* other = c == &m32x.shm ? &m32x.shs : &m32x.shm;
			if (!other->parked && (c->handedOver || other->thread.clock < c->thread.clock)) {
				c->handedOver = false;
				c = other;
				continue;
			}
		}
		c->waiting = NULL;
		if (!YIELD_SET(c->yield)) {
			run(c);
		}
	}
}

// When the PWM next asks the SH-2s for samples (its timer's interrupt), or ~0 if it won't.
static inline __attribute__((always_inline)) u64 pwmNextInterrupt(void) {
	if (m32x.pwm.cycle == 1 || !(((m32x.pwm.lmode ^ m32x.pwm.lmode >> 1) & 1) || ((m32x.pwm.rmode ^ m32x.pwm.rmode >> 1) & 1))) {
		return ~0ull;
	}
	u32 clocks = (m32x.pwm.cycle - 1u) & 0xfff;
	clocks += !clocks;
	u32 steps = (((m32x.pwm.timer - 1u) & 15) - m32x.pwm.periods) & 15;
	return m32x.pwm.thread.clock + m32x.pwm.thread.scalar * clocks * steps;
}

static void sync(void) {
	while (m32x.shm.thread.clock < md.cpuThread.clock) {
		resume(&m32x.shm);
	}
	while (m32x.shs.thread.clock < md.cpuThread.clock) {
		resume(&m32x.shs);
	}
	if (m32x.pwm.thread.clock < md.cpuThread.clock) {
		pwmRun();
	}
}

void m32xSync(void) {
	sync();
}

static void cpuReset(struct M32xCpu* c, bool reset) {
	shPower(&c->sh, reset);
	memset(&c->pwm, 0, sizeof(c->pwm));
	memset(&c->cmd, 0, sizeof(c->cmd));
	memset(&c->hint, 0, sizeof(c->hint));
	memset(&c->vint, 0, sizeof(c->vint));
	memset(&c->vres, 0, sizeof(c->vres));
	c->vres.enable = 1;
	// Whatever it was in the middle of is dropped.
	c->running = false;
	c->leanStep = false;
	c->nested = false;
	c->handedOver = false;
	c->stage = 0;
	c->waiting = NULL;
}

void m32xLoad(const u8* vectors, const u8* master, const u8* slave) {
	for (u32 opcode = 0; opcode < 65536; ++opcode) {
		kinds[opcode] = shKind((u16) opcode);
	}
	for (int n = 0; n < 128; ++n) {
		m32x.vectors[n] = (u16) (vectors[n * 2] << 8 | vectors[n * 2 + 1]);
	}
	for (int n = 0; n < 1024; ++n) {
		m32x.shm.boot[n] = (u16) (master[n * 2] << 8 | master[n * 2 + 1]);
	}
	for (int n = 0; n < 512; ++n) {
		m32x.shs.boot[n] = (u16) (slave[n * 2] << 8 | slave[n * 2 + 1]);
	}
	m32x.shm.bootMask = 1023;
	m32x.shs.bootMask = 511;
}

void m32xPower(bool reset) {
	m32xJitFlush();
	memset(m32x.sdram, 0, sizeof(m32x.sdram));
	threadFrequency(&m32x.shm.thread, md.frequency / 7.0 * 3.0);
	threadFrequency(&m32x.shs.thread, md.frequency / 7.0 * 3.0);
	cpuReset(&m32x.shm, reset);
	cpuReset(&m32x.shs, reset);

	memset(m32x.vdp.dram, 0, sizeof(m32x.vdp.dram));
	memset(m32x.vdp.cram, 0, sizeof(m32x.vdp.cram));
	m32x.vdp.mode = m32x.vdp.lines = m32x.vdp.priority = m32x.vdp.dotshift = 0;
	memset(&m32x.vdp.latch, 0, sizeof(m32x.vdp.latch));
	m32x.vdp.autofillLength = 0;
	m32x.vdp.autofillAddress = m32x.vdp.autofillData = 0;
	m32x.vdp.framebufferAccess = m32x.vdp.framebufferActive = m32x.vdp.framebufferSelect = 0;
	m32x.vdp.framebufferWait = 0;
	m32x.vdp.hblank = 0;
	m32x.vdp.vblank = 1;
	selectFramebuffer(0);

	threadFrequency(&m32x.pwm.thread, md.frequency / 7.0 * 3.0);
	m32x.pwm.lmode = m32x.pwm.rmode = m32x.pwm.mono = m32x.pwm.dreqIRQ = m32x.pwm.timer = 0;
	m32x.pwm.cycle = 0;
	m32x.pwm.periods = m32x.pwm.counter = 0;
	m32x.pwm.lsample = m32x.pwm.rsample = 0;
	m32x.pwm.lfifo.at = m32x.pwm.lfifo.count = m32x.pwm.rfifo.at = m32x.pwm.rfifo.count = 0;
	m32x.pwm.lfifoLatch = m32x.pwm.rfifoLatch = m32x.pwm.mfifoLatch = 0;
	memset(m32x.pwm.filter, 0, sizeof(m32x.pwm.filter));

	u32 vectorLevel4 = m32x.io.vectorLevel4;
	memset(&m32x.io, 0, sizeof(m32x.io));
	m32x.io.adapterReset = 1;
	m32x.io.resetEnable = 1;
	if (reset) {
		m32x.io.vectorLevel4 = vectorLevel4;
	}
	memset(&m32x.dreq, 0, sizeof(m32x.dreq));
	memset(m32x.communication, 0, sizeof(m32x.communication));
	m32x.shm.sh.link = &m32x.shs.sh;
	m32x.shs.sh.link = &m32x.shm.sh;
}

// The cartridge slot as the 68000 sees it through the 32X: with the adapter on, only the vectors (and
// the cartridge itself while the 68000 has it for a DMA).
u16 m32xCartRead(unsigned upper, unsigned lower, u32 address, u16 data) {
	if (!m32x.io.adapterEnable) {
		return mdCartStandardRead(upper, lower, address, data);
	}
	if (address <= 0x0000ff) {
		return m32xReadExternal(upper, lower, address, data);
	}
	if (m32x.dreq.vram) {
		return mdCartStandardRead(upper, lower, address, data);
	}
	return data;
}

void m32xCartWrite(unsigned upper, unsigned lower, u32 address, u16 data) {
	if (!m32x.io.adapterEnable) {
		mdCartStandardWrite(upper, lower, address, data);
	} else if (address <= 0x0000ff) {
		m32xWriteExternal(upper, lower, address, data);
	} else if (m32x.dreq.vram) {
		mdCartStandardWrite(upper, lower, address, data);
	}
}

// The 68000's side: the vectors, the frame buffer at $840000 and the cartridge at $880000 and $900000.

u16 m32xReadExternal(unsigned upper, unsigned lower, u32 address, u16 data) {
	if (!m32x.io.adapterEnable) {
		return data;
	}
	if (address <= 0x0000ff) {
		if (address == 0x70) {
			return (u16) (m32x.io.vectorLevel4 >> 16);
		}
		if (address == 0x72) {
			return (u16) m32x.io.vectorLevel4;
		}
		return m32x.vectors[address >> 1];
	}
	if (address >= 0x840000 && address <= 0x87ffff) {
		if (m32x.vdp.framebufferAccess || framebufferEngaged()) {
			return data;
		}
		return m32x.vdp.dram[m32x.vdp.bbram + (address >> 1 & 0xffff)];
	}
	if (address >= 0x880000 && address <= 0x8fffff) {
		if (!m32x.dreq.vram) {
			return mdCartStandardRead(upper, lower, address & 0x7ffff, data);
		}
	}
	if (address >= 0x900000 && address <= 0x9fffff) {
		if (!m32x.dreq.vram) {
			return mdCartStandardRead(upper, lower, m32x.io.romBank * 0x100000u | (address & 0x0fffff), data);
		}
	}
	return data;
}

void m32xWriteExternal(unsigned upper, unsigned lower, u32 address, u16 data) {
	wakeBoth(md.cpuThread.clock);
	if (!m32x.io.adapterEnable) {
		return;
	}
	if (address <= 0x0000ff) {
		if (address == 0x70 && upper) {
			m32x.io.vectorLevel4 = (m32x.io.vectorLevel4 & 0x00ffffff) | (u32) (data >> 8) << 24;
		}
		if (address == 0x70 && lower) {
			m32x.io.vectorLevel4 = (m32x.io.vectorLevel4 & 0xff00ffff) | (u32) (data & 0xff) << 16;
		}
		if (address == 0x72 && upper) {
			m32x.io.vectorLevel4 = (m32x.io.vectorLevel4 & 0xffff00ff) | (u32) (data & 0xff00);
		}
		if (address == 0x72 && lower) {
			m32x.io.vectorLevel4 = (m32x.io.vectorLevel4 & 0xffffff00) | (data & 0xff);
		}
		return;
	}
	if (address >= 0x840000 && address <= 0x87ffff) {
		bool overwrite = address >= 0x860000;
		if (m32x.vdp.framebufferAccess || framebufferEngaged()) {
			return;
		}
		if (!overwrite && !data && (!upper || !lower)) {
			return;
		}
		writeFramebuffer(upper, lower, address, data, overwrite);
		return;
	}
	if (address >= 0x900000 && address <= 0x9fffff) {
		if (!m32x.dreq.vram) {
			mdCartStandardWrite(upper, lower, m32x.io.romBank * 0x100000u | (address & 0x0fffff), data);
		}
	}
}

u16 m32xReadExternalIO(unsigned upper, unsigned lower, u32 address, u16 data) {
	if (address >= 0xa130ec && address <= 0xa130ef) {
		if (address == 0xa130ec && upper) {
			SET(data, 8, 15, 'M');
		}
		if (address == 0xa130ec && lower) {
			SET(data, 0, 7, 'A');
		}
		if (address == 0xa130ee && upper) {
			SET(data, 8, 15, 'R');
		}
		if (address == 0xa130ee && lower) {
			SET(data, 0, 7, 'S');
		}
	}
	if (address == 0xa15100) {
		data = (u16) (m32x.io.adapterEnable | m32x.io.adapterReset << 1 | m32x.io.resetEnable << 7 | m32x.vdp.framebufferAccess << 15);
	}
	if (address == 0xa15102) {
		data = (u16) (m32x.shm.cmd.active | m32x.shs.cmd.active << 1);
	}
	if (address == 0xa15104) {
		data = m32x.io.romBank;
	}
	if (address == 0xa15106) {
		data = (u16) (m32x.dreq.vram | m32x.dreq.dma << 1 | m32x.dreq.active << 2 | dreqFull() << 7);
	}
	if (address == 0xa15108) {
		SET(data, 0, 7, m32x.dreq.source >> 16);
	}
	if (address == 0xa1510a) {
		data = (u16) m32x.dreq.source;
	}
	if (address == 0xa1510c) {
		SET(data, 0, 7, m32x.dreq.target >> 16);
	}
	if (address == 0xa1510e) {
		data = (u16) m32x.dreq.target;
	}
	if (address == 0xa15110) {
		data = m32x.dreq.length;
	}
	if (address == 0xa15114 || address == 0xa15116 || address == 0xa15118 || address == 0xa1511c || address == 0xa1511e) {
		data = 0;
	}
	if (address == 0xa1511a) {
		data = m32x.io.cartridgeMode;
	}
	if (address >= 0xa15120 && address <= 0xa1512f) {
		data = m32x.communication[address >> 1 & 7];
	}
	if (address == 0xa15130) {
		SET(data, 0, 1, m32x.pwm.lmode);
		SET(data, 2, 3, m32x.pwm.rmode);
		SET(data, 4, 4, m32x.pwm.mono);
		SET(data, 7, 7, m32x.pwm.dreqIRQ);
		SET(data, 8, 11, m32x.pwm.timer);
	}
	if (address == 0xa15132) {
		SET(data, 0, 11, m32x.pwm.cycle);
	}
	if (address == 0xa15134) {
		SET(data, 0, 12, m32x.pwm.lfifoLatch);
		SET(data, 14, 14, pwmEmpty(&m32x.pwm.lfifo));
		SET(data, 15, 15, pwmFull(&m32x.pwm.lfifo));
	}
	if (address == 0xa15136) {
		SET(data, 0, 12, m32x.pwm.rfifoLatch);
		SET(data, 14, 14, pwmEmpty(&m32x.pwm.rfifo));
		SET(data, 15, 15, pwmFull(&m32x.pwm.rfifo));
	}
	if (address == 0xa15138) {
		SET(data, 0, 12, m32x.pwm.mfifoLatch);
		SET(data, 14, 14, pwmEmpty(&m32x.pwm.lfifo) && pwmEmpty(&m32x.pwm.rfifo));
		SET(data, 15, 15, pwmFull(&m32x.pwm.lfifo) || pwmFull(&m32x.pwm.rfifo));
	}
	if (address == 0xa15180) {
		SET(data, 0, 1, m32x.vdp.mode);
		SET(data, 6, 6, m32x.vdp.lines);
		SET(data, 7, 7, m32x.vdp.priority);
		SET(data, 15, 15, md.region != MD_PAL);
	}
	if (address == 0xa15182) {
		SET(data, 0, 0, m32x.vdp.dotshift);
	}
	if (address == 0xa15184) {
		SET(data, 0, 7, m32x.vdp.autofillLength);
	}
	if (address == 0xa15186) {
		data = m32x.vdp.autofillAddress;
	}
	if (address == 0xa15188) {
		data = m32x.vdp.autofillData;
	}
	if (address == 0xa1518a) {
		SET(data, 0, 0, m32x.vdp.framebufferActive);
		SET(data, 1, 1, mdVdpRefreshing() || framebufferEngaged());
		SET(data, 2, 12, 0);
		SET(data, 13, 13, !paletteEngaged());
		SET(data, 14, 14, m32x.vdp.hblank);
		SET(data, 15, 15, m32x.vdp.vblank);
	}
	if (address >= 0xa15200 && address <= 0xa153ff) {
		if (m32x.vdp.framebufferAccess) {
			return data;
		}
		// (ares waits for ever here if it isn't the 68000 asking.)
		while (paletteEngaged() && md.active == MD_ACTIVE_CPU) {
			mdCpuWait(1);
		}
		data = m32x.vdp.cram[address >> 1 & 0xff];
	}
	return data;
}

void m32xWriteExternalIO(unsigned upper, unsigned lower, u32 address, u16 data) {
	wakeBoth(md.cpuThread.clock);
	if (address == 0xa15100) {
		if (lower) {
			m32x.io.adapterEnable = BIT(data, 0);
			if (BIT(data, 1) == 0) {
				cpuReset(&m32x.shm, true);
				cpuReset(&m32x.shs, true);
			}
			m32x.io.adapterReset = BIT(data, 1);
		}
		if (upper) {
			m32x.vdp.framebufferAccess = BIT(data, 15);
		}
	}
	if (address == 0xa15102 && lower) {
		m32x.shm.cmd.active = BIT(data, 0);
		m32x.shs.cmd.active = BIT(data, 1);
	}
	if (address == 0xa15104 && lower) {
		m32x.io.romBank = BITS(data, 0, 1);
	}
	if (address == 0xa15106 && lower) {
		m32x.dreq.vram = BIT(data, 0);
		m32x.dreq.dma = BIT(data, 1);
		if (m32x.dreq.active > BIT(data, 2)) {
			// (One game needs a moment between its last word and the queue being emptied.)
			if (md.active == MD_ACTIVE_CPU) {
				mdCpuWait(1);
			}
			dreqFlush();
			m32x.shm.sh.dmac.dreq[0] = 0;
			m32x.shs.sh.dmac.dreq[0] = 0;
		}
		m32x.dreq.active = BIT(data, 2);
	}
	if (address == 0xa15108 && lower) {
		m32x.dreq.source = (m32x.dreq.source & 0x00ffff) | (u32) (data & 0xff) << 16;
	}
	if (address == 0xa1510a) {
		if (upper) {
			m32x.dreq.source = (m32x.dreq.source & 0xff00ff) | (data & 0xff00u);
		}
		if (lower) {
			m32x.dreq.source = (m32x.dreq.source & 0xffff00) | (data & 0x00ffu);
		}
	}
	if (address == 0xa1510c && lower) {
		m32x.dreq.target = (m32x.dreq.target & 0x00ffff) | (u32) (data & 0xff) << 16;
	}
	if (address == 0xa1510e) {
		if (upper) {
			m32x.dreq.target = (m32x.dreq.target & 0xff00ff) | (data & 0xff00u);
		}
		if (lower) {
			m32x.dreq.target = (m32x.dreq.target & 0xffff00) | (data & 0x00ffu);
		}
	}
	if (address == 0xa15110) {
		if (upper) {
			m32x.dreq.length = (u16) ((m32x.dreq.length & 0x00ff) | (data & 0xff00));
		}
		if (lower) {
			m32x.dreq.length = (u16) ((m32x.dreq.length & 0xff00) | (data & 0x00fc));
		}
	}
	if (address == 0xa15112) {
		if (m32x.dreq.active && !dreqFull()) {
			m32x.dreq.fifo[(m32x.dreq.fifoAt + m32x.dreq.fifoCount) & 7] = data;
			m32x.dreq.fifoCount++;
			if (!--m32x.dreq.length) {
				m32x.dreq.active = 0;
			}
			m32x.shm.sh.dmac.dreq[0] = !dreqEmpty();
			m32x.shs.sh.dmac.dreq[0] = !dreqEmpty();
		}
	}
	if (address == 0xa1511a && lower) {
		m32x.io.cartridgeMode = BIT(data, 0);
	}
	if (address >= 0xa15120 && address <= 0xa1512f) {
		u16* word = &m32x.communication[address >> 1 & 7];
		if (lower) {
			*word = (u16) ((*word & 0xff00) | (data & 0x00ff));
		}
		if (upper) {
			*word = (u16) ((*word & 0x00ff) | (data & 0xff00));
		}
	}
	// The 68000 can't set the sound's interrupt rate.
	if (address == 0xa15130 && lower) {
		m32x.pwm.lmode = BITS(data, 0, 1);
		m32x.pwm.rmode = BITS(data, 2, 3);
		m32x.pwm.mono = BIT(data, 4);
	}
	if (address == 0xa15132) {
		if (lower) {
			m32x.pwm.cycle = (u16) ((m32x.pwm.cycle & 0xf00) | (data & 0x0ff));
		}
		if (upper) {
			m32x.pwm.cycle = (u16) ((m32x.pwm.cycle & 0x0ff) | (data & 0xf00));
		}
	}
	if (address == 0xa15134) {
		if (upper) {
			m32x.pwm.lfifoLatch = (u16) ((m32x.pwm.lfifoLatch & ~0xf00) | (data & 0xf00));
		}
		if (lower) {
			m32x.pwm.lfifoLatch = (u16) ((m32x.pwm.lfifoLatch & 0xff00) | (data & 0xff));
			pwmWrite(&m32x.pwm.lfifo, m32x.pwm.lfifoLatch);
		}
	}
	if (address == 0xa15136) {
		if (upper) {
			m32x.pwm.rfifoLatch = (u16) ((m32x.pwm.rfifoLatch & ~0xf00) | (data & 0xf00));
		}
		if (lower) {
			m32x.pwm.rfifoLatch = (u16) ((m32x.pwm.rfifoLatch & 0xff00) | (data & 0xff));
			pwmWrite(&m32x.pwm.rfifo, m32x.pwm.rfifoLatch);
		}
	}
	if (address == 0xa15138) {
		if (upper) {
			m32x.pwm.mfifoLatch = (u16) ((m32x.pwm.mfifoLatch & ~0xf00) | (data & 0xf00));
		}
		if (lower) {
			m32x.pwm.mfifoLatch = (u16) ((m32x.pwm.mfifoLatch & 0xff00) | (data & 0xff));
			pwmWrite(&m32x.pwm.lfifo, m32x.pwm.mfifoLatch);
			pwmWrite(&m32x.pwm.rfifo, m32x.pwm.mfifoLatch);
		}
	}
	// The video registers are the 68000's only while the SH-2s don't have the frame buffer.
	if (address >= 0xa15180 && address <= 0xa1518a && m32x.vdp.framebufferAccess) {
		return;
	}
	if (address == 0xa15180 && lower) {
		m32x.vdp.mode = BITS(data, 0, 1);
		m32x.vdp.lines = BIT(data, 6);
		m32x.vdp.priority = BIT(data, 7);
	}
	if (address == 0xa15182 && lower) {
		m32x.vdp.dotshift = BIT(data, 0);
	}
	if (address == 0xa15184 && lower) {
		m32x.vdp.autofillLength = (u8) data;
	}
	if (address == 0xa15186) {
		if (upper) {
			m32x.vdp.autofillAddress = (u16) ((m32x.vdp.autofillAddress & 0x00ff) | (data & 0xff00));
		}
		if (lower) {
			m32x.vdp.autofillAddress = (u16) ((m32x.vdp.autofillAddress & 0xff00) | (data & 0x00ff));
		}
	}
	if (address == 0xa15188) {
		if (upper) {
			m32x.vdp.autofillData = (u16) ((m32x.vdp.autofillData & 0x00ff) | (data & 0xff00));
		}
		if (lower) {
			m32x.vdp.autofillData = (u16) ((m32x.vdp.autofillData & 0xff00) | (data & 0x00ff));
		}
		fill();
	}
	if (address == 0xa1518a && lower) {
		selectFramebuffer(BIT(data, 0));
	}
	if (address >= 0xa15200 && address <= 0xa153ff) {
		if (m32x.vdp.framebufferAccess) {
			return;
		}
		while (paletteEngaged() && md.active == MD_ACTIVE_CPU) {
			mdCpuWait(1);
		}
		writePalette(upper, lower, address, data);
	}
}
