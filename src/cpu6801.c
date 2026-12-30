/* Copyright (c) Aaron Giles
 * Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: BSD-3-Clause AND GPL-2.0-or-later
 *
 * After MAME's cpu/m6800/m6800.cpp, m6801.cpp and 6800ops.hxx (BSD-3-Clause), and Motorola's MC6801 reference manual. */

#include "cpu6801.h"

#include <string.h>

enum { C = 1, V = 2, Z = 4, N = 8, I = 16, H = 32 };
enum { WAITS_SAVED = 1, WAITS_SLEEPS = 2 };
enum { END = 3 };  // of due[]: the counter's end
enum { VECTOR_TRAP = 0xFFEE, VECTOR_SERIAL = 0xFFF0, VECTOR_END = 0xFFF2, VECTOR_COMPARE = 0xFFF4, VECTOR_CAPTURE = 0xFFF6, VECTOR_LINE = 0xFFF8,
	VECTOR_SWI = 0xFFFA, VECTOR_NMI = 0xFFFC, VECTOR_RESET = 0xFFFE };
// The timer's control: what its compare output becomes, which edge it captures, what interrupts, and the flags
enum { T_LEVEL = 0x01, T_EDGE = 0x02, T_END_ASKS = 0x04, T_COMPARE_ASKS = 0x08, T_CAPTURE_ASKS = 0x10,
	T_END = 0x20, T_COMPARE = 0x40, T_CAPTURE = 0x80, T_FLAGS = 0xE0 };
enum { U_COMPARE2 = 0x10, U_COMPARE3 = 0x20 };  // the U4's further flags; its control has the same bits to let them interrupt
enum { S_LATCHES = 0x08, S_FLAG = 0x80 };       // port 3's strobe
enum { S_ASKS = 0x40, S_ON_WRITE = 0x10 };
enum { SERIAL_WAKE = 0x01, SERIAL_SEND = 0x02, SERIAL_SEND_ASKS = 0x04, SERIAL_TAKE = 0x08, SERIAL_TAKE_ASKS = 0x10,
	SERIAL_CONTROL = 0x1F, SERIAL_EMPTY = 0x20, SERIAL_OVERRUN = 0x40, SERIAL_FULL = 0x80 };

static const uint8_t cycles[3][256] = { {
	4, 2, 4, 4, 3, 3, 2, 2, 3, 3, 2, 2, 2, 2, 2, 2,
	2, 2, 4, 4, 4, 4, 2, 2, 4, 2, 4, 2, 4, 4, 4, 4,
	3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3,
	3, 3, 4, 4, 3, 3, 3, 3, 5, 5, 3, 10, 4, 10, 9, 12,
	2, 4, 4, 2, 2, 4, 2, 2, 2, 2, 2, 4, 2, 2, 4, 2,
	2, 4, 4, 2, 2, 4, 2, 2, 2, 2, 2, 4, 2, 2, 4, 2,
	6, 4, 4, 6, 6, 4, 6, 6, 6, 6, 6, 4, 6, 6, 3, 6,
	6, 4, 4, 6, 6, 4, 6, 6, 6, 6, 6, 4, 6, 6, 3, 6,
	2, 2, 2, 4, 2, 2, 2, 2, 2, 2, 2, 2, 4, 6, 3, 3,
	3, 3, 3, 5, 3, 3, 3, 3, 3, 3, 3, 3, 5, 5, 4, 4,
	4, 4, 4, 6, 4, 4, 4, 4, 4, 4, 4, 4, 6, 6, 5, 5,
	4, 4, 4, 6, 4, 4, 4, 4, 4, 4, 4, 4, 6, 6, 5, 5,
	2, 2, 2, 4, 2, 2, 2, 2, 2, 2, 2, 2, 3, 4, 3, 3,
	3, 3, 3, 5, 3, 3, 3, 3, 3, 3, 3, 3, 4, 4, 4, 4,
	4, 4, 4, 6, 4, 4, 4, 4, 4, 4, 4, 4, 5, 5, 5, 5,
	4, 4, 4, 6, 4, 4, 4, 4, 4, 4, 4, 4, 5, 5, 5, 5,
}, {  // Hitachi's
	4, 1, 4, 4, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
	1, 1, 4, 4, 4, 4, 1, 1, 2, 2, 4, 1, 4, 4, 4, 4,
	3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3,
	1, 1, 3, 3, 1, 1, 4, 4, 4, 5, 1, 10, 5, 7, 9, 12,
	1, 4, 4, 1, 1, 4, 1, 1, 1, 1, 1, 4, 1, 1, 4, 1,
	1, 4, 4, 1, 1, 4, 1, 1, 1, 1, 1, 4, 1, 1, 4, 1,
	6, 7, 7, 6, 6, 7, 6, 6, 6, 6, 6, 5, 6, 4, 3, 5,
	6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 4, 6, 4, 3, 5,
	2, 2, 2, 3, 2, 2, 2, 4, 2, 2, 2, 2, 3, 5, 3, 4,
	3, 3, 3, 4, 3, 3, 3, 3, 3, 3, 3, 3, 4, 5, 4, 4,
	4, 4, 4, 5, 4, 4, 4, 4, 4, 4, 4, 4, 5, 5, 5, 5,
	4, 4, 4, 5, 4, 4, 4, 4, 4, 4, 4, 4, 5, 6, 5, 5,
	2, 2, 2, 3, 2, 2, 2, 4, 2, 2, 2, 2, 3, 4, 3, 4,
	3, 3, 3, 4, 3, 3, 3, 3, 3, 3, 3, 3, 4, 4, 4, 4,
	4, 4, 4, 5, 4, 4, 4, 4, 4, 4, 4, 4, 5, 5, 5, 5,
	4, 4, 4, 5, 4, 4, 4, 4, 4, 4, 4, 4, 5, 5, 5, 5,
}, {  // the 6800's, 0 for what isn't an instruction there
	0, 2, 0, 0, 0, 0, 2, 2, 4, 4, 2, 2, 2, 2, 2, 2,
	2, 2, 0, 0, 0, 0, 2, 2, 0, 2, 0, 2, 0, 0, 0, 0,
	4, 0, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4,
	4, 4, 4, 4, 4, 4, 4, 4, 0, 5, 0, 10, 0, 0, 9, 12,
	2, 0, 0, 2, 2, 0, 2, 2, 2, 2, 2, 0, 2, 2, 0, 2,
	2, 0, 0, 2, 2, 0, 2, 2, 2, 2, 2, 0, 2, 2, 0, 2,
	7, 0, 0, 7, 7, 0, 7, 7, 7, 7, 7, 0, 7, 7, 4, 7,
	6, 0, 0, 6, 6, 0, 6, 6, 6, 6, 6, 0, 6, 6, 3, 6,
	2, 2, 2, 0, 2, 2, 2, 0, 2, 2, 2, 2, 3, 8, 3, 0,
	3, 3, 3, 0, 3, 3, 3, 4, 3, 3, 3, 3, 4, 0, 4, 5,
	5, 5, 5, 0, 5, 5, 5, 6, 5, 5, 5, 5, 6, 8, 6, 7,
	4, 4, 4, 0, 4, 4, 4, 5, 4, 4, 4, 4, 5, 9, 5, 6,
	2, 2, 2, 0, 2, 2, 2, 0, 2, 2, 2, 2, 0, 0, 3, 0,
	3, 3, 3, 0, 3, 3, 3, 4, 3, 3, 3, 3, 0, 0, 4, 5,
	5, 5, 5, 0, 5, 5, 5, 6, 5, 5, 5, 5, 0, 0, 6, 7,
	4, 4, 4, 0, 4, 4, 4, 5, 4, 4, 4, 4, 0, 0, 5, 6,
} };  // (what isn't an instruction is given 4)

