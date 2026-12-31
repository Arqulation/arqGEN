/* Copyright (c) 2004-2025 ares team, Near et al
 * Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Ported from ares (ISC); see LICENSES/ISC-ares.txt. */
#include "m32x.h"

#include "md.h"
#include "sh2.h"
#include "sh2jit.h"

#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif
#include <math.h>
#include <stdlib.h>
#include <string.h>

// Sega 32X (ares/md/m32x), with Arqulators' SH-2s (cpu/sh2).
//
// The 68000 runs the show: when it reaches the 32X, and every so often, the SH-2s run up to its clock
// (m32xSync), in pieces that end where the sound's timer asks them for samples. What only the 68000's
// side ends (a palette or cartridge access while it has them) waits to the end of the piece.

struct M32x m32x;
u16 m32xSdram[0x20000];
u32 m32xRomPlain;
uintptr_t m32xBootMap[2];
int m32xSh2Mode = SH2_MODE_EXACT;
u8 m32xCpu = M32X_RECOMPILER;

static u16 boot[2][0x8000];  // each CPU's boot ROM, mirrored over 0x0000-0x3fff, and the registers' zeros
static u16 nothing[0x8000];  // the fast map's page where there's no plain memory
static i32 shNext;           // the SH-2s' next event: the piece's end, or a DMA's
static i32 shEnd;            // the piece's end
static bool shRunning;
static int setUp = -2;       // the mode the recompiler was set up for
static u8 setUpCpu;          // and what runs the SH-2s in it

// The SH-2s' time: on their bus while they run, else where they stopped.
static inline i32 shNow(void) {
	return shRunning ? SH7095_mem_timestamp : m32x.shTs;
}

// The threads' time at an SH-2 timestamp in the piece under way.
static inline u64 threadAt(i32 ts) {
	return m32x.thread.clock + (u64) (ts - m32x.shTs) * m32x.thread.scalar;
}

// Balanced and Fast: the slave catches up a whole turn at once, and in it can write over a value of its own
// that the master is waiting for (a game's slave takes a command by putting 0 in a port, and its next one
// there a few instructions on). The master's next read has that value first, if it comes soon: a loop on the
// port, which would have seen it. (In a state: timesPacked.)
enum { UNSEEN_CLOCKS = 128 };
static struct {
	u16 value[2];
	u8 pair;  // which two of the eight ports
	u8 mask;  // which of the two
	i32 until;
} unseen;
static i32 slaveWroteAt[8];  // the master's time at the slave's last write of each

static void slaveWritesForget(void) {
	for (unsigned n = 0; n < 8; ++n) {
		slaveWroteAt[n] = INT32_MIN;
	}
}

static void portWritten(bool slave, unsigned n, u16 before) {
	const u8 bit = (u8) (1 << (n & 1));
	if (!slave) {
		slaveWroteAt[n] = INT32_MIN;
		if (unseen.pair == n >> 1) {
			unseen.mask &= (u8) ~bit;
		}
		return;
	}
	const i32 now = CPU[0].timestamp;
	if (SH2_TURN() && slaveWroteAt[n] == now && before != m32x.communication[n]) {
		if (unseen.pair != n >> 1 || now > unseen.until) {
			unseen.pair = (u8) (n >> 1);
			unseen.mask = 0;
		}
		if (!(unseen.mask & bit)) {
			unseen.value[n & 1] = before;
			unseen.mask |= bit;
			unseen.until = now + UNSEEN_CLOCKS;
		}
	}
	slaveWroteAt[n] = now;
}

static inline bool portUnseen(unsigned which, unsigned n, i32 at) {
	return unseen.mask && !which && unseen.pair == n >> 1 && unseen.mask >> (n & 1) & 1 && at <= unseen.until;
}

// The 32X's interrupts by level: VRES 14, VINT 12, HINT 10, CMD 8, PWM 6.
static void irqUpdate(unsigned n) {
	const struct M32xCpu* c = &m32x.cpu[n];
	unsigned level = c->vres.active && c->vres.enable ? 14
	                 : c->vint.active && c->vint.enable ? 12
	                 : c->hint.active && c->hint.enable ? 10
	                 : c->cmd.active && c->cmd.enable   ? 8
	                 : c->pwm.active && c->pwm.enable   ? 6
	                                                    : 0;
	sh2SetIRL(&CPU[n], level);
}

// With ICR's vector mode set, the vector as the auto-vector would have it.
static uint8_t vectorMaster(void) {
	return (uint8_t) (64 + (CPU[0].IRL >> 1));
}

static uint8_t vectorSlave(void) {
	return (uint8_t) (64 + (CPU[1].IRL >> 1));
}

bool m32xDreq(unsigned which, unsigned ch) {
	return ch ? m32x.cpu[which].pwmDreq : m32x.dreq.fifoCount != 0;
}

void m32xDack(unsigned which, unsigned ch) {
	if (ch) {
		m32x.cpu[which].pwmDreq = 0;
	}
}

void m32xDmaEvent(unsigned which, i32 ts) {
	m32x.dmaAt[which] = ts;
	if (shRunning) {
		shNext = shEnd < m32x.dmaAt[0] ? shEnd : m32x.dmaAt[0];
		shNext = shNext < m32x.dmaAt[1] ? shNext : m32x.dmaAt[1];
	}
}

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

// What m32xFramebufferWrite() looks at first, for compiled code: kept while the SH-2s run, from run() on.
struct M32xWindow m32xWindow;
static void windowSet(void) {
	const bool open = m32x.vdp.framebufferAccess && !(m32x.vdp.latch.mode != 0 && m32x.vdp.framebufferSelect != m32x.vdp.framebufferActive);
	m32xWindow.words = open ? &m32x.vdp.dram[m32x.vdp.bbram] : NULL;
	m32xWindow.from = m32x.fillUntil;
}

static void selectFramebuffer(unsigned select) {
	m32x.vdp.framebufferSelect = (u8) select;
	if (!m32x.vdp.vblank && m32x.vdp.latch.mode) {
		windowSet();
		return;
	}
	m32x.vdp.framebufferActive = (u8) select;
	m32x.vdp.fbram = 0x10000 * (select == 0);
	m32x.vdp.bbram = 0x10000 * (select == 1);
	windowSet();
}

// The one drawn on can't be reached while a swap is waiting for the vertical blank or a fill is going.
static bool framebufferEngaged(void) {
	return (m32x.vdp.latch.mode != 0 && m32x.vdp.framebufferSelect != m32x.vdp.framebufferActive) || shNow() < m32x.fillUntil;
}

static bool paletteEngaged(void) {
	return !m32x.vdp.vblank && !m32x.vdp.hblank && (m32x.vdp.latch.mode & 1);
}

// The last FEN each SH-2 read. (A read catches the VDP up after it takes the frame buffer's bit, so the
// next read can differ.)
static u16 fenSeen[2];

