/* Copyright (c) 2004-2025 ares team, Near et al
 * Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Ported from ares (ISC); see LICENSES/ISC-ares.txt. */
#include "mcd.h"

#include "hd.h"

#include <math.h>
#include <string.h>

// Sega Mega CD: the CD controller, the drive, the graphics chip and the PCM chip (ares/md/mcd).

struct Mcd mcd;

// The interrupt sources share one "something is pending" flag, which is only ever set.
static void irqSynchronize(void) {
	mcd.irq.pending |= mcd.irq.reset.pending | mcd.gpu.irq.pending | mcd.external.irq.pending | mcd.timer.irq.pending |
	                   mcd.cdd.irq.pending | mcd.cdc.irq.line.pending | mcd.irq.subcode.pending;
}

bool mcdIrqRaise(struct McdIrq* irq) {
	if (irq->pending) {
		return false;
	}
	irq->pending = irq->enable;
	irqSynchronize();
	return true;
}

bool mcdIrqLower(struct McdIrq* irq) {
	if (!irq->pending) {
		return false;
	}
	irq->pending = 0;
	irqSynchronize();
	return true;
}

// The CD controller, a Sanyo LC8951x: one that never meets a read error.

#define cdc mcd.cdc

// Its interrupt line, which its three sources share. The gate array asks for the interrupt as the line goes
// down, not while it is held: a source left as it was keeps the others' interrupts from coming.
static bool lineHeld;  // (what cdcLine gave last: a state's is worked out again)
static bool cdcLine(void) {
	return (cdc.irq.decoder.enable && cdc.irq.decoder.pending) || (cdc.irq.transfer.enable && cdc.irq.transfer.pending) ||
	       (cdc.irq.command.enable && cdc.irq.command.pending);
}

void mcdCdcLineSettle(void) {
	lineHeld = cdcLine();
}

// Whenever the state of the line may have changed.
static void cdcPoll(void) {
	bool was = lineHeld;
	mcdCdcLineSettle();
	if (!lineHeld) {
		mcdIrqLower(&cdc.irq.line);
	} else if (!was) {
		mcdIrqRaise(&cdc.irq.line);
	}
}

void mcdCdcClock(void) {
	cdc.stopwatch = (cdc.stopwatch + 1) & 0xfff;
}

static inline u8 bcd(unsigned value) {
	return (u8) (value / 10 << 4 | value % 10);
}

// The decoder's own block, 75 times a second: with sync insertion on it goes on when no sector comes (a
// seek, a stopped drive, an audio track), and interrupts for each all the same. Krikzz's test of a real
// console waits for that with no command sent to the drive, and while it seeks. Its header is no sector's.
static void cdcDecodeNothing(void) {
	if (!cdc.decoder.enable || !cdc.control.syncInterrupt) {
		return;
	}
	memset(&cdc.header, 0, sizeof(cdc.header));
	cdc.decoder.valid = 0;
	cdc.irq.decoder.pending = 1;
	cdcPoll();
	if (cdc.control.writeRequest) {
		cdc.transfer.pointer += 2352;
		cdc.transfer.target += 2352;
	}
}

// Whether a sector was decoded.
bool mcdCdcDecode(i32 sector) {
	u8 data[2352];
	if (!cdc.decoder.enable || !mcdDiscRead(sector, data)) {
		return false;
	}
	// The time of the sector, counted from two seconds before the first (a time before that counts
	// back from a hundred minutes; one out of range is 0:0 and frame 255, as an empty MSF of ares is).
	i32 time = sector + 150;
	if (time < 0) {
		time += 100 * 60 * 75;
	}
	u32 minute = 0, second = 0, frame = 0xff;
	if (time >= 0 && time < 100 * 60 * 75) {
		minute = (u32) time / (75 * 60) % 100, second = (u32) time / 75 % 60, frame = (u32) time % 75;
	}
	cdc.header.minute = bcd(minute);
	cdc.header.second = bcd(second);
	cdc.header.frame = bcd(frame);
	cdc.header.mode = 0x01;

	cdc.decoder.valid = 1;
	cdc.irq.decoder.pending = 0;  // (each sector's is one of its own, the last one's read or not)
	mcdCdcLineSettle();
	cdc.irq.decoder.pending = 1;
	cdcPoll();

	if (cdc.control.writeRequest) {
		cdc.transfer.pointer += 2352;
		cdc.transfer.target += 2352;
		// The sync pattern goes at the tail, not the head.
		for (u32 index = 0; index < 12; index += 2) {
			cdc.ram[(cdc.transfer.pointer + index + 2340) >> 1 & 0x1fff] = (u16) (data[index] << 8 | data[index + 1]);
		}
		for (u32 index = 0; index < 2340; index += 2) {
			cdc.ram[(cdc.transfer.pointer + index) >> 1 & 0x1fff] = (u16) (data[12 + index] << 8 | data[13 + index]);
		}
	}
	return true;
}

static void transferStop(void) {
	cdc.transfer.active = 0;
	cdc.transfer.busy = 0;
	cdc.transfer.ready = 0;
}

static void transferComplete(void) {
	cdc.transfer.active = 0;
	cdc.transfer.busy = 0;
	cdc.transfer.ready = 0;
	cdc.transfer.completed = 1;
	cdc.irq.transfer.pending = 1;
	cdcPoll();
}

