/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
#include "md.h"

#include <string.h>

// The Sega Pico's tablet and speech chip (pico.h). The speech chip is a uPD7759 in its slave mode: every
// byte it asks for comes from a 64-byte FIFO (one place always kept empty) the 68000 fills, and it raises
// the 68000's level 3 interrupt as the FIFO runs dry. Its clock is 1.28 MHz; its sound is given at 40 kHz.
// Unlike MAME's model, once a sample is playing a dry FIFO holds the chip's request (it waits for its byte
// rather than taking the last one again), and a byte written to a full FIFO is lost: games fill it with more
// than it holds as they start a sample, and refill it only from the interrupt.

struct Pico pico;
bool mdPico;
void (*mdPicoSample)(double sample);

enum {
	PCM_IDLE, PCM_DROP_DRQ, PCM_START, PCM_FIRST_REQ, PCM_LAST_SAMPLE, PCM_DUMMY1, PCM_ADDR_MSB, PCM_ADDR_LSB,
	PCM_DUMMY2, PCM_BLOCK_HEADER, PCM_NIBBLE_COUNT, PCM_NIBBLE_MSN, PCM_NIBBLE_LSN,
};

// The ADPCM's change of sample by step (row) and nibble, and the change of step by nibble.
static const i16 stepTable[16][16] = {
	{0, 0, 1, 2, 3, 5, 7, 10, 0, 0, -1, -2, -3, -5, -7, -10},
	{0, 1, 2, 3, 4, 6, 8, 13, 0, -1, -2, -3, -4, -6, -8, -13},
	{0, 1, 2, 4, 5, 7, 10, 15, 0, -1, -2, -4, -5, -7, -10, -15},
	{0, 1, 3, 4, 6, 9, 13, 19, 0, -1, -3, -4, -6, -9, -13, -19},
	{0, 2, 3, 5, 8, 11, 15, 23, 0, -2, -3, -5, -8, -11, -15, -23},
	{0, 2, 4, 7, 10, 14, 19, 29, 0, -2, -4, -7, -10, -14, -19, -29},
	{0, 3, 5, 8, 12, 16, 22, 33, 0, -3, -5, -8, -12, -16, -22, -33},
	{1, 4, 7, 10, 15, 20, 29, 43, -1, -4, -7, -10, -15, -20, -29, -43},
	{1, 4, 8, 13, 18, 25, 35, 53, -1, -4, -8, -13, -18, -25, -35, -53},
	{1, 6, 10, 16, 22, 31, 43, 64, -1, -6, -10, -16, -22, -31, -43, -64},
	{2, 7, 12, 19, 27, 37, 51, 76, -2, -7, -12, -19, -27, -37, -51, -76},
	{2, 9, 16, 24, 34, 46, 64, 96, -2, -9, -16, -24, -34, -46, -64, -96},
	{3, 11, 19, 29, 41, 57, 79, 117, -3, -11, -19, -29, -41, -57, -79, -117},
	{4, 13, 24, 36, 50, 69, 96, 143, -4, -13, -24, -36, -50, -69, -96, -143},
	{4, 16, 29, 44, 62, 85, 118, 175, -4, -16, -29, -44, -62, -85, -118, -175},
	{6, 20, 36, 54, 76, 104, 144, 214, -6, -20, -36, -54, -76, -104, -144, -214},
};
static const i8 stepChange[16] = {-1, -1, 0, 0, 1, 2, 2, 3, -1, -1, 0, 0, 1, 2, 2, 3};

// A Pico game says so in its header: "SEGA PICO", "SEGATOYS PICO", "SAMSUNG PICO" (and a few Japanese
// ones name their series or maker instead: "IMA IKUNOUJYUKU", spelt "IMA IKUNOJYUKU" once, and "SEGA IAC").
bool picoIdentify(const u8* rom, size_t size) {
	if (size < 0x120) {
		return false;
	}
	char console[17];
	memcpy(console, rom + 0x100, 16);
	console[16] = 0;
	return strstr(console, " PICO") || !memcmp(console, "IMA IKUNO", 9) || !memcmp(console, "SEGA IAC ", 9);
}

static u8 fifoSpace(void) {
	const struct PicoPcm* p = &pico.pcm;
	return (u8) ((p->fifoRead - p->fifoWrite) & 63);
}

static void fifoPut(u8 data) {
	struct PicoPcm* p = &pico.pcm;
	if (!fifoSpace()) {
		return;  // (full: the byte is lost)
	}
	p->fifo[p->fifoWrite] = data;
	p->fifoWrite = (p->fifoWrite + 1) & 63;
	p->fifoEmpty = 0;
}

static void fifoClear(void) {
	struct PicoPcm* p = &pico.pcm;
	p->fifoRead = 63, p->fifoWrite = 0, p->fifoEmpty = 0;
}