// The time up to which FEN stays as it is at from, with nothing else running: through the fill and the
// refresh slots.
static i32 fenUntil(i32 from) {
	if (m32x.vdp.latch.mode != 0 && m32x.vdp.framebufferSelect != m32x.vdp.framebufferActive) {
		return INT32_MAX;
	}
	if (from < m32x.fillUntil) {
		return m32x.fillUntil;
	}
	u64 at = threadAt(from), until = mdVdpRefreshUntil(at);
	if (until == UINT64_MAX) {
		return INT32_MAX;
	}
	i64 end = (i64) from + (i64) ((until - at + m32x.thread.scalar - 1) / m32x.thread.scalar);
	return end > INT32_MAX ? INT32_MAX : (i32) end;
}

// Fast's wait loops on the VDP's registers (sh2config.h SH2_POLL_UNTIL): with nothing else running,
// only the time moves FEN, through the fill and the refresh slots.
int32_t m32xPollUntil(unsigned which, u32 A, i32 from) {
	if ((A & 0xe) != 0xa) {
		return from;
	}
	const u16 held = (u16) (m32x.vdp.framebufferActive | !paletteEngaged() << 13 | m32x.vdp.hblank << 14 | m32x.vdp.vblank << 15);
	if ((fenSeen[which] & 0xe001) != held) {
		return from;
	}
	return fenUntil(from);
}

static void pwmCatchUp(i32* dmaHax);
static u16 pwmQueueWord(u32 address, u16 data);

static bool pwmTakes(void) {
	// (A cycle of 1 stops it, and so do the two modes that aren't one.)
	return m32x.pwm.cycle != 1 && (((m32x.pwm.lmode ^ m32x.pwm.lmode >> 1) & 1) || ((m32x.pwm.rmode ^ m32x.pwm.rmode >> 1) & 1));
}

// The time up to which the full and empty bits of the sound's queues stay, brought up to from: a full queue's
// until the next sample is taken from it, another's until its last is.
static i32 pwmUntil(i32 from) {
	const u64 at = threadAt(from);
	if (!pwmTakes() || m32x.pwm.thread.clock <= at) {
		return INT32_MAX;  // (the second: it waits for its interrupt, where the piece ends)
	}
	u32 samples = 3;
	for (unsigned n = 0; n < 2; ++n) {
		const u32 count = n ? m32x.pwm.rfifo.count : m32x.pwm.lfifo.count, left = count == 3 ? 1 : count ? count : 3;
		samples = left < samples ? left : samples;
	}
	u32 clocks = (m32x.pwm.cycle - 1u) & 0xfff;
	clocks += !clocks;
	const u64 until = m32x.pwm.thread.clock + m32x.pwm.thread.scalar * clocks * (samples - 1);
	const i64 end = (i64) from + (i64) ((until - at + m32x.thread.scalar - 1) / m32x.thread.scalar);
	return end > INT32_MAX ? INT32_MAX : (i32) end;
}

// The status word as readInternal has it (sh2config.h SH2_POLL_TIMED_WORD).
bool m32xPollWord(uint32_t A, int32_t t, uint16_t* word, int32_t* until) {
	if ((A & 0x1f0) == 0x030) {
		if ((A & 0xe) < 4 || (A & 0xe) > 8) {
			return false;
		}
		pwmCatchUp(&t);
		*word = pwmQueueWord(0x4030 | (A & 0xe), 0);
		*until = pwmUntil(t);
		return true;
	}
	if ((A & 0xe) != 0xa) {
		return false;
	}
	const bool refreshing = mdVdpRefreshing(threadAt(t));  // (first: it brings the VDP up to date)
	const bool swap = m32x.vdp.latch.mode != 0 && m32x.vdp.framebufferSelect != m32x.vdp.framebufferActive;
	*word = (u16) (m32x.vdp.framebufferActive | (refreshing || swap || t < m32x.fillUntil) << 1 | !paletteEngaged() << 13 | m32x.vdp.hblank << 14 | m32x.vdp.vblank << 15);
	*until = fenUntil(t);
	return true;
}
static void fill(void) {
	const i32 now = shNow();
	if (now < m32x.fillUntil) {
		return;
	}
	m32x.fillUntil = now + 7 + 3 * (m32x.vdp.autofillLength + 1);
	windowSet();
	for (u32 repeat = 0; repeat < 1u + m32x.vdp.autofillLength; ++repeat) {
		m32x.vdp.dram[m32x.vdp.bbram + m32x.vdp.autofillAddress] = m32x.vdp.autofillData;
		m32x.vdp.autofillAddress = (u16) ((m32x.vdp.autofillAddress & 0xff00) | ((m32x.vdp.autofillAddress + 1) & 0xff));
	}
}

// A line of the picture, over the Mega Drive's: dots of its own to a pixel (4, or 1 on a compact line).
// A pixel goes over the Mega Drive's backdrop always, and over the rest when its through bit says so
// (set: it shows, unless priority turns that round). Marked (bit 15) as the 32X's.
// Taken as it is now in the frame buffer (m32xLineTake), and made into pixels where it's drawn, maybe on the
// drawing thread: that has a palette of its own, which comes with the first line taken after a change.
static u16 linePalette[256];
static bool paletteChanged = true;

bool m32xLineTake(struct M32xLine* l, u32 y) {
	if (y >= (m32x.vdp.latch.lines ? 240u : 224u) || m32x.vdp.latch.mode == 0) {
		return false;
	}
	l->flip = m32x.vdp.latch.priority ? 0x8000 : 0;
	l->mode = m32x.vdp.latch.mode, l->shift = m32x.vdp.latch.dotshift;
	const u16* fbram = &m32x.vdp.dram[m32x.vdp.fbram];
	// (Mode 1 has two pixels to a word; a run of mode 3 is a word, and may be of one pixel.)
	u32 const address = fbram[y], words = l->mode == 1 ? 161 : 320, first = words < 0x10000 - address ? words : 0x10000 - address;
	memcpy(l->words, &fbram[address], first * sizeof(u16));
	memcpy(l->words + first, fbram, (words - first) * sizeof(u16));
	l->recolored = paletteChanged;
	if (paletteChanged) {
		memcpy(l->palette, m32x.vdp.cram, sizeof(l->palette));
		paletteChanged = false;
	}
	return true;
}