// For a processor to read, a word is taken out of the controller ahead: with the last one taken the transfer is
// over (its flag and its interrupt), while that word still waits to be read.
static void transferAhead(void) {
	if (cdc.transfer.ready && cdc.transfer.active && cdc.transfer.length <= 1) {
		cdc.transfer.length = 0xfff;
		transferComplete();
		cdc.transfer.ready = 1;
	}
}

static void transferStart(void) {
	if (!cdc.transfer.enable) {
		return;
	}
	cdc.transfer.active = 1;
	cdc.transfer.busy = 1;
	cdc.transfer.ready = cdc.transfer.destination == 2 || cdc.transfer.destination == 3;
	cdc.transfer.completed = 0;
	// (Its interrupt's flag stays up from the transfer before until DTACK is written, and until then no other comes.)
	transferAhead();
}

// Two bytes counted off the length, each of which can end the transfer.
static inline void transferCount(void) {
	for (int n = 0; n < 2; ++n) {
		bool done = !cdc.transfer.length;
		cdc.transfer.length = (cdc.transfer.length - 1) & 0xfff;
		if (done) {
			transferComplete();
			break;
		}
	}
}

void mcdCdcTransferDma(void) {
	if (!cdc.transfer.active) {
		return;
	}
	if (cdc.transfer.destination != 4 && cdc.transfer.destination != 5 && cdc.transfer.destination != 7) {
		return;
	}
	if (!cdc.transfer.length) {
		// (An odd length: its last byte makes no word, and only the PCM chip's RAM, bytes wide, takes it.)
		if (cdc.transfer.destination == 4) {
			mcdPcmWrite(0x1000 | (cdc.transfer.address >> 1 & 0xfff), (u8) (cdc.ram[cdc.transfer.source >> 1 & 0x1fff] >> 8));
		}
		transferCount();
		return;
	}
	u16 data = cdc.ram[cdc.transfer.source >> 1 & 0x1fff];
	switch (cdc.transfer.destination) {
	case 4:  // the PCM chip's RAM, the 4 KiB bank selected
		mcdPcmWrite(0x1000 | (cdc.transfer.address >> 1 & 0xfff) | 0, (u8) (data >> 8));  // (in the disc's order)
		mcdPcmWrite(0x1000 | (cdc.transfer.address >> 1 & 0xfff) | 1, (u8) data);
		cdc.transfer.address = (cdc.transfer.address + 2) & 0x7ffff;  // two writes of a byte each time
		break;
	case 5:  // program RAM, protected from the processor or not: it waits while the main 68000 has the bus
		if (mcd.io.request) {
			return;
		}
		mcdProgramWrite(cdc.transfer.address, data);
		break;
	case 7:  // word RAM
		if (mcd.io.wramMode == 0) {
			// With word RAM in the main 68000's hands the transfer stops until it is handed back. (ares
			// stops the whole processor for it; Genesis Plus GX halts the DMA, as here.)
			if (!mcdWrite(1, 1, 0x080000 | (cdc.transfer.address & 0x3fffe), data)) {
				return;
			}
		} else {
			mcdWrite(1, 1, 0x0c0000 | (cdc.transfer.address & 0x1fffe), data);
		}
		break;
	}
	cdc.transfer.address = (cdc.transfer.address + 2) & 0x7ffff;
	cdc.transfer.source += 2;
	transferCount();
}

// By the processor it is for (taker), or by the other, which sees the word but doesn't take it.
u16 mcdCdcTransferRead(bool taker) {
	if (!cdc.transfer.ready) {
		return 0xffff;
	}
	u16 data = cdc.ram[cdc.transfer.source >> 1 & 0x1fff];
	if (!taker) {
		return data;
	}
	cdc.transfer.source += 2;
	if (cdc.transfer.active) {
		transferCount();
		transferAhead();
	} else {
		cdc.transfer.ready = 0;  // (the last one)
	}
	return data;
}

u8 mcdCdcRead(void) {
	u8 data = 0;
	switch (cdc.address) {
	case 0x0:  // COMIN: command input
		if (cdc.command.empty) {
			data = 0xff;
			break;
		}
		data = cdc.command.fifo[cdc.command.read];
		cdc.command.read = (cdc.command.read + 1) & 7;
		if (cdc.command.read == cdc.command.write) {
			cdc.command.empty = 1;
			cdc.irq.command.pending = 0;
			cdcPoll();
		}
		break;
	case 0x1:  // IFSTAT: interface status
		data = (u8) (!cdc.status.active << 0 | !cdc.transfer.active << 1 | !cdc.status.busy << 2 | !cdc.transfer.busy << 3 | 1 << 4 |
		             !cdc.irq.decoder.pending << 5 | !cdc.irq.transfer.pending << 6 | !cdc.irq.command.pending << 7);
		break;
	case 0x2:  // DBCL: data byte counter
		data = (u8) cdc.transfer.length;
		break;
	case 0x3:  // DBCH
		data = (u8) (cdc.transfer.length >> 8 & 15);
		break;
	case 0x4:  // HEAD0-3: the header, or the subheader
		data = cdc.control.head == 0 ? cdc.header.minute : cdc.subheader.file;
		break;
	case 0x5:
		data = cdc.control.head == 0 ? cdc.header.second : cdc.subheader.channel;
		break;
	case 0x6:
		data = cdc.control.head == 0 ? cdc.header.frame : cdc.subheader.submode;
		break;
	case 0x7:
		data = cdc.control.head == 0 ? cdc.header.mode : cdc.subheader.coding;
		break;
	case 0x8:  // PTL: block pointer
		data = (u8) cdc.transfer.pointer;
		break;
	case 0x9:  // PTH
		data = (u8) (cdc.transfer.pointer >> 8);
		break;
	case 0xa:  // WAL: write address
		data = (u8) cdc.transfer.target;
		break;
	case 0xb:  // WAH
		data = (u8) (cdc.transfer.target >> 8);
		break;
	case 0xc:  // STAT0: no errors; CRCOK while the decoder is on
		data = (u8) (cdc.decoder.enable << 7);
		break;
	case 0xd:  // STAT1: no errors reading the header
		data = 0;
		break;
	case 0xe:  // STAT2
		data = (u8) (cdc.decoder.form << 2 | cdc.decoder.mode << 3);
		break;
	case 0xf:  // STAT3
		data = (u8) (!cdc.decoder.valid << 7);
		cdc.decoder.valid = 0;
		cdc.irq.decoder.pending = 0;
		cdcPoll();
		break;
	default:  // (no register there)
		data = 0xff;
		break;
	}
	// Reading COMIN doesn't move the address on.
	if (cdc.address) {
		cdc.address = (cdc.address + 1) & 31;
	}
	return data;
}