// --- The timer ---

static uint16_t counter(const struct Arc6801* p) {
	return (uint16_t) (p->clock - p->zero);
}

static unsigned compares(const struct Arc6801Bus* b) {
	return b->kind == ARC_6801U4 ? 3 : 1;
}

static void soonest(struct Arc6801* p, const struct Arc6801Bus* b) {
	p->next = p->due[END];
	for (unsigned n = 0; n < compares(b); n++) {
		p->next = p->due[n] < p->next ? p->due[n] : p->next;
	}
}

static void aim(struct Arc6801* p, const struct Arc6801Bus* b, bool all) {  // after a register or the counter has changed
	if (b->kind == ARC_6802) {  // (it has none)
		p->due[0] = p->due[1] = p->due[2] = p->due[END] = p->next = INT64_MAX;
		return;
	}
	for (unsigned n = 0; n < 3; n++) {
		p->due[n] = p->clock + (uint16_t) (p->compare[n] - counter(p));
	}
	p->due[END] = all ? p->clock + (uint16_t) (0xFFFF - counter(p)) : p->due[END];
	soonest(p, b);
}

static void putPort(const struct Arc6801* p, const struct Arc6801Bus* b, unsigned port) {
	if (b->out) {
		uint8_t const driven = p->direction[port] & (port == 1 ? 0x1F : 0xFF);  // (port 2 has five pins)
		b->out(port, p->latch[port] | (uint8_t) ~driven, driven);
	}
}

static void timer(struct Arc6801* p, const struct Arc6801Bus* b) {
	for (unsigned n = 0; n < compares(b); n++) {
		if (p->clock < p->due[n]) {
			continue;
		}
		p->due[n] += 0x10000;
		if (n) {
			p->flags2 |= U_COMPARE2 << (n - 1), p->fresh2 |= U_COMPARE2 << (n - 1);
			continue;
		}
		p->control |= T_COMPARE, p->fresh |= T_COMPARE;
		if (b->kind != ARC_6801U4 && p->direction[1] & 2) {
			p->latch[1] = (uint8_t) ((p->latch[1] & ~2) | (p->control & T_LEVEL) << 1);
			putPort(p, b, 1);
		}
	}
	if (p->clock >= p->due[END]) {
		p->due[END] += 0x10000;
		p->control |= T_END, p->fresh |= T_END;
	}
	soonest(p, b);
}

// --- The serial port ---

int64_t arc6801BitCycles(const struct Arc6801* p) {
	static const uint16_t bit[4] = { 16, 128, 1024, 4096 };
	return bit[p->rate & 3];
}