static void lineDecode(u16* line, const struct M32xLine* l) {
	const u16* cram = linePalette;
	const u16* words = l->words;
	if (l->mode == 1) {
		if (!l->shift) {
			for (u32 x = 0; x < 160; ++x) {
				u16 word = words[x];
				line[2 * x] = cram[word >> 8];
				line[2 * x + 1] = cram[word & 0xff];
			}
		} else {
			for (u32 x = 0; x < 320; ++x) {
				u16 word = words[(x + 1) >> 1];
				line[x] = cram[(x + 1) & 1 ? (u8) word : (u8) (word >> 8)];
			}
		}
	} else if (l->mode == 2) {
		memcpy(line, words, 320 * sizeof(u16));
	} else {
		for (u32 x = 0; x < 320;) {
			u16 word = *words++;
			u32 length = word >> 8;
			u16 pixel = cram[word & 0xff];
			u32 count = length + 1 < 320 - x ? length + 1 : 320 - x;
			for (u32 end = x + count; x < end; ++x) {
				line[x] = pixel;
			}
		}
	}
}

static void lineCompose(u32* pixels, const u16* line, u32 flip, int dots) {
#if defined(__ARM_NEON)
	if (dots == 1 || dots == 4) {
		uint32x4_t const flips = vdupq_n_u32(flip), top = vdupq_n_u32(0x8000), through = vdupq_n_u32(0x800);
		for (u32 x = 0; x < 320; x += 4) {
			uint32x4_t color = vmovl_u16(vld1_u16(&line[x]));
			uint32x4_t over = vtstq_u32(veorq_u32(color, flips), top);
			color = vorrq_u32(color, top);
			if (dots == 1) {
				uint32x4_t under = vld1q_u32(&pixels[x]);
				vst1q_u32(&pixels[x], vbslq_u32(vorrq_u32(over, vtstq_u32(under, through)), color, under));
				continue;
			}
#define PIXEL(n, half, lane) do { \
	u32* to = &pixels[(x + (n)) * 4]; \
	uint32x4_t under = vld1q_u32(to); \
	uint32x4_t shows = vorrq_u32(vdupq_lane_u32(half(over), lane), vtstq_u32(under, through)); \
	vst1q_u32(to, vbslq_u32(shows, vdupq_lane_u32(half(color), lane), under)); \
} while (0)
			PIXEL(0, vget_low_u32, 0);
			PIXEL(1, vget_low_u32, 1);
			PIXEL(2, vget_high_u32, 0);
			PIXEL(3, vget_high_u32, 1);
#undef PIXEL
		}
		return;
	}
#endif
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

void m32xLineDraw(u32* pixels, const struct M32xLine* l, int dots) {
	u16 line[320];
	if (l->recolored) {
		memcpy(linePalette, l->palette, sizeof(linePalette));
	}
	lineDecode(line, l);
	lineCompose(pixels, line, l->flip, dots);
}

void m32xScanline(u32* pixels, u32 y, int dots) {
	struct M32xLine l;
	if (m32xLineTake(&l, y)) {
		m32xLineDraw(pixels, &l, dots);
	}
}

void m32xVblank(bool line) {
	m32x.vdp.vblank = line;
	m32x.cpu[0].vint.active = line;
	m32x.cpu[1].vint.active = line;
	irqUpdate(0);
	irqUpdate(1);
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
	m32x.cpu[0].hint.active = 0;
	m32x.cpu[1].hint.active = 0;
	if (line && (!m32x.vdp.vblank || m32x.io.hintVblank)) {
		if (m32x.io.hcounter++ >= m32x.io.hperiod) {
			m32x.io.hcounter = 0;
			m32x.cpu[0].hint.active = 1;
			m32x.cpu[1].hint.active = 1;
		}
	}
	irqUpdate(0);
	irqUpdate(1);
}

// The sound: a sample from each queue every "cycle" clocks.

static double dcRemoval(double* filter, double in) {
	filter[0] = 0.999 * filter[0] + in - filter[1];
	filter[1] = in;
	return filter[0];
}