void mcdCdcWrite(u8 data) {
	switch (cdc.address) {
	case 0x0:  // SBOUT: status byte output
		if (cdc.status.wait && cdc.transfer.busy) {
			break;
		}
		if (cdc.status.read == cdc.status.write && !cdc.status.empty) {
			cdc.status.read = (cdc.status.read + 1) & 7;
		}
		cdc.status.fifo[cdc.status.write] = data;
		cdc.status.write = (cdc.status.write + 1) & 7;
		cdc.status.empty = 0;
		cdc.status.active = 1;
		cdc.status.busy = 1;
		break;
	case 0x1:  // IFCTRL
		cdc.status.enable = BIT(data, 0);
		cdc.transfer.enable = BIT(data, 1);
		cdc.status.wait = !BIT(data, 2);
		cdc.transfer.wait = !BIT(data, 3);
		cdc.control.commandBreak = !BIT(data, 4);
		cdc.irq.decoder.enable = BIT(data, 5);
		cdc.irq.transfer.enable = BIT(data, 6);
		cdc.irq.command.enable = BIT(data, 7);
		cdcPoll();
		// A transfer is abandoned if data output is turned off.
		if (!cdc.transfer.enable) {
			transferStop();
		}
		break;
	case 0x2:  // DBCL
		cdc.transfer.length = (u16) ((cdc.transfer.length & 0xf00) | data);
		break;
	case 0x3:  // DBCH
		cdc.transfer.length = (u16) ((cdc.transfer.length & 0x0ff) | (data & 15) << 8);
		break;
	case 0x4:  // DACL: data address counter
		cdc.transfer.source = (u16) ((cdc.transfer.source & 0xff00) | data);
		break;
	case 0x5:  // DACH
		cdc.transfer.source = (u16) ((cdc.transfer.source & 0x00ff) | data << 8);
		break;
	case 0x6:  // DTRG: data trigger
		transferStart();
		break;
	case 0x7:  // DTACK
		cdc.irq.transfer.pending = 0;
		cdcPoll();
		break;
	case 0x8:  // WAL
		cdc.transfer.target = (u16) ((cdc.transfer.target & 0xff00) | data);
		break;
	case 0x9:  // WAH
		cdc.transfer.target = (u16) ((cdc.transfer.target & 0x00ff) | data << 8);
		break;
	case 0xa:  // CTRL0
		cdc.control.pCodeCorrection = BIT(data, 0);
		cdc.control.qCodeCorrection = BIT(data, 1);
		cdc.control.writeRequest = BIT(data, 2);
		cdc.control.erasureRequest = BIT(data, 3);
		cdc.control.autoCorrection = BIT(data, 4);
		cdc.control.errorCorrection = BIT(data, 5);
		cdc.control.edcCorrection = BIT(data, 6);
		cdc.decoder.enable = BIT(data, 7);
		if (!cdc.decoder.enable && cdc.irq.decoder.pending) {
			cdc.irq.decoder.pending = 0;
			cdcPoll();
		}
		cdc.decoder.mode = cdc.control.mode;
		cdc.decoder.form = cdc.control.form & cdc.control.autoCorrection;
		break;
	case 0xb:  // CTRL1
		cdc.control.head = BIT(data, 0);
		cdc.control.modeByteCheck = BIT(data, 1);
		cdc.control.form = BIT(data, 2);
		cdc.control.mode = BIT(data, 3);
		cdc.control.correctionWrite = BIT(data, 4);
		cdc.control.descramble = BIT(data, 5);
		cdc.control.syncDetection = BIT(data, 6);
		cdc.control.syncInterrupt = BIT(data, 7);
		cdc.decoder.mode = cdc.control.mode;
		cdc.decoder.form = cdc.control.form & cdc.control.autoCorrection;
		break;
	case 0xc:  // PTL
		cdc.transfer.pointer = (u16) ((cdc.transfer.pointer & 0xff00) | data);
		break;
	case 0xd:  // PTH
		cdc.transfer.pointer = (u16) ((cdc.transfer.pointer & 0x00ff) | data << 8);
		break;
	case 0xe:  // CTRL2
		cdc.control.statusTrigger = BIT(data, 0);
		cdc.control.statusControl = BIT(data, 1);
		cdc.control.erasureCorrection = BIT(data, 2);
		break;
	case 0xf:  // RESET
		cdc.status.active = 0;
		cdc.transfer.active = 0;
		cdc.status.busy = 0;
		cdc.transfer.busy = 0;
		cdc.irq.decoder.pending = 0;
		cdc.irq.transfer.pending = 0;
		cdc.irq.command.pending = 0;
		cdc.status.enable = 0;
		cdc.transfer.enable = 0;
		cdc.status.wait = 1;
		cdc.transfer.wait = 1;
		cdc.irq.decoder.enable = 0;
		cdc.irq.transfer.enable = 0;
		cdc.irq.command.enable = 0;
		memset(&cdc.control, 0, sizeof(cdc.control));
		cdc.control.commandBreak = 1;
		cdc.decoder.enable = 0;
		cdc.decoder.form = 0;
		cdc.decoder.mode = 0;
		memset(&cdc.header, 0, sizeof(cdc.header));
		memset(&cdc.subheader, 0, sizeof(cdc.subheader));
		transferStop();
		cdcPoll();
		break;
	}
	// Writing SBOUT doesn't move the address on.
	if (cdc.address) {
		cdc.address = (cdc.address + 1) & 31;
	}
}