static void serial(struct Arc6801* p, const struct Arc6801Bus* b) {
	int64_t const bit = arc6801BitCycles(p);
	if (p->sending && p->clock >= p->sendStart + 10 * bit) {
		p->sending = 0;
		if (b->sent) {
			b->sent(p->shifting, p->sendStart);
		}
		p->sendStart += 10 * bit;
	}
	if (!p->sending && p->serial & SERIAL_SEND && !(p->serial & SERIAL_EMPTY) && p->clock >= p->sendStart) {
		// (back to back with the one before if it was waiting by then, or on the port's next clock)
		p->sendStart = p->clock - p->sendStart < bit ? p->sendStart : p->clock;
		p->shifting = p->waiting;
		p->sending = 1;
		p->serial |= SERIAL_EMPTY;
	}
	if (p->serial & SERIAL_WAKE && p->serial & SERIAL_TAKE && p->clock - p->idleFrom >= 10 * bit) {
		p->serial &= (uint8_t) ~SERIAL_WAKE;  // (ten bits of nothing: a new message comes next)
	}
}

void arc6801Receive(struct Arc6801* p, uint8_t data) {
	if (!(p->serial & SERIAL_TAKE) || p->serial & SERIAL_WAKE) {
		return;
	}
	if (p->serial & SERIAL_FULL) {
		p->serial |= SERIAL_OVERRUN;
	} else if (!(p->serial & SERIAL_OVERRUN)) {
		p->received = data;
		p->serial |= SERIAL_FULL;
	}
}

bool arc6801SendLine(const struct Arc6801* p, int64_t at) {
	int64_t const n = (at - p->sendStart) / arc6801BitCycles(p);
	return !p->sending || at < p->sendStart || n > 8 || (n && p->shifting >> (n - 1) & 1);
}

static bool serialAsks(const struct Arc6801* p) {
	return (p->serial & SERIAL_TAKE_ASKS && p->serial & (SERIAL_FULL | SERIAL_OVERRUN)) ||
		(p->serial & (SERIAL_SEND_ASKS | SERIAL_EMPTY)) == (SERIAL_SEND_ASKS | SERIAL_EMPTY);
}

static uint16_t timerAsks(const struct Arc6801* p) {  // the vector of what does, or 0
	uint8_t const on = p->control & (uint8_t) (p->control << 3), more = p->control2 & p->flags2;
	return on & T_CAPTURE ? VECTOR_CAPTURE : (on & T_COMPARE) || (more & (U_COMPARE2 | U_COMPARE3)) ? VECTOR_COMPARE :
		on & T_END ? VECTOR_END : serialAsks(p) ? VECTOR_SERIAL : 0;
}

// --- Its registers ---

static uint8_t pins(const struct Arc6801* p, const struct Arc6801Bus* b, unsigned port) {
	uint8_t const driven = p->direction[port];
	return (uint8_t) ((p->latch[port] & driven) | ((driven != 0xFF && b->in ? b->in(port) : 0xFF) & ~driven));
}

static void strobeSeen(struct Arc6801* p) {
	p->strobes &= p->seen ? (uint8_t) ~S_FLAG : 0xFF;
	p->seen = 0;
}

static uint8_t registerRead(struct Arc6801* p, const struct Arc6801Bus* b, unsigned n) {
	switch (n) {
	case 0x02: return pins(p, b, 0);
	case 0x03: return pins(p, b, 1);
	case 0x06: {
		strobeSeen(p);
		if (b->strobe && !(p->strobes & S_ON_WRITE)) {
			b->strobe();
		}
		uint8_t const data = p->strobes & S_LATCHES ? p->latch[2] : pins(p, b, 2);
		p->strobed = 0;
		return data;
	}
	case 0x07: return pins(p, b, 3);
	case 0x08:
		p->fresh = 0;
		return p->control;
	case 0x09: case 0x15:
		p->control &= p->fresh & T_END ? 0xFF : (uint8_t) ~T_END;
		return (uint8_t) (counter(p) >> 8);
	case 0x0A: case 0x16: return (uint8_t) counter(p);
	case 0x0B: return (uint8_t) (p->compare[0] >> 8);
	case 0x0C: return (uint8_t) p->compare[0];
	case 0x0D:
		p->control &= p->fresh & T_CAPTURE ? 0xFF : (uint8_t) ~T_CAPTURE;
		return (uint8_t) (p->capture >> 8);
	case 0x0E: return (uint8_t) p->capture;
	case 0x0F:
		p->seen |= p->strobes & S_FLAG;
		return p->strobes;
	case 0x10: return p->rate;
	case 0x11:
		p->serialSeen = p->serial;
		return p->serial;
	case 0x12:
		p->serial &= (uint8_t) ~(p->serialSeen & (SERIAL_FULL | SERIAL_OVERRUN));
		p->serialSeen &= SERIAL_EMPTY;
		return p->received;
	case 0x14: return p->ramControl | 0x3F;
	case 0x18: return p->control2 | 0x03;
	case 0x19:
		p->fresh = 0, p->fresh2 = 0;
		return (uint8_t) (p->flags2 | 0x03 | (p->control & T_CAPTURE ? 0x40 : 0) | (p->control & T_END ? 0x04 : 0) |
			(p->control & T_COMPARE ? 0x08 : 0));
	case 0x1A: case 0x1C: return (uint8_t) (p->compare[(n - 0x18) / 2] >> 8);
	case 0x1B: case 0x1D: return (uint8_t) p->compare[(n - 0x18) / 2];
	default: return 0xFF;
	}
}

