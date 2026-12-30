/* Copyright (c) 2004-2025 ares team, Near et al
 * Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Ported from ares (ISC); see LICENSES/ISC-ares.txt. */
#ifndef ARQ_GEN_MCD_H
#define ARQ_GEN_MCD_H

#include "../common.h"
#include "../compactdisc.h"
#include "m68k.h"  // Arqulators' cpu/m68k

// Sega Mega CD, ares's (ares/md/mcd): the second 68000 with what it carries along as its clock moves on
// (the CD drive and its controller, the graphics chip, the timer and the PCM chip).
// (mcd.c has the chips, mcdcpu.c the processor, its registers and both buses.)

struct McdIrq {
	u8 enable, pending;
};

struct McdCdc {
	u16 ram[8192];
	u8 address;
	u16 stopwatch;
	struct {
		struct McdIrq line, decoder, transfer, command;
	} irq;
	struct {
		u8 fifo[8];
		u8 read, write, empty;
	} command;
	struct {
		u8 fifo[8];
		u8 read, write, empty, enable, active, busy, wait;
	} status;
	struct {
		u8 destination;
		u32 address;
		u16 source, target, pointer, length;
		u8 enable, active, busy, wait, ready, completed;
	} transfer;
	struct {
		u8 enable, mode, form, valid;
	} decoder;
	struct {
		u8 minute, second, frame, mode;
	} header;
	struct {
		u8 file, channel, submode, coding;
	} subheader;
	struct {
		u8 head, mode, form, commandBreak, modeByteCheck, erasureRequest, writeRequest, pCodeCorrection, qCodeCorrection;
		u8 autoCorrection, errorCorrection, edcCorrection, correctionWrite, descramble, syncDetection, syncInterrupt;
		u8 erasureCorrection, statusTrigger, statusControl;
	} control;
};

struct McdGpu {
	struct McdIrq irq;
	struct {
		struct {
			u8 background, foreground;
		} color;
		u16 data;
	} font;
	struct {
		u8 repeat;
		struct {
			u8 size;  // 0: 16x16, 1: 32x32
		} tile;
		struct {
			u8 size;  // 0: 1x1, 1: 16x16
			u32 base, address;
		} map;
	} stamp;
	struct {
		u32 base;
		u8 offset, vcells, vdots;
		u16 hdots;
		u32 address;
	} image;
	struct {
		u32 base, address;
	} vector;
	u8 active;
	u32 counter, period;
};

struct McdPcm {
	u8 ram[65536];
	struct {
		u8 enable, bank, channel;
	} io;
	struct {
		u8 enable, envelope, pan;
		u16 step, loop;
		u8 start;
		u32 address;
	} channels[8];
};

// The drive's controller, a NEC uPD75006 (done at a high level, as in ares), and its DAC.
enum {
	CDD_STOPPED, CDD_PLAYING, CDD_SEEKING, CDD_SCANNING, CDD_PAUSED, CDD_DOOR_OPENED, CDD_CHECKSUM_ERROR, CDD_COMMAND_ERROR,
	CDD_FUNCTION_ERROR, CDD_READING_TOC, CDD_TRACKING, CDD_NO_DISC, CDD_LEAD_OUT, CDD_LEAD_IN, CDD_TRAY_MOVING, CDD_TEST,
};

struct McdCdd {
	struct McdIrq irq;
	u16 counter;
	struct {
		u8 rate, deemphasis;
		u16 attenuator, attenuated;
	} dac;
	struct {
		u8 status, seeking;
		u16 latency;
		i32 sector;
		u16 sample;
		u8 track, tocRead, subcodePosition;
	} io;
	u8 hostClockEnable, statusPending;  // statusPending: unused, kept for the saved state's layout
	u8 status[10], command[10];
	u16 subcode[64];
};

struct Mcd {
	struct M68000 m68k;
	struct Thread thread;
	// An instruction stopped part way is run again from its start when this processor is next run, as
	// the Mega Drive's Z80 is (md/apu.c): the registers as they were, the bus events already done
	// skipped (reads answered from the log), and the one it stopped in gone on with.
	struct M68000 start;
	bool running;
	u32 done, at, stage;
	u32 logged, logAt;
	u16 log[128];
	u8 choice;        // what this run of the processor is: see mcdcpu.c
	Yield yield;