void mcdCdcPower(void) {
	memset(&cdc, 0, sizeof(cdc));
	cdc.command.empty = 1;
	cdc.status.empty = 1;
	mcdCdcLineSettle();
}

#undef cdc

// The graphics chip: it rotates and scales stamps into an image in word RAM, a line at a time.

#define gpu mcd.gpu

static inline u32 gpuRead(u32 address) {
	address &= 0x7ffff;
	return mcd.wram[address >> 2] >> (12 - ((address & 3) << 2)) & 15;
}

static inline void gpuWrite(u32 address, u32 data) {
	address &= 0x7ffff;
	u32 shift = 12 - ((address & 3) << 2);
	mcd.wram[address >> 2] = (u16) ((mcd.wram[address >> 2] & ~(15u << shift)) | (data & 15) << shift);
}

// What the chip draws at a point of its stamps (13.11 fixed point each way): a stamp's pixel, or 0.
struct GpuSetup {
	u32 stampShift, mapShift, indexMask, pixelOffsetMask, mapMask;
};

static inline u32 gpuSample(const struct GpuSetup* c, u32 x, u32 y) {
	if (gpu.stamp.repeat) {
		x &= c->mapMask;
		y &= c->mapMask;
	}
	if ((x | y) & ~c->mapMask) {
		return 0;
	}
	u32 xtrunc = x >> 11, ytrunc = y >> 11;
	u32 xstamp = xtrunc >> c->stampShift, ystamp = ytrunc >> c->stampShift;
	u16 mapEntry = mcd.wram[(gpu.stamp.map.address + (ystamp << c->mapShift) + xstamp) & 0x1ffff];
	u32 index = mapEntry & c->indexMask;
	bool lroll = BIT(mapEntry, 13);  // 90 degrees
	bool hroll = BIT(mapEntry, 14);  // 180 degrees
	bool hflip = BIT(mapEntry, 15);
	if (!index) {
		return 0;
	}
	if (hflip) {
		xtrunc = ~xtrunc;
	}
	if (hroll) {
		xtrunc = ~xtrunc;
		ytrunc = ~ytrunc;
	}
	if (lroll) {
		u32 t = xtrunc;
		xtrunc = ~ytrunc;
		ytrunc = t;
	}
	u32 xpixel = xtrunc & c->pixelOffsetMask, ypixel = ytrunc & c->pixelOffsetMask;
	return gpuRead(index << 8 | (xpixel & ~7u) << c->stampShift | ypixel << 3 | (xpixel & 7));
}

// The pixel drawn over what word RAM holds, as its priority mode has it.
static inline u32 gpuOver(u32 output, u32 input) {
	switch (mcd.io.wramPriority) {
	case 1:
		return input ? input : output;
	case 2:
		return output ? output : input;
	case 3:
		return input;
	}
	return output;
}

// The HD chip's line before: how its start moved from the one before (for the last line's finer rows).
static i32 hdLastDx, hdLastDy;

