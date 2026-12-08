/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
#include "md.h"

#include <string.h>

// The Sega Pico's tablet and speech chip (pico.h). The speech chip is a uPD7759 in its slave mode: every
// byte it takes comes from a 64-byte FIFO (one place always kept empty) the 68000 fills. Idle, it waits
// for a byte that isn't 0, which starts it and is its first block's header; then come the chip's blocks
// (silence, 256 nibbles, a count of nibbles) until a block header of 0 ends the stream. A 0 it waits on is
// taken as a stream that ends as it starts, in a start's time: games keep an idle FIFO topped up with 0s
// from the interrupt, which those would otherwise raise without end. As the chip takes a byte that
// leaves fewer than 16 in the FIFO, the 68000's level 3 interrupt asks for more, if the control register's
// bit 14 lets it: games refill the FIFO only from that interrupt, and one takes an interrupt that finds
// fewer than 8 bytes left for a stream that ran dry, and starts it over. Its clock is 1.28 MHz; its sound
// is given at 40 kHz. A dry FIFO holds the chip (it waits for its byte), and a byte written to a full FIFO
// is lost: games fill it with more than it holds as they start a sample.

struct Pico pico;
struct PicoKeyboard picoKeyboard;
bool mdPico, mdPicoKeyboard;
void (*mdPicoSample)(double sample);

enum { PCM_WAIT, PCM_HEADER, PCM_COUNT, PCM_HIGH, PCM_LOW };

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
}

// The 68000 asked for more, while the FIFO is low and the control register lets it.
static void interrupt(void) {
	if (BIT(pico.pcm.control, 14) && 63 - fifoSpace() < 16) {
		mdCpuRaise(MD_IRQ_PICO);
	}
}

static bool fifoTake(u8* data) {
	struct PicoPcm* p = &pico.pcm;
	if (fifoSpace() == 63) {
		return false;
	}
	p->fifoRead = (p->fifoRead + 1) & 63;
	*data = p->fifo[p->fifoRead];
	interrupt();
	return true;
}

// The chip and its FIFO reset: idle, silent, nothing queued.
static void pcmReset(void) {
	struct PicoPcm* p = &pico.pcm;
	p->state = PCM_WAIT, p->clocks = 4;
	p->rate = 1, p->nibbles = 0, p->data = 0, p->sample = 0, p->step = 0;
	p->fifoRead = 63, p->fifoWrite = 0;
}

