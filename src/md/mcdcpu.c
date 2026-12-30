/* Copyright (c) 2004-2025 ares team, Near et al
 * Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Ported from ares (ISC); see LICENSES/ISC-ares.txt. */
#include "mcd.h"
#include "md.h"

#include <stdlib.h>
#include <string.h>

// Sega Mega CD: its 68000, the registers, and the two buses (ares/md/mcd).
//
// The processor keeps a clock, and everything else in the unit is clocked from it as it steps. In ares
// it hands over to the main 68000 whenever its clock passes that one's, anywhere in an instruction. As
// with the Mega Drive's Z80 (apu.c), an instruction that has to stop is abandoned and run again from
// its start the next time, with what it had already done skipped.

static const u16 Unmapped = 0;

// The clocks moved on: what hangs off them (step: the processor's clock too).
static void stepUnit(u32 clocks) {
	if (mcd.gpu.active) {
		mcdGpuStep(clocks);
	}

	mcd.counter.divider += clocks;
	while (mcd.counter.divider >= 384) {
		mcd.counter.divider -= 384;
		mcdCdcClock();
		mcdCddClock();
		if (mcd.timer.frequency && !mcd.timer.counter--) {
			mcd.timer.counter = mcd.timer.frequency;
			mcdIrqRaise(&mcd.timer.irq);
		}
		mcdPcmClock();
	}

	mcd.counter.dma += clocks;
	if (mcd.counter.dma >= 6) {
		u8 to = mcd.cdc.transfer.destination;
		if (mcd.cdc.transfer.active && (to == 4 || to == 5 || to == 7)) {
			while (mcd.counter.dma >= 6) {
				mcd.counter.dma -= 6;
				mcdCdcTransferDma();
			}
		} else {
			mcd.counter.dma %= 6;  // (no transfer to run: the DMA's turns pass)
		}
	}

	mcd.counter.pcm += clocks;
	while (mcd.counter.pcm >= 12500000 / 44100.0) {
		mcd.counter.pcm -= 12500000 / 44100.0;
		mcdCddSample();
	}
}

static void step(u32 clocks) {
	stepUnit(clocks);
	mcd.thread.clock += mcd.thread.scalar * clocks;
}

// How many clocks the unit can go on without anything happening in it: to the divider's next turn (the
// CD controller and drive, the timer, the PCM chip), the drive's next sample, the graphics chip's next
// line and the DMA's next word (rounded down: at worst it's stepped early, with nothing to do).
static u32 unitQuiet(void) {
	u32 quiet = 384u - mcd.counter.divider;
	double sample = 12500000 / 44100.0 - mcd.counter.pcm;
	u32 toSample = sample > 0 ? (u32) sample : 0;
	if (toSample < quiet) {
		quiet = toSample;
	}
	if (mcd.gpu.active && mcd.gpu.period - mcd.gpu.counter < quiet) {
		quiet = mcd.gpu.period - mcd.gpu.counter;
	}
	u8 to = mcd.cdc.transfer.destination;
	if (mcd.cdc.transfer.active && (to == 4 || to == 5 || to == 7) && 6u - mcd.counter.dma < quiet) {
		quiet = 6u - mcd.counter.dma;
	}
	return quiet;
}

static void resetCpu(void);

// The registers at $ff8000.

