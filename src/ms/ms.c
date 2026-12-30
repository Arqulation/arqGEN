/* Copyright (c) 2004-2025 ares team, Near et al
 * Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Ported from ares (ISC); see LICENSES/ISC-ares.txt. */
#include "ms.h"

#include "../memory.h"
#include "oldopll.h"
#include "sha256.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "cable.h"

// The console: its Z80, memory, ports, controls and sound chips, and the order its parts run in
// (ares/ms/system, cpu, psg, opll, controller).

struct Ms msConsoles[2];
struct Ms* msNow = &msConsoles[0];
bool msLinked;
bool msLinkPort;
bool msScreenOnly;

// The FM unit's YM2413
#define OPLL_NAME(x) msOpll##x
#define OPLL_WRITTEN(y, address, data) (soundWrite ? soundWrite(SOUND_YM2413, (u8) (address), data) : (void) 0)
#include "opll.inc"

static bool deviceGameGear(void) {
	return ms.model == MS_GAME_GEAR;
}

static bool modeGameGear(void) {
	return ms.model == MS_GAME_GEAR && !ms.gameGearMs;
}

// The Gear-to-Gear cable (not in ares). Its parallel lines cross: what one console writes on PC0-PC6
// the other reads on PC2, PC3, PC0, PC1, PC5, PC4 and PC6. In serial mode PC4 sends and PC5 receives,
// 8 bits with a start and a stop bit, at 4800, 2400, 1200 or 300 bits a second.

static struct Ms* other(void) {
	return msNow == &msConsoles[0] ? &msConsoles[1] : &msConsoles[0];
}

static u64 linkByteTime(u8 baudRate) {
	static const u64 rates[4] = {4800, 2400, 1200, 300};
	return THREAD_SECOND / rates[baudRate & 3] * 10;
}

// A line of the other console's port as this one reads it across the cable: high unless the other
// drives it low (its serial transmitter keeps PC4 high between bytes).
static const struct ArqCable* cable;
static u8 cableLines = 0x7f;  // (the other's levels as it drives them, on the cable)

static unsigned linkLine(int n) {
	static const u8 crossed[7] = {2, 3, 0, 1, 5, 4, 6};
	int const from = crossed[n];
	if (cable) {
		return BIT(cableLines, from);
	}
	const struct Ms* o = other();
	if (BIT(o->sio.dataDirection, from) || (from == 4 && BIT(o->sio.unknown, 1)) || o->model != MS_GAME_GEAR || o->gameGearMs) {
		return 1;
	}
	return BIT(o->sio.parallelData, from);
}

// The bytes due by now come in: each to the receive register, when the receiver is on, with an NMI
// if it's asked for.
static NOINLINE void linkArrive(void) {
	while (ms.link.coming && ms.link.due[0] <= ms.link.time) {
		if (BIT(ms.sio.unknown, 2)) {
			ms.sio.receiveData = ms.link.byte[0];
			ms.sio.receiveFull = 1;
			if (BIT(ms.sio.unknown, 0)) {
				ms.state.nmiLine = 1;
			}
		}
		--ms.link.coming;
		memmove(ms.link.due, ms.link.due + 1, sizeof(ms.link.due[0]) * ms.link.coming);
		memmove(ms.link.byte, ms.link.byte + 1, ms.link.coming);
	}
}

// Link Mode Separate's cable (in ticks of 1 << 31 a second, link.time's top bits, counted on from
// cableBase as each frame takes them off): what this console drives on its lines, sent as it changes,
// and what's come from the other, taken a lookahead's quarter at a time and each at the tick it arrives.
enum { CABLE_SHIFT = 32, CABLE_LINES = 16 };
static u64 cableBase, cableWake = ~0ull;
static u8 cableDriven = 0x7f;
static struct ArqCableEvent cableComing[CABLE_LINES];
static u32 cableComingCount;

u64 msCableLookahead(void) {
	return linkByteTime(0) >> CABLE_SHIFT;  // (a byte at 4800 bits a second, the quickest)
}

static u64 cableTick(u64 time) {
	return cableBase + (time >> CABLE_SHIFT);
}

static u64 cableTime(u64 tick) {
	u64 const ahead = tick > cableBase ? tick - cableBase : 0;
	return ahead >= 1ull << (63 - CABLE_SHIFT) ? ~0ull >> 1 : ahead << CABLE_SHIFT;
}

// The levels this console drives on its seven lines, as the other reads them (high where it doesn't)
static u8 linkDriven(void) {
	u8 levels = 0;
	for (int from = 0; from < 7; ++from) {
		bool high = BIT(ms.sio.dataDirection, from) || (from == 4 && BIT(ms.sio.unknown, 1)) || !modeGameGear() || BIT(ms.sio.parallelData, from);
		levels |= (u8) (high << from);
	}
	return levels;
}

static void cableLinesChanged(void) {
	u8 const levels = linkDriven();
	if (levels != cableDriven) {
		cableDriven = levels;
		u64 const now = cableTick(ms.link.time);
		struct ArqCableEvent const e = {now + msCableLookahead(), ARQ_CABLE_LINE, levels, 0};
		cable->send(cable->context, now, &e);
	}
}

// The lines' levels due by now taken, and the next look's time (the soonest of a quarter lookahead on
// and the next level due)
static void cableDue(u64 now) {
	u32 taken = 0;
	while (taken < cableComingCount && cableComing[taken].arrive <= now) {
		cableLines = cableComing[taken++].value;
	}
	if (taken) {
		cableComingCount -= taken;
		memmove(cableComing, cableComing + taken, cableComingCount * sizeof(cableComing[0]));
	}
}

static NOINLINE void cableLook(void) {
	cableLinesChanged();  // (in case a reset or a state changed them)
	u64 const now = cableTick(ms.link.time);
	cable->progress(cable->context, now);
	u64 const checkAt = now + msCableLookahead() / 4 + 1;
	struct ArqCableEvent e;
	while (cable->receive(cable->context, checkAt, true, &e)) {
		if (e.kind == ARQ_CABLE_BYTE) {
			if (ms.link.coming < 4) {
				ms.link.due[ms.link.coming] = cableTime(e.arrive);
				ms.link.byte[ms.link.coming] = e.value;
				++ms.link.coming;
			}
		} else if (e.kind == ARQ_CABLE_LINE) {
			if (cableComingCount == CABLE_LINES) {
				cableDue(cableComing[0].arrive);
			}
			cableComing[cableComingCount++] = e;
		}
	}
	cableDue(now);
	u64 wake = checkAt;
	if (cableComingCount && cableComing[0].arrive < wake) {
		wake = cableComing[0].arrive;
	}
	cableWake = cableTime(wake);
}

void msCableSet(const struct ArqCable* to) {
	cable = to;
	msLinkPort = msLinked || cable;
	cableBase = 0;
	cableLines = cableDriven = 0x7f;
	cableComingCount = 0;
	memset(&ms.link, 0, sizeof(ms.link));
	cableWake = cable ? 0 : ~0ull;
}

// Exact timing's intervals, half a frame: both consoles run one, swap what they sent in it, and go back
// to run it again until each has run it with just what the other sent (Arqulators' linkmode.h).
u64 msCableInterval(void) {
	return (u64) ((double) THREAD_SECOND * (228.0 * (ms.region == MS_PAL ? 313 : 262) / 2) / ms.colorburst) >> CABLE_SHIFT;
}

// The frame's whole ticks taken off link.time, so it never runs out
void msCableFrameEnd(void) {
	if (!cable) {
		return;
	}
	u64 const whole = ms.link.time >> CABLE_SHIFT, gone = whole << CABLE_SHIFT;
	cableBase += whole;
	ms.link.time -= gone;
	ms.link.sentAt = ms.link.sentAt > gone ? ms.link.sentAt - gone : 0;
	for (int k = 0; k < ms.link.coming; ++k) {
		ms.link.due[k] = ms.link.due[k] > gone ? ms.link.due[k] - gone : 0;
	}
	cableWake = cableWake > gone ? cableWake - gone : 0;
}

// A byte written to send: on its way to the other console, there as its last bit is.
static void linkSend(u8 data) {
	u64 const start = ms.link.sentAt > ms.link.time ? ms.link.sentAt : ms.link.time;
	ms.link.sentAt = start + linkByteTime(ms.sio.baudRate);
	if (cable) {
		u64 const now = cableTick(ms.link.time), soonest = now + msCableLookahead(), arrive = cableTick(ms.link.sentAt);
		struct ArqCableEvent const e = {arrive > soonest ? arrive : soonest, ARQ_CABLE_BYTE, data, ms.sio.baudRate};
		cable->send(cable->context, now, &e);
		return;
	}
	struct Ms* o = other();
	if (o->link.coming < 4) {
		o->link.due[o->link.coming] = ms.link.sentAt;
		o->link.byte[o->link.coming] = data;
		++o->link.coming;
	}
}

// The sound chips, each a thread of ares's: a sample, then on by one of its clocks, until it is ahead
// of the CPU.