void picoPower(void) {
	u8 buttons = pico.buttons, page = pico.page;
	u16 x = pico.penX, y = pico.penY;
	memset(&pico, 0, sizeof(pico));
	pico.buttons = buttons, pico.page = page, pico.penX = x, pico.penY = y;
	threadFrequency(&pico.thread, 1280000);
	pico.thread.clock = md.cpuThread.clock;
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
	u8 byte;
	if (p->state == PCM_LOW) {
		adpcm(p->data & 15);
		p->clocks = p->rate * 4;
		p->state = --p->nibbles ? PCM_HIGH : PCM_HEADER;
		return;
	}
	// (a start takes as long as the chip's own, from its start line to its first block's header)
	if (p->state == PCM_WAIT && fifoSpace() != 63 && p->fifo[(p->fifoRead + 1) & 63]) {
		p->clocks = 290, p->state = PCM_HEADER;  // (the byte stays: it is that header)
		return;
	}
	if (!fifoTake(&byte)) {
		p->clocks = 4;  // (dry: it waits for its byte)
		return;
	}
	switch (p->state) {
	case PCM_WAIT:  // a 0
		p->clocks = 290;
		break;
	case PCM_HEADER:
		p->clocks = 36;
		switch (byte >> 6) {
		case 0:
			p->sample = 0, p->step = 0;
			if (byte) {  // silence
				p->clocks = 1024 * ((byte & 63) + 1);
			} else {  // the stream's end (the other half of its last word, if that is all there is, isn't a start)
				p->state = PCM_WAIT, p->clocks = 4;
				if (fifoSpace() == 62) {
					fifoTake(&byte);
				}
			}
			break;
		case 1:  // 256 nibbles
			p->rate = (u8) ((byte & 63) + 1);
			p->nibbles = 256;
			p->state = PCM_HIGH;
			break;
		case 2:  // a count of nibbles next
			p->rate = (u8) ((byte & 63) + 1);
			p->state = PCM_COUNT;
			break;
		default:  // a repeat (which the FIFO can't go back for)
			break;
		}
		break;
	case PCM_COUNT:
		p->nibbles = (u16) (byte + 1);
		p->state = PCM_HIGH, p->clocks = 36;
		break;
	default:  // PCM_HIGH
		p->data = byte;
		adpcm(p->data >> 4);
		p->clocks = p->rate * 4;
		p->state = --p->nibbles ? PCM_LOW : PCM_HEADER;
		break;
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
				// (the control register's low three bits turn it down, in eighths)
				mdPicoSample(p->state == PCM_WAIT ? 0.0 : p->sample / 512.0 * (8 - (p->control & 7)) / 8.0);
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

// The control register: bit 15 resets the chip and empties the FIFO, bit 14 lets the FIFO interrupt the
// 68000, bits 0-2 are the volume (0: loudest). It reads back as written but for bit 15.
static void control(u16 data) {
	pico.pcm.control = data;
	if (BIT(data, 15)) {
		pcmReset();  // (and no interrupt for the FIFO it empties: games wait here for the chip to say it's idle)
	} else {
		interrupt();
	}
}

u16 picoRead(unsigned upper, unsigned lower, u32 address, u16 data) {
	(void) upper, (void) lower;
	if (address > 0x80001f) {
		return data;
	}
	switch (address >> 1 & 15) {
	case 0: {  // the version: the region in bits 5-6
		static const u8 regions[] = {[MD_NTSC_J] = 0x40, [MD_NTSC_U] = 0x60, [MD_PAL] = 0x20};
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
		// bit 15: the chip is idle with nothing queued
		return (u16) ((pico.pcm.state == PCM_WAIT && fifoSpace() == 63) << 15 | (pico.pcm.control & 0x7fff));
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
		if (upper) {
			fifoPut((u8) (data >> 8));
		}
		if (lower) {
			fifoPut((u8) data);
		}
	} else if ((address >> 1 & 15) == 9 && upper && lower) {
		picoRunTo(md.cpuThread.clock);
		control(data);
	}
}

// The Keyboard Pico (pico.h).

enum { KEY_SHIFT = 0x12, KEY_CAPS_LOCK = 0x58 };
enum { EVENT_PRESSED = 8, EVENT_RELEASED = 1 };
enum { REPEAT_DELAY = 30, REPEAT_RATE = 6 };  // frames: half a second, then ten a second

bool picoKeyboardIdentify(const u8* rom, size_t size) {
	// move.b #$60,$200001 (the port made idle), or lea $200001,a0
	static const u8 idle[8] = {0x13, 0xfc, 0x00, 0x60, 0x00, 0x20, 0x00, 0x01};
	static const u8 lea[6] = {0x41, 0xf9, 0x00, 0x20, 0x00, 0x01};
	for (size_t n = 0; n + 8 <= size; n += 2) {
		if (!memcmp(rom + n, idle, 8) || !memcmp(rom + n, lea, 6)) {
			return true;
		}
	}
	return false;
}

void picoKeyboardPower(void) {
	u8 down[32];
	memcpy(down, picoKeyboard.down, sizeof(down));
	memset(&picoKeyboard, 0, sizeof(picoKeyboard));
	memcpy(picoKeyboard.down, down, sizeof(down));  // (the keys stay as the player has them)
	picoKeyboard.th = picoKeyboard.tr = 1;
}

static void keyEvent(u8 code, u8 event) {
	struct PicoKeyboard* k = &picoKeyboard;
	if (k->count == 16) {
		return;  // (its buffer full: the key is lost, as a keyboard beeps and drops it)
	}
	u8* e = k->queue[(k->head + k->count++) & 15];
	e[0] = code, e[1] = event;
}

void picoKeyboardKeys(const u8 down[32]) {
	struct PicoKeyboard* k = &picoKeyboard;
	for (unsigned code = 1; code < 256; ++code) {
		bool now = BIT(down[code >> 3], code & 7), was = BIT(k->down[code >> 3], code & 7);
		if (now == was) {
			continue;
		}
		keyEvent((u8) code, now ? EVENT_PRESSED : EVENT_RELEASED);
		if (now) {
			k->caps ^= code == KEY_CAPS_LOCK;
			bool repeats = code != KEY_SHIFT && code != KEY_CAPS_LOCK;
			k->held = repeats ? (u8) code : k->held, k->repeatIn = repeats ? REPEAT_DELAY : k->repeatIn;
		} else if (k->held == code) {
			k->held = 0;
		}
	}
	memcpy(k->down, down, sizeof(k->down));
	if (k->held && !--k->repeatIn) {
		keyEvent(k->held, EVENT_PRESSED);
		k->repeatIn = REPEAT_RATE;
	}
}

static u8 nibble(void) {
	const struct PicoKeyboard* k = &picoKeyboard;
	switch (k->index) {
	case 1: return 3;
	case 2: return 4;
	case 7: return k->caps ? 4 : 0;
	case 8: return (u8) (6 | k->event);
	case 9: return k->code >> 4;
	case 10: return k->code & 15;
	}
	return k->index ? 0 : 1;
}

u8 picoKeyboardRead(void) {
	return (u8) (picoKeyboard.tr ? 0xf0 : 0x00) | nibble();
}

void picoKeyboardWrite(u8 data) {
	struct PicoKeyboard* k = &picoKeyboard;
	u8 th = BIT(data, 6), tr = BIT(data, 5);
	if (th) {
		k->index = 0;
	} else if (k->th) {
		// A report starts: the next event waiting is its own.
		k->index = 0, k->event = k->code = 0;
		if (k->count) {
			const u8* e = k->queue[k->head];
			k->code = e[0], k->event = e[1];
			k->head = (k->head + 1) & 15, k->count--;
		}
	} else if (tr != k->tr && k->index < 15) {
		k->index++;
	}
	k->th = th, k->tr = tr;
}