// The chip reset: idle, in its stand-alone mode, silent.
static void pcmReset(void) {
	struct PicoPcm* p = &pico.pcm;
	p->state = PCM_IDLE, p->clocks = 4;
	p->mdLine = 1;
	p->requested = p->last = p->firstHeader = p->repeats = p->nibbles = p->data = 0;
	p->rate = 1, p->sample = 0, p->step = 0, p->in = 0;
	fifoClear();
}

void picoPower(void) {
	u8 buttons = pico.buttons, page = pico.page;
	u16 x = pico.penX, y = pico.penY;
	memset(&pico, 0, sizeof(pico));
	pico.buttons = buttons, pico.page = page, pico.penX = x, pico.penY = y;
	threadFrequency(&pico.thread, 1280000);
	pico.thread.clock = md.cpuThread.clock;
	pico.pcm.resetLine = 1;
	pcmReset();
}

static void adpcm(u8 nibble) {
	struct PicoPcm* p = &pico.pcm;
	p->sample = (i16) (p->sample + stepTable[p->step][nibble]);
	p->step = (i8) (p->step + stepChange[nibble]);
	p->step = p->step < 0 ? 0 : p->step > 15 ? 15 : p->step;
}

// What the chip does as its wait runs out, and the wait for the next.
static void advance(void) {
	struct PicoPcm* p = &pico.pcm;
	bool request = false;
	switch (p->state) {
	case PCM_IDLE:
		p->clocks = 4;
		// (Playback on, in slave mode, with bytes given: started again, which games that play stream after
		// stream with bit 14 kept up need.)
		if (!p->mdLine && p->resetLine && p->startLine && ((p->fifoRead + 1) & 63) != p->fifoWrite) {
			p->state = PCM_START;
		}
		return;
	case PCM_DROP_DRQ:
		if (!p->mdLine && ((p->fifoRead + 1) & 63) == p->fifoWrite && p->after > PCM_LAST_SAMPLE && p->resetLine) {
			p->clocks = 4;  // (dry: the request stays up until the 68000 gives a byte)
			return;
		}
		if (!p->mdLine && ((p->fifoRead + 1) & 63) != p->fifoWrite) {
			p->fifoRead = (p->fifoRead + 1) & 63;
			p->in = p->fifo[p->fifoRead];
			if (fifoSpace() == 63) {
				p->fifoEmpty = 1;
				mdCpuRaise(MD_IRQ_PICO);  // (dry: the 68000 asked for more)
			}
		}
		p->state = p->after;
		p->clocks = p->afterClocks > 0 ? p->afterClocks : 1;
		return;
	case PCM_START:
		p->requested = p->mdLine ? p->in : 0x10;
		p->state = PCM_FIRST_REQ, p->clocks = 70;
		break;
	case PCM_FIRST_REQ:
		request = true;
		p->state = PCM_LAST_SAMPLE, p->clocks = 44;
		break;
	case PCM_LAST_SAMPLE:
		p->last = p->in;
		request = true;
		p->state = p->requested > p->last ? PCM_IDLE : PCM_DUMMY1, p->clocks = 28;
		break;
	case PCM_DUMMY1:
		request = true;
		p->state = PCM_ADDR_MSB, p->clocks = 32;
		break;
	case PCM_ADDR_MSB:
		request = true;
		p->state = PCM_ADDR_LSB, p->clocks = 44;
		break;
	case PCM_ADDR_LSB:
		request = true;
		p->state = PCM_DUMMY2, p->clocks = 36;
		break;
	case PCM_DUMMY2:
		p->firstHeader = 0;
		request = true;
		p->state = PCM_BLOCK_HEADER, p->clocks = 36;
		break;
	case PCM_BLOCK_HEADER: {
		if (p->repeats) {
			p->repeats--;
		}
		u8 header = p->in;
		request = true;
		switch (header >> 6) {
		case 0:  // silence
			p->clocks = 1024 * ((header & 63) + 1);
			p->state = !header && p->firstHeader ? PCM_IDLE : PCM_BLOCK_HEADER;
			p->sample = 0, p->step = 0;
			break;
		case 1:  // 256 nibbles
			p->rate = (u8) ((header & 63) + 1);
			p->nibbles = 256;
			p->clocks = 36, p->state = PCM_NIBBLE_MSN;
			break;
		case 2:  // a count of nibbles next
			p->rate = (u8) ((header & 63) + 1);
			p->clocks = 36, p->state = PCM_NIBBLE_COUNT;
			break;
		default:  // a repeat (which the FIFO can't go back for)
			p->repeats = (u8) ((header & 7) + 1);
			p->clocks = 36;
			break;
		}
		if (header) {
			p->firstHeader = 1;
		}
		break;
	}
	case PCM_NIBBLE_COUNT:
		p->nibbles = (u16) (p->in + 1);
		request = true;
		p->state = PCM_NIBBLE_MSN, p->clocks = 36;
		break;
	case PCM_NIBBLE_MSN:
		p->data = p->in;
		adpcm(p->data >> 4);
		request = true;
		p->clocks = p->rate * 4;
		p->state = --p->nibbles ? PCM_NIBBLE_LSN : PCM_BLOCK_HEADER;
		break;
	case PCM_NIBBLE_LSN:
		adpcm(p->data & 15);
		p->clocks = p->rate * 4;
		p->state = --p->nibbles ? PCM_NIBBLE_MSN : PCM_BLOCK_HEADER;
		break;
	}
	if (request) {
		// The chip asks for a byte, and the 315-5641 gives it the FIFO's next as it lets the request go.
		p->after = p->state, p->afterClocks = p->clocks - 21;
		p->state = PCM_DROP_DRQ, p->clocks = 21;
	}
}