// A step's sample: the channels each side has (the Game Gear's), at a quarter each.
static void psgMix(const u8 channels[4], double* left, double* right) {
	const double* volume = ms.psg.volume;
	if (!deviceGameGear()) {
		double output = 0.0;
		output += sn76489Level(&ms.psg.chip, volume, channels, 0);
		output += sn76489Level(&ms.psg.chip, volume, channels, 1);
		output += sn76489Level(&ms.psg.chip, volume, channels, 2);
		output += sn76489Level(&ms.psg.chip, volume, channels, 3);
		if (ms.psg.mute) {
			output = 0.0;
		}
		*left = *right = output / 4.0;
		return;
	}
	double l = 0.0, r = 0.0;
	for (int n = 0; n < 4; ++n) {
		if (BIT(ms.psg.enable, 4 + n)) {
			l += sn76489Level(&ms.psg.chip, volume, channels, n);
		}
	}
	for (int n = 0; n < 4; ++n) {
		if (BIT(ms.psg.enable, n)) {
			r += sn76489Level(&ms.psg.chip, volume, channels, n);
		}
	}
	*left = l / 4.0, *right = r / 4.0;
}

// The PSG's steps until one ends past the CPU (at least one). Nothing reads the chip, so it's caught up
// only when written, and as the frame ends: steps in which no channel heard changes are taken at once.
static void psgRun(void) {
	u32 steps = (u32) ((ms.cpuThread.clock - ms.psgThread.clock) / ms.psgThread.scalar) + 1;
	ms.psgThread.clock += ms.psgThread.scalar * steps;
	double left, right;
	while (steps) {
		u8 channels[4];
		u32 quiet = sn76489Quiet(&ms.psg.chip);
		if (quiet && steps > 1) {
			u32 run = steps - 1 < quiet ? steps - 1 : quiet;
			for (int n = 0; n < 3; ++n) {
				channels[n] = ms.psg.chip.tone[n].output ? ms.psg.chip.tone[n].volume : 15;
			}
			channels[3] = ms.psg.chip.noise.output ? ms.psg.chip.noise.volume : 15;
			sn76489Skip(&ms.psg.chip, run);
			psgMix(channels, &left, &right);
			if (ms.psgRepeat) {
				ms.psgRepeat(left, right, run);
			} else if (ms.psgSample) {
				for (u32 n = 0; n < run; ++n) {
					ms.psgSample(left, right);
				}
			}
			steps -= run;
		}
		sn76489Clock(&ms.psg.chip, channels);
		psgMix(channels, &left, &right);
		if (ms.psgSample) {
			ms.psgSample(left, right);
		}
		steps--;
	}
}

static inline void psgSync(void) {
	if (ms.psgThread.clock < ms.cpuThread.clock) {
		psgRun();
	}
}

static void opllRun(void) {
	do {
		double output = msOpllClock(&ms.opll.chip) / 32768.0 * 4.0;
		if (ms.opll.mute) {
			output = 0.0;
		}
		if (ms.opllSample) {
			ms.opllSample(output);
		}
		ms.opllThread.clock += ms.opllThread.scalar;
	} while (!(ms.cpuThread.clock < ms.opllThread.clock));
}

// The link's clock on with the CPU's, and what's due on Separate's cable taken (out of line: unlinked and
// Together play pay only for the tests)
static NOINLINE void cableStep(u32 clocks) {
	ms.link.time += ms.cpuThread.scalar * clocks;
	if (ms.link.coming && ms.link.due[0] <= ms.link.time) {
		linkArrive();
	}
	if (ms.link.time >= cableWake) {
		cableLook();
	}
}

static bool deviceTimed(int type);
static void deviceThreads(void);
static void deviceRun(int n);

// The CPU's clock moved on, and every other part caught up, in the order ares's scheduler has them.
static inline void cpuStep(u32 clocks) {
	ms.cpuThread.clock += ms.cpuThread.scalar * clocks;
	if (msLinkPort) {
		if (cable) {
			cableStep(clocks);
		} else {
			ms.link.time += ms.cpuThread.scalar * clocks;
			if (ms.link.coming && ms.link.due[0] <= ms.link.time) {
				linkArrive();
			}
		}
	}
	for (int n = 0; n < 2; ++n) {
		if (deviceTimed(ms.device[n].type) && ms.deviceThread[n].clock < ms.cpuThread.clock) {
			deviceRun(n);
		}
	}
	if (ms.vdpThread.clock < ms.cpuThread.clock && ms.cpuThread.clock > ms.vdpHorizon) {
		msVdpRun();
	}
	if (ms.hasOpll && ms.opllThread.clock < ms.cpuThread.clock) {
		opllRun();
	}
}

// The controls.

static void dpadUpdate(struct MsDpad* d, bool up, bool down, bool left, bool right) {
	if (!(up & down)) {
		d->yHold = 0, d->upLatch = up, d->downLatch = down;
	} else if (!d->yHold) {
		u8 swapped = d->upLatch;
		d->yHold = 1, d->upLatch = d->downLatch, d->downLatch = swapped;
	}
	if (!(left & right)) {
		d->xHold = 0, d->leftLatch = left, d->rightLatch = right;
	} else if (!d->xHold) {
		u8 swapped = d->leftLatch;
		d->xHold = 1, d->leftLatch = d->rightLatch, d->rightLatch = swapped;
	}
}

// A Master System pad as its port reads it: 7 lines, low when pressed.
static u8 gamepadRead(int n) {
	u32 held = ms.pad[n];
	struct MsDpad* d = &ms.port[n].dpad;
	dpadUpdate(d, held & MS_UP, held & MS_DOWN, held & MS_LEFT, held & MS_RIGHT);
	return (u8) ((!d->upLatch) | (!d->downLatch) << 1 | (!d->leftLatch) << 2 | (!d->rightLatch) << 3 | (!(held & MS_1)) << 4 | (!(held & MS_2)) << 5 | 1 << 6);
}

// The other devices (ares/ms/controller): what each port reads (7 lines, D0-D3, TL, TH, TR), what each
// hears of the CPU's writes to $3f (bits 0-1: TR's and TH's directions, 2: TR, 3: TH), and the clocks
// of those that keep time.

static i16 clampSpeed(i32 value, i32 most) {
	return (i16) (value > most ? most : value < -most ? -most : value);
}

static u8 deviceRead(int n) {
	struct MsDpad* d = &ms.device[n].dpad;
	u32 held = ms.pad[n];
	u8 data = 0;
	switch (ms.device[n].type) {
	case MS_DEVICE_GAMEPAD:
		return gamepadRead(n);
	case MS_DEVICE_MASTER_TAP:
		held = ms.tapPad[n][ms.device[n].index & 3];
		return (u8) ((!(held & MS_UP)) | (!(held & MS_DOWN)) << 1 | (!(held & MS_LEFT)) << 2 | (!(held & MS_RIGHT)) << 3 | (!(held & MS_1)) << 4 | (!(held & MS_2)) << 5 | 1 << 6);
	case MS_DEVICE_LIGHT_PHASER: {
		// The trigger, and TH low while the beam is near where it points (not in ares, whose phaser sees
		// nothing): the VDP latches the H counter as the light first reaches it.
		u8 th = 1;
		if (ms.gunOn[n] && ms.port[n].thDirection) {
			int line, dot;
			msVdpBeam(&line, &dot);
			if (abs(line - ms.gunY[n]) <= 5 && abs(dot - ms.gunX[n]) <= 60) {
				th = 0;
				if (!ms.gunLatched[n]) {
					msVdpLatchDot(ms.gunX[n]);
					ms.gunLatched[n] = 1;
				}
			} else {
				ms.gunLatched[n] = 0;
			}
		}
		return (u8) (0x2f | th << 6 | (!(held & MS_1)) << 4);
	}
	case MS_DEVICE_PADDLE:
		if (ms.device[n].secondNibble) {
			data = (u8) BITS(ms.device[n].value, 4, 7);
		} else {
			// -32768 to 32767 made 0 to 255
			ms.device[n].value = (u8) ((ms.axisX[n] + 32768.0) * 255.0 / 65535.0);
			data = (u8) BITS(ms.device[n].value, 0, 3);
		}
		return (u8) (data | (!(held & MS_1)) << 4 | ms.device[n].secondNibble << 5 | 1 << 6);
	case MS_DEVICE_SPORTS_PAD:
		return (u8) (ms.device[n].status[ms.device[n].index] | (!(held & MS_1)) << 4 | (!(held & MS_2)) << 5 | 1 << 6);
	case MS_DEVICE_MD_CONTROL_PAD:
	case MS_DEVICE_MD_FIGHTING_PAD: {
		dpadUpdate(d, held & MS_UP, held & MS_DOWN, held & MS_LEFT, held & MS_RIGHT);
		bool six = ms.device[n].type == MS_DEVICE_MD_FIGHTING_PAD;
		u8 counter = six ? ms.device[n].counter : 0;
		u8 select = six ? ms.device[n].select : ms.device[n].th;
		if (select == 0) {
			if (counter == 0 || counter == 1 || counter == 4) {
				data = (u8) (d->upLatch | d->downLatch << 1 | 3 << 2);
			}
			if (counter == 2) {
				data = 15;  // how a game tells there are six buttons
			}
			data |= (u8) ((held & MS_A ? 0x10 : 0) | (held & MS_MD_START ? 0x20 : 0));
		} else if (counter == 3) {
			data = (u8) ((held & MS_Z ? 1 : 0) | (held & MS_Y ? 2 : 0) | (held & MS_X ? 4 : 0) | (held & MS_MODE ? 8 : 0));
		} else {
			data = (u8) (d->upLatch | d->downLatch << 1 | d->leftLatch << 2 | d->rightLatch << 3 | (held & MS_1 ? 0x10 : 0) | (held & MS_C ? 0x20 : 0));
		}
		return (u8) ((~data & 0x3f) | select << 6);
	}
	case MS_DEVICE_MOUSE:
		data = ms.device[n].th ? ms.device[n].status[0] : ms.device[n].status[ms.device[n].index];
		return (u8) (data | ms.device[n].tl << 4 | ms.device[n].tr << 5 | 1 << 6);
	case MS_DEVICE_GRAPHIC_BOARD: {
		// TL low: ready. While TR is high, 0 (how the software knows the board is there); after TR falls, the
		// buttons (low when pressed: 1, 2 and the pen); then each edge of TH gives the next nibble, high first,
		// of three bytes: the pen's state (from $fd up while it is over the board, which the software takes as
		// there; less, not), its X and its Y.
		u8 index = ms.device[n].index;
		if (index == 0) {
			data = 0;
		} else if (index == 1) {
			data = (u8) (~((held & MS_1 ? 1 : 0) | (held & MS_2 ? 2 : 0) | (held & MS_PEN ? 4 : 0)) & 15);
		} else {
			bool on = ms.gunOn[n];
			// (the software puts the pen 2 dots right of X's reading and 36 lines above Y's)
			i32 x = ms.gunX[n] - 2, y = ms.gunY[n] + 36;
			x = x < 0 ? 0 : x > 255 ? 255 : x, y = y < 0 ? 0 : y > 255 ? 255 : y;
			u8 value = index <= 3 ? (on ? 0xfe : 0) : index <= 5 ? (u8) x : index <= 7 ? (u8) y : 0xff;
			data = index & 1 ? value & 15 : value >> 4;
		}
		return (u8) (data | 0 << 4 | 1 << 5 | ms.device[n].th << 6);
	}
	}
	return 0x7f;
}