static void compareWrite(struct Arc6801* p, const struct Arc6801Bus* b, unsigned n, bool upper, uint8_t data) {
	if (n == 0) {
		p->control &= p->fresh & T_COMPARE ? 0xFF : (uint8_t) ~T_COMPARE;
	} else {
		uint8_t const flag = (uint8_t) (U_COMPARE2 << (n - 1));
		p->flags2 &= p->fresh2 & flag ? 0xFF : (uint8_t) ~flag;
	}
	uint16_t const now = upper ? (uint16_t) (data << 8 | (p->compare[n] & 0xFF)) : (uint16_t) ((p->compare[n] & 0xFF00) | data);
	if (p->compare[n] != now) {
		p->compare[n] = now;
		aim(p, b, false);
	}
}

static void registerWrite(struct Arc6801* p, const struct Arc6801Bus* b, unsigned n, uint8_t data) {
	static const uint8_t ports[8] = { 0, 1, 0, 1, 2, 3, 2, 3 };
	switch (n) {
	case 0x00: case 0x01: case 0x04: case 0x05:
		if (p->direction[ports[n]] != data) {
			p->direction[ports[n]] = data;
			putPort(p, b, ports[n]);
		}
		break;
	case 0x06:
		strobeSeen(p);  // fall through
	case 0x02: case 0x03: case 0x07:
		p->latch[ports[n]] = data;
		putPort(p, b, ports[n]);
		if (n == 0x06 && b->strobe && p->strobes & S_ON_WRITE) {
			b->strobe();  // (after the byte is out: what it brings in stays latched)
		}
		break;
	case 0x08:
		p->control = (uint8_t) ((p->control & T_FLAGS) | (data & ~T_FLAGS));
		p->fresh &= p->control;
		break;
	case 0x09: case 0x15:
		p->high = data;
		p->zero = p->clock - 0xFFF8;
		aim(p, b, true);
		break;
	case 0x0A: case 0x16:
		p->zero = p->clock - (p->high << 8 | data);
		aim(p, b, true);
		break;
	case 0x0B: case 0x0C:
		compareWrite(p, b, 0, n == 0x0B, data);
		break;
	case 0x0F:
		p->strobes = data;
		break;
	case 0x10:
		p->rate = data;
		break;
	case 0x11:
		if (data & SERIAL_SEND && !(p->serial & SERIAL_SEND) && !p->sending) {
			p->sendStart = p->clock + 10 * arc6801BitCycles(p);  // (ten bits of nothing first)
		}
		p->serial = (uint8_t) ((p->serial & ~SERIAL_CONTROL) | (data & SERIAL_CONTROL));
		if (data & SERIAL_WAKE && p->idleFrom < p->clock - 10 * arc6801BitCycles(p)) {
			p->idleFrom = p->clock;  // (they are counted from here)
		}
		break;
	case 0x13:
		p->waiting = data;
		if (p->serialSeen & SERIAL_EMPTY) {
			p->serial &= (uint8_t) ~SERIAL_EMPTY;
			p->serialSeen &= (uint8_t) ~SERIAL_EMPTY;
		}
		break;
	case 0x14:
		p->ramControl = data;
		break;
	case 0x18:
		p->control2 = data & 0xFC;
		break;
	case 0x1A: case 0x1B: case 0x1C: case 0x1D:
		compareWrite(p, b, (n - 0x18) / 2, !(n & 1), data);
		break;
	default:
		break;
	}
}

// --- Its memory ---

static unsigned registers(const struct Arc6801Bus* b) {
	return b->kind == ARC_6802 ? 0 : b->kind == ARC_6801U4 ? 0x20 : 0x15;
}

static uint8_t* ram(struct Arc6801* p, const struct Arc6801Bus* b, uint16_t at) {  // NULL if that isn't there
	if (b->kind == ARC_6802) {
		return at < 0x80 ? p->ram + at : NULL;
	}
	return at >= (b->kind == ARC_6801U4 || b->kind == ARC_63701 ? 0x40 : 0x80) && at < 0x100 ? p->ram + at - 0x40 : NULL;
}

static uint8_t read(struct Arc6801* p, const struct Arc6801Bus* b, uint16_t at) {
	if (b->pages[at >> 8]) {
		return b->pages[at >> 8][at & 0xFF];
	}
	const uint8_t* const inside = ram(p, b, at);
	if (inside) {
		return *inside;
	} else if (at < registers(b)) {
		return registerRead(p, b, at);
	} else if (b->program && at >= 0x10000 - b->size) {
		return b->program[at - (0x10000 - b->size)];
	}
	return b->read ? b->read(at) : 0xFF;
}

static void write(struct Arc6801* p, const struct Arc6801Bus* b, uint16_t at, uint8_t data) {
	uint8_t* const inside = ram(p, b, at);
	if (inside) {
		*inside = data;
	} else if (at < registers(b)) {
		registerWrite(p, b, at, data);
	} else if (b->write) {
		b->write(at, data);
	}
}

static uint8_t next(struct Arc6801* p, const struct Arc6801Bus* b) {
	return read(p, b, p->pc++);
}

static uint16_t nextWord(struct Arc6801* p, const struct Arc6801Bus* b) {
	uint8_t const high = next(p, b);
	return (uint16_t) (high << 8 | next(p, b));
}