static void pcmRun(u32 clocks) {
	struct PicoPcm* p = &pico.pcm;
	while (clocks) {
		u32 step = clocks;
		if ((u32) p->clocks < step) {
			step = (u32) p->clocks;
		}
		if ((u32) (32 - p->audioClock) < step) {
			step = 32u - p->audioClock;
		}
		clocks -= step;
		p->clocks -= (i32) step;
		p->audioClock = (u8) (p->audioClock + step);
		if (p->audioClock == 32) {
			p->audioClock = 0;
			if (mdPicoSample) {
				mdPicoSample(p->state == PCM_IDLE ? 0.0 : p->sample / 512.0);
			}
		}
		if (p->clocks <= 0) {
			advance();
		}
	}
}

void picoRunTo(u64 clock) {
	if (!(pico.thread.clock < clock)) {
		return;
	}
	u64 steps = (clock - pico.thread.clock) / pico.thread.scalar + 1;
	pico.thread.clock += steps * pico.thread.scalar;
	pcmRun((u32) steps);
}

// The control register: bit 15 empties the FIFO, bit 14 starts (four bytes queued: a last sample of $ff, a
// dummy and an address of 0, as the 315-5641 does), bit 11 is the reset line (low: reset), whose inverse is
// the chip's mode line (low: slave).
static void control(u16 data) {
	struct PicoPcm* p = &pico.pcm;
	u8 fifoReset = BIT(data, 15), reset = BIT(data, 11), mode = !reset, start = BIT(data, 14);
	if (fifoReset && !p->fifoReset) {
		if (p->fifoEmpty) {
			mdCpuRaise(MD_IRQ_PICO);  // (as for a byte given)
		}
		fifoClear();
	}
	p->fifoReset = fifoReset;
	if (p->resetLine && !reset) {
		pcmReset();
	}
	p->resetLine = reset;
	if (p->state == PCM_IDLE && reset && p->mdLine && !mode) {
		p->state = PCM_START, p->clocks = 4;  // into slave mode
	}
	p->mdLine = mode;
	if (!p->mdLine && reset && start && !p->startLine) {
		fifoPut(0xff), fifoPut(0x00), fifoPut(0x00), fifoPut(0x00);
	}
	p->startLine = start;
	p->control = data;
}

u16 picoRead(unsigned upper, unsigned lower, u32 address, u16 data) {
	(void) upper, (void) lower;
	if (address > 0x80001f) {
		return data;
	}
	switch (address >> 1 & 15) {
	case 0: {  // the version: the region in bits 5-6
		static const u8 regions[] = {[MD_NTSC_J] = 0x00, [MD_NTSC_U] = 0x40, [MD_PAL] = 0x20};
		return regions[md.region];
	}
	case 1:  // the buttons (0: pressed)
		return (u16) (u8) ~pico.buttons;
	case 2:
		return pico.penX >> 8;
	case 3:
		return pico.penX & 0xff;
	case 4:
		return pico.penY >> 8;
	case 5:
		return pico.penY & 0xff;
	case 6:  // the page sensors uncovered
		return (u16) ((1u << pico.page) - 1);
	case 8:
		picoRunTo(md.cpuThread.clock);
		return fifoSpace();
	case 9:
		picoRunTo(md.cpuThread.clock);
		return (u16) ((pico.pcm.state == PCM_IDLE) << 15);  // (/BUSY)
	default:
		return 0;
	}
}

void picoWrite(unsigned upper, unsigned lower, u32 address, u16 data) {
	if (address > 0x80001f) {
		return;
	}
	if ((address >> 1 & 15) == 8) {
		picoRunTo(md.cpuThread.clock);
		// (A byte given while the FIFO is marked dry raises the interrupt again, as MAME's 315-5641 has it.)
		bool dry = pico.pcm.fifoEmpty;
		if (upper) {
			fifoPut((u8) (data >> 8));
		}
		if (lower) {
			fifoPut((u8) data);
		}
		if (dry) {
			mdCpuRaise(MD_IRQ_PICO);
		}
	} else if ((address >> 1 & 15) == 9 && upper && lower) {
		picoRunTo(md.cpuThread.clock);
		control(data);
	}
}