static void deviceWrite(int n, u8 data) {
	switch (ms.device[n].type) {
	case MS_DEVICE_MASTER_TAP:
		if (ms.device[n].th && !BIT(data, 3)) {
			ms.device[n].index = (ms.device[n].index + 1) & 3;
		}
		ms.device[n].th = BIT(data, 3);
		return;
	case MS_DEVICE_SPORTS_PAD:
		// TH low for 60 us starts the four nibbles over; each edge of TH moves on to the next.
		if (ms.device[n].th && !BIT(data, 3)) {
			ms.device[n].timeout = 60;
			ms.device[n].index = (ms.device[n].index + 1) & 3;
		}
		if (!ms.device[n].th && BIT(data, 3)) {
			ms.device[n].index = (ms.device[n].index + 1) & 3;
		}
		ms.device[n].th = BIT(data, 3);
		return;
	case MS_DEVICE_MD_CONTROL_PAD:
		ms.device[n].th = BIT(data, 3);
		return;
	case MS_DEVICE_GRAPHIC_BOARD:
		// TR high starts it over; while it is low each edge of TH moves on a nibble
		// (a line set as an input is pulled high)
		if (BIT(data, 0) || BIT(data, 2)) {
			ms.device[n].index = 0;
		} else if (!ms.device[n].index) {
			ms.device[n].index = 1;
		} else if (ms.device[n].th != (BIT(data, 1) | BIT(data, 3)) && ms.device[n].index < 8) {
			ms.device[n].index++;
		}
		ms.device[n].th = BIT(data, 1) | BIT(data, 3);
		return;
	case MS_DEVICE_MD_FIGHTING_PAD:
		if (!ms.device[n].select && BIT(data, 3) && ++ms.device[n].counter == 5) {
			ms.device[n].counter = 0;
		}
		ms.device[n].select = BIT(data, 3);
		ms.device[n].timeout = 1600;  // about 1.6 ms
		return;
	case MS_DEVICE_MOUSE:
		if (!BIT(data, 3) && ms.device[n].th) {
			// TH falling: what it holds and how far it moved, from the second nibble on.
			u8* status = ms.device[n].status;
			u32 held = ms.pad[n];
			ms.device[n].index = 1;
			status[5] = (u8) ((held & MS_1 ? 1 : 0) | (held & MS_2 ? 2 : 0) | (held & MS_MIDDLE ? 4 : 0) | (held & MS_MD_START ? 8 : 0));
			i16 x = clampSpeed((i16) ms.axisX[n], 255), y = clampSpeed((i16) -ms.axisY[n], 255);
			status[4] = (u8) (BIT(x, 8) | BIT(y, 8) << 1);
			status[6] = (u8) BITS(x, 4, 7), status[7] = (u8) BITS(x, 0, 3);
			status[8] = (u8) BITS(y, 4, 7), status[9] = (u8) BITS(y, 0, 3);
		}
		ms.device[n].tr = BIT(data, 2);
		if (ms.device[n].tr != ms.device[n].tl) {
			ms.device[n].timeout = 28;  // it answers 14 us later
		}
		ms.device[n].th = BIT(data, 3);
		return;
	}
}

static bool deviceTimed(int type) {
	return type == MS_DEVICE_PADDLE || type == MS_DEVICE_SPORTS_PAD || type == MS_DEVICE_MD_FIGHTING_PAD || type == MS_DEVICE_MOUSE;
}

// A device's clock, until it is ahead of the CPU.
static void deviceRun(int n) {
	struct Thread* t = &ms.deviceThread[n];
	do {
		switch (ms.device[n].type) {
		case MS_DEVICE_PADDLE:
			ms.device[n].secondNibble ^= 1;
			break;
		case MS_DEVICE_SPORTS_PAD:
			// TH held low for 60 us: the speeds are taken, and it starts over at the first nibble.
			if (!ms.device[n].th && ms.device[n].timeout && !--ms.device[n].timeout) {
				ms.device[n].index = 0;
				i16 x = clampSpeed((i16) -ms.axisX[n], 60), y = clampSpeed((i16) -ms.axisY[n], 60);
				ms.device[n].status[0] = (u8) BITS(x, 4, 7), ms.device[n].status[1] = (u8) BITS(x, 0, 3);
				ms.device[n].status[2] = (u8) BITS(y, 4, 7), ms.device[n].status[3] = (u8) BITS(y, 0, 3);
			}
			break;
		case MS_DEVICE_MD_FIGHTING_PAD:
			if (ms.device[n].timeout) {
				ms.device[n].timeout--;
			} else {
				ms.device[n].counter = 0;
			}
			break;
		case MS_DEVICE_MOUSE:
			if (ms.device[n].timeout) {
				ms.device[n].timeout--;
				if (ms.device[n].timeout == 20 && ++ms.device[n].index > 9) {
					ms.device[n].index = 1;
				}
				if (ms.device[n].timeout == 0) {
					ms.device[n].tl = ms.device[n].tr;
				}
			}
			break;
		}
		t->clock += t->scalar;
	} while (!(ms.cpuThread.clock < t->clock));
}

// The console's own controls read (ares's System::Controls::poll): once a frame, and by the Game
// Gear's pad port.
static void controlsPoll(void) {
	if (!deviceGameGear()) {
		if (ms.region != MS_NTSC_J) {
			ms.controls.reset = (ms.console & MS_RESET) != 0;
		}
		bool paused = ms.controls.pause;
		ms.controls.pause = (ms.console & MS_PAUSE) != 0;
		if (!paused && ms.controls.pause) {
			ms.state.nmiLine = 1;
		}
		return;
	}
	bool paused = ms.controls.start;
	u8 held = ms.pad[0];
	ms.controls.start = (ms.console & MS_START) != 0;
	if (!paused && ms.controls.start && !modeGameGear()) {
		ms.state.nmiLine = 1;
	}
	dpadUpdate(&ms.controls.dpad, held & MS_UP, held & MS_DOWN, held & MS_LEFT, held & MS_RIGHT);
}

// The memory and the ports (ares/ms/cpu/memory.cpp).

static u8 mdr(void) {
	return (u8) ((ms.bus.mdr | ms.bus.pullup) & ~ms.bus.pulldown);
}

static u8 biosRead(u16 address, u8 data) {
	if (!ms.bios.rom) return data;
	if (address <= 0x03ff) return ms.bios.rom[address & ms.bios.mask];
	if (address <= 0xbfff) return ms.bios.rom[((u32) ms.bios.romBank[address >> 14] << 14 | (address & 0x3fff)) & ms.bios.mask];
	return data;
}

static void biosWrite(u16 address, u8 data) {
	if (ms.bios.rom && address >= 0xfffd) {
		ms.bios.romBank[address - 0xfffd] = data;
	}
}

// Each console's 1 KB pages the CPU reads as plain memory: the byte at the page's start, or NULL where a
// read goes the long way (mapUpdate whenever what's mapped may change). Not in the struct, so states
// stay as they are.
static const u8* readPages[2][64];

static void mapUpdate(void) {
	bool const gg = deviceGameGear();
	const u8** pages = readPages[msNow != msConsoles];
	for (u32 p = 0; p < 64; ++p) {
		u16 const address = (u16) (p << 10);
		const u8* at = NULL;
		bool const bios = ms.bus.biosEnable && (!gg || address < 0x400);
		bool const cart = gg ? address >= 0x400 || !ms.bus.biosEnable : ms.bus.cartridgeEnable;
		if (!bios) {
			const u8* c = cart && ms.cart.rom ? msCartPage(address) : msPagePass;
			if (c != msPagePass) {
				at = c;
			} else if (address >= 0xc000 && ms.bus.ramEnable) {
				at = &ms.ram[address & 0x1fff];
			}
		}
		pages[p] = at;
	}
}