static void gpuRender(u32 address, u32 width, bool last) {
	struct GpuSetup c = {4, 4u << gpu.stamp.map.size, 0x7ff, 0x0f, 0};
	if (gpu.stamp.tile.size) {
		c.stampShift++;
		c.mapShift--;
		c.indexMask &= ~3u;
		c.pixelOffsetMask |= 0x10;
	}
	u32 imageWidth = ((gpu.image.vcells + 1u) << 6) & 0x7ffff;
	c.mapMask = !gpu.stamp.map.size ? 0x07ffff : 0x7fffff;

	// 13.3 fixed point made 13.11.
	u32 x = ((u32) mcd.wram[gpu.vector.address] << 8) & 0xffffff;
	gpu.vector.address = (gpu.vector.address + 1) & 0x1ffff;
	u32 y = ((u32) mcd.wram[gpu.vector.address] << 8) & 0xffffff;
	gpu.vector.address = (gpu.vector.address + 1) & 0x1ffff;
	i16 xstep = (i16) mcd.wram[gpu.vector.address];
	gpu.vector.address = (gpu.vector.address + 1) & 0x1ffff;
	i16 ystep = (i16) mcd.wram[gpu.vector.address];
	gpu.vector.address = (gpu.vector.address + 1) & 0x1ffff;

	// HD: each pixel's finer samples, the rows between this line's start and the next's.
	u32 const n = mdHdScale;
	i32 dx = 0, dy = 0;
	if (n > 1) {
		if (!last) {
			u32 nx = ((u32) mcd.wram[gpu.vector.address] << 8) & 0xffffff;
			u32 ny = ((u32) mcd.wram[(gpu.vector.address + 1) & 0x1ffff] << 8) & 0xffffff;
			// (the shorter way round the 24 bits)
			dx = (i32) ((nx - x) << 8) >> 8;
			dy = (i32) ((ny - y) << 8) >> 8;
			hdLastDx = dx, hdLastDy = dy;
		} else {
			dx = hdLastDx, dy = hdLastDy;
		}
	}
	// (each finer sample's place from its pixel's, the same for the whole line)
	u32 offX[MD_HD_MOST * MD_HD_MOST], offY[MD_HD_MOST * MD_HD_MOST];
	for (u32 j = 0; j < n; ++j) {
		for (u32 i = 0; i < n; ++i) {
			offX[j * n + i] = (u32) (dx * (i32) j / (i32) n) + (u32) (xstep * (i32) i / (i32) n);
			offY[j * n + i] = (u32) (dy * (i32) j / (i32) n) + (u32) (ystep * (i32) i / (i32) n);
		}
	}

	while (width--) {
		u32 input = gpuRead(address);
		u32 output = gpuOver(gpuSample(&c, x, y), input);
		gpuWrite(address, output);
		if (n > 1) {
			u8* s = mdHdPixel(address);
			for (u32 k = 0; k < n * n; ++k) {
				s[k] = (u8) gpuOver(gpuSample(&c, (x + offX[k]) & 0xffffff, (y + offY[k]) & 0xffffff), s[k]);
			}
		}
		address = (address + 1) & 0x7ffff;
		if (!(address & 7)) {
			address = (address + imageWidth - 8) & 0x7ffff;
		}
		x = (x + (u32) (i32) xstep) & 0xffffff;
		y = (y + (u32) (i32) ystep) & 0xffffff;
	}
}

void mcdGpuStep(u32 clocks) {
	if (!gpu.active) {
		return;
	}
	gpu.counter += clocks;
	while (gpu.counter >= gpu.period) {
		gpu.counter -= gpu.period;
		gpuRender(gpu.image.address, gpu.image.hdots, gpu.image.vdots == 1);
		gpu.image.address = (gpu.image.address + 8) & 0x7ffff;
		if (!--gpu.image.vdots) {
			gpu.active = 0;
			if (mdHdScale > 1) {
				mdHdJobDone(mcd.wram);
			}
			mcdIrqRaise(&gpu.irq);
			break;
		}
	}
}

void mcdGpuStart(void) {
	if (mcd.io.wramMode) {
		return;  // only with word RAM in its 2 Mbit mode
	}
	gpu.active = 1;
	gpu.period = 5u * gpu.image.hdots;
	gpu.counter = 0;
	gpu.image.address = ((gpu.image.base << 1) + gpu.image.offset) & 0x7ffff;
	gpu.vector.address = (gpu.vector.base >> 1) & 0x1ffff;
	gpu.stamp.map.address = gpu.stamp.map.base >> 1;
	if (gpu.stamp.map.size == 0 && gpu.stamp.tile.size == 0) {
		gpu.stamp.map.address &= 0x1ff00;
	}
	if (gpu.stamp.map.size == 0 && gpu.stamp.tile.size == 1) {
		gpu.stamp.map.address &= 0x1ffc0;
	}
	if (gpu.stamp.map.size == 1 && gpu.stamp.tile.size == 0) {
		gpu.stamp.map.address &= 0x10000;
	}
	if (gpu.stamp.map.size == 1 && gpu.stamp.tile.size == 1) {
		gpu.stamp.map.address &= 0x1c000;
	}
}

void mcdGpuPower(void) {
	memset(&gpu, 0, sizeof(gpu));
}

#undef gpu

// The PCM chip, a Ricoh RF5C164: eight channels of 8-bit samples from its own 64 KiB.

#define pcm mcd.pcm

static inline i32 clamp16(i32 x) {
	return x > 32767 ? 32767 : x < -32768 ? -32768 : x;
}

void mcdPcmClock(void) {
	i32 left = 0, right = 0;
	for (int n = 0; pcm.io.enable && n < 8; ++n) {
		if (!pcm.channels[n].enable) {
			continue;
		}
		i32 data = pcm.ram[pcm.channels[n].address >> 11 & 0xffff];
		if (data == 0xff) {  // the loop mark
			pcm.channels[n].address = (u32) pcm.channels[n].loop << 11;
			data = pcm.ram[pcm.channels[n].loop];
			if (data == 0xff) {
				continue;  // a loop of nothing: silence
			}
		} else {
			pcm.channels[n].address = (pcm.channels[n].address + pcm.channels[n].step) & 0x7ffffff;
		}
		data = data & 0x80 ? +(data & 0x7f) : -(data & 0x7f);
		left += data * pcm.channels[n].envelope * (pcm.channels[n].pan & 15) >> 5;
		right += data * pcm.channels[n].envelope * (pcm.channels[n].pan >> 4) >> 5;
	}
	// The DAC takes ten bits.
	left = clamp16(left) >> 2 & ~15;
	right = clamp16(right) >> 2 & ~15;
	if (mcd.pcmSample) {
		mcd.pcmSample(left / 32768.0, right / 32768.0);
	}
}

