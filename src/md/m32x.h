/* Copyright (c) 2004-2025 ares team, Near et al
 * Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Ported from ares (ISC); see LICENSES/ISC-ares.txt. */
#ifndef ARQ_GEN_M32X_H
#define ARQ_GEN_M32X_H

#include "../common.h"

#include <stddef.h>

// Sega 32X: two SH-2s (Arqulators cpu/sh2, set up for the 32X by sh2config.h), a frame buffer drawn
// over the Mega Drive's picture, and two channels of pulse-width sound (ares/md/m32x).

struct M32xIrq {
	u8 enable, active;
};

// What the 32X wires to each SH-2: its interrupts, and the sound's DMA request until a transfer.
struct M32xCpu {
	struct M32xIrq pwm, cmd, hint, vint, vres;
	u8 pwmDreq;
};

struct M32xFifo {
	i16 data[3];  // 12 bits, signed
	u32 at, count;
	i16 last;
};

struct M32x {
	u16 vectors[128];
	struct M32xCpu cpu[2];  // master and slave
	// Where the SH-2s are: in the threads' time, and as their bus's timestamp (rebased each frame).
	struct Thread thread;
	i32 shTs;
	i32 dmaAt[2];   // each one's DMA event
	i32 fillUntil;  // a fill of the frame buffer goes on until then

	struct {
		u16 dram[0x20000];  // two frame buffers
		u16 cram[256];
		u32 fbram, bbram;  // where in dram the one shown and the one drawn on start
		u8 mode;           // 0 blank, 1 packed, 2 direct, 3 run-length
		u8 lines;          // 0: 224, 1: 240
		u8 priority;       // 0: the Mega Drive's picture in front, 1: the 32X's
		u8 dotshift;
		u8 autofillLength;
		u16 autofillAddress, autofillData;
		u8 framebufferAccess, framebufferActive, framebufferSelect;
		u8 hblank, vblank;
		struct {
			u8 mode, lines, priority, dotshift;
		} latch;
	} vdp;

	struct {
		struct Thread thread;
		struct M32xFifo lfifo, rfifo;
		u8 lmode, rmode, mono, dreqIRQ, timer;
		u16 cycle;  // 12 bits
		u32 periods, counter;
		i16 lsample, rsample;
		u16 lfifoLatch, rfifoLatch, mfifoLatch;
		double filter[2][2];  // the DC filters' x and y
	} pwm;

	struct {
		u32 vectorLevel4;
		u8 adapterEnable, adapterReset, resetEnable;
		u8 romBank;
		u8 cartridgeMode;
		u8 hperiod, hcounter, hintVblank;
	} io;

	struct {
		u8 vram, dma, active;
		u32 source, target;  // 24 bits
		u16 length;
		u16 fifo[8];
		u32 fifoAt, fifoCount;
	} dreq;

	u16 communication[8];

	void (*pwmSample)(double left, double right);
};

extern struct M32x m32x;
extern u16 m32xSdram[0x20000];

void m32xLoad(const u8* vectors, const u8* master, const u8* slave);
void m32xPower(bool reset);
void m32xClocksReduced(u64 reduce);
// What runs the SH-2s in Balanced and Fast (Exact always goes a step at a time). Where the recompiler can't
// run, M32X_RECOMPILER is M32X_BLOCKS.
enum { M32X_RECOMPILER, M32X_BLOCKS, M32X_STEPS };
extern u8 m32xCpu;
void m32xRomChanged(void);  // by a cheat
void m32xSync(void);  // the 68000 lets the 32X catch up
void m32xSyncTo(u64 until);  // up to a clock it has already passed
void m32xVblank(bool line);
void m32xHblank(bool line);
void m32xScanline(u32* pixels, u32 y, int dots);  // dots: a pixel's on the canvas (1: a compact row)
struct M32xLine;
// The same in two halves: the line as it is now in the frame buffer (false if it has none), then put over the
// Mega Drive's line, where and when it is drawn. Every line taken is drawn, in order (the palette's changes).
bool m32xLineTake(struct M32xLine* l, u32 y);
void m32xLineDraw(u32* pixels, const struct M32xLine* l, int dots);
u16 m32xCartRead(unsigned upper, unsigned lower, u32 address, u16 data);
void m32xCartWrite(unsigned upper, unsigned lower, u32 address, u16 data);
u16 m32xReadExternal(unsigned upper, unsigned lower, u32 address, u16 data);
void m32xWriteExternal(unsigned upper, unsigned lower, u32 address, u16 data);
// Whether the 68000 reaches the 32X at an address in $a10000-$bfffff: its name or its registers.
static inline bool m32xIo(u32 address) {
	return (address >= 0xa15100 && address <= 0xa153ff) || (address >= 0xa130ec && address <= 0xa130ef);
}
u16 m32xReadExternalIO(unsigned upper, unsigned lower, u32 address, u16 data);
void m32xWriteExternalIO(unsigned upper, unsigned lower, u32 address, u16 data);
// Save states: the 32X with its SH-2s and SDRAM.
size_t m32xStateSize(void);
void m32xStateSave(u8* at);
void m32xStateLoad(const u8* at);
void m32xReplayPoint(void);  // (md.c replayPoint)

#endif