static u8 cpuRead(u16 address) {
	const u8* page = readPages[msNow != msConsoles][address >> 10];
	if (page) {
		return ms.bus.mdr = page[address & 0x3ff];
	}
	u8 data = mdr();
	if (address >= 0xc000 && ms.bus.ramEnable) {
		data = ms.ram[address & 0x1fff];
	}
	if (!deviceGameGear()) {
		if (ms.bus.biosEnable) {
			data = biosRead(address, data);
		}
		if (ms.bus.cartridgeEnable) {
			data = msCartRead(address, data);
		}
	} else {
		if (ms.bus.biosEnable && address < 0x400) {
			data = biosRead(address, data);
		}
		if (address >= 0x400 || !ms.bus.biosEnable) {
			data = msCartRead(address, data);
		}
	}
	return ms.bus.mdr = data;
}

static void cpuWrite(u16 address, u8 data) {
	ms.bus.mdr = data;
	if (address >= 0xc000 && ms.bus.ramEnable) {
		ms.ram[address & 0x1fff] = data;
	}
	if (address >= 0xfff8 && address <= 0xfffb) {
		ms.glasses = (u8) (0x80 | (data & 1));
	}
	if (!deviceGameGear()) {
		if (ms.bus.biosEnable) {
			biosWrite(address, data);
		}
		if (ms.bus.cartridgeEnable) {
			msCartWrite(address, data);
		}
	} else {
		if (ms.bus.biosEnable && address < 0x400) {
			biosWrite(address, data);
		}
		if (address >= 0x400 || !ms.bus.biosEnable) {
			msCartWrite(address, data);
		}
	}
	// (the banks: a Sega board's and the BIOS's at the top, the others' below the RAM)
	if (address >= 0xfffc || (address < 0xc000 && ms.cart.board != MS_BOARD_SEGA)) {
		mapUpdate();
	}
}

// A line of the Game Gear's parallel port: as an input high, or on the cable what the other console
// drives it to; else what was written.
static unsigned sioLine(int n) {
	if (BIT(ms.sio.dataDirection, n)) {
		return msLinkPort && modeGameGear() ? linkLine(n) : 1;
	}
	return BIT(ms.sio.parallelData, n);
}

// Note (ares's): the Japanese Mark III and Master System supposedly decode a0-a7 fully for I/O.
static u8 cpuIn(u16 address) {
	u8 data = mdr();
	u8 const port = (u8) address;
	bool const lcd = deviceGameGear(), gg = modeGameGear();
	if (port == 0x00 && gg) {
		ms.controls.start = (ms.console & MS_START) != 0;
		data = (u8) ((ms.region == MS_PAL) << 5 | (ms.region != MS_NTSC_J) << 6 | !ms.controls.start << 7);
	} else if (port == 0x01 && gg) {
		data = (u8) (sioLine(0) | sioLine(1) << 1 | sioLine(2) << 2 | sioLine(3) << 3 | sioLine(4) << 4 | sioLine(5) << 5 | sioLine(6) << 6 |
		             BIT(ms.sio.parallelData, 7) << 7);
	} else if (port == 0x02 && gg) {
		data = (u8) (ms.sio.dataDirection | ms.sio.nmiEnable << 7);
	} else if (port == 0x03 && gg) {
		data = ms.sio.transmitData;
	} else if (port == 0x04 && gg) {
		data = ms.sio.receiveData;
		if (msLinkPort) {
			ms.sio.receiveFull = 0;  // taken: the next byte can come in
		}
	} else if (port == 0x05 && gg) {
		if (msLinkPort) {
			ms.sio.transmitFull = ms.link.sentAt > ms.link.time;
		}
		data = (u8) (ms.sio.transmitFull | ms.sio.receiveFull << 1 | ms.sio.framingError << 2 | ms.sio.unknown << 3 | ms.sio.baudRate << 6);
	} else if (port == 0x06 && lcd) {
		data = mdr();
	} else if ((port & 0xc1) == 0x00) {
		data = mdr();
	} else if ((port & 0xc1) == 0x01 && !lcd) {
		if (ms.bus.ioEnable && ms.region != MS_NTSC_J) {
			data = (u8) (ms.port[0].trDirection | ms.port[0].thDirection << 1 | ms.port[1].trDirection << 2 | ms.port[1].thDirection << 3 |
			             ms.port[0].trLevel << 4 | ms.port[0].thLevel << 5 | ms.port[1].trLevel << 6 | ms.port[1].thLevel << 7);
		} else {
			data = mdr();
		}
	} else if ((port & 0xc1) == 0x40) {
		data = msVdpVcounterQuery();
	} else if ((port & 0xc1) == 0x41) {
		data = msVdpHcounterQuery();
	} else if ((port & 0xc1) == 0x80) {
		data = msVdpDataRead();
	} else if ((port & 0xc1) == 0x81) {
		data = msVdpStatus();
	} else if (port == 0xf2 && ms.hasOpll) {
		static const u8 mutes[2][2] = { { 3, 0 }, { 1, 2 } };  // by the PSG's mute, then the FM unit's
		data = (u8) (mutes[ms.psg.mute][ms.opll.mute] | BIT(ms.vdp.io.ccounter, 3) << 5 | BIT(ms.vdp.io.ccounter, 7) << 6 | BIT(ms.vdp.io.ccounter, 11) << 7);
	} else if ((port & 0xc1) == 0xc0 && !lcd) {
		u8 port1 = deviceRead(0), port2 = deviceRead(1);
		data = (u8) (BITS(port1, 0, 5) | BITS(port2, 0, 1) << 6);
		if (ms.port[0].trDirection == 0) {
			data = (u8) ((data & ~0x20) | ms.port[0].trLevel << 5);
		}
	} else if ((port & 0xc1) == 0xc1 && !lcd) {
		u8 port1 = deviceRead(0), port2 = deviceRead(1);
		data = (u8) (BITS(port2, 2, 5) | (ms.region == MS_NTSC_J ? 1 : !ms.controls.reset) << 4 | 1 << 5 | BIT(port1, 6) << 6 | BIT(port2, 6) << 7);
		if (ms.port[1].trDirection == 0) {
			data = (u8) ((data & ~0x08) | ms.port[1].trLevel << 3);
		}
		if (ms.port[0].thDirection == 0) {
			data = (u8) ((data & ~0x40) | ms.port[0].thLevel << 6);
		}
		if (ms.port[1].thDirection == 0) {
			data = (u8) ((data & ~0x80) | ms.port[1].thLevel << 7);
		}
	} else if ((port == 0xc0 || port == 0xdc) && lcd) {
		controlsPoll();
		const struct MsDpad* d = &ms.controls.dpad;
		data = (u8) ((!d->upLatch) | (!d->downLatch) << 1 | (!d->leftLatch) << 2 | (!d->rightLatch) << 3 | (!(ms.pad[0] & MS_1)) << 4 | (!(ms.pad[0] & MS_2)) << 5 |
		             sioLine(0) << 6 | sioLine(1) << 7);
	} else if ((port == 0xc1 || port == 0xdd) && lcd) {
		data = (u8) (sioLine(2) | sioLine(3) << 1 | sioLine(4) << 2 | sioLine(5) << 3 | 1 << 4 | 1 << 5 | 1 << 6 | sioLine(6) << 7);
	}
	return data;
}

static void cpuOut(u16 address, u8 data) {
	u8 const port = (u8) address;
	bool const lcd = deviceGameGear();
	if (lcd) {
		switch (port) {
		case 0x01:
			ms.sio.parallelData = data;
			if (cable) {
				cableLinesChanged();
			}
			break;
		case 0x02:
			ms.sio.dataDirection = BITS(data, 0, 6);
			ms.sio.nmiEnable = BIT(data, 7);
			if (cable) {
				cableLinesChanged();
			}
			break;
		case 0x03:
			ms.sio.transmitData = data;
			if (msLinkPort && modeGameGear() && BIT(ms.sio.unknown, 1)) {
				linkSend(data);
			}
			break;
		case 0x05:
			// (on the cable, a byte going out or come in stays)
			if (!msLinkPort) {
				ms.sio.transmitFull = 0;
				ms.sio.receiveFull = 0;
			}
			ms.sio.framingError = 0;
			ms.sio.unknown = BITS(data, 3, 5);
			ms.sio.baudRate = BITS(data, 6, 7);
			if (cable) {
				cableLinesChanged();
			}
			break;
		case 0x06:
			psgSync();
			ms.psg.enable = data;
			if (soundWrite) {
				soundWrite(SOUND_GG_STEREO, 0, data);
			}
			break;
		}
	}
	// Fully decoded on a Game Gear.
	if (port == 0x3e || (!lcd && (port & 0xc1) == 0x00)) {
		ms.bus.ioEnable = !BIT(data, 2);
		ms.bus.biosEnable = !BIT(data, 3);
		ms.bus.ramEnable = !BIT(data, 4);
		ms.bus.cardEnable = !BIT(data, 5);
		ms.bus.cartridgeEnable = !BIT(data, 6);
		ms.bus.expansionEnable = !BIT(data, 7);
		mapUpdate();
	} else if ((port & 0xc1) == 0x01 && !lcd) {
		u8 thLevel1 = ms.port[0].thLevel, thLevel2 = ms.port[1].thLevel;
		ms.port[0].trDirection = BIT(data, 0);
		ms.port[0].thDirection = BIT(data, 1);
		ms.port[1].trDirection = BIT(data, 2);
		ms.port[1].thDirection = BIT(data, 3);
		if (ms.region == MS_NTSC_J) {
			// The NTSC-J region sets the TH level to its direction.
			ms.port[0].thLevel = ms.port[0].thDirection;
			ms.port[1].thLevel = ms.port[1].thDirection;
		} else {
			// The NTSC-U and PAL regions let the values be set.
			ms.port[0].trLevel = BIT(data, 4);
			ms.port[0].thLevel = BIT(data, 5);
			ms.port[1].trLevel = BIT(data, 6);
			ms.port[1].thLevel = BIT(data, 7);
		}
		if (!thLevel1 && ms.port[0].thLevel) {
			msVdpHcounterLatch();
		}
		if (!thLevel2 && ms.port[1].thLevel) {
			msVdpHcounterLatch();
		}
		deviceWrite(0, (u8) (BITS(data, 0, 1) | BIT(data, 4) << 2 | BIT(data, 5) << 3));
		deviceWrite(1, (u8) (BITS(data, 2, 3) | BIT(data, 6) << 2 | BIT(data, 7) << 3));
	} else if ((port & 0xc0) == 0x40) {
		psgSync();
		sn76489Write(&ms.psg.chip, data);
	} else if ((port & 0xc1) == 0x80) {
		msVdpDataWrite(data);
	} else if ((port & 0xc1) == 0x81) {
		msVdpControl(data);
	} else if (port == 0xf0 && ms.hasOpll) {
		msOpllAddress(&ms.opll.chip, data);
	} else if (port == 0xf1 && ms.hasOpll) {
		msOpllWrite(&ms.opll.chip, data);
	} else if (port == 0xf2 && ms.hasOpll) {
		if (ms.model == MS_MARK_III) {
			data &= (u8) ~2;
		}
		static const u8 psgMute[4] = { 0, 1, 1, 0 }, opllMute[4] = { 1, 0, 1, 0 };
		psgSync();
		ms.psg.mute = psgMute[data & 3];
		ms.opll.mute = opllMute[data & 3];
	}
}