u8 mcdPcmRead(u32 address, u8 data) {
	address &= 0x1fff;
	if (address >= 0x1000) {
		return pcm.ram[pcm.io.bank << 12 | (address & 0xfff)];
	}
	if (address >= 0x0010 && address <= 0x001f) {
		u16 offset = (u16) (pcm.channels[address >> 1 & 7].address >> 11);
		return (u8) (address & 1 ? offset >> 8 : offset);
	}
	(void) data;
	return 0xff;
}

void mcdPcmWrite(u32 address, u8 data) {
	address &= 0x1fff;
	if (address >= 0x1000) {
		pcm.ram[pcm.io.bank << 12 | (address & 0xfff)] = data;
		return;
	}
	__typeof__(pcm.channels[0])* channel = &pcm.channels[pcm.io.channel];
	switch (address) {
	case 0x0:  // ENV
		channel->envelope = data;
		break;
	case 0x1:  // PAN
		channel->pan = data;
		break;
	case 0x2:  // FDL
		channel->step = (u16) ((channel->step & 0xff00) | data);
		break;
	case 0x3:  // FDH
		channel->step = (u16) ((channel->step & 0x00ff) | data << 8);
		break;
	case 0x4:  // LSL
		channel->loop = (u16) ((channel->loop & 0xff00) | data);
		break;
	case 0x5:  // LSH
		channel->loop = (u16) ((channel->loop & 0x00ff) | data << 8);
		break;
	case 0x6:  // ST
		channel->start = data;
		if (!channel->enable) {
			channel->address = (u32) channel->start << 19;
		}
		break;
	case 0x7:  // CTRL
		if (BIT(data, 6)) {
			pcm.io.channel = data & 7;
		} else {
			pcm.io.bank = data & 15;
		}
		pcm.io.enable = BIT(data, 7);
		break;
	case 0x8:  // ONOFF
		for (int n = 0; n < 8; ++n) {
			pcm.channels[n].enable = !(data & 1);
			data >>= 1;
			if (!pcm.channels[n].enable) {
				pcm.channels[n].address = (u32) pcm.channels[n].start << 19;
			}
		}
		break;
	}
}

void mcdPcmPower(void) {
	memset(&pcm, 0, sizeof(pcm));
	for (int n = 0; n < 8; ++n) {
		pcm.channels[n].pan = 0xff;
	}
}

#undef pcm

// The drive.

#define cdd mcd.cdd

bool mcdDiscRead(i32 sector, u8 data[2352]) {
	if (!mcd.disc) {
		return false;
	}
	discRead(mcd.disc, sector, data);
	return true;
}

static const struct DiscTrack* cddTrack(void) {
	static const struct DiscTrack none = {.control = 15};
	return mcd.disc ? &mcd.disc->session.tracks[cdd.io.track & 0x7f] : &none;
}

static void cddAdvance(void) {
	unsigned track = mcd.disc ? discInTrack(&mcd.disc->session, cdd.io.sector + 1) : 0;
	if (track) {
		cdd.io.track = (u8) track;
		cdd.io.sector += 1;
		cdd.io.sample = 0;
		return;
	}
	if (cdd.io.sector + 1 < 0) {
		cdd.io.status = CDD_LEAD_IN;
		cdd.io.track = 0xa0 & 0x7f;
	} else {
		cdd.io.status = CDD_LEAD_OUT;
		cdd.io.track = 0xaa & 0x7f;
	}
}

// The subchannel of the sector, turned back from ares's twelve bytes a channel into the words a drive gives.
static void cddReadSubcode(void) {
	if (!mcd.disc) {
		return;
	}
	const u8* subchannel = discSubchannel(mcd.disc, cdd.io.sector);
	cdd.io.subcodePosition = (cdd.io.subcodePosition + 49) & 63;
	u32 index = cdd.io.subcodePosition;
	for (int i = 0; i < 96; i += 2) {
		u16 data = 0;
		for (int channel = 0; channel < 8; ++channel) {
			u32 bits = subchannel[channel * 12 + i / 8] >> (6 - (i & 6)) & 3;
			data |= (u16) ((bits & 1) << (7 - channel) | (bits >> 1) << (15 - channel));
		}
		cdd.subcode[index] = data;
		index = (index + 1) & 63;
	}
	mcdIrqRaise(&mcd.irq.subcode);
}

// The drive's tick; whether it gave the decoder a sector.
static bool cddClock(void) {
	bool decoded = false;
	// A real drive sends its status every time, whether or not the host wrote a command: one that
	// missed an interrupt while masked waits for the next one before it writes.
	mcdIrqRaise(&cdd.irq);
	unsigned track;
	switch (cdd.io.status) {
	case CDD_STOPPED:
		// (one asked for the disc's contents spins up, and reads them again)
		if (cdd.io.latency && !--cdd.io.latency) {
			cdd.io.status = mcd.disc ? CDD_READING_TOC : CDD_NO_DISC;
		}
		break;
	case CDD_READING_TOC:
		cdd.io.sector++;
		if (!(mcd.disc && discInLeadIn(&mcd.disc->session, cdd.io.sector))) {
			cdd.io.status = CDD_PAUSED;
			if (mcd.disc && (track = discInTrack(&mcd.disc->session, cdd.io.sector))) {
				cdd.io.track = (u8) track;
			}
			cdd.io.tocRead = 1;
		}
		break;
	case CDD_PLAYING:
		cddReadSubcode();
		if (discTrackIsAudio(cddTrack())) {
			break;
		}
		decoded = mcdCdcDecode(cdd.io.sector);
		cddAdvance();
		break;
	case CDD_TRACKING:
	case CDD_SEEKING:
		if (cdd.io.latency && --cdd.io.latency) {
			break;
		}
		cdd.io.status = cdd.io.seeking;
		if (mcd.disc && (track = discInTrack(&mcd.disc->session, cdd.io.sector))) {
			cdd.io.track = (u8) track;
		}
		break;
	}
	return decoded;
}