static u16 readIO(unsigned upper, unsigned lower, u32 address, u16 data) {
	address = 0xff8000 | (address & 0x1ff);
#define SET(lo, hi, value) data = (u16) ((data & ~(((1u << ((hi) - (lo) + 1)) - 1) << (lo))) | ((u32) (value) & ((1u << ((hi) - (lo) + 1)) - 1)) << (lo))
	if (address == 0xff8000) {
		data = (u16) (1 | mcd.led.red << 8 | mcd.led.green << 9);  // the peripherals are ready; version 0
	}
	if (address == 0xff8002) {
		data = (u16) ((!mcd.io.wramMode ? !mcd.io.wramSwitch : mcd.io.wramSelect) << 0 | (!mcd.io.wramMode ? mcd.io.wramSwitch : mcd.io.wramSwitchRequest) << 1 |
		              mcd.io.wramMode << 2 | mcd.io.wramPriority << 3 | mcd.io.pramProtect << 8);
	}
	if (address == 0xff8004) {
		data = (u16) (mcd.cdc.address | mcd.cdc.transfer.destination << 8 | mcd.cdc.transfer.ready << 14 | mcd.cdc.transfer.completed << 15);
	}
	if (address == 0xff8006) {
		if (lower) {
			SET(0, 7, mcdCdcRead());
		}
		if (upper) {
			SET(8, 15, Unmapped);
		}
	}
	if (address == 0xff8008) {
		data = mcdCdcTransferRead(mcd.cdc.transfer.destination == 3);
	}
	if (address == 0xff800a) {
		data = (u16) (mcd.cdc.transfer.address >> 3);
	}
	if (address == 0xff800c) {
		data = mcd.cdc.stopwatch & 0xfff;
	}
	if (address == 0xff800e) {
		data = (u16) (mcd.communication.cfs | mcd.communication.cfm << 8);
	}
	if (address >= 0xff8010 && address <= 0xff801f) {
		data = mcd.communication.command[(address - 0xff8010) >> 1 & 7];
	}
	if (address >= 0xff8020 && address <= 0xff802f) {
		data = mcd.communication.status[(address - 0xff8020) >> 1 & 7];
	}
	if (address == 0xff8030) {
		data = mcd.timer.frequency;
	}
	if (address == 0xff8032) {
		data = (u16) (mcd.gpu.irq.enable << 1 | mcd.external.irq.enable << 2 | mcd.timer.irq.enable << 3 | mcd.cdd.irq.enable << 4 |
		              mcd.cdc.irq.line.enable << 5 | mcd.irq.subcode.enable << 6);
	}
	if (address == 0xff8034) {
		data = 0;
	}
	if (address == 0xff8036) {
		const struct DiscTrack* track = mcd.disc ? &mcd.disc->session.tracks[mcd.cdd.io.track & 0x7f] : NULL;
		data = (u16) (mcd.cdd.hostClockEnable << 2 | (track && discTrackIsData(track)) << 8);
	}
	if (address >= 0xff8038 && address <= 0xff8041) {
		u32 index = address - 0xff8038;
		data = (u16) (mcd.cdd.status[index | 1] | mcd.cdd.status[index | 0] << 8);
	}
	if (address >= 0xff8042 && address <= 0xff804b) {
		u32 index = address - 0xff8042;
		data = (u16) (mcd.cdd.command[index | 1] | mcd.cdd.command[index | 0] << 8);
	}
	if (address == 0xff804c) {
		data = (u16) (mcd.gpu.font.color.background | mcd.gpu.font.color.foreground << 4);
	}
	if (address == 0xff804e) {
		data = mcd.gpu.font.data;
	}
	if (address >= 0xff8050 && address <= 0xff8057) {
		u32 index = 12 - ((address - 0xff8050) << 1);
		u32 foreground = mcd.gpu.font.color.foreground, background = mcd.gpu.font.color.background;
		data = 0;
		for (u32 n = 0; n < 4; ++n) {
			data |= (u16) ((BIT(mcd.gpu.font.data, index | n) ? foreground : background) << (n * 4));
		}
	}
	if (address == 0xff8058) {
		data = (u16) (mcd.gpu.stamp.repeat | mcd.gpu.stamp.tile.size << 1 | mcd.gpu.stamp.map.size << 2 | mcd.gpu.active << 15);
	}
	if (address == 0xff805a) {
		data = (u16) ((mcd.gpu.stamp.map.base >> 9 & 0x1ff) << 7);
	}
	if (address == 0xff805c) {
		data = mcd.gpu.image.vcells;
	}
	if (address == 0xff805e) {
		data = (u16) ((mcd.gpu.image.base >> 5 & 0x1fff) << 3);
	}
	if (address == 0xff8060) {
		data = mcd.gpu.image.offset;
	}
	if (address == 0xff8062) {
		data = mcd.gpu.image.hdots;
	}
	if (address == 0xff8064) {
		data = mcd.gpu.image.vdots;
	}
	if (address == 0xff8066) {
		data = (u16) ((mcd.gpu.vector.base >> 3 & 0x7fff) << 1);
	}
	if (address == 0xff8068) {
		data = (u16) (mcd.cdd.io.subcodePosition << 1);
	}
	if (address >= 0xff8100 && address <= 0xff81ff) {
		data = mcd.cdd.subcode[(address - 0xff8100) >> 1 & 63];
	}
#undef SET
	return data;
}