#define z80 ms.z80
#define Z80_STEP(clocks) cpuStep(clocks)
#define Z80_READ(address) cpuRead(address)
#define Z80_FETCH(address) cpuRead(address)
#define Z80_WRITE(address, data) cpuWrite((address), (data))
#define Z80_IN(address) cpuIn(address)
#define Z80_OUT(address, data) cpuOut((address), (data))
#include "../z80.inc"
#undef z80

// The frame is done: shown, the console's controls read, and the clocks taken down by the least of
// them, as ares's scheduler does on the way out.
void msFrameEvent(void) {
	ms.frame = true;
	u32* shown = ms.canvas;
	ms.canvas = ms.picture;
	ms.picture = shown;
	// ares's screen clears a picture once it has been shown, so a frame is drawn on a blank one.
	memset(ms.canvas, 0, sizeof(u32) * MS_SCREEN_WIDTH * (size_t) msScreenHeight());
	ms.drawnFirst = ~0u, ms.drawnLast = 0;
	controlsPoll();
	psgSync();
	u64 minimum = (u64) -1;
	for (unsigned n = 0; n < 6; ++n) {
		if (ms.threads[n] && ms.threads[n]->clock - n < minimum) {
			minimum = ms.threads[n]->clock - n;
		}
	}
	for (unsigned n = 0; n < 6; ++n) {
		if (ms.threads[n]) {
			ms.threads[n]->clock -= minimum;
		}
	}
}

static inline void instruction(void) {
	if (ms.state.nmiLine) {
		ms.state.nmiLine = 0;  // edge-sensitive
		z80Nmi();
	}
	if (ms.state.irqLine) {
		z80Irq(0xff);  // level-sensitive
	}
	z80Instruction();
}

static void runUntil(u64 until, bool toFrame);
void (*msSoundAgain)(bool back);

// What going back to an interval's start takes: the console but its pictures (the rows drawn since are
// drawn again), its save RAM, and what's on the cable
static struct {
	u8 before[offsetof(struct Ms, screens)], after[sizeof(struct Ms) - offsetof(struct Ms, screens) - sizeof(((struct Ms*) 0)->screens)];
	u8* ram;
	u32 ramSize;
	struct ArqCableEvent coming[CABLE_LINES];
	u32 comingCount;
	u8 lines, driven;
} agreed;

static void intervalStart(void) {
	memcpy(agreed.before, &ms, sizeof(agreed.before));
	memcpy(agreed.after, (const u8*) &ms + sizeof(ms) - sizeof(agreed.after), sizeof(agreed.after));
	if (ms.cart.ram && ms.cart.ramSize) {
		if (agreed.ramSize < ms.cart.ramSize) {
			free(agreed.ram);
			agreed.ram = malloc(ms.cart.ramSize);
			agreed.ramSize = agreed.ram ? ms.cart.ramSize : 0;
		}
		if (agreed.ram) {
			memcpy(agreed.ram, ms.cart.ram, ms.cart.ramSize);
		}
	}
	memcpy(agreed.coming, cableComing, sizeof(agreed.coming));
	agreed.comingCount = cableComingCount, agreed.lines = cableLines, agreed.driven = cableDriven;
	if (msSoundAgain) {
		msSoundAgain(false);
	}
}

static void intervalAgain(void) {
	memcpy(&ms, agreed.before, sizeof(agreed.before));
	memcpy((u8*) &ms + sizeof(ms) - sizeof(agreed.after), agreed.after, sizeof(agreed.after));
	if (ms.cart.ram && agreed.ram) {
		memcpy(ms.cart.ram, agreed.ram, ms.cart.ramSize);
	}
	memcpy(cableComing, agreed.coming, sizeof(agreed.coming));
	cableComingCount = agreed.comingCount, cableLines = agreed.lines, cableDriven = agreed.driven;
	cableWake = 0;  // (what the other sent is known now: look at once)
	mapUpdate();
	if (msSoundAgain) {
		msSoundAgain(true);
	}
}

// A frame in Exact timing's intervals
static NOINLINE void runAgreed(void) {
	u64 const half = ms.link.time + (msCableInterval() << CABLE_SHIFT);
	for (int part = 0; part < 2; ++part) {
		intervalStart();
		for (;;) {
			runUntil(part ? ~0ull : half, true);
			psgSync();
			if (!cable->again(cable->context, cableTick(ms.link.time))) {
				break;
			}
			intervalAgain();
		}
	}
}

void msRunFrame(void) {
	if (msSystemE) {
		systemERunFrame();
		return;
	}
	ms.frame = false;
	if (cable && cable->again) {
		runAgreed();
		return;
	}
	do {
		instruction();
	} while (!ms.frame);
	psgSync();
}

// The console running now, until its time on the cable reaches until (or player 1's frame ends).
static void runUntil(u64 until, bool toFrame) {
	while (ms.link.time < until && !(toFrame && ms.frame)) {
		instruction();
	}
}

// The consoles take turns a bit's time at 4800 bits a second, a tenth of the least a byte takes to
// cross: neither is ever as far ahead of the other as a byte it sends, which lands on time.
void msLinkRunFrame(void) {
	struct Ms* const one = &msConsoles[0];
	struct Ms* const two = &msConsoles[1];
	u64 const slice = THREAD_SECOND / 4800;
	// (player 2's sound chips' writes aren't logged)
	void (*logging)(int, u8, u8) = soundWrite;
	one->frame = false;
	while (!one->frame) {
		msNow = one;
		runUntil(one->link.time + slice, true);
		msNow = two;
		soundWrite = NULL;
		runUntil(one->link.time, false);
		soundWrite = logging;
	}
	msNow = two;
	psgSync();
	msNow = one;
	psgSync();
	// Each frame's times from its start, so they never run out.
	u64 const base = one->link.time < two->link.time ? one->link.time : two->link.time;
	for (int n = 0; n < 2; ++n) {
		struct Ms* c = &msConsoles[n];
		c->link.time -= base;
		c->link.sentAt = c->link.sentAt > base ? c->link.sentAt - base : 0;
		for (int k = 0; k < c->link.coming; ++k) {
			c->link.due[k] = c->link.due[k] > base ? c->link.due[k] - base : 0;
		}
	}
}

// Player 2's console run half a frame on, its time then the same as player 1's.
static void linkOffset(void) {
	msNow = &msConsoles[1];
	memset(&ms.link, 0, sizeof(ms.link));
	double const frame = 228.0 * (ms.region == MS_PAL ? 313 : 262) / ms.colorburst;
	runUntil((u64) ((double) THREAD_SECOND * (frame / 2)), false);
	memset(&ms.link, 0, sizeof(ms.link));
	msNow = &msConsoles[0];
	memset(&ms.link, 0, sizeof(ms.link));
}

void msLinkStart(void) {
	msLinked = true;
	msLinkPort = true;
	linkOffset();
}

void msLinkStop(void) {
	if (msLinked) {
		msLinked = false;
		msLinkPort = cable != NULL;
		msNow = &msConsoles[1];
		msUnload();
		msNow = &msConsoles[0];
	}
	memset(&ms.link, 0, sizeof(ms.link));
}

void msLinkPower(void) {
	msNow = &msConsoles[1];
	msPower();
	msNow = &msConsoles[0];
	msPower();
	linkOffset();
}

int msScreenHeight(void) {
	return ms.region == MS_PAL ? MS_SCREEN_HEIGHT_PAL : MS_SCREEN_HEIGHT_NTSC;
}