// 75 times a second (every 434th call).
void mcdCddClock(void) {
	if (++cdd.counter < 434) {
		// (the decoder's flag is up for two fifths of each block, read or not)
		if (cdd.counter == 434 * 2 / 5) {
			mcd.cdc.irq.decoder.pending = 0;  // (an interrupt asked for already stays asked for)
			mcdCdcLineSettle();
		}
		return;
	}
	cdd.counter = 0;
	if (!cdd.hostClockEnable || !cddClock()) {
		cdcDecodeNothing();
	}
}

// 44100 times a second: the next sample of an audio track, through the DAC's fader.
void mcdCddSample(void) {
	i16 left = 0, right = 0;
	if (cdd.io.status == CDD_PLAYING && discTrackIsAudio(cddTrack())) {
		u8 data[2352 + 4] = {0};
		discRead(mcd.disc, cdd.io.sector, data);
		if (cdd.io.sample + 4u > 2352) {
			// (ares reads on into the sector's subchannel here; samples are four bytes, so it doesn't happen.)
			memcpy(data + 2352, discSubchannel(mcd.disc, cdd.io.sector), 4);
		}
		left = (i16) (data[cdd.io.sample] | data[cdd.io.sample + 1] << 8);
		right = (i16) (data[cdd.io.sample + 2] | data[cdd.io.sample + 3] << 8);
		cdd.io.sample += 4;
		if (cdd.io.sample >= 2352) {
			cddAdvance();
		}
	}
	left = (i16) ((left * (i32) cdd.dac.attenuated) / 0x4000 >> 1);
	right = (i16) ((right * (i32) cdd.dac.attenuated) / 0x4000 >> 1);
	if (mcd.cddSample) {
		mcd.cddSample(left / 32768.0, right / 32768.0);
	}
	if (cdd.dac.attenuated < cdd.dac.attenuator) {
		cdd.dac.attenuated++;
	} else if (cdd.dac.attenuated > cdd.dac.attenuator) {
		cdd.dac.attenuated--;
	}
}

// Where a sector is across the disc's surface, for how long a seek takes.
static double cddPosition(i32 sector) {
	static const double sectors = 7500.0 + 330000.0 + 6750.0;
	static const double radius = 0.058 - 0.024;
	static const double innerRadius = 0.024 * 0.024;
	static const double outerRadius = 0.058 * 0.058;
	sector += mcd.disc ? mcd.disc->session.leadIn.lba : DISC_INVALID_LBA;
	return sqrt(sector / sectors * (outerRadius - innerRadius) + innerRadius) / radius;
}

static inline void cddStatus(u8 report, u8 a, u8 b, u8 c, u8 d, u8 e, u8 f, u8 g) {
	cdd.status[1] = report & 15;
	cdd.status[2] = a & 15, cdd.status[3] = b & 15, cdd.status[4] = c & 15, cdd.status[5] = d & 15;
	cdd.status[6] = e & 15, cdd.status[7] = f & 15, cdd.status[8] = g & 15;
}

static void cddChecksum(void) {
	u32 sum = 0;
	for (int n = 0; n < 9; ++n) {
		sum += cdd.status[n];
	}
	cdd.status[9] = ~sum & 15;
}

static void cddSeek(u8 then) {
	u32 minute = cdd.command[2] * 10u + cdd.command[3];
	u32 second = cdd.command[4] * 10u + cdd.command[5];
	u32 frame = cdd.command[6] * 10u + cdd.command[7];
	i32 lba = discLbaFromMsf(minute, second, frame) - 3;
	cdd.counter = 0;
	cdd.io.status = CDD_SEEKING;
	cdd.io.seeking = then;
	cdd.io.latency = (u16) (i64) (11 + 112.5 * fabs(cddPosition(cdd.io.sector) - cddPosition(lba)));
	cdd.io.sector = lba;
	cdd.io.sample = 0;
	cddStatus(0xf, 0, 0, 0, 0, 0, 0, 0);
}