static void writeIO(unsigned upper, unsigned lower, u32 address, u16 data) {
	address = 0xff8000 | (address & 0x1ff);
	if (address == 0xff8000) {
		if (lower && !BIT(data, 0)) {
			mcdCddPower();  // the peripherals reset (it should take about a tenth of a second)
		}
		if (upper) {
			mcd.led.red = BIT(data, 8);
			mcd.led.green = BIT(data, 9);
		}
	}
	if (address == 0xff8002) {
		// An 8-bit register: every write goes to the low byte.
		if (mcd.io.wramSelect != BIT(data, 0)) {
			mcd.io.wramSwitchRequest = 0;
		}
		mcd.io.wramSelect = BIT(data, 0);
		mcd.io.wramMode = BIT(data, 2);
		mcd.io.wramPriority = BITS(data, 3, 4);
		if (mcd.io.wramSelect) {
			mcd.io.wramSwitch = 0;
		}
	}
	if (address == 0xff8004) {
		if (lower) {
			mcd.cdc.address = data & 31;
		}
		if (upper) {
			mcd.cdc.transfer.destination = BITS(data, 8, 10);
			mcd.cdc.transfer.address = 0;
			mcd.cdc.transfer.completed = 0;  // (only this, and a transfer begun, takes the end's flag back)
		}
	}
	if (address == 0xff8006 && lower) {
		mcdCdcWrite((u8) data);
	}
	if (address == 0xff8008) {
		mcdCdcTransferRead(mcd.cdc.transfer.destination == 3);  // (a word written there is one passed over)
	}
	if (address == 0xff800a) {
		mcd.cdc.transfer.address = (u32) data << 3;
	}
	if (address == 0xff800c) {
		mcd.cdc.stopwatch = 0;
	}
	if (address == 0xff800e) {
		mcd.communication.cfs = (u8) data;
	}
	if (address >= 0xff8020 && address <= 0xff802f) {
		u16* status = &mcd.communication.status[(address - 0xff8020) >> 1 & 7];
		if (lower) {
			*status = (u16) ((*status & 0xff00) | (data & 0x00ff));
		}
		if (upper) {
			*status = (u16) ((*status & 0x00ff) | (data & 0xff00));
		}
	}
	if (address == 0xff8030) {
		mcd.timer.counter = mcd.timer.frequency = (u8) data;
	}
	if (address == 0xff8032 && lower) {
		mcd.gpu.irq.enable = BIT(data, 1);
		mcd.external.irq.enable = BIT(data, 2);
		mcd.timer.irq.enable = BIT(data, 3);
		mcd.cdd.irq.enable = BIT(data, 4);
		mcd.cdc.irq.line.enable = BIT(data, 5);
		mcd.irq.subcode.enable = BIT(data, 6);
	}
	if (address == 0xff8034) {
		// (ares also puts a de-emphasis filter on the stream here, which is its frontend's sound, not the chip's.)
		mcd.cdd.dac.rate = BIT(data, 1);
		mcd.cdd.dac.deemphasis = BITS(data, 2, 3);
		mcd.cdd.dac.attenuator = (u16) ((mcd.cdd.dac.attenuator & 0x3f) | (data & 0xffc0));
	}
	if (address == 0xff8036 && lower) {
		// (Turning HOCK on raises nothing by itself: level 4 comes with the drive's status.)
		mcd.cdd.hostClockEnable = BIT(data, 2);
		mcd.cdd.counter = 0;
	}
	if (address >= 0xff8042 && address <= 0xff804b) {
		u32 index = address - 0xff8042;
		if (lower) {
			mcd.cdd.command[index | 1] = data & 15;
		}
		if (upper) {
			mcd.cdd.command[index | 0] = data >> 8 & 15;
		}
		if (lower && (index | 1) == 9) {
			mcdCddProcess();
		}
	}
	if (address == 0xff804c) {
		mcd.gpu.font.color.background = data & 15;
		mcd.gpu.font.color.foreground = data >> 4 & 15;
	}
	if (address == 0xff804e) {
		if (lower) {
			mcd.gpu.font.data = (u16) ((mcd.gpu.font.data & 0xff00) | (data & 0x00ff));
		}
		if (upper) {
			mcd.gpu.font.data = (u16) ((mcd.gpu.font.data & 0x00ff) | (data & 0xff00));
		}
	}
	if (address == 0xff8058 && lower) {
		mcd.gpu.stamp.repeat = BIT(data, 0);
		mcd.gpu.stamp.tile.size = BIT(data, 1);
		mcd.gpu.stamp.map.size = BIT(data, 2);
	}
	if (address == 0xff805a) {
		mcd.gpu.stamp.map.base = (mcd.gpu.stamp.map.base & 0x7f) | (u32) (data >> 5) << 7;
	}
	if (address == 0xff805c) {
		mcd.gpu.image.vcells = data & 31;
	}
	if (address == 0xff805e) {
		mcd.gpu.image.base = (mcd.gpu.image.base & 0x1f) | (u32) (data >> 3) << 5;
	}
	if (address == 0xff8060) {
		mcd.gpu.image.offset = data & 63;
	}
	if (address == 0xff8062) {
		mcd.gpu.image.hdots = data & 0x1ff;
	}
	if (address == 0xff8064) {
		mcd.gpu.image.vdots = (u8) data;
	}
	if (address == 0xff8066) {
		mcd.gpu.vector.base = (mcd.gpu.vector.base & 7) | (u32) (data >> 1) << 3;
		mcdGpuStart();
	}
}

// The processor's own bus.

static u16 busRead(unsigned upper, unsigned lower, u32 address, u16 data) {
	address &= 0xffffff;
	if (address <= 0x07ffff) {
		return mcd.pram[address >> 1];
	}
	if (address <= 0x0bffff) {
		if (mcd.io.wramMode == 0) {
			if (mcd.io.wramSwitch == 0) {
				return data;
			}
			return mcd.wram[(address & 0x3ffff) >> 1];
		}
		// The window on the other half, a dot to a byte.
		u32 ofs = BIT(address, 1) ? 0 : 8;
		u16 word = mcd.wram[((address >> 1 & 0x1ffff) & ~1u) | !mcd.io.wramSelect];
		return (u16) ((word >> (4 + ofs) & 15) << 8 | (word >> ofs & 15));
	}
	if (address >= 0x0c0000 && address <= 0x0dffff) {
		if (mcd.io.wramMode == 1) {
			return mcd.wram[((address & 0x1ffff) & ~1u) | !mcd.io.wramSelect];
		}
		return data;
	}
	if (address >= 0xfe0000 && address <= 0xfeffff) {
		if (!lower) {
			return data;
		}
		return mcd.bram[address >> 1 & 0x1fff];
	}
	if (address >= 0xff0000 && address <= 0xff7fff) {
		if (!lower) {
			return data;
		}
		return mcdPcmRead(address >> 1, (u8) data);
	}
	if (address >= 0xff8000) {
		return readIO(upper, lower, address, data);
	}
	return data;
}