void msPower(void) {
	// bios, cartridge
	ms.bios.romBank[0] = 0, ms.bios.romBank[1] = 1, ms.bios.romBank[2] = 2;
	msCartPower();
	// cpu
	z80Power(MOSFET_NMOS);
	threadCpuClock(&ms.cpuThread, ms.colorburst, ms.cpuClock);
	ms.z80.pc = 0x0000;  // the reset vector
	ms.z80.sp = 0xfffd;  // the initial stack pointer
	memset(ms.ram, 0, sizeof(ms.ram));  // fixes a hang in one Game Gear game (ares); the BIOS usually clears RAM
	ms.ram[0xc000 & 0x1fff] = 0xab;     // CPU $3e's initial value
	ms.ram[0xc700 & 0x1fff] = 0x9b;     // VDP $01's initial value
	memset(&ms.state, 0, sizeof(ms.state));
	memset(&ms.bus, 0, sizeof(ms.bus));
	ms.bus.ioEnable = ms.bus.ramEnable = ms.bus.cardEnable = ms.bus.expansionEnable = 1;
	ms.bus.biosEnable = ms.bios.rom != NULL;
	ms.bus.cartridgeEnable = ms.bios.rom == NULL;
	if (ms.model == MS_MASTER_SYSTEM_II || ms.model == MS_GAME_GEAR) {
		ms.bus.pullup = 0xff;
	}
	memset(&ms.sio, 0, sizeof(ms.sio));
	ms.sio.parallelData = 0x7f, ms.sio.dataDirection = 0x7f, ms.sio.nmiEnable = 1, ms.sio.receiveData = 0xff;
	// vdp
	threadFrequency(&ms.vdpThread, ms.colorburst * 15.0 / 5.0);
	memset(ms.screens, 0, sizeof(ms.screens));
	ms.canvas = ms.screens[0], ms.picture = ms.screens[1];
	msVdpPower();
	// psg
	sn76489Power(&ms.psg.chip);
	threadFrequency(&ms.psgThread, ms.colorburst / 16.0);
	ms.psg.mute = 0, ms.psg.enable = 0xff;
	for (int level = 0; level < 15; ++level) {
		ms.psg.volume[level] = pow(2, level * -2.0 / 6.0);
	}
	ms.psg.volume[15] = 0;
	// the controller ports
	for (int n = 0; n < 2; ++n) {
		ms.port[n].trDirection = ms.port[n].thDirection = ms.port[n].trLevel = ms.port[n].thLevel = 1;
	}
	// opll
	if (ms.hasOpll) {
		msOpllPower(&ms.opll.chip);
		threadFrequency(&ms.opllThread, ms.colorburst / 72.0);
		ms.opll.mute = 1;
	}
	// The scheduler: each part's clock starts at its place in the order, the devices that keep time first
	// (made when they were plugged in, before the power came on).
	memset(ms.threads, 0, sizeof(ms.threads));
	u32 place = 0;
	for (int n = 0; n < 2; ++n) {
		if (deviceTimed(ms.device[n].type)) {
			static const double rates[] = {[MS_DEVICE_PADDLE] = 18000, [MS_DEVICE_SPORTS_PAD] = 1000000, [MS_DEVICE_MD_FIGHTING_PAD] = 1000000, [MS_DEVICE_MOUSE] = 2000000};
			threadFrequency(&ms.deviceThread[n], rates[ms.device[n].type]);
			ms.threads[place++] = &ms.deviceThread[n];
		}
	}
	ms.threads[place++] = &ms.cpuThread;
	ms.threads[place++] = &ms.vdpThread;
	ms.threads[place++] = &ms.psgThread;
	if (ms.hasOpll) {
		ms.threads[place++] = &ms.opllThread;
	}
	for (u32 n = 0; n < place; ++n) {
		ms.threads[n]->clock = n;
	}
	ms.vdpHorizon = 0;
	ms.frame = false;
	ms.drawnFirst = ~0u, ms.drawnLast = 0;
	mapUpdate();
}

// mia.

struct KnownGame {
	u8 hash[32];
	u8 regions, board;
	i32 ram;
	u8 paddle, sportsPad, msMode;
};
#include "games.inc"

// Whether the ROM has "TMR SEGA" and an export region code: without them it only runs on Japanese
// consoles.
static bool validHeader(const u8* rom, size_t size) {
	if (size < 0x200) {
		return false;
	}
	u32 offset;
	if (size >= 0x8000 && !memcmp(rom + 0x7ff0, "TMR SEGA", 8)) {
		offset = 0x7ff0;
	} else if (size >= 0x4000 && !memcmp(rom + 0x3ff0, "TMR SEGA", 8)) {
		offset = 0x3ff0;
	} else if (size >= 0x2000 && !memcmp(rom + 0x1ff0, "TMR SEGA", 8)) {
		offset = 0x1ff0;
	} else {
		return false;
	}
	return rom[offset + 0xf] >> 4 == 4;
}

void msIdentify(const u8* rom, size_t size, bool gameGear, bool smsExtension, struct MsGame* game) {
	u8 digest[32];
	arqSha256(rom, size, digest);
	*game = (struct MsGame) { .board = MS_BOARD_SEGA, .ram = 32 * 1024 };
	const struct KnownGame* table = gameGear ? gameGearGames : masterSystemGames;
	size_t const count = gameGear ? sizeof(gameGearGames) / sizeof(*gameGearGames) : sizeof(masterSystemGames) / sizeof(*masterSystemGames);
	if (gameGear) {
		game->regions = 1 << MS_NTSC_J | 1 << MS_NTSC_U;
		game->msMode = smsExtension;
	} else {
		// Games without "TMR SEGA" and a correct region code only run on Japanese systems.
		game->regions = validHeader(rom, size) ? 1 << MS_NTSC_J | 1 << MS_NTSC_U | 1 << MS_PAL : 1 << MS_NTSC_J;
	}
	static const u8 graphicBoard[32] = {0x20, 0x8f, 0x39, 0xae, 0x99, 0xb6, 0x91, 0xe8, 0x77, 0x77, 0x66, 0x1e, 0xba, 0xfa, 0x85, 0x32,
	                                    0x93, 0x94, 0x16, 0xda, 0x7b, 0x88, 0x93, 0xfd, 0x3e, 0x66, 0x38, 0xf3, 0x89, 0xb0, 0x72, 0x79};
	game->graphicBoard = !gameGear && !memcmp(digest, graphicBoard, 32);
	for (size_t n = 0; n < count; ++n) {
		const struct KnownGame* known = &table[n];
		if (memcmp(known->hash, digest, 32)) {
			continue;
		}
		game->regions = known->regions ? known->regions : game->regions;
		game->board = known->board ? known->board : game->board;
		game->ram = known->ram >= 0 ? (u32) known->ram : game->ram;
		game->paddle |= known->paddle;
		game->sportsPad |= known->sportsPad;
		game->msMode |= known->msMode;
	}
}

int msRegion(u8 regions) {
	return regions & 1 << MS_NTSC_U ? MS_NTSC_U : regions & 1 << MS_NTSC_J ? MS_NTSC_J : MS_PAL;
}

void msUnload(void) {
	free(ms.cart.rom);
	free(ms.cart.ram);
	free(ms.bios.rom);
	void (*psgSample)(double, double) = ms.psgSample;
	void (*psgRepeat)(double, double, u32) = ms.psgRepeat;
	void (*opllSample)(double) = ms.opllSample;
	memset(&ms, 0, sizeof(ms));
	ms.psgSample = psgSample, ms.psgRepeat = psgRepeat, ms.opllSample = opllSample;
	mapUpdate();
}

// A state: a header, the struct without its two pictures, the save RAM, and the rows of the picture being
// drawn on since the frame began. What points somewhere stays as the game loaded now has it, and the
// VDP's place in its picture is kept as an offset.
struct StateHeader {
	char magic[8];
	u32 size, ram, rows, output;
};

static u32 drawnRows(u32 first, u32 last) {
	return first <= last ? last - first + 1 : 0;
}

static size_t stateSize(void) {
	return sizeof(struct StateHeader) + sizeof(ms) - sizeof(ms.screens) + (ms.cart.ram ? ms.cart.ramSize : 0) +
	       (size_t) drawnRows(ms.drawnFirst, ms.drawnLast) * MS_SCREEN_WIDTH * sizeof(u32);
}

static void stateSave(u8* state) {
	u32 rows = drawnRows(ms.drawnFirst, ms.drawnLast);
	struct StateHeader h = {"armGEN", (u32) stateSize(), ms.cart.ram ? ms.cart.ramSize : 0, rows,
	                        ms.vdp.dac.output ? (u32) (ms.vdp.dac.output - ms.canvas) : ~0u};
	size_t before = offsetof(struct Ms, screens), after = before + sizeof(ms.screens);
	u8* at = state;
	memcpy(at, &h, sizeof(h));
	at += sizeof(h);
	memcpy(at, &ms, before);
	at += before;
	memcpy(at, (const u8*) &ms + after, sizeof(ms) - after);
	at += sizeof(ms) - after;
	if (h.ram) {  // (no RAM: ms.cart.ram is NULL)
		memcpy(at, ms.cart.ram, h.ram);
	}
	at += h.ram;
	memcpy(at, ms.canvas + (size_t) ms.drawnFirst * MS_SCREEN_WIDTH, (size_t) rows * MS_SCREEN_WIDTH * sizeof(u32));
}