static uint16_t readWord(struct Arc6801* p, const struct Arc6801Bus* b, uint16_t at) {
	uint8_t const high = read(p, b, at);
	return (uint16_t) (high << 8 | read(p, b, (uint16_t) (at + 1)));
}

static void writeWord(struct Arc6801* p, const struct Arc6801Bus* b, uint16_t at, uint16_t data) {
	write(p, b, at, (uint8_t) (data >> 8));
	write(p, b, (uint16_t) (at + 1), (uint8_t) data);
}

static void push(struct Arc6801* p, const struct Arc6801Bus* b, uint8_t data) {
	write(p, b, p->sp--, data);
}

static void pushWord(struct Arc6801* p, const struct Arc6801Bus* b, uint16_t data) {
	push(p, b, (uint8_t) data);
	push(p, b, (uint8_t) (data >> 8));
}

static uint8_t pull(struct Arc6801* p, const struct Arc6801Bus* b) {
	return read(p, b, ++p->sp);
}

static uint16_t pullWord(struct Arc6801* p, const struct Arc6801Bus* b) {
	uint8_t const high = pull(p, b);
	return (uint16_t) (high << 8 | pull(p, b));
}

static void save(struct Arc6801* p, const struct Arc6801Bus* b) {
	pushWord(p, b, p->pc);
	pushWord(p, b, p->x);
	push(p, b, p->a), push(p, b, p->b), push(p, b, p->cc);
}

static void serve(struct Arc6801* p, const struct Arc6801Bus* b, uint16_t vector) {
	if (p->waits & WAITS_SAVED) {
		p->clock += 4;
	} else {
		save(p, b);
		p->clock += 12;
	}
	p->waits = 0;
	p->cc |= I;
	p->pc = readWord(p, b, vector);
}

// --- Its instructions ---

static uint16_t both(const struct Arc6801* p) {
	return (uint16_t) (p->a << 8 | p->b);
}

static void setBoth(struct Arc6801* p, unsigned data) {
	p->a = (uint8_t) (data >> 8), p->b = (uint8_t) data;
}

static void put(struct Arc6801* p, unsigned mask, unsigned flags) {
	p->cc = (uint8_t) ((p->cc & ~mask) | flags);
}

static unsigned sign(uint8_t r) {
	return (r & 0x80 ? N : 0) | (r ? 0 : Z);
}

static unsigned signWord(uint16_t r) {
	return (r & 0x8000 ? N : 0) | (r ? 0 : Z);
}

static uint8_t subtract(struct Arc6801* p, unsigned from, unsigned what, unsigned one) {
	unsigned const r = from - what - one;
	put(p, N | Z | V | C, sign((uint8_t) r) | (r & 0x100 ? C : 0) | ((from ^ what) & (from ^ r) & 0x80 ? V : 0));
	return (uint8_t) r;
}

static uint8_t add(struct Arc6801* p, unsigned to, unsigned what, unsigned one) {
	unsigned const r = to + what + one;
	put(p, H | N | Z | V | C, sign((uint8_t) r) | (r & 0x100 ? C : 0) | (~(to ^ what) & (to ^ r) & 0x80 ? V : 0) |
		((to ^ what ^ r) & 0x10 ? H : 0));
	return (uint8_t) r;
}

static uint16_t subtractWord(struct Arc6801* p, unsigned from, unsigned what) {
	unsigned const r = from - what;
	put(p, N | Z | V | C, signWord((uint16_t) r) | (r & 0x10000 ? C : 0) | ((from ^ what) & (from ^ r) & 0x8000 ? V : 0));
	return (uint16_t) r;
}

static uint16_t addWord(struct Arc6801* p, unsigned to, unsigned what) {
	unsigned const r = to + what;
	put(p, N | Z | V | C, signWord((uint16_t) r) | (r & 0x10000 ? C : 0) | (~(to ^ what) & (to ^ r) & 0x8000 ? V : 0));
	return (uint16_t) r;
}

static uint8_t shifted(struct Arc6801* p, unsigned r, unsigned out) {  // V is N against C
	unsigned const n = r & 0x80 ? 1 : 0;
	put(p, N | Z | V | C, sign((uint8_t) r) | (out ? C : 0) | (n != (out ? 1u : 0u) ? V : 0));
	return (uint8_t) r;
}

// Rows 4 to 7: one value in, one out. False when nothing is written back
static bool change(struct Arc6801* p, unsigned op, uint8_t* value) {
	uint8_t const m = *value;
	switch (op & 15) {
	case 0x0: *value = subtract(p, 0, m, 0); return true;
	case 0x3:
		*value = (uint8_t) ~m;
		put(p, N | Z | V | C, sign(*value) | C);
		return true;
	case 0x4: *value = shifted(p, m >> 1, m & 1); return true;
	case 0x6: *value = shifted(p, m >> 1 | (p->cc & C) << 7, m & 1); return true;
	case 0x7: *value = shifted(p, m >> 1 | (m & 0x80), m & 1); return true;
	case 0x8: *value = shifted(p, (uint8_t) (m << 1), m & 0x80); return true;
	case 0x9: *value = shifted(p, (uint8_t) (m << 1 | (p->cc & C)), m & 0x80); return true;
	case 0xA:
		*value = (uint8_t) (m - 1);
		put(p, N | Z | V, sign(*value) | (m == 0x80 ? V : 0));
		return true;
	case 0xC:
		*value = (uint8_t) (m + 1);
		put(p, N | Z | V, sign(*value) | (m == 0x7F ? V : 0));
		return true;
	case 0xD:
		put(p, N | Z | V | C, sign(m));
		return false;
	case 0xF:
		*value = 0;
		put(p, N | Z | V | C, Z);
		return true;
	default:
		return false;
	}
}