// The PWM up to a clock (past it by part of a cycle at most).
static void pwmRunTo(u64 until) {
	do {
		u32 clocks = (m32x.pwm.cycle - 1u) & 0xfff;
		if (clocks == 0) {
			clocks++;
		}
		if (pwmTakes()) {
			m32x.pwm.lsample = pwmRead(&m32x.pwm.lfifo);
			m32x.pwm.rsample = pwmRead(&m32x.pwm.rfifo);
			if (m32x.pwm.periods++ == ((m32x.pwm.timer - 1u) & 15)) {
				m32x.pwm.periods = 0;
				for (unsigned n = 0; n < 2; ++n) {
					m32x.cpu[n].pwm.active = 1;
					irqUpdate(n);
					if (m32x.pwm.dreqIRQ) {
						m32x.cpu[n].pwmDreq = 1;
						sh2DmaRequest(&CPU[n]);
					}
				}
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

// When the PWM next asks the SH-2s for samples (its timer's interrupt), or ~0 if it won't.
static inline __attribute__((always_inline)) u64 pwmNextInterrupt(void) {
	if (!pwmTakes()) {
		return ~0ull;
	}
	u32 clocks = (m32x.pwm.cycle - 1u) & 0xfff;
	clocks += !clocks;
	u32 steps = (((m32x.pwm.timer - 1u) & 15) - m32x.pwm.periods) & 15;
	return m32x.pwm.thread.clock + m32x.pwm.thread.scalar * clocks * steps;
}

// The SH-2s' registers at $4000-$43ff.

// 0x4034, 0x4036 and 0x4038: a queue's last sample, and whether it is empty or full.
static __attribute__((noinline)) u16 pwmQueueWord(u32 address, u16 data) {
	switch (address) {
	case 0x4034:
		SET(data, 0, 12, m32x.pwm.lfifoLatch);
		SET(data, 14, 14, pwmEmpty(&m32x.pwm.lfifo));
		SET(data, 15, 15, pwmFull(&m32x.pwm.lfifo));
		break;
	case 0x4036:
		SET(data, 0, 12, m32x.pwm.rfifoLatch);
		SET(data, 14, 14, pwmEmpty(&m32x.pwm.rfifo));
		SET(data, 15, 15, pwmFull(&m32x.pwm.rfifo));
		break;
	case 0x4038:
		SET(data, 0, 12, m32x.pwm.mfifoLatch);
		SET(data, 14, 14, pwmEmpty(&m32x.pwm.lfifo) && pwmEmpty(&m32x.pwm.rfifo));
		SET(data, 15, 15, pwmFull(&m32x.pwm.lfifo) || pwmFull(&m32x.pwm.rfifo));
		break;
	}
	return data;
}

static u16 readInternalRegister(unsigned which, u32 address, u16 data) {
	const struct M32xCpu* c = &m32x.cpu[which];
	switch (address) {
	case 0x4000:
		SET(data, 0, 0, c->pwm.enable);
		SET(data, 1, 1, c->cmd.enable);
		SET(data, 2, 2, c->hint.enable);
		SET(data, 3, 3, c->vint.enable);
		SET(data, 7, 7, m32x.io.hintVblank);
		SET(data, 8, 8, !md.cart.rom);  // 0: a cartridge is in (1 with a Mega CD's disc in its place)
		SET(data, 9, 9, m32x.io.adapterEnable);
		SET(data, 15, 15, m32x.vdp.framebufferAccess);
		break;
	case 0x4004:
		SET(data, 0, 7, m32x.io.hperiod);
		break;
	case 0x4006:
		SET(data, 0, 0, m32x.dreq.vram);
		SET(data, 1, 1, m32x.dreq.dma);
		SET(data, 2, 2, m32x.dreq.active);
		SET(data, 14, 14, dreqEmpty());
		SET(data, 15, 15, dreqFull());
		break;
	case 0x4008:
		SET(data, 0, 7, m32x.dreq.source >> 16);
		break;
	case 0x400a:
		data = (u16) m32x.dreq.source;
		break;
	case 0x400c:
		SET(data, 0, 7, m32x.dreq.target >> 16);
		break;
	case 0x400e:
		data = (u16) m32x.dreq.target;
		break;
	case 0x4010:
		data = m32x.dreq.length;
		break;
	case 0x4012:
		if (!dreqEmpty()) {
			data = m32x.dreq.fifo[m32x.dreq.fifoAt];
			m32x.dreq.fifoAt = (m32x.dreq.fifoAt + 1) & 7;
			m32x.dreq.fifoCount--;
		}
		break;
	case 0x4020:
	case 0x4022:
	case 0x4024:
	case 0x4026:
	case 0x4028:
	case 0x402a:
	case 0x402c:
	case 0x402e: {
		const unsigned n = address >> 1 & 7;
		data = m32x.communication[n];
		if (UNLIKELY(portUnseen(which, n, CPU[0].timestamp))) {
			data = unseen.value[n & 1];
			unseen.mask &= (u8) ~(1 << (n & 1));
		}
		break;
	}
	case 0x4030:
		SET(data, 0, 1, m32x.pwm.lmode);
		SET(data, 2, 3, m32x.pwm.rmode);
		SET(data, 4, 4, m32x.pwm.mono);
		SET(data, 7, 7, m32x.pwm.dreqIRQ);
		SET(data, 8, 11, m32x.pwm.timer);
		break;
	case 0x4032:
		SET(data, 0, 11, m32x.pwm.cycle);
		break;
	case 0x4034:
	case 0x4036:
	case 0x4038:
		data = pwmQueueWord(address, data);
		break;
	case 0x4100:
		SET(data, 0, 1, m32x.vdp.mode);
		SET(data, 6, 6, m32x.vdp.lines);
		SET(data, 7, 7, m32x.vdp.priority);
		SET(data, 15, 15, md.region != MD_PAL);
		break;
	case 0x4102:
		SET(data, 0, 0, m32x.vdp.dotshift);
		break;
	case 0x4104:
		SET(data, 0, 7, m32x.vdp.autofillLength);
		break;
	case 0x4106:
		data = m32x.vdp.autofillAddress;
		break;
	case 0x4108:
		data = m32x.vdp.autofillData;
		break;
	case 0x410a:
		SET(data, 0, 0, m32x.vdp.framebufferActive);
		SET(data, 1, 1, mdVdpRefreshing(threadAt(shNow())) || framebufferEngaged());
		SET(data, 13, 13, !paletteEngaged());
		SET(data, 14, 14, m32x.vdp.hblank);
		SET(data, 15, 15, m32x.vdp.vblank);
		fenSeen[which] = data;
		break;
	}
	return data;
}

static void writeInternalRegister(unsigned which, unsigned upper, unsigned lower, u32 address, u16 data) {
	struct M32xCpu* c = &m32x.cpu[which];
	// (First: what a game reaches most.)
	if (address >= 0x4020 && address <= 0x402f) {
		u16* word = &m32x.communication[address >> 1 & 7];
		const u16 before = *word;
		if (upper) {
			*word = (u16) ((*word & 0x00ff) | (data & 0xff00));
		}
		if (lower) {
			*word = (u16) ((*word & 0xff00) | (data & 0x00ff));
		}
		portWritten(which, address >> 1 & 7, before);
		return;
	}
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
			windowSet();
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
	if (address == 0x4000 || (address >= 0x4014 && address <= 0x401c)) {
		irqUpdate(which);
	}
	if (address == 0x4030) {
		if (lower) {
			m32x.pwm.lmode = BITS(data, 0, 1);
			m32x.pwm.rmode = BITS(data, 2, 3);
			m32x.pwm.mono = BIT(data, 4);
			m32x.pwm.dreqIRQ = BIT(data, 7);
			if (!m32x.pwm.dreqIRQ) {
				m32x.cpu[0].pwmDreq = m32x.cpu[1].pwmDreq = 0;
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
	paletteChanged = true;
	if (upper) {
		*word = (u16) ((*word & 0x00ff) | (data & 0xff00));
	}
	if (lower) {
		*word = (u16) ((*word & 0xff00) | (data & 0x00ff));
	}
}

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

// The SH-2s' bus. A wait goes on the CPU's bus time, or its DMA's.

// The clocks each takes, from Sega's 32X Hardware Manual (4.1): its waits and the 2 of a bus cycle.
enum { CLOCKS_BOOT = 3, CLOCKS_REGISTER = 3, CLOCKS_VDP = 7, CLOCKS_PALETTE = 7, CLOCKS_CARTRIDGE = 8, CLOCKS_FRAMEBUFFER_READ = 7 };

// A word into the frame buffer's queue of four from t: 3 clocks, or 5 once it's full, as fast as it empties.
// Returns when the bus is free. (In a state: timesPacked.) Balanced and Fast take a time between: there one SH-2
// runs a turn ahead, and the other would wait for what it writes only later.
static i32 queueEmptyAt;
static inline i32 framebufferQueue(i32 t) {
	if (SH2_TURN()) {
		return t + 4;
	}
	queueEmptyAt = (queueEmptyAt > t ? queueEmptyAt : t) + 5;
	return queueEmptyAt - 8 > t + 3 ? queueEmptyAt - 8 : t + 3;
}

static inline void busWait(i32* dmaHax, i32 clocks) {
	if (dmaHax) {
		*dmaHax += clocks;
	} else {
		SH7095_mem_timestamp += clocks;
	}
}

// Held up by what only the 68000's side ends (the cartridge while it has it for a DMA, the palette
// while the picture is drawn): to the piece's end.
static void stall(i32* dmaHax) {
	i32* t = dmaHax ? dmaHax : &SH7095_mem_timestamp;
	if (*t < shEnd) {
		*t = shEnd;
	}
}

// The sound up to the SH-2s' time, short of its timer's next request (where the piece ends).
static void pwmCatchUp(i32* dmaHax) {
	u64 t = threadAt(dmaHax ? *dmaHax : SH7095_mem_timestamp);
	const u64 next = pwmNextInterrupt();
	if (t >= next) {
		t = next - 1;
	}
	if (m32x.pwm.thread.clock <= t) {
		pwmRunTo(t);
	}
}

static u16 readInternal(unsigned which, u32 address, i32* dmaHax) {
	busWait(dmaHax, address >= 0x4200 ? CLOCKS_PALETTE : address >= 0x4100 ? CLOCKS_VDP : CLOCKS_REGISTER);
	if (address >= 0x4200) {
		if (!m32x.vdp.framebufferAccess) {
			return 0;
		}
		if (paletteEngaged()) {
			stall(dmaHax);
		}
		return m32x.vdp.cram[address >> 1 & 0xff];
	}
	if (address >= 0x4030 && address <= 0x4038) {
		pwmCatchUp(dmaHax);
	}
	return readInternalRegister(which, address, 0);
}

static void writeInternal(unsigned which, unsigned upper, unsigned lower, u32 address, u16 data, i32* dmaHax) {
	busWait(dmaHax, address >= 0x4200 ? CLOCKS_PALETTE : address >= 0x4100 ? CLOCKS_VDP : CLOCKS_REGISTER);
	if (address >= 0x4200) {
		if (!m32x.vdp.framebufferAccess) {
			return;
		}
		if (paletteEngaged()) {
			stall(dmaHax);
		}
		writePalette(upper, lower, address, data);
		return;
	}
	if (address >= 0x4030 && address <= 0x4038) {
		pwmCatchUp(dmaHax);
	}
	writeInternalRegister(which, upper, lower, address, data);
}

// CS0, 16 bits: the boot ROMs and the registers.
void m32xBusCs0(unsigned which, u32 A, u32* DB, unsigned size, bool write, i32* dmaHax) {
	const u32 address = A & 0x07fffffe;
	if (address <= 0x3fff) {
		busWait(dmaHax, CLOCKS_BOOT);
		if (!write) {
			*DB = (*DB & 0xffff0000) | boot[which][address >> 1];
		}
	} else if (address <= 0x43ff) {
		if (write) {
			writeInternal(which, size == 2 || !(A & 1), size == 2 || (A & 1), address, (u16) *DB, dmaHax);
		} else {
			*DB = (*DB & 0xffff0000) | readInternal(which, address, dmaHax);
		}
	} else if (!write) {
		*DB &= 0xffff0000;
	}
}

// A word of CS1 (the cartridge, as the 68000 sees it at $000000) or CS2 (the frame buffer drawn on, and
// its overwrite image at 0x04020000), both 16 bits wide.
static u16 busWord(u32 address, unsigned upper, unsigned lower, u16 data, bool write, i32* dmaHax) {
	if (address < 0x04000000) {
		if (write) {
			return 0;
		}
		if (m32x.dreq.vram) {
			stall(dmaHax);
		}
		busWait(dmaHax, CLOCKS_CARTRIDGE);
		return mdCartStandardRead(upper, lower, address & 0xffffff, 0);
	}
	if (!m32x.vdp.framebufferAccess || framebufferEngaged()) {
		return 0;
	}
	if (!write) {
		busWait(dmaHax, CLOCKS_FRAMEBUFFER_READ);
		return m32x.vdp.dram[m32x.vdp.bbram + (address >> 1 & 0xffff)];
	}
	address &= 0x0403ffff;
	bool overwrite = address >= 0x04020000;
	if (!overwrite && !data && (!upper || !lower)) {
		return 0;  // a zero byte doesn't go through
	}
	i32* const t = dmaHax ? dmaHax : &SH7095_mem_timestamp;
	*t = framebufferQueue(*t);
	writeFramebuffer(upper, lower, address, data, overwrite);
	return 0;
}

// CS1 and CS2, which the bus controller takes for 32 bits wide: a long is two words.
void m32xBusCs12(unsigned which, u32 A, u32* DB, unsigned size, bool write, i32* dmaHax) {
	(void) which;
	A &= 0x07ffffff;
	if (size == 4) {
		const u32 address = A & ~3u;
		const u32 high = busWord(address, 1, 1, (u16) (*DB >> 16), write, dmaHax);
		const u32 low = busWord(address | 2, 1, 1, (u16) *DB, write, dmaHax);
		if (!write) {
			*DB = high << 16 | low;
		}
		return;
	}
	const unsigned shift = A & 2 ? 0 : 16;
	u16 data = (u16) (*DB >> shift);
	if (size == 1) {
		// (A byte is on both halves: the frame buffer tells a zero one from the word, whose other half
		// here is whatever the bus last had.)
		data = (u16) ((A & 1 ? data & 0xff : data >> 8) * 0x101);
	}
	const u16 v = busWord(A & ~1u, size == 2 || !(A & 1), size == 2 || (A & 1), data, write, dmaHax);
	if (!write) {
		*DB = (*DB & ~(0xffffu << shift)) | (u32) v << shift;
	}
}

// A communication port's word (sh2config.h SH2_POLL_PORT).
uint16_t m32xPort(unsigned which, uint32_t A) {
	const unsigned n = A >> 1 & 7;
	return portUnseen(which, n, CPU[0].timestamp) ? unseen.value[n & 1] : m32x.communication[n];
}

// A CPU's write of the frame buffer as m32xBusCs12 has it, in one step (sh2config.h SH2_DIRECT_WRITE).
int32_t m32xFramebufferWrite(uint32_t A, uint32_t V, unsigned size, int32_t t) {
	if (!m32x.vdp.framebufferAccess || (m32x.vdp.latch.mode != 0 && m32x.vdp.framebufferSelect != m32x.vdp.framebufferActive) || t < m32x.fillUntil) {
		return t;
	}
	const bool overwrite = A & 0x20000;
	u16* const words = &m32x.vdp.dram[m32x.vdp.bbram];
	const u32 at = A >> 1 & 0xffff;
	if (size == 1) {
		if (!V) {
			return overwrite ? framebufferQueue(t) : t;  // a zero byte doesn't go through
		}
		words[at] = (u16) (A & 1 ? (words[at] & 0xff00) | V : (words[at] & 0x00ff) | V << 8);
		return framebufferQueue(t);
	}
	if (overwrite) {
		if (size == 4) {
			writeFramebuffer(1, 1, A, (u16) (V >> 16), true);
			writeFramebuffer(1, 1, A | 2, (u16) V, true);
			return framebufferQueue(framebufferQueue(t));
		}
		writeFramebuffer(1, 1, A, (u16) V, true);
		return framebufferQueue(t);
	}
	if (size == 4) {
		words[at] = (u16) (V >> 16);
		words[at | 1] = (u16) V;
		return framebufferQueue(framebufferQueue(t));
	}
	words[at] = (u16) V;
	return framebufferQueue(t);
}

// CS3: SDRAM, 256 KiB at 0x06000000. Its timing is in the SH-2's bus controller.
void m32xBusCs3(u32 A, u32* DB, unsigned size, bool write, i32* dmaHax) {
	if ((A & 0x07fc0000) != 0x06000000) {
		if (!write) {
			*DB = 0;
		}
		return;
	}
	if (!write) {
		*DB = ne16_rbo_be32(m32xSdram, A & 0x3fffc);
	} else if (size == 4) {
		if (dmaHax) {
			sh2CodeWrite(A & ~3u, 4);
		} else {
			sh2CodeWriteCpu(A & ~3u, 4);
		}
		ne16_wbo_be32(m32xSdram, A & 0x3fffc, *DB);
	} else {
		const u32 v = *DB >> (((A & 3) ^ (4 - size)) << 3);
		if (dmaHax) {
			sh2CodeWrite(A, size);
		} else {
			sh2CodeWriteCpu(A, size);
		}
		if (size == 1) {
			ne16_wbo_be8(m32xSdram, A & 0x3ffff, (u8) v);
		} else {
			ne16_wbo_be16(m32xSdram, A & 0x3fffe, (u16) v);
		}
	}
}

// Running them.

// Their DMA events due by eff (as sat.c's handlers take them).
static void dmaEvents(i32 eff) {
	while (true) {
		const unsigned n = m32x.dmaAt[1] < m32x.dmaAt[0];
		const i32 et = m32x.dmaAt[n];
		if (et > eff) {
			return;
		}
		m32x.dmaAt[n] = et < SH7095_mem_timestamp ? SH7095_mem_timestamp : SH7095_BusLock ? et + 1 : sh2DmaUpdate(&CPU[n], et);
	}
}

// A piece: on to a time of the threads' (an instruction may take them a little past it).
static void run(u64 until) {
	if (until <= m32x.thread.clock) {
		return;
	}
	const u64 scalar = m32x.thread.scalar;
	u64 span = (until - m32x.thread.clock + scalar - 1) / scalar;
	shEnd = m32x.shTs + (i32) (span < 0x1000000 ? span : 0x1000000);
	windowSet();
	shRunning = true;
	i32 eff;
	do {
		shNext = shEnd < m32x.dmaAt[0] ? shEnd : m32x.dmaAt[0];
		shNext = shNext < m32x.dmaAt[1] ? shNext : m32x.dmaAt[1];
		eff = sh2RunSlice(&shNext);
		dmaEvents(eff);
	} while (eff < shEnd);
	shRunning = false;
	m32x.thread.clock += (u64) (eff - m32x.shTs) * scalar;
	m32x.shTs = eff;
	shEnd = eff;
}

// The mode, and the recompiler set up for it. The SH-2s run a step faster than the console's mode:
// Balanced in their Fast, Fast in their Turbo (wait loops skipped harder, blocks timed less closely).
// Exact stays Exact.
static void modeSet(void) {
	m32xSh2Mode = arq_genMode == MODE_EXACT ? SH2_MODE_EXACT : arq_genMode == MODE_FAST ? SH2_MODE_TURBO : SH2_MODE_FAST;
	sh2JitInit(&shNext);
	sh2JitEnable(m32xCpu == M32X_RECOMPILER);
	sh2QuickOn = m32xCpu != M32X_STEPS;
	setUp = arq_genMode;
	setUpCpu = m32xCpu;
}

static bool modeChanged(void) {
	return setUp != arq_genMode || (setUpCpu != m32xCpu && arq_genMode != MODE_EXACT);
}

// The SH-2s' timestamps from 0 again, where they are (m32x.thread's clock was put back with the rest).
static void rebase(void) {
	sh2ParkSync();
	const i32 shift = m32x.shTs;
	SH7095_mem_timestamp -= shift;
	for (unsigned n = 0; n < 2; ++n) {
		sh2AdjustTS(&CPU[n], -shift);
		if (m32x.dmaAt[n] != SH2_TS_DISABLED) {
			m32x.dmaAt[n] -= shift;
		}
	}
	// (not put up to 0 once it has passed: a CPU can be a little behind, at a time below that)
	m32x.fillUntil = m32x.fillUntil > INT32_MIN + shift ? m32x.fillUntil - shift : INT32_MIN;
	queueEmptyAt = INT32_MIN / 2;
	if (unseen.until < shift) {
		unseen.mask = 0;
	} else {
		unseen.until -= shift;
	}
	slaveWritesForget();
	m32x.shTs = shEnd = 0;
	sh2SlaveSettle();  // (as a state saved here has it)
	sh2FrameStart();  // (Fast: a frame starts the same after a state is loaded as when it goes on)
}

// The clocks put back at frames' ends while the SH-2s ran (a status read of theirs ran the VDP to one).
static u64 putBack;

// The two words fetched last, again from memory: only Exact keeps them, and takes the word at PC from them
// where that is the second. What Balanced or Fast left there would be run as an instruction.
static void fetchAgain(void) {
	for (unsigned n = 0; n < 2; ++n) {
		const u32 at = CPU[n].PC & ~3u;
		CPU[n].IBuffer = sh2JitFetchWord(&CPU[n], at) << 16 | sh2JitFetchWord(&CPU[n], at | 2);
	}
}

void m32xSyncTo(u64 upTo) {
	if (shRunning) {
		return;
	}
	if (modeChanged()) {
		sh2SlaveSettle();
		sh2CachePurge(&CPU[0]);
		sh2CachePurge(&CPU[1]);
		fetchAgain();
		modeSet();
	}
	const u64 behind = md.cpuThread.clock - upTo;  // (the clocks may be put back at a frame's end meanwhile)
	while (m32x.thread.clock < md.cpuThread.clock - behind) {
		const u64 now = md.cpuThread.clock - behind;
		const u64 irq = pwmNextInterrupt();
		u64 until = irq < now ? irq : now;
		const bool atIrq = until == irq;
		if (m32x.io.adapterReset) {
			putBack = 0;
			run(until);
			if (putBack) {
				until -= putBack;
				rebase();
			}
		} else if (until > m32x.thread.clock) {
			m32x.thread.clock = until;  // held in reset: their time stands still
		}
		if (m32x.pwm.thread.clock < until || (atIrq && m32x.pwm.thread.clock == until)) {
			pwmRunTo(until);
		}
	}
	if (m32x.pwm.thread.clock < md.cpuThread.clock - behind) {
		pwmRunTo(md.cpuThread.clock - behind);
	}
}

void m32xSync(void) {
	m32xSyncTo(md.cpuThread.clock);
}

// The cartridge's ROM was changed (a cheat): what was compiled from it goes.
void m32xRomChanged(void) {
	if (md.mega32X) {
		sh2CodeChanged();
	}
}

// Every clock was put back at a frame's end (m32x.thread and the sound's among them): the SH-2s'
// timestamps start again from where they are, once they've stopped.
void m32xClocksReduced(u64 reduce) {
	if (shRunning) {
		putBack += reduce;
		return;
	}
	rebase();
}

// Power and reset.

// In each of the eight areas: a fetch reads through the map whatever the address (one with bit 31 set
// takes its word from the cache after).
static void mapPages(u32 start, u32 end, u16* memory, u32 length) {
	for (u64 base = 0; base < 0x100000000; base += 0x20000000) {
		for (u64 a = start; a <= end; a += 0x10000) {
			SH7095_FastMap[(base + a) >> 16] = (uintptr_t) memory + (a - start) % length - (base + a);
		}
	}
}

// The cartridge's ROM the SH-2s read as plain memory: up to its end or its save memory, 4 MiB at most.
static u32 romPlain(void) {
	const struct MdCart* c = &md.cart;
	if (!c->rom || c->board != MD_BOARD_STANDARD) {
		return 0;
	}
	u32 end = c->romSize * 2 < 0x400000 ? c->romSize * 2 : 0x400000;
	if ((c->ramMode || c->m24c) && c->sramAddr < end) {
		end = c->sramAddr & ~0xffffu;
	}
	return end & ~0xfu;  // (whole lines of the cache)
}

static void cpuReset(bool powerOn) {
	sh2SlaveSettle();
	for (unsigned n = 0; n < 2; ++n) {
		memset(&m32x.cpu[n], 0, sizeof(m32x.cpu[n]));
		m32x.cpu[n].vres.enable = 1;
		sh2Reset(&CPU[n], powerOn, false);
		irqUpdate(n);
	}
}

void m32xLoad(const u8* vectors, const u8* master, const u8* slave) {
	for (int n = 0; n < 128; ++n) {
		m32x.vectors[n] = (u16) (vectors[n * 2] << 8 | vectors[n * 2 + 1]);
	}
	memset(boot, 0, sizeof(boot));
	for (int n = 0; n < 0x2000; ++n) {
		boot[0][n] = (u16) (master[(n & 1023) * 2] << 8 | master[(n & 1023) * 2 + 1]);
		boot[1][n] = (u16) (slave[(n & 511) * 2] << 8 | slave[(n & 511) * 2 + 1]);
	}
	m32xBootMap[0] = (uintptr_t) boot[0];
	m32xBootMap[1] = (uintptr_t) boot[1];
}

void m32xPower(bool reset) {
	threadFrequency(&m32x.thread, md.frequency / 7.0 * 3.0);
	if (!reset) {
		sh2SlaveSettle();
		memset(m32xSdram, 0, sizeof(m32xSdram));
		m32xRomPlain = romPlain();
		mapPages(0, 0x1fffffff, nothing, sizeof(nothing));
		if (m32xRomPlain) {
			// (The last page whole, over the 0xff mdLoad() has after the ROM: only a fetch gets there.)
			mapPages(0x02000000, 0x02000000 + m32xRomPlain - 1, md.cart.rom, (m32xRomPlain + 0xffff) & ~0xffffu);
		}
		mapPages(0x06000000, 0x0603ffff, m32xSdram, sizeof(m32xSdram));
		SH7095_mem_timestamp = 0;
		SH7095_DB = 0;
		SH7095_BusLock = 0;
		sh2Init(&CPU[0], 0, 0, vectorMaster);
		sh2Init(&CPU[1], 1, 1, vectorSlave);
		sh2SetMD5(&CPU[1], true);
		m32x.thread.clock = md.cpuThread.clock;
		m32x.shTs = shEnd = 0;
		queueEmptyAt = INT32_MIN / 2;
		memset(&unseen, 0, sizeof(unseen));
		slaveWritesForget();
		m32x.dmaAt[0] = m32x.dmaAt[1] = SH2_TS_DISABLED;
		m32x.fillUntil = 0;
	}
	cpuReset(!reset);
	modeSet();

	memset(m32x.vdp.dram, 0, sizeof(m32x.vdp.dram));
	memset(m32x.vdp.cram, 0, sizeof(m32x.vdp.cram));
	paletteChanged = true;
	m32x.vdp.mode = m32x.vdp.lines = m32x.vdp.priority = m32x.vdp.dotshift = 0;
	memset(&m32x.vdp.latch, 0, sizeof(m32x.vdp.latch));
	m32x.vdp.autofillLength = 0;
	m32x.vdp.autofillAddress = m32x.vdp.autofillData = 0;
	m32x.vdp.framebufferAccess = m32x.vdp.framebufferActive = m32x.vdp.framebufferSelect = 0;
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
}

// Save states: the 32X, SDRAM, the SH-2s' bus, then each SH-2 (sh2StateAction).

struct M32xState {
	u8* at;
};

void m32xStateBytes(struct M32xState* sm, bool load, void* p, size_t n) {
	if (load) {
		memcpy(p, sm->at, n);
	} else {
		memcpy(sm->at, p, n);
	}
	sm->at += n;
}

size_t m32xStateSize(void) {
	return sizeof(m32x) + sizeof(m32xSdram) + 3 * sizeof(u32) + 2 * offsetof(struct Sh2, which);
}

// After a state is loaded, the bus's fields, which the 32X keeps outside the SH-2s' structs (the SH-2s
// check their own: sh2StateAction), brought back to what the machine itself leaves there. A no-op for any
// state it saved.
static __attribute__((cold)) void busLoaded(void) {
	// The bus time keeps up with the master's, and the frame's end moves both back together. One far from
	// it would overflow, or have the events run for minutes to catch up: it's kept within 2^21 clocks of
	// the master's, which the master's own check keeps within 2^21 of 0.
	enum { NEAR = 1 << 21 };
	i64 const t = CPU[0].timestamp;
	i64 at = SH7095_mem_timestamp;
	SH7095_mem_timestamp = (i32) (at < t - NEAR ? t - NEAR : at > t + NEAR ? t + NEAR : at);
	// The bus is locked only inside a TAS.B, from its read to its write, and a state holds whole
	// instructions (sh2SlaveSettle). A lock left on would hold the SH-2s' DMA off for good. (Its place in
	// a state has the mode instead: stateBus.)
	SH7095_BusLock = 0;
	// (SH7095_DB, the last value on the data bus, can be any 32 bits.)
}

// The port's value the master hasn't seen and the frame buffer's queue, in the 24 bits over a state's mode: which
// port (4 bits), how long from now it's kept (8), and when the queue is empty (12: from 2048 clocks before the
// bus's time, 0 if sooner). The value itself is where m32x's pointer would be. 0 in a state from before these.
static u32 timesPacked(void) {
	u32 bits = 0;
	const i64 kept = (i64) unseen.until - CPU[0].timestamp;
	if (unseen.mask && kept >= 0) {
		bits = (u32) (unseen.mask | unseen.pair << 2) | (u32) (kept < 0xff ? kept : 0xff) << 4;
	}
	const i64 empty = (i64) queueEmptyAt - SH7095_mem_timestamp + 2048;
	return bits | (u32) (empty < 0 ? 0 : empty > 0xfff ? 0xfff : empty) << 12;
}

static void timesUnpack(u32 bits) {
	unseen.mask = bits & 3;
	unseen.pair = bits >> 2 & 3;
	unseen.until = CPU[0].timestamp + (i32) (bits >> 4 & 0xff);
	const u32 empty = bits >> 12;
	queueEmptyAt = empty ? SH7095_mem_timestamp - 2048 + (i32) empty : INT32_MIN / 2;
	slaveWritesForget();
}

static void stateBus(struct M32xState* sm, bool load) {
	m32xStateBytes(sm, load, &SH7095_mem_timestamp, sizeof(u32));
	m32xStateBytes(sm, load, &SH7095_DB, sizeof(u32));
	// The mode it was saved in, 1 up (0: a state from before it was kept), where the bus's lock was, always 0.
	u32 mode = ((u32) setUp + 1) | timesPacked() << 8;
	m32xStateBytes(sm, load, &mode, sizeof(u32));
	const u32 times = mode >> 8;
	mode &= 0xff;
	sh2StateAction(&CPU[0], sm, load);
	sh2StateAction(&CPU[1], sm, load);
	if (load) {
		busLoaded();
		timesUnpack(times);
		// Balanced and Fast leave lines in the caches that memory has moved on from, which Exact would run:
		// another mode's state starts with them empty, as a change of mode does (m32xSync).
		if (mode && mode != (u32) setUp + 1) {
			sh2CachePurge(&CPU[0]);
			sh2CachePurge(&CPU[1]);
		}
		if (mode != (u32) setUp + 1) {
			fetchAgain();
		}
	}
}

void m32xStateSave(u8* at) {
	sh2ParkSync();
	sh2SlaveSettle();
	struct M32xState sm = {at};
	m32xStateBytes(&sm, false, &m32x, sizeof(m32x));
	memcpy(at + offsetof(struct M32x, pwmSample), unseen.value, sizeof(unseen.value));
	m32xStateBytes(&sm, false, m32xSdram, sizeof(m32xSdram));
	stateBus(&sm, false);
}

void m32xReplayPoint(void) {
	sh2CodeReplay();
}

void m32xStateLoad(const u8* at) {
	static u16 before[0x20000];
	void (*pwmSample)(double, double) = m32x.pwmSample;
	struct M32xState sm = {(u8*) at};
	if (modeChanged()) {
		sh2SlaveSettle();
		modeSet();  // (now, so that a state of the same mode goes on with its caches)
	}
	m32xStateBytes(&sm, true, &m32x, sizeof(m32x));
	paletteChanged = true;
	m32x.pwmSample = pwmSample;
	memcpy(unseen.value, at + offsetof(struct M32x, pwmSample), sizeof(unseen.value));
	memcpy(before, m32xSdram, sizeof(m32xSdram));
	m32xStateBytes(&sm, true, m32xSdram, sizeof(m32xSdram));
	sh2CodeLoaded(before, m32xSdram);
	// A damaged state's places in the FIFOs and the frame buffers, to ones there are.
	if (m32x.vdp.fbram + m32x.vdp.bbram != 0x10000 || (m32x.vdp.fbram && m32x.vdp.bbram)) {
		m32x.vdp.framebufferActive &= 1;
		m32x.vdp.fbram = 0x10000 * (m32x.vdp.framebufferActive == 0), m32x.vdp.bbram = 0x10000 * (m32x.vdp.framebufferActive == 1);
	}
	m32x.vdp.mode &= 3, m32x.vdp.latch.mode &= 3, m32x.vdp.dotshift &= 1, m32x.vdp.latch.dotshift &= 1;
	m32x.dreq.fifoAt &= 7, m32x.dreq.fifoCount = m32x.dreq.fifoCount <= 8 ? m32x.dreq.fifoCount : 0;
	m32x.pwm.lfifo.at %= 3, m32x.pwm.lfifo.count = m32x.pwm.lfifo.count <= 3 ? m32x.pwm.lfifo.count : 0;
	m32x.pwm.rfifo.at %= 3, m32x.pwm.rfifo.count = m32x.pwm.rfifo.count <= 3 ? m32x.pwm.rfifo.count : 0;
	m32x.pwm.cycle &= 0xfff, m32x.pwm.timer &= 15, m32x.pwm.periods = m32x.pwm.periods <= 15 ? m32x.pwm.periods : 0;
	m32x.io.romBank &= 3;
	stateBus(&sm, true);
	// The SH-2s' time and a fill's end, near the bus's own.
	i64 const apart = (i64) m32x.shTs - SH7095_mem_timestamp;
	if (apart < -(1 << 22) || apart > 1 << 22) {
		m32x.shTs = SH7095_mem_timestamp;
	}
	if ((i64) m32x.fillUntil - m32x.shTs > 1 << 12) {
		m32x.fillUntil = m32x.shTs;
	}
	shEnd = m32x.shTs;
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
	// (First: what a game reaches most.)
	if (address >= 0xa15120 && address <= 0xa1512f) {
		return m32x.communication[address >> 1 & 7];
	}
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
		data = (u16) (m32x.cpu[0].cmd.active | m32x.cpu[1].cmd.active << 1);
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
		SET(data, 1, 1, mdVdpRefreshing(md.cpuThread.clock) || framebufferEngaged());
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
	// (First: what a game reaches most.)
	if (address >= 0xa15120 && address <= 0xa1512f) {
		u16* word = &m32x.communication[address >> 1 & 7];
		if (lower) {
			*word = (u16) ((*word & 0xff00) | (data & 0x00ff));
		}
		if (upper) {
			*word = (u16) ((*word & 0x00ff) | (data & 0xff00));
		}
		portWritten(false, address >> 1 & 7, 0);
		return;
	}
	if (address == 0xa15100) {
		if (lower) {
			m32x.io.adapterEnable = BIT(data, 0);
			if (BIT(data, 1) == 0) {
				cpuReset(false);
			}
			m32x.io.adapterReset = BIT(data, 1);
		}
		if (upper) {
			m32x.vdp.framebufferAccess = BIT(data, 15);
			windowSet();
		}
	}
	if (address == 0xa15102 && lower) {
		m32x.cpu[0].cmd.active = BIT(data, 0);
		m32x.cpu[1].cmd.active = BIT(data, 1);
		irqUpdate(0);
		irqUpdate(1);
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
			sh2DmaRequest(&CPU[0]);
			sh2DmaRequest(&CPU[1]);
		}
	}
	if (address == 0xa1511a && lower) {
		m32x.io.cartridgeMode = BIT(data, 0);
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