// False if it can't be done yet: word RAM is with the main 68000 (the write waits for it).
static bool busWrite(unsigned upper, unsigned lower, u32 address, u16 data) {
	address &= 0xffffff;
	if (address <= 0x07ffff && address >= (u32) mcd.io.pramProtect << 9) {
		u16* word = &mcd.pram[address >> 1];
		if (upper) {
			*word = (u16) ((*word & 0x00ff) | (data & 0xff00));
		}
		if (lower) {
			*word = (u16) ((*word & 0xff00) | (data & 0x00ff));
		}
		return true;
	}
	if (address >= 0x080000 && address <= 0x0bffff) {
		if (mcd.io.wramMode == 0) {
			if (mcd.io.wramSwitch == 0) {
				return false;
			}
			u16* word = &mcd.wram[(address & 0x3ffff) >> 1];
			if (upper) {
				*word = (u16) ((*word & 0x00ff) | (data & 0xff00));
			}
			if (lower) {
				*word = (u16) ((*word & 0xff00) | (data & 0x00ff));
			}
		} else {
			u32 ofs = BIT(address, 1) ? 0 : 8;
			u16* word = &mcd.wram[((address >> 1 & 0x1ffff) & ~1u) | !mcd.io.wramSelect];
			u32 high = *word >> (4 + ofs) & 15, low = *word >> ofs & 15;
			u32 newHigh = data >> 8 & 15, newLow = data & 15;
			bool writeHigh = false, writeLow = false;
			switch (mcd.io.wramPriority) {
			case 0:  // every dot
				writeHigh = upper, writeLow = lower;
				break;
			case 1:  // only under: where there is nothing yet
				writeHigh = upper && !high, writeLow = lower && !low;
				break;
			case 2:  // only over: dots that aren't nothing
				writeHigh = upper && newHigh, writeLow = lower && newLow;
				break;
			}
			if (writeHigh) {
				*word = (u16) ((*word & ~(15u << (4 + ofs))) | newHigh << (4 + ofs));
			}
			if (writeLow) {
				*word = (u16) ((*word & ~(15u << ofs)) | newLow << ofs);
			}
			return true;
		}
		// (ares goes on to the checks below from its 2 Mbit branch; none of them match this address.)
		return true;
	}
	if (address >= 0x0c0000 && address <= 0x0dffff) {
		if (mcd.io.wramMode == 1) {
			u16* word = &mcd.wram[((address & 0x1ffff) & ~1u) | !mcd.io.wramSelect];
			if (upper) {
				*word = (u16) ((*word & 0x00ff) | (data & 0xff00));
			}
			if (lower) {
				*word = (u16) ((*word & 0xff00) | (data & 0x00ff));
			}
		}
	}
	if (address >= 0xfe0000 && address <= 0xfeffff) {
		if (lower) {
			mcd.bram[address >> 1 & 0x1fff] = (u8) data;
		}
		return true;
	}
	if (address >= 0xff0000 && address <= 0xff7fff) {
		if (lower) {
			mcdPcmWrite(address >> 1, (u8) data);
		}
		return true;
	}
	if (address >= 0xff8000) {
		writeIO(upper, lower, address, data);
	}
	return true;
}

// For the CD controller's DMA. False if word RAM is with the main 68000: the DMA waits for it.
// The CD controller's writes to program RAM, which its write protection doesn't stop.
void mcdProgramWrite(u32 address, u16 data) {
	u8 protect = mcd.io.pramProtect;
	mcd.io.pramProtect = 0;
	busWrite(1, 1, address & 0x7fffe, data);
	mcd.io.pramProtect = protect;
}

bool mcdWrite(unsigned upper, unsigned lower, u32 address, u16 data) {
	return busWrite(upper, lower, address, data);
}

// The processor's bus events, run or skipped (see the top).

static inline bool replaying(void) {
	return mcd.at < mcd.done;
}

static inline void finish(void) {
	mcd.stage = 0;
	mcd.done++;
	mcd.at++;
}

#define YIELD(id) \
	if (md.cpuThread.clock < mcd.thread.clock) { \
		mcd.stage = (id); \
		YIELD_JUMP(mcd.yield); \
	} \
	/* fall through */ \
case (id):

// Balanced and Fast: the clocks of the instruction under way (owed), added to the processor's clock at
// its end; and those the rest of the unit hasn't had yet (held), given to it once it has something to do
// (quiet: unitQuiet), before the processor reaches anything but program RAM (the registers, word RAM, the
// PCM chip), and before the main 68000 has its turn. So the unit moves on in the instruction it would have
// at each of its bus cycles, but stepped once for many instructions. (Exact steps at each, as ares does.)
static u32 owed, held, quiet;
bool mcdFlagComing;

static inline void settle(void) {
	mcd.thread.clock += mcd.thread.scalar * owed;
	held += owed;
	owed = 0;
	if (held) {
		u32 clocks = held;
		held = 0;
		stepUnit(clocks);
	}
	quiet = unitQuiet();
}