static bool branches(const struct Arc6801* p, unsigned op) {
	unsigned const cc = p->cc;
	bool const less = !(cc & N) != !(cc & V);
	bool taken;
	switch (op >> 1 & 7) {
	case 0: taken = true; break;
	case 1: taken = !(cc & (C | Z)); break;
	case 2: taken = !(cc & C); break;
	case 3: taken = !(cc & Z); break;
	case 4: taken = !(cc & V); break;
	case 5: taken = !(cc & N); break;
	case 6: taken = !less; break;
	default: taken = !less && !(cc & Z); break;
	}
	return taken != (op & 1);
}

static void decimal(struct Arc6801* p) {
	unsigned const low = p->a & 0x0F, high = p->a & 0xF0;
	unsigned fix = low > 0x09 || p->cc & H ? 0x06 : 0;
	fix |= (high > 0x80 && low > 0x09) || high > 0x90 || p->cc & C ? 0x60 : 0;
	unsigned const r = p->a + fix;
	put(p, N | Z | V, sign((uint8_t) r) | (r & 0x100 ? C : 0));  // (a carry stays)
	p->a = (uint8_t) r;
}

static void trap(struct Arc6801* p, const struct Arc6801Bus* b) {
	if (b->kind == ARC_63701) {
		p->pc--;
		serve(p, b, VECTOR_TRAP);
	}
}

// Hitachi's that work on memory with a value of their own: AND, OR, XOR, and AND for the flags only
static void bits(struct Arc6801* p, const struct Arc6801Bus* b, unsigned op) {
	uint8_t const mask = next(p, b);
	uint16_t const at = (uint16_t) (next(p, b) + (op < 0x70 ? p->x : 0));
	uint8_t const m = read(p, b, at);
	uint8_t const r = (op & 15) == 2 ? m | mask : (op & 15) == 5 ? m ^ mask : m & mask;
	put(p, N | Z | V, sign(r));
	if ((op & 15) != 0xB) {
		write(p, b, at, r);
	}
}

static void simple(struct Arc6801* p, const struct Arc6801Bus* b, unsigned op) {  // rows 0, 1 and 3
	switch (op) {
	case 0x01: break;
	case 0x04: {
		unsigned const d = both(p), r = d >> 1;
		put(p, N | Z | V | C, signWord((uint16_t) r) | (d & 1 ? C | V : 0));
		setBoth(p, r);
		break;
	}
	case 0x05: setBoth(p, addWord(p, both(p), both(p))); break;
	case 0x06: p->cc = p->a, p->later = 1; break;
	case 0x07: p->a = p->cc; break;
	case 0x08: p->x++, put(p, Z, p->x ? 0 : Z); break;
	case 0x09: p->x--, put(p, Z, p->x ? 0 : Z); break;
	case 0x0A: put(p, V, 0); break;
	case 0x0B: put(p, V, V); break;
	case 0x0C: put(p, C, 0); break;
	case 0x0D: put(p, C, C); break;
	case 0x0E: p->later = p->cc & I ? 1 : 0, put(p, I, 0); break;
	case 0x0F: put(p, I, I); break;
	case 0x10: p->a = subtract(p, p->a, p->b, 0); break;
	case 0x11: subtract(p, p->a, p->b, 0); break;
	case 0x12: case 0x13:
		if (b->kind != ARC_63701) {
			break;
		}
		p->x = (uint16_t) (p->x + read(p, b, (uint16_t) (p->sp + 1)));
		break;
	case 0x16: p->b = p->a, put(p, N | Z | V, sign(p->b)); break;
	case 0x17: p->a = p->b, put(p, N | Z | V, sign(p->a)); break;
	case 0x18: case 0x1A:
		if (b->kind != ARC_63701) {
			break;
		} else if (op == 0x1A) {
			p->waits = WAITS_SLEEPS;
		} else {
			uint16_t const x = p->x;
			p->x = both(p);
			setBoth(p, x);
		}
		break;
	case 0x19: decimal(p); break;
	case 0x1B: p->a = add(p, p->a, p->b, 0); break;
	case 0x30: p->x = (uint16_t) (p->sp + 1); break;
	case 0x31: p->sp++; break;
	case 0x32: p->a = pull(p, b); break;
	case 0x33: p->b = pull(p, b); break;
	case 0x34: p->sp--; break;
	case 0x35: p->sp = (uint16_t) (p->x - 1); break;
	case 0x36: push(p, b, p->a); break;
	case 0x37: push(p, b, p->b); break;
	case 0x38: p->x = pullWord(p, b); break;
	case 0x39: p->pc = pullWord(p, b); break;
	case 0x3A: p->x = (uint16_t) (p->x + p->b); break;
	case 0x3B:
		p->cc = pull(p, b), p->b = pull(p, b), p->a = pull(p, b);
		p->x = pullWord(p, b), p->pc = pullWord(p, b);
		break;
	case 0x3C: pushWord(p, b, p->x); break;
	case 0x3D:
		setBoth(p, (unsigned) p->a * p->b);
		put(p, C, p->b & 0x80 ? C : 0);
		break;
	case 0x3E:
		save(p, b);
		p->waits = WAITS_SAVED;
		break;
	case 0x3F:
		save(p, b);
		p->cc |= I;
		p->pc = readWord(p, b, VECTOR_SWI);
		break;
	default: trap(p, b); break;
	}
}