// Whether a console's state can be loaded into the console msNow is: nothing changed either way, so that
// a state of two consoles can be checked whole before either is loaded.
static bool stateFits(const u8* state, size_t size) {
	struct StateHeader h;
	if (size < sizeof(h)) {
		return false;
	}
	memcpy(&h, state, sizeof(h));
	size_t fixed = sizeof(h) + sizeof(ms) - sizeof(ms.screens);
	if (memcmp(h.magic, "armGEN", 7) || h.size != size || h.ram != (ms.cart.ram ? ms.cart.ramSize : 0) || h.rows > MS_SCREEN_HEIGHT_PAL ||
	    size != fixed + h.ram + (size_t) h.rows * MS_SCREEN_WIDTH * sizeof(u32)) {
		return false;
	}
	const u8* at = state + sizeof(h);
	// The rows of the picture come at the first the state has drawn on: they have to be the rows the
	// header counts, and in the picture. The VDP's place in it is a row's start, or none. (Fields past
	// the pictures sit that much earlier in the state.)
	u32 first, last;
	memcpy(&first, at + offsetof(struct Ms, drawnFirst) - sizeof(ms.screens), sizeof(first));
	memcpy(&last, at + offsetof(struct Ms, drawnLast) - sizeof(ms.screens), sizeof(last));
	if (h.rows != drawnRows(first, last) || (h.rows && last >= MS_SCREEN_HEIGHT_PAL) ||
	    (h.output != ~0u && (h.output % MS_SCREEN_WIDTH || h.output / MS_SCREEN_WIDTH >= MS_SCREEN_HEIGHT_PAL))) {
		return false;
	}
	return true;
}

static bool stateLoad(const u8* state, size_t size) {
	if (!stateFits(state, size)) {
		return false;
	}
	struct StateHeader h;
	memcpy(&h, state, sizeof(h));
	size_t before = offsetof(struct Ms, screens), after = before + sizeof(ms.screens);
	const u8* at = state + sizeof(h);
	u32* canvas = ms.canvas;
	u32* picture = ms.picture;
	u8* rom = ms.cart.rom;
	u8* ram = ms.cart.ram;
	u8* bios = ms.bios.rom;
	struct MsCart cart = ms.cart;
	u32 biosMask = ms.bios.mask;
	struct Thread* threads[6];
	memcpy(threads, ms.threads, sizeof(threads));
	u64 rates[6];
	threadRates(threads, 6, rates);
	double const colorburst = ms.colorburst;
	u8 const region = ms.region;
	void (*psgSample)(double, double) = ms.psgSample;
	void (*psgRepeat)(double, double, u32) = ms.psgRepeat;
	void (*opllSample)(double) = ms.opllSample;
	memcpy(&ms, at, before);
	at += before;
	memcpy((u8*) &ms + after, at, sizeof(ms) - after);
	at += sizeof(ms) - after;
	ms.canvas = canvas, ms.picture = picture, ms.cart.rom = rom, ms.cart.ram = ram, ms.bios.rom = bios;
	// What the cartridge is, from the one plugged in (the same in any state it saved): its board, and its
	// memories' sizes and masks; the BIOS's mask too.
	ms.cart.board = cart.board;
	ms.cart.romSize = cart.romSize, ms.cart.romMask = cart.romMask, ms.cart.ramSize = cart.ramSize, ms.cart.ramMask = cart.ramMask;
	ms.bios.mask = biosMask;
	memcpy(ms.threads, threads, sizeof(threads));
	threadsLoaded(threads, 6, rates);
	if (ms.vdpHorizon > THREAD_FAR) {
		ms.vdpHorizon = 0;
	}
	if (!frequencyFits(ms.colorburst, colorburst)) {
		ms.colorburst = colorburst, ms.region = region;
	}
	threadFrequency(&ms.vdpThread, ms.colorburst * 15.0 / 5.0);  // (the chips' rates come from the console's clock)
	if (!msSystemE) {  // (System E's sound is its own: systemELoaded)
		threadFrequency(&ms.psgThread, ms.colorburst / 16.0);
	}
	// (the FM unit keeps time only where this console has one)
	bool opll = false;
	for (unsigned n = 0; n < 6; ++n) {
		opll |= threads[n] == &ms.opllThread;
	}
	u8 had;
	memcpy(&had, &ms.hasOpll, 1);
	ms.hasOpll = had && opll;
	deviceThreads();  // for the devices in the state
	ms.psgSample = psgSample, ms.psgRepeat = psgRepeat, ms.opllSample = opllSample;
	ms.vdp.dac.output = h.output == ~0u ? NULL : ms.canvas + h.output;
	msVdpLoaded();
	z80Loaded();
	sn76489Loaded(&ms.psg.chip);
	if (ms.hasOpll) {  // (else it's all zeros)
		threadFrequency(&ms.opllThread, ms.colorburst / 72.0);
		msOpllLoaded(&ms.opll.chip);
	}
	if (h.ram) {  // (no RAM: ms.cart.ram is NULL)
		memcpy(ms.cart.ram, at, h.ram);
	}
	at += h.ram;
	memset(ms.canvas, 0, sizeof(u32) * MS_SCREEN_WIDTH * MS_SCREEN_HEIGHT_PAL);
	if (h.rows) {
		memcpy(ms.canvas + (size_t) ms.drawnFirst * MS_SCREEN_WIDTH, at, (size_t) h.rows * MS_SCREEN_WIDTH * sizeof(u32));
	}
	mapUpdate();
	return true;
}

// The FM unit's YM2413 from an older state's: its registers and where its voices were. Its notes play on
// from there.
static void opllFromOld(struct Opll* y, const struct OldYm2413* old) {
	msOpllPower(y);
	memcpy(y->gain, old->gain, sizeof(y->gain));
	y->address = old->io.address;
	memcpy(y->regs, old->customTone, sizeof(old->customTone));
	bool const rhythm = old->io.rhythmMode & 1;
	y->regs[0x0e] = (u8) (rhythm << 5);
	for (unsigned n = 0; n < 9; ++n) {
		const struct OldYm2413Operator* const from[2] = {&old->voices[n].modulator, &old->voices[n].carrier};
		bool const drums = rhythm && n >= 6;
		y->regs[0x10 + n] = (u8) old->voices[n].fnumber;
		y->regs[0x20 + n] = (u8) ((from[1]->sustainOn & 1) << 5 | (drums ? 0 : (from[1]->keyOn & 1) << 4) | (old->voices[n].block & 7) << 1 |
		                          (old->voices[n].fnumber >> 8 & 1));
		y->regs[0x30 + n] = (u8) (old->voices[n].tone << 4 | (old->voices[n].level & 15));
		for (unsigned k = 0; k < 2; ++k) {
			struct OpllSlot* const s = &y->slots[2 * n + k];
			s->phase = from[k]->phase;
			s->output = from[k]->output, s->prior = from[k]->prior;
			s->envelope = from[k]->envelope;
			s->state = from[k]->state;  // (the same five in the same order)
			s->key = drums && n > 6 ? from[k]->keyOn : from[1]->keyOn;
		}
	}
	if (rhythm) {
		static const u8 slots[5] = {14, 17, 16, 15, 13};  // the drum of each of the register's bits
		for (unsigned n = 0; n < 5; ++n) {
			y->regs[0x0e] |= (u8) ((y->slots[slots[n]].key & 1) << n);
		}
	}
	y->clock = (u16) old->io.clock;
	y->tremoloClock = (u16) (old->io.clock % (210 * 64));
	y->vibratoClock = old->io.clock & 0x1fff;
	y->noise = old->io.noise;
	msOpllLoaded(y);
}

// States up to arqGEN 1.2 have the FM unit as it was then, a bigger one (oldopll.h), and are otherwise the
// same: with consoles of them, each a console's and so many bytes more after them, one as it would be saved
// now (to be freed), and its size. NULL if they aren't.
static u8* stateOlder(const u8* state, size_t* size, unsigned consoles, size_t more) {
	size_t const before = offsetof(struct Ms, opll), extra = sizeof(struct OldOpll) - sizeof(ms.opll);
	size_t const rest = sizeof(ms) - sizeof(ms.screens) - before - sizeof(ms.opll);  // (the pictures come after)
	_Static_assert(offsetof(struct Ms, screens) > offsetof(struct Ms, opll), "stateOlder has the pictures after the FM unit");
	_Static_assert(sizeof(struct OldOpll) > sizeof(msConsoles[0].opll), "stateOlder makes a state smaller");
	_Static_assert((sizeof(struct OldOpll) - sizeof(msConsoles[0].opll)) % 8 == 0, "What comes after the FM unit moves by its alignment");
	size_t left = *size;
	u8* const now = malloc(left ? left : 1);
	if (!now) {
		return NULL;
	}
	u8* to = now;
	for (unsigned n = 0; n < consoles; ++n) {
		struct StateHeader h;
		if (left < sizeof(h)) {
			free(now);
			return NULL;
		}
		memcpy(&h, state, sizeof(h));
		size_t const fixed = sizeof(h) + sizeof(ms) - sizeof(ms.screens) + extra;
		if (memcmp(h.magic, "armGEN", 7) || h.size > left || h.rows > MS_SCREEN_HEIGHT_PAL ||
		    h.size != fixed + h.ram + (size_t) h.rows * MS_SCREEN_WIDTH * sizeof(u32)) {
			free(now);
			return NULL;
		}
		size_t const whole = h.size, tail = rest + h.ram + (size_t) h.rows * MS_SCREEN_WIDTH * sizeof(u32);
		h.size -= (u32) extra;
		memcpy(to, &h, sizeof(h));
		memcpy(to + sizeof(h), state + sizeof(h), before);
		struct OldOpll old;
		memcpy(&old, state + sizeof(h) + before, sizeof(old));
		__typeof__(ms.opll) opll;
		memset(&opll, 0, sizeof(opll));
		if (old.chip.io.noise) {  // (else there was none: all zeros)
			opllFromOld(&opll.chip, &old.chip);
		}
		opll.mute = old.mute;
		memcpy(to + sizeof(h) + before, &opll, sizeof(opll));
		memcpy(to + sizeof(h) + before + sizeof(opll), state + sizeof(h) + before + sizeof(old), tail);
		state += whole, left -= whole, to += h.size;
	}
	if (left != more) {
		free(now);
		return NULL;
	}
	memcpy(to, state, more);
	*size = (size_t) (to - now) + more;
	return now;
}