static inline void instructionDone(void) {
	mcd.thread.clock += mcd.thread.scalar * owed;
	held += owed;
	owed = 0;
	if (held >= quiet) {
		u32 clocks = held;
		held = 0;
		stepUnit(clocks);
		quiet = unitQuiet();
	}
}

static void eventIdle(u32 clocks) {
	if (replaying()) {
		mcd.at++;
		return;
	}
	if (arq_genMode != MODE_EXACT) {
		owed += clocks;
	} else {
		step(clocks);
	}
	finish();
}

static void eventWait(u32 clocks) {
	if (replaying()) {
		mcd.at++;
		return;
	}
	if (arq_genMode != MODE_EXACT) {
		owed += clocks;  // (Balanced and Fast stop only at the end of an instruction: see mcdLoop)
		finish();
		return;
	}
	switch (mcd.stage) {
	case 0:
		step(clocks);
		YIELD(1);
	}
	finish();
}

static inline u16 eventReadDone(u16 data);

static u16 eventRead(unsigned upper, unsigned lower, u32 address, u16 data) {
	if (replaying()) {
		mcd.at++;
		return mcd.log[mcd.logAt++];
	}
	if (arq_genMode != MODE_EXACT && (address & 0xffffff) >= 0x080000) {
		u32 at = address & 0xffffff;
		if ((at >= 0xff800e && at <= 0xff801f) || (at & ~1u) == 0xff8002) {
			// What the main 68000 writes. This processor is brought up to it before it does (mcdFlagComing), and is
			// up to an instruction ahead by then: a read after that write is held until it is done, as in Exact.
			// Read early, the flag was missed and a loop waiting for it went round once more.
			switch (mcd.stage) {
			case 0:
				if (!mcdFlagComing) {
					break;
				}
				if (md.cpuThread.clock < mcd.thread.clock + mcd.thread.scalar * owed) {
					settle();
				}
				YIELD(1);
			}
			return eventReadDone(busRead(upper, lower, address, data));
		}
		if (at >= 0xff8020 && at <= 0xff802f) {
			return eventReadDone(busRead(upper, lower, address, data));  // (this processor's own words)
		}
		if (at <= 0x0dffff && !mcd.gpu.active && !mcd.cdc.transfer.active) {
			return eventReadDone(busRead(upper, lower, address, data));  // (word RAM, which only they change)
		}
		settle();
		data = busRead(upper, lower, address, data);
		if (at >= 0xff8000 && at <= 0xff800d) {
			quiet = unitQuiet();  // (the CD controller's registers: a read can end a transfer)
		}
		return eventReadDone(data);
	}
	data = busRead(upper, lower, address, data);
	return eventReadDone(data);
}

static inline u16 eventReadDone(u16 data) {
	finish();
	if (mcd.logged >= sizeof(mcd.log) / sizeof(mcd.log[0])) {
		abort();
	}
	mcd.log[mcd.logged++] = data;
	mcd.logAt++;
	return data;
}

static void eventWrite(unsigned upper, unsigned lower, u32 address, u16 data) {
	if (replaying()) {
		mcd.at++;
		return;
	}
	switch (mcd.stage) {
	case 0:
		if (arq_genMode != MODE_EXACT && (address & 0xffffff) >= 0x080000) {
			settle();
			// The registers the main 68000 sees too: written once it has come to this clock, as in Exact. This
			// processor is at the end of its instruction, ahead of it: a word RAM swap done early, between the
			// main one's read of the register and its write asking again for that swap, left it asking for ever.
			if ((address & 0xffffff) >= 0xff8000 && (address & 0x1ff) < 0x30) {
				YIELD(2);
			}
		}
		// Word RAM that the main 68000 has: held until it is handed over (or this processor is halted).
		while (!busWrite(upper, lower, address, data)) {
			step(7);
			YIELD(1);
			if (mcd.io.halt) {
				break;
			}
		}
		if (arq_genMode != MODE_EXACT && (address & 0xffffff) >= 0x080000) {
			quiet = unitQuiet();  // (a write can start the graphics chip or a transfer)
		}
	}
	finish();
}

#define m68k mcd.m68k
#define M68K_IDLE(clocks) eventIdle(clocks)
#define M68K_WAIT(clocks) eventWait(clocks)
#define M68K_READ(upper, lower, address, data) eventRead((upper), (lower), (address), (data))
#define M68K_WRITE(upper, lower, address, data) eventWrite((upper), (lower), (address), (data))
#define M68K_LOCKABLE true
#include "m68k.inc"

// After a state is loaded: the sub 68000, and the one it goes back to while an instruction is under way.
void mcdCpuLoaded(void) {
	struct M68000 now = m68k;
	m68k = mcd.start;
	m68kLoaded();
	mcd.start = m68k;
	m68k = now;
	m68kLoaded();
}