	u16 bios[65536];
	u16 pram[262144];  // program RAM
	u16 wram[131072];  // word RAM
	u8 bram[8192];     // backup RAM
	// A backup RAM cartridge in the cartridge slot (not in ares): its size code at $400001 (8 KiB << it;
	// 0: none), its memory on the odd bytes of $600000-$6fffff, and the switch at $7fffff that lets it
	// be written (bit 0).
	u8 cartRam[512 << 10];
	u8 cartRamId, cartRamWritable;
	struct {
		u16 divider, dma;
		double pcm;
	} counter;
	struct {
		u8 red, green;
	} led;
	struct {
		struct McdIrq irq;
	} external;
	struct {
		u8 cfm, cfs;
		u16 command[8], status[8];
	} communication;
	struct {
		struct McdIrq irq;
		u8 frequency, counter;
	} timer;
	struct {
		u8 run, request, halt;
		u16 wramLatch;
		u8 wramSwitchRequest, wramSwitch, wramSelect, wramMode, wramPriority, pramBank, pramProtect;
		u32 vectorLevel4;
	} io;
	struct {
		u8 pending;
		struct McdIrq reset, subcode;
	} irq;
	struct McdCdc cdc;
	struct McdGpu gpu;
	struct McdPcm pcm;
	struct McdCdd cdd;
	struct CompactDisc* disc;
	// For the tools: called as the processor starts each thing it does (an instruction, an interrupt, a halted wait).
	void (*trace)(u32 pc, u32 extra);
	void (*pcmSample)(double left, double right);
	void (*cddSample)(double left, double right);
};

extern struct Mcd mcd;

// One of the interrupt sources asked for, or withdrew: true if that changed anything.
bool mcdIrqRaise(struct McdIrq* irq);
bool mcdIrqLower(struct McdIrq* irq);

void mcdCdcClock(void);
void mcdCdcLineSettle(void);
bool mcdCdcDecode(i32 sector);
u8 mcdCdcRead(void);
void mcdCdcWrite(u8 data);
void mcdCdcPower(void);
// After a state is loaded: the sub 68000 checked (m68kLoaded).
void mcdCpuLoaded(void);
void mcdStateLoaded(void);  // a state's counters and places in tables, brought into their ranges
void mcdCpuOwing(u32 clocks[4], bool loaded);  // a state's: the clocks not passed on yet, given or taken
void mcdCdcTransferDma(void);
u16 mcdCdcTransferRead(bool taker);

void mcdGpuStep(u32 clocks);
void mcdGpuStart(void);
void mcdGpuPower(void);

void mcdPcmClock(void);
u8 mcdPcmRead(u32 address, u8 data);
void mcdPcmWrite(u32 address, u8 data);
void mcdPcmPower(void);

void mcdCddClock(void);
void mcdCddSample(void);
void mcdCddProcess(void);
void mcdCddInsert(void);
void mcdCddEject(void);  // the tray opened by the player, to change the disc (ares has none)
void mcdCddPower(void);
bool mcdDiscRead(i32 sector, u8 data[2352]);  // a sector as it is on the disc; false if there is no disc

// mcdcpu.c: the processor and its buses.
void mcdProgramWrite(u32 address, u16 data);
bool mcdWrite(unsigned upper, unsigned lower, u32 address, u16 data);  // its own bus, for the controller's DMA
extern bool mcdFlagComing;  // the main 68000 is about to write a register the sub one reads
void mcdRun(void);                // until it is ahead of the main 68000
void mcdPower(bool reset);
void mcdLoad(const u8* bios, size_t size, struct CompactDisc* disc);  // 128 KiB of BIOS; the disc may be NULL
// The main 68000's side.
u16 mcdReadExternal(unsigned upper, unsigned lower, u32 address, u16 data);
void mcdWriteExternal(unsigned upper, unsigned lower, u32 address, u16 data);
u16 mcdReadExternalIO(unsigned upper, unsigned lower, u32 address, u16 data);
void mcdWriteExternalIO(unsigned upper, unsigned lower, u32 address, u16 data);

#endif