static void storeWord(struct Arc6801* p, const struct Arc6801Bus* b, uint16_t at, uint16_t data) {
	put(p, N | Z | V, signWord(data));
	writeWord(p, b, at, data);
}

// Rows 8 to F: an accumulator, or 16 bits, against a value of the instruction's own (row 8, C), in page 0, by X or anywhere
static void work(struct Arc6801* p, const struct Arc6801Bus* b, unsigned op) {
	unsigned const what = op & 15, way = op >> 4 & 3;
	bool const second = op & 0x40, wide = what == 3 || what == 0xC || what >= 0xE || (what == 0xD && second);
	uint8_t* const r = second ? &p->b : &p->a;
	if (op == 0x8D) {
		int8_t const by = (int8_t) next(p, b);
		pushWord(p, b, p->pc);
		p->pc = (uint16_t) (p->pc + by);
		return;
	}
	if (way == 0 && b->kind == ARC_63701 && (what == 7 || what == 0xF || op == 0xCD)) {
		trap(p, b);
		return;
	}
	uint16_t at;
	switch (way) {
	case 0: at = p->pc, p->pc = (uint16_t) (p->pc + (wide ? 2 : 1)); break;
	case 1: at = next(p, b); break;
	case 2: at = (uint16_t) (next(p, b) + p->x); break;
	default: at = nextWord(p, b); break;
	}
	switch (what) {
	case 0x0: *r = subtract(p, *r, read(p, b, at), 0); break;
	case 0x1: subtract(p, *r, read(p, b, at), 0); break;
	case 0x2: *r = subtract(p, *r, read(p, b, at), p->cc & C); break;
	case 0x3: {
		uint16_t const m = readWord(p, b, at);
		setBoth(p, second ? addWord(p, both(p), m) : subtractWord(p, both(p), m));
		break;
	}
	case 0x4: *r &= read(p, b, at), put(p, N | Z | V, sign(*r)); break;
	case 0x5: put(p, N | Z | V, sign(*r & read(p, b, at))); break;
	case 0x6: *r = read(p, b, at), put(p, N | Z | V, sign(*r)); break;
	case 0x7: put(p, N | Z | V, sign(*r)), write(p, b, at, *r); break;
	case 0x8: *r ^= read(p, b, at), put(p, N | Z | V, sign(*r)); break;
	case 0x9: *r = add(p, *r, read(p, b, at), p->cc & C); break;
	case 0xA: *r |= read(p, b, at), put(p, N | Z | V, sign(*r)); break;
	case 0xB: *r = add(p, *r, read(p, b, at), 0); break;
	case 0xC:
		if (second) {
			setBoth(p, readWord(p, b, at));
			put(p, N | Z | V, signWord(both(p)));
		} else if (b->kind == ARC_6802) {  // (its C stays, and N and V are the upper halves' by themselves)
			uint16_t const m = readWord(p, b, at);
			uint8_t const c = p->cc & C;
			subtract(p, p->x >> 8, m >> 8, 0);
			put(p, Z | C, (p->x == m ? Z : 0) | c);
		} else {
			subtractWord(p, p->x, readWord(p, b, at));
		}
		break;
	case 0xD:
		if (second) {
			storeWord(p, b, at, both(p));
		} else {
			pushWord(p, b, p->pc);
			p->pc = at;
		}
		break;
	case 0xE: {
		uint16_t* const to = second ? &p->x : &p->sp;
		*to = readWord(p, b, at);
		put(p, N | Z | V, signWord(*to));
		break;
	}
	default: storeWord(p, b, at, second ? p->x : p->sp); break;
	}
}

static void step(struct Arc6801* p, const struct Arc6801Bus* b) {
	unsigned const op = next(p, b), row = op >> 4;
	if (b->kind == ARC_6802 && !cycles[2][op]) {
		p->pc = (uint16_t) (p->pc + (row < 6 && op != 0x21 ? 0 : row == 7 || row == 0xB || row == 0xF ? 2 : 1));
		p->clock += 4;
		return;
	}
	if (row >= 8) {
		work(p, b, op);
	} else if (row == 2) {
		int8_t const by = (int8_t) next(p, b);
		p->pc = (uint16_t) (p->pc + (branches(p, op) ? by : 0));
	} else if (row < 4) {
		simple(p, b, op);
	} else if (0x4826 >> (op & 15) & 1) {  // (columns 1, 2, 5, B and E)
		if (row >= 6 && (op & 15) == 0xE) {
			p->pc = row == 6 ? (uint16_t) (next(p, b) + p->x) : nextWord(p, b);
		} else if (row >= 6 && b->kind == ARC_63701) {
			bits(p, b, op);
		} else {
			trap(p, b);
		}
	} else if (row < 6) {
		change(p, op, row == 4 ? &p->a : &p->b);
	} else {
		uint16_t const at = row == 6 ? (uint16_t) (next(p, b) + p->x) : nextWord(p, b);
		uint8_t value = read(p, b, at);
		if (change(p, op, &value)) {
			write(p, b, at, value);
		}
	}
	p->clock += cycles[b->kind == ARC_63701 ? 1 : b->kind == ARC_6802 ? 2 : 0][op];
}