// A damaged state's: what indexes a table, or is counted to by equality, to what the machine itself leaves there.
void mcdStateLoaded(void) {
	mcd.logged = mcd.logged <= 128 ? mcd.logged : 0, mcd.logAt = mcd.logAt <= mcd.logged ? mcd.logAt : mcd.logged;
	mcd.counter.divider %= 384, mcd.counter.dma %= 6;
	mcd.counter.pcm = mcd.counter.pcm >= 0 && mcd.counter.pcm < 1000 ? mcd.counter.pcm : 0;
	mcd.io.wramSelect &= 1, mcd.io.wramMode &= 1, mcd.io.wramPriority &= 3, mcd.io.pramBank &= 3;
	mcd.cdc.address &= 31;
	mcd.cdc.command.read &= 7, mcd.cdc.command.write &= 7, mcd.cdc.status.read &= 7, mcd.cdc.status.write &= 7;
	mcd.gpu.stamp.map.address &= 0x1ffff, mcd.gpu.vector.address &= 0x1ffff, mcd.gpu.image.address &= 0x7ffff;
	mcd.gpu.image.vcells &= 31, mcd.gpu.image.hdots &= 0x1ff;
	mcd.pcm.io.channel &= 7, mcd.pcm.io.bank &= 15;
	mcd.cdd.io.sample = mcd.cdd.io.sample <= 2352 ? mcd.cdd.io.sample : 0;
	mcd.cdd.io.track = mcd.cdd.io.track < 100 ? mcd.cdd.io.track : 0;  // (the disc's table has 1 to 99)
	mcd.cdd.io.status &= 15, mcd.cdd.io.seeking &= 15, mcd.cdd.io.subcodePosition &= 63;
	if (mcd.cdd.io.sector < -(1 << 20) || mcd.cdd.io.sector > 1 << 20) {
		mcd.cdd.io.sector = 0;
	}
}

// Those three are the state's too: left as they were, a state loaded went on with the clocks of whatever ran
// before it. (None is ever near a second's: a damaged state's aren't taken.)
void mcdCpuOwing(u32 clocks[4], bool loaded) {
	if (!loaded) {
		clocks[0] = owed, clocks[1] = held, clocks[2] = quiet;
	} else if (clocks[0] < 0x10000 && clocks[1] < 0x10000) {
		owed = clocks[0], held = clocks[1], quiet = clocks[2];
	} else {
		owed = held = quiet = 0;
	}
}

// What the processor does next, decided once: 0 halted, 1-6 an interrupt of that level, 7 its reset,
// 8 an instruction.
static u8 choose(void) {
	if (mcd.io.halt) {
		return 0;
	}
	if (mcd.irq.pending) {
		if (1 > m68k.r.i && mcd.gpu.irq.pending && mcdIrqLower(&mcd.gpu.irq)) {
			return 1;
		}
		if (2 > m68k.r.i && mcd.external.irq.pending && mcdIrqLower(&mcd.external.irq)) {
			return 2;
		}
		if (3 > m68k.r.i && mcd.timer.irq.pending && mcdIrqLower(&mcd.timer.irq)) {
			return 3;
		}
		if (4 > m68k.r.i && mcd.cdd.irq.pending && mcdIrqLower(&mcd.cdd.irq)) {
			return 4;
		}
		if (5 > m68k.r.i && mcd.cdc.irq.line.pending && mcdIrqLower(&mcd.cdc.irq.line)) {
			return 5;
		}
		if (6 > m68k.r.i && mcd.irq.subcode.pending && mcdIrqLower(&mcd.irq.subcode)) {
			return 6;
		}
		if (mcd.irq.reset.pending && mcdIrqLower(&mcd.irq.reset)) {
			return 7;
		}
	}
	return 8;
}

static NOINLINE void mcdLoop(void) {
	quiet = unitQuiet();
	while (true) {
		if (arq_genMode != MODE_EXACT && !mcd.running && md.cpuThread.clock < mcd.thread.clock) {
			settle();
			return;
		}
		if (mcd.running) {
			m68k = mcd.start;
		} else {
			if (mcd.trace) {
				mcd.trace(m68k.r.pc, m68k.r.d[0] ^ m68k.r.a[7] ^ (u32) m68k.r.irc << 16 ^ (u32) mcd.io.halt << 8);
			}
			mcd.choice = choose();
			mcd.start = m68k;
			mcd.running = true;
			mcd.done = 0;
			mcd.stage = 0;
			mcd.logged = 0;
		}
		mcd.at = 0;
		mcd.logAt = 0;
		if (mcd.choice == 0) {
			eventWait(16);
		} else if (mcd.choice <= 6) {
			m68kInterrupt(Vector_Level1 + mcd.choice - 1u, mcd.choice);
		} else if (mcd.choice == 7) {
			u32 high = eventRead(1, 1, 0, 0);
			m68k.r.a[7] = high << 16 | eventRead(1, 1, 2, 0);
			high = eventRead(1, 1, 4, 0);
			m68k.r.pc = high << 16 | eventRead(1, 1, 6, 0);
			m_prefetch();
			m_prefetch();
		} else {
			m68kInstruction();
		}
		if (arq_genMode != MODE_EXACT) {
			instructionDone();
		}
		mcd.running = false;
	}
}

void mcdRun(void) {
	if (!YIELD_SET(mcd.yield)) {
		mcdLoop();
	}
}

// The processor reset by the main 68000. The reset line stops the chip where it is, so whatever was
// left of the instruction under way isn't done. (ares resets the registers and lets it go on with them.)
static void resetCpu(void) {
	mcd.running = false;
	m68kPower();
	mcd.irq.reset.enable = 1;
	mcdIrqRaise(&mcd.irq.reset);
}

