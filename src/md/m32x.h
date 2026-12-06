/* Copyright (c) 2004-2025 ares team, Near et al
 * Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Ported from ares (ISC); see LICENSES/ISC-ares.txt. */
#ifndef ARQ_GEN_M32X_H
#define ARQ_GEN_M32X_H

#include "../sh2.h"

// Sega 32X: two SH-2s, a frame buffer drawn over the Mega Drive's picture, and two channels of
// pulse-width sound (ares/md/m32x).

#define M32X_LOG 256

struct M32xIrq {
	u8 enable, active;
};

// One of the two processors, with what it takes to stop it in the middle of an instruction and run that
// instruction again from its start later (m32x.c).
struct M32xCpu {
	struct SH2 sh;  // first: the SH-2's code is handed this
	struct Thread thread;
	u16 boot[1024];
	u32 bootMask;
	struct M32xIrq pwm, cmd, hint, vint, vres;
	i32 cyclesUntilSh2Sync, cyclesUntilM68kSync;

	struct SH2Registers start;  // the registers when the unit under way began
	u32 startExceptions;
	bool running;            // a unit is under way
	bool leanStep;           // it is a lean unit (leanRun) stopped in its clock step
	bool nested;             // it is being run by the other one, which waits for it (catchUp)
	bool handedOver;         // it switched to the other one already (catchUp found more than lean units)
	u32 done, at;            // the events it has finished; the one this run of it is at
	u32 stage;               // where the event under way stopped (0: not started)
	struct Thread* waiting;  // the part it stopped to let catch up
	u64 log[M32X_LOG];       // what its finished events saw

	// Fast: a poll that turns without anything changing (see pollSkip).
	u32 touches;  // bus accesses a poll can't skip: writes, reads but of comm registers, SDRAM, a still VDP status
	u32 pollHead, pollLeft, pollTouches;
	u64 pollClock;
	u32 pollReads[8], pollReadCount;  // the words a poll read over the bus in its last turn (9: more)
	bool pollPwm, parkPwm;  // it read the PWM's queues (in its last turn; in the wait parked)
	struct SH2Registers pollRegs;
	// (its writes to SDRAM in its last turn, and the last one; a poll that counts its turns writes one word
	// each turn, by the same step each time: see pollSkip)
	u32 pollWrites, pollWriteAt, pollWriteSize, pollWriteData;
	u32 pollCountAt, pollCountSize, pollCountData, pollCountStep;
	// Parked: run on ahead in whole turns of a wait, put back to its first turn after anything that could
	// end it (see park).
	bool parked;
	u32 parkPer, parkTurns;
	u32 parkReg, parkCount;  // the register a countdown counts down by one a turn (16: none), from
	u32 parkReads[8], parkReadCount;  // what the wait reads over the bus (pollReads), when it is a poll
	bool parkCounts;  // a poll that counts its turns in SDRAM: the word, its size, its value then, its step
	u32 parkCountAt, parkCountSize, parkCountData, parkCountStep;
	u64 parkClock;
	i32 parkSh2Sync;
	struct FRT parkFrt;
	struct WDT parkWdt;
	Yield yield;
};

struct M32xFifo {
	i16 data[3];  // 12 bits, signed
	u32 at, count;
	i16 last;
};

struct M32x {
	u16 vectors[128];
	u16 sdram[0x20000];
	struct M32xCpu shm, shs;  // master and slave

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
		i32 framebufferWait;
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
	void (*trace)(int slave, u32 pc, u32 hash);
};

extern struct M32x m32x;

void m32xLoad(const u8* vectors, const u8* master, const u8* slave);
void m32xPower(bool reset);
void m32xClocksReduced(u64 reduce);
void m32xJitFlush(void);  // memory changed under the compiled code (a state loaded)
void m32xJitReplay(bool loaded);  // a replay point: the compiled code put as if compiled afresh
extern bool m32xJitOn;
void m32xSync(void);  // the 68000 lets the 32X catch up
void m32xVblank(bool line);
void m32xHblank(bool line);
// The writes to each 256 bytes of SDRAM so far (wrapping): compiled code from there is checked by them.
extern u32 m32xSdramWrites[1024];
// The pages with blocks linked to (m32xjit.inc), and the call that unlinks them when one is written.
extern u16 m32xSdramCode[1024];  // by SDRAM page: its 16-byte parts with code linked to (bit n: part n)
void m32xSdramCodeWritten(u32 address);
void m32xScanline(u32* pixels, u32 y, int dots);  // dots: a pixel's on the canvas (1: a compact row)
// The same in two halves: the line's pixels as they are now (false if it has none), then put over the
// Mega Drive's line, where and when it is drawn.
bool m32xLineDecode(u16* line, u32 y, u16* flip);
void m32xLineCompose(u32* pixels, const u16* line, u32 flip, int dots);
u16 m32xCartRead(unsigned upper, unsigned lower, u32 address, u16 data);
void m32xCartWrite(unsigned upper, unsigned lower, u32 address, u16 data);
u16 m32xReadExternal(unsigned upper, unsigned lower, u32 address, u16 data);
void m32xWriteExternal(unsigned upper, unsigned lower, u32 address, u16 data);
u16 m32xReadExternalIO(unsigned upper, unsigned lower, u32 address, u16 data);
void m32xWriteExternalIO(unsigned upper, unsigned lower, u32 address, u16 data);

#endif