// --- From outside ---

static bool interrupted(struct Arc6801* p, const struct Arc6801Bus* b) {
	uint16_t const vector = p->nmi ? VECTOR_NMI : p->line || (p->strobes & (S_FLAG | S_ASKS)) == (S_FLAG | S_ASKS) ? VECTOR_LINE : timerAsks(p);
	if (!vector) {
		return false;
	}
	p->waits &= (uint8_t) ~WAITS_SLEEPS;  // (it wakes even if it won't take it)
	if (!p->nmi && p->cc & I) {
		return false;
	}
	p->nmi = 0;
	serve(p, b, vector);
	return true;
}

void arc6801Run(struct Arc6801* p, const struct Arc6801Bus* b, int64_t until) {
	if (p->held) {
		int64_t const by = until > p->clock ? until - p->clock : 0;  // (its counter stands still too)
		p->clock += by, p->zero += by, p->next += by;
		for (unsigned n = 0; n < 4; n++) {
			p->due[n] += by;
		}
		return;
	}
	while (p->clock < until && !p->held) {
		if (p->later) {
			p->later = 0;
		} else if ((p->nmi || p->line || (p->control & T_FLAGS) || p->flags2 || p->strobes & S_FLAG || serialAsks(p)) && interrupted(p, b)) {
			if (p->clock >= p->next) {
				timer(p, b);
			}
			continue;
		}
		if (p->waits) {
			p->clock = p->next < until ? p->next : until;
		} else {
			step(p, b);
		}
		if (p->clock >= p->next) {
			timer(p, b);
		}
		if (p->sending || (p->serial & (SERIAL_SEND | SERIAL_EMPTY)) == SERIAL_SEND || p->serial & SERIAL_WAKE) {
			serial(p, b);
		}
	}
}

void arc6801Reset(struct Arc6801* p, const struct Arc6801Bus* b) {
	memset(p->direction, 0, sizeof(p->direction));
	p->strobes = p->strobed = p->seen = 0;
	p->control = p->fresh = p->control2 = p->flags2 = p->fresh2 = p->high = 0;
	p->rate = 0;
	p->serial = SERIAL_EMPTY;
	p->serialSeen = p->sending = p->received = p->waiting = p->shifting = 0;
	p->sendStart = p->idleFrom = p->clock;
	p->ramControl |= 0x40;
	p->nmi = p->waits = p->later = 0;
	p->cc = 0xC0 | I;
	p->compare[0] = 0xFFFF;
	p->zero = p->clock;
	aim(p, b, true);
	p->pc = readWord(p, b, VECTOR_RESET);
}

void arc6801Power(struct Arc6801* p, const struct Arc6801Bus* b) {
	memset(p, 0, sizeof(*p));
	p->compare[1] = p->compare[2] = 0xFFFF;
	arc6801Reset(p, b);
}

void arc6801Line(struct Arc6801* p, bool low) {
	p->line = low;
}

void arc6801Nmi(struct Arc6801* p) {
	p->nmi = 1;
}

void arc6801Capture(struct Arc6801* p, bool high) {
	if (p->pin != high) {
		p->pin = high;
		if (high == !!(p->control & T_EDGE)) {
			p->control |= T_CAPTURE, p->fresh |= T_CAPTURE;
			p->capture = counter(p);
		}
	}
}

void arc6801Strobe(struct Arc6801* p, const struct Arc6801Bus* b) {
	if (!p->strobed && p->strobes & S_LATCHES) {
		p->latch[2] = pins(p, b, 2);
		p->strobed = 1;
		p->strobes |= S_FLAG;
	}
}

void arc6801Frame(struct Arc6801* p, int64_t cycles) {
	p->clock -= cycles, p->zero -= cycles, p->next -= cycles, p->sendStart -= cycles, p->idleFrom -= cycles;
	for (unsigned n = 0; n < 4; n++) {
		p->due[n] -= cycles;
	}
	p->zero += (p->clock - p->zero) >> 16 << 16;  // (only the lower 16 bits of what has passed since matter: it stays near)
}

void arc6801Loaded(struct Arc6801* p) {
	// A state from elsewhere may say anything: what's due is kept within one turn of the counter.
	if (p->clock - p->zero < 0 || p->clock - p->zero > 1 << 20) {
		p->zero = p->clock;
	}
	p->next = INT64_MAX;
	for (unsigned n = 0; n < 4; n++) {
		if (p->due[n] < p->clock || (p->due[n] > p->clock + 0x10000 && p->due[n] < INT64_MAX / 2)) {  // (a 6802's are never)
			p->due[n] = p->clock + 0x10000;
		}
		p->next = p->due[n] < p->next ? p->due[n] : p->next;
	}
	int64_t const far = 1 << 20;  // (longer than a byte and the wait before it at the slowest rate)
	if (p->sendStart < 0 || p->sendStart > p->clock + far) {
		p->sendStart = p->clock;
	}
	if (p->idleFrom < 0 || p->idleFrom > p->clock + far) {
		p->idleFrom = p->clock;
	}
	p->waits &= WAITS_SAVED | WAITS_SLEEPS;
	p->pin = !!p->pin;
}