// On the cable, player 1's console's state and then player 2's.
// System E's: both VDPs' consoles, then the board's own.
size_t msStateSize(void) {
	size_t size = stateSize();
	if (msSystemE) {
		msNow = &msConsoles[1];
		size += stateSize();
		msNow = &msConsoles[0];
		return size + sizeof(se);
	}
	if (msLinked) {
		msNow = &msConsoles[1];
		size += stateSize();
		msNow = &msConsoles[0];
	}
	return size;
}

void msStateSave(u8* state) {
	size_t const first = stateSize();
	stateSave(state);
	if (msSystemE) {
		msNow = &msConsoles[1];
		size_t const second = stateSize();
		stateSave(state + first);
		msNow = &msConsoles[0];
		memcpy(state + first + second, &se, sizeof(se));
		return;
	}
	if (msLinked) {
		msNow = &msConsoles[1];
		stateSave(state + first);
		msNow = &msConsoles[0];
	}
}

static bool stateLoadNow(const u8* state, size_t size);

bool msStateLoad(const u8* state, size_t size) {
	u8* const older = stateOlder(state, &size, msSystemE || msLinked ? 2 : 1, msSystemE ? sizeof(se) : 0);
	bool const loaded = stateLoadNow(older ? older : state, size);
	free(older);
	return loaded;
}

static bool stateLoadNow(const u8* state, size_t size) {
	if (msSystemE) {
		struct StateHeader h, h2;
		if (size < sizeof(h) + sizeof(se)) {
			return false;
		}
		memcpy(&h, state, sizeof(h));
		if (h.size >= size - sizeof(se) || size - h.size - sizeof(se) < sizeof(h2)) {
			return false;
		}
		memcpy(&h2, state + h.size, sizeof(h2));
		if ((size_t) h.size + h2.size + sizeof(se) != size || !stateFits(state, h.size)) {
			return false;
		}
		msNow = &msConsoles[1];
		bool const fits = stateFits(state + h.size, h2.size);
		msNow = &msConsoles[0];
		if (!fits) {
			return false;
		}
		struct Thread* const own[4] = {&se.cpuThread, &se.psgThread, &msConsoles[0].vdpThread, &msConsoles[1].vdpThread};
		u64 rates[4];
		threadRates(own, 4, rates);
		stateLoad(state, h.size);
		msNow = &msConsoles[1];
		stateLoad(state + h.size, h2.size);
		msNow = &msConsoles[0];
		memcpy(&se, state + h.size + h2.size, sizeof(se));
		threadsLoaded(own, 4, rates);
		systemELoaded();
		return true;
	}
	if (!msLinked) {
		if (!cable) {
			return stateLoad(state, size);
		}
		// (on Separate's cable, its time goes on from where it was: nothing in a state is on it)
		u64 const tick = cableTick(ms.link.time);
		bool const loaded = stateLoad(state, size);
		memset(&ms.link, 0, sizeof(ms.link));
		cableBase = tick;
		cableWake = 0;
		return loaded;
	}
	struct StateHeader h;
	if (size < sizeof(h)) {
		return false;
	}
	memcpy(&h, state, sizeof(h));
	if (h.size >= size || !stateFits(state, h.size)) {
		return false;
	}
	msNow = &msConsoles[1];
	bool const fits = stateFits(state + h.size, size - h.size);
	msNow = &msConsoles[0];
	if (!fits) {
		return false;
	}
	stateLoad(state, h.size);
	msNow = &msConsoles[1];
	stateLoad(state + h.size, size - h.size);
	msNow = &msConsoles[0];
	return true;
}

static int deviceTypes[2] = {MS_DEVICE_GAMEPAD, MS_DEVICE_GAMEPAD};

// A device as it is when plugged in.
static void deviceInit(int n, int type) {
	memset(&ms.device[n], 0, sizeof(ms.device[n]));
	ms.device[n].type = (u8) type;
	if (type == MS_DEVICE_SPORTS_PAD) {
		ms.device[n].th = 1;
	}
	if (type == MS_DEVICE_MD_FIGHTING_PAD) {
		ms.device[n].select = 1;
	}
	if (type == MS_DEVICE_MOUSE) {
		ms.device[n].th = ms.device[n].tr = ms.device[n].tl = 1;
		ms.device[n].status[1] = 0xb, ms.device[n].status[2] = 0xf, ms.device[n].status[3] = 0xf;
	}
}

// The devices that keep time of their own in the threads (in a free place), and no others.
static void deviceThreads(void) {
	static const double rates[] = {[MS_DEVICE_PADDLE] = 18000, [MS_DEVICE_SPORTS_PAD] = 1000000, [MS_DEVICE_MD_FIGHTING_PAD] = 1000000, [MS_DEVICE_MOUSE] = 2000000};
	for (int n = 0; n < 2; ++n) {
		struct Thread* t = &ms.deviceThread[n];
		bool timed = deviceTimed(ms.device[n].type), listed = false;
		u32 free = 6;
		for (u32 k = 0; k < 6; ++k) {
			listed |= ms.threads[k] == t;
			ms.threads[k] = ms.threads[k] == t && !timed ? NULL : ms.threads[k];
			free = !ms.threads[k] && free == 6 ? k : free;
		}
		if (timed && !listed && free < 6) {
			threadFrequency(t, rates[ms.device[n].type]);
			t->clock = ms.cpuThread.clock;
			ms.threads[free] = t;
		}
	}
}

void msSetCpuClock(int quarters) {
	for (int n = 0; n < (msLinked ? 2 : 1); ++n) {
		struct Ms* c = &msConsoles[n];
		c->cpuClock = (u8) (quarters < 1 ? 1 : quarters > 16 ? 16 : quarters);
		threadCpuClock(&c->cpuThread, c->colorburst, c->cpuClock);
	}
}

void msPlug(int port, int device) {
	int n = port & 1;
	if (ms.device[n].type == device || ms.model == MS_GAME_GEAR) {
		return;
	}
	deviceInit(n, device);
	deviceThreads();
}

static u8* biosBytes;
static size_t biosSize;

u8* msSaveMemory(size_t* size) {
	*size = ms.cart.ram ? ms.cart.ramSize : 0;
	return ms.cart.ram;
}

void msSetBios(const u8* rom, size_t size) {
	free(biosBytes);
	biosBytes = NULL, biosSize = 0;
	if (rom && size) {
		biosBytes = malloc(size);
		if (biosBytes) {
			memcpy(biosBytes, rom, size);
			biosSize = size;
		}
	}
}

void msSetDevices(int first, int second) {
	deviceTypes[0] = first;
	deviceTypes[1] = second;
}

bool msLoad(int model, int region, const u8* rom, size_t size, const struct MsGame* game, const u8* save, size_t saveSize) {
	msUnload();
	if (!size || size > 64u << 20) {
		return false;
	}
	ms.model = (u8) model;
	ms.region = (u8) region;
	ms.colorburst = region == MS_PAL ? (283.75 * 15625.0 + 25.0) * 4.0 / 5.0 : 315.0 / 88.0 * 1000000.0;
	ms.gameGearMs = model == MS_GAME_GEAR && game->msMode;
	// The FM unit is in Japanese consoles (the Mark III's goes in its expansion port).
	ms.hasOpll = model != MS_GAME_GEAR && region == MS_NTSC_J;
	ms.vdp.revision = (model == MS_MARK_III || model == MS_MASTER_SYSTEM_I) && region == MS_NTSC_J ? 1 : 2;
	// The devices as they are when plugged in (none on a Game Gear, which has its own controls).
	for (int n = 0; n < 2; ++n) {
		deviceInit(n, model == MS_GAME_GEAR ? MS_DEVICE_NONE : deviceTypes[n]);
	}
	ms.cart.board = game->board;
	ms.cart.romSize = (u32) size;
	ms.cart.rom = memoryMake(rom, (u32) size, &ms.cart.romMask);
	if (!ms.cart.rom) {
		return false;
	}
	// Save RAM, on the boards that have it: as saved, or new, all 0xff.
	if (game->ram && (game->board == MS_BOARD_SEGA || game->board == MS_BOARD_CODEMASTERS)) {
		ms.cart.ramSize = game->ram;
		ms.cart.ram = memoryMake(NULL, game->ram, &ms.cart.ramMask);
		if (!ms.cart.ram) {
			return false;
		}
		if (save) {
			memcpy(ms.cart.ram, save, saveSize < game->ram ? saveSize : game->ram);
		}
	}
	if (biosBytes) {
		ms.bios.rom = memoryMake(biosBytes, (u32) biosSize, &ms.bios.mask);
		if (!ms.bios.rom) {
			return false;
		}
	}
	msPower();
	return true;
}