void mcdPower(bool reset) {
	threadFrequency(&mcd.thread, 12500000);
	mcd.running = false;
	if (!reset) {
		memset(&mcd.irq, 0, sizeof(mcd.irq));
	}
	resetCpu();
	u32 vec4 = mcd.io.vectorLevel4;
	memset(&mcd.io, 0, sizeof(mcd.io));
	mcd.io.halt = 1;
	mcd.io.vectorLevel4 = reset ? vec4 : ~0u;
	memset(&mcd.counter, 0, sizeof(mcd.counter));
	memset(&mcd.led, 0, sizeof(mcd.led));
	memset(&mcd.external, 0, sizeof(mcd.external));
	memset(&mcd.communication, 0, sizeof(mcd.communication));
	mcdCdcPower();
	memset(&mcd.timer, 0, sizeof(mcd.timer));
	mcdGpuPower();
	mcdPcmPower();
	mcdCddPower();
}

void mcdLoad(const u8* bios, size_t size, struct CompactDisc* disc) {
	void (*pcmSample)(double, double) = mcd.pcmSample;
	void (*cddSample)(double, double) = mcd.cddSample;
	void (*trace)(u32, u32) = mcd.trace;
	memset(&mcd, 0, sizeof(mcd));
	mcd.trace = trace;
	mcd.pcmSample = pcmSample;
	mcd.cddSample = cddSample;
	mcd.disc = disc;
	for (size_t n = 0; n < 65536; ++n) {
		mcd.bios[n] = (u16) ((n * 2 < size ? bios[n * 2] << 8 : 0) | (n * 2 + 1 < size ? bios[n * 2 + 1] : 0));
	}
	memset(mcd.pram, 0xff, sizeof(mcd.pram));
	memset(mcd.wram, 0xff, sizeof(mcd.wram));
	// Backup RAM as ares's mia makes it: empty, and formatted (the last 64 bytes).
	static const u8 formatted[64] = {
		0x5f, 0x5f, 0x5f, 0x5f, 0x5f, 0x5f, 0x5f, 0x5f, 0x5f, 0x5f, 0x5f, 0x00, 0x00, 0x00, 0x00, 0x40,
		0x00, 0x7d, 0x00, 0x7d, 0x00, 0x7d, 0x00, 0x7d, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
		0x53, 0x45, 0x47, 0x41, 0x5f, 0x43, 0x44, 0x5f, 0x52, 0x4f, 0x4d, 0x00, 0x01, 0x00, 0x00, 0x00,
		0x52, 0x41, 0x4d, 0x5f, 0x43, 0x41, 0x52, 0x54, 0x52, 0x49, 0x44, 0x47, 0x45, 0x5f, 0x5f, 0x5f,
	};
	memset(mcd.bram, 0xff, sizeof(mcd.bram));
	memcpy(mcd.bram + sizeof(mcd.bram) - sizeof(formatted), formatted, sizeof(formatted));
}

// The main 68000's side: the BIOS, program RAM a bank at a time, and word RAM.

static u32 wramExternal(u32 address) {
	if (mcd.io.wramMode == 0) {
		return (address & 0x3ffff) >> 1;
	}
	if (address >= 0x220000) {
		// The windows that lay cells out for the VDP, 32, 16, 8 and 4 cells high.
		if (address < 0x230000) {
			address = (address & 0x0fc00) >> 8 | (address & 0x003fc) << 6 | (address & 0x10002);
		} else if (address < 0x238000) {
			address = (address & 0x07e00) >> 7 | (address & 0x001fc) << 6 | (address & 0x18002);
		} else if (address < 0x23c000) {
			address = (address & 0x03f00) >> 6 | (address & 0x000fc) << 6 | (address & 0x1c002);
		} else {
			address = (address & 0x01f80) >> 5 | (address & 0x0007c) << 6 | (address & 0x1e002);
		}
	}
	return ((address & 0x1ffff) & ~1u) | mcd.io.wramSelect;
}

u16 mcdReadExternal(unsigned upper, unsigned lower, u32 address, u16 data) {
	(void) upper, (void) lower;
	address &= 0x3fffff & ~0x1c0000u;  // mirrors
	if (address <= 0x01ffff) {
		if (address == 0x70) {
			return (u16) (mcd.io.vectorLevel4 >> 16);
		}
		if (address == 0x72) {
			return (u16) mcd.io.vectorLevel4;
		}
		return mcd.bios[address >> 1];
	}
	if (address <= 0x03ffff) {
		if (!mcd.io.request) {
			return data;
		}
		return mcd.pram[((u32) mcd.io.pramBank << 17 | (address & 0x1ffff)) >> 1];
	}
	if (address >= 0x200000 && address <= 0x23ffff) {
		if (mcd.io.wramMode == 0 && mcd.io.wramSwitch == 1) {
			return data;
		}
		u32 at = wramExternal(address);
		if (!md.vdp.dma.active) {
			return mcd.wram[at];
		}
		// A DMA from word RAM to video RAM answers one access late.
		data = mcd.io.wramLatch;
		mcd.io.wramLatch = mcd.wram[at];
		return data;
	}
	return data;
}