// A command from the game, answered in the status nibbles.
void mcdCddProcess(void) {
	const struct DiscSession* session = mcd.disc ? &mcd.disc->session : NULL;
	u32 sum = 0;
	for (int n = 0; n < 9; ++n) {
		sum += cdd.command[n];
	}
	u8 msf[3];
	u8 error = 0;  // (said once: a real drive's logs have it back at what it was doing in the next status)
	if ((~sum & 15) != cdd.command[9]) {
		error = CDD_CHECKSUM_ERROR;
	} else {
		switch (cdd.command[0]) {
		case 0x0:  // idle
			if (!cdd.io.latency && cdd.status[1] == 0xf) {
				cdd.status[1] = 0x2;
				cdd.status[2] = cdd.io.track / 10 & 15;
				cdd.status[3] = cdd.io.track % 10;
			}
			break;
		case 0x1:  // stop
			cdd.io.status = mcd.disc ? CDD_STOPPED : cdd.io.status == CDD_DOOR_OPENED ? CDD_DOOR_OPENED : CDD_NO_DISC;
			// (ares then reads the contents again and pauses; a real drive stays stopped.)
			cdd.io.latency = 0;
			cdd.io.sector = 0;
			cdd.io.sample = 0;
			cdd.io.track = 0;
			cddStatus(0, 0, 0, 0, 0, 0, 0, 0);
			break;
		case 0x2:  // request: what the status reports
			if (cdd.io.status == CDD_STOPPED && !cdd.io.latency && cdd.command[3] >= 3 && cdd.command[3] <= 5) {
				cdd.io.latency = 85;  // (a real drive's logs: 84 to 86 of its ticks)
			}
			switch (cdd.command[3]) {
			case 0x0:  // absolute time
				discMsfFromLba(cdd.io.sector, msf);
				cddStatus(cdd.command[3], msf[0] / 10, msf[0] % 10, msf[1] / 10, msf[1] % 10, msf[2] / 10, msf[2] % 10,
				          (u8) (discTrackIsData(cddTrack()) << 2));
				break;
			case 0x1:  // relative time
				discMsfFromAba(cdd.io.sector - cddTrack()->indices[1].lba, msf);
				cddStatus(cdd.command[3], msf[0] / 10, msf[0] % 10, msf[1] / 10, msf[1] % 10, msf[2] / 10, msf[2] % 10,
				          (u8) (discTrackIsData(cddTrack()) << 2));
				break;
			case 0x2:  // track
				cddStatus(cdd.command[3], cdd.io.track / 10, cdd.io.track % 10, 0, 0, 0, 0, 0);
				if (session && discInLeadIn(session, cdd.io.sector)) {
					cdd.status[2] = 0x0, cdd.status[3] = 0x0;
				}
				if (session && discInLeadOut(session, cdd.io.sector)) {
					cdd.status[2] = 0xa, cdd.status[3] = 0xa;
				}
				break;
			case 0x3:  // the disc's length
				discMsfFromLba(session ? session->leadOut.lba : DISC_INVALID_LBA, msf);
				cddStatus(cdd.command[3], msf[0] / 10, msf[0] % 10, msf[1] / 10, msf[1] % 10, msf[2] / 10, msf[2] % 10, 0);
				break;
			case 0x4: {  // first and last tracks
				u8 first = session ? session->firstTrack : 0xff, last = session ? session->lastTrack : 0xff;
				cddStatus(cdd.command[3], first / 10, first % 10, last / 10, last % 10, 0, 0, 0);
				break;
			}
			case 0x5: {  // where a track starts
				if (cdd.command[4] > 9 || cdd.command[5] > 9) {
					break;
				}
				u32 track = cdd.command[4] * 10u + cdd.command[5];
				static const struct DiscTrack none = {.control = 15, .indices = {[1] = {DISC_INVALID_LBA, DISC_INVALID_LBA}}};
				const struct DiscTrack* t = session ? &session->tracks[track] : &none;
				discMsfFromLba(t->indices[1].lba, msf);
				cddStatus(cdd.command[3], msf[0] / 10, msf[0] % 10, msf[1] / 10, msf[1] % 10, msf[2] / 10, msf[2] % 10, (u8) (track % 10));
				cdd.status[6] = (u8) ((cdd.status[6] & 7) | discTrackIsData(t) << 3);
				break;
			}
			case 0x6:  // errors
				cddStatus(cdd.command[3], 0, 0, 0, 0, 0, 0, 0);
				break;
			}
			break;
		case 0x3:  // seek and play
			cddSeek(CDD_PLAYING);
			break;
		case 0x4:  // seek and pause
			cddSeek(CDD_PAUSED);
			break;
		case 0x6:  // pause
			if (cdd.io.status == CDD_SEEKING) {
				cdd.io.seeking = CDD_PAUSED;
			} else {
				cdd.io.status = CDD_PAUSED;
			}
			break;
		case 0x7:  // play
			if (cdd.io.status == CDD_SEEKING) {
				cdd.io.seeking = CDD_PLAYING;
			} else {
				cdd.io.status = CDD_PLAYING;
			}
			break;
		case 0xa:  // skip tracks
			cdd.counter = 0;
			cdd.io.status = CDD_TRACKING;
			cdd.io.seeking = CDD_PAUSED;
			cdd.io.latency = 0;
			cdd.io.sample = 0;
			cddStatus(0xf, 0, 0, 0, 0, 0, 0, 0);
			break;
		default:
			error = CDD_COMMAND_ERROR;
		}
	}
	cdd.status[0] = error ? error : cdd.io.status;
	cddChecksum();
}

void mcdCddEject(void) {
	cdd.io.status = CDD_DOOR_OPENED;
	cdd.io.sector = 0;
	cdd.io.sample = 0;
	cdd.io.track = 0;
	cdd.io.tocRead = 0;
}

void mcdCddInsert(void) {
	if (!mcd.disc) {
		cdd.io.status = CDD_NO_DISC;
		return;
	}
	cdd.io.status = CDD_READING_TOC;
	cdd.io.sector = mcd.disc->session.leadIn.lba;
	cdd.io.sample = 0;
	cdd.io.track = 0;
}

void mcdCddPower(void) {
	memset(&cdd, 0, sizeof(cdd));
	cdd.dac.attenuator = 0x4000;
	cdd.dac.attenuated = 0x4000;
	cdd.io.status = CDD_NO_DISC;
	mcdCddInsert();
	cddChecksum();
}

#undef cdd