void mcdWriteExternal(unsigned upper, unsigned lower, u32 address, u16 data) {
	address &= 0x3fffff & ~0x1c0000u;
	u16* word;
	if (address >= 0x020000 && address <= 0x03ffff) {
		if (!mcd.io.request) {
			return;
		}
		word = &mcd.pram[((u32) mcd.io.pramBank << 17 | (address & 0x1ffff)) >> 1];
	} else if (address >= 0x200000 && address <= 0x23ffff) {
		if (mcd.io.wramMode == 0 && mcd.io.wramSwitch == 1) {
			return;
		}
		word = &mcd.wram[wramExternal(address)];
	} else {
		return;
	}
	if (upper) {
		*word = (u16) ((*word & 0x00ff) | (data & 0xff00));
	}
	if (lower) {
		*word = (u16) ((*word & 0xff00) | (data & 0x00ff));
	}
}

u16 mcdReadExternalIO(unsigned upper, unsigned lower, u32 address, u16 data) {
	(void) upper, (void) lower;
	address &= ~0xc0u;  // $a12040-a120ff mirror $a12000-a1203f
	if (address == 0xa12000) {
		data = (u16) (mcd.io.run | mcd.io.request << 1 | mcd.external.irq.pending << 8 | mcd.external.irq.enable << 15);
	}
	if (address == 0xa12002) {
		data = (u16) ((!mcd.io.wramMode ? !mcd.io.wramSwitch : mcd.io.wramSelect) << 0 | (!mcd.io.wramMode ? mcd.io.wramSwitch : mcd.io.wramSwitchRequest) << 1 |
		              mcd.io.wramMode << 2 | mcd.io.pramBank << 6 | mcd.io.pramProtect << 8);
	}
	if (address == 0xa12004) {
		data = (u16) (mcd.cdc.transfer.destination << 8 | mcd.cdc.transfer.ready << 14 | mcd.cdc.transfer.completed << 15);
	}
	if (address == 0xa12008) {
		data = mcdCdcTransferRead(mcd.cdc.transfer.destination == 2);
	}
	if (address == 0xa12006) {
		data = (u16) mcd.io.vectorLevel4;
	}
	if (address == 0xa1200c) {
		data = mcd.cdc.stopwatch & 0xfff;
	}
	if (address == 0xa1200e) {
		data = (u16) (mcd.communication.cfs | mcd.communication.cfm << 8);
	}
	if (address >= 0xa12010 && address <= 0xa1201f) {
		data = mcd.communication.command[(address - 0xa12010) >> 1 & 7];
	}
	if (address >= 0xa12020 && address <= 0xa1202f) {
		data = mcd.communication.status[(address - 0xa12020) >> 1 & 7];
	}
	return data;
}

void mcdWriteExternalIO(unsigned upper, unsigned lower, u32 address, u16 data) {
	address &= ~0xc0u;
	if (address == 0xa12008) {
		mcdCdcTransferRead(mcd.cdc.transfer.destination == 2);  // (a word written there is one passed over)
	}
	if (address == 0xa12000) {
		if (lower) {
			// (A written sequence that resets the gate array is noticed here by ares and left alone.)
			if (!(mcd.io.request && !mcd.io.run && !(data & 3) && mcd.io.pramProtect == 0xff && mcd.io.pramBank == 0 && mcd.io.wramSwitchRequest)) {
				if (mcd.io.run && !BIT(data, 0)) {
					resetCpu();
				}
				mcd.io.run = BIT(data, 0);
				mcd.io.request = mcd.io.run ? BIT(data, 1) : 1;  // held in reset, its bus is requested too
				mcd.io.halt = mcd.io.request;
			}
		}
		if (upper && BIT(data, 8)) {
			mcdIrqRaise(&mcd.external.irq);
		}
	}
	if (address == 0xa12002) {
		if (lower) {
			if (BIT(data, 1) == 0) {
				mcd.io.wramSwitchRequest = 1;
			}
			if (BIT(data, 1) == 1) {
				mcd.io.wramSwitch = 1;
			}
			mcd.io.pramBank = BITS(data, 6, 7);
		}
		if (upper) {
			mcd.io.pramProtect = (u8) (data >> 8);
		}
	}
	if (address == 0xa12006) {
		if (upper) {
			mcd.io.vectorLevel4 = (mcd.io.vectorLevel4 & ~0xff00u) | (data & 0xff00);
		}
		if (lower) {
			mcd.io.vectorLevel4 = (mcd.io.vectorLevel4 & ~0x00ffu) | (data & 0x00ff);
		}
	}
	if (address == 0xa1200e) {
		mcd.communication.cfm = (u8) (data >> 8);  // every write goes to the high byte
	}
	if (address >= 0xa12010 && address <= 0xa1201f) {
		u16* command = &mcd.communication.command[(address - 0xa12010) >> 1 & 7];
		if (lower) {
			*command = (u16) ((*command & 0xff00) | (data & 0x00ff));
		}
		if (upper) {
			*command = (u16) ((*command & 0x00ff) | (data & 0xff00));
		}
	}
}
