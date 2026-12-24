/* Copyright (c) Aaron Giles
 * Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: BSD-3-Clause AND GPL-2.0-or-later
 *
 * After MAME's cpu/m6800/m6800.cpp, m6801.cpp and 6800ops.hxx (BSD-3-Clause), and Motorola's MC6801 reference manual. */

// Motorola's 6801 and its family: an 8-bit processor with RAM, four ports, a 16-bit timer and, in most, its program inside. The 6803
// has no program of its own; the 6801U4 has twice the timer; Hitachi's 63701 is faster and has a few more instructions. Their serial
// port sends and takes whole bytes, each the ten bits long it is on the wire (the Adam's network). The 6802 is the older 6800 with 128 bytes of RAM
// and nothing else inside: slower, and without the instructions on 16 bits.

#ifndef ARQ_GEN_CPU6801_H
#define ARQ_GEN_CPU6801_H

#include <stdbool.h>
#include <stdint.h>

enum Arc6801Kind { ARC_6801, ARC_6803, ARC_6801U4, ARC_63701, ARC_6802 };

struct Arc6801 {              // part of a board's state
	int64_t clock;            // in its own cycles, each four of its crystal's
	int64_t zero;             // when its counter was 0
	int64_t due[4];           // when the counter gets to each compare register, and to its end
	int64_t next;             // the first of those
	uint16_t pc, x, sp;
	uint16_t compare[3], capture;
	uint8_t a, b, cc;
	uint8_t latch[4], direction[4];
	uint8_t control, fresh;   // the timer's control and flags; and the flags the program hasn't seen, which it can't clear yet
	uint8_t control2, flags2, fresh2;  // the U4's
	uint8_t strobes;          // port 3's control and flag
	uint8_t strobed, seen;    // port 3 holds what it latched; and the program has seen the flag for that
	uint8_t high;             // what was last written to the counter's upper half
	uint8_t ramControl, rate, serial;
	uint8_t serialSeen;       // the serial flags the program has seen, which its next read or write of a byte clears
	uint8_t received, waiting, shifting;  // the byte that came, the one to send next, and the one being sent
	uint8_t sending;
	int64_t sendStart;        // when that one's start bit went out, or the next may at the earliest
	int64_t idleFrom;         // since when the line it listens to has been high (arc6801Receive's caller says)
	uint8_t line, nmi, pin;   // /IRQ1 held low; an edge on NMI waits; the capture input
	uint8_t waits;            // for an interrupt: 1 with its registers saved, 2 without
	uint8_t later;            // no interrupt before the next instruction
	uint8_t held;             // in reset
	uint8_t ram[192];
	uint8_t spare[2];
};
struct Arc6801Bus {
	enum Arc6801Kind kind;
	const uint8_t* program;      // inside it, up to address FFFF; NULL if there is none
	uint32_t size;
	const uint8_t* pages[256];   // memory outside that only needs reading, in pages of 256 bytes
	uint8_t (*read)(uint16_t address);
	void (*write)(uint16_t address, uint8_t data);
	uint8_t (*in)(unsigned port);                              // what drives a port's pins; ports count from 0
	void (*strobe)(void);                                      // port 3's output strobe, NULL if nothing is on it
	void (*sent)(uint8_t data, int64_t start);                 // a byte has gone out on the serial port, its start bit at that clock
	void (*out)(unsigned port, uint8_t data, uint8_t driven);  // what it puts on them (1 where it drives none), and which it drives
};

void arc6801Power(struct Arc6801* p, const struct Arc6801Bus* b);
void arc6801Reset(struct Arc6801* p, const struct Arc6801Bus* b);
void arc6801Run(struct Arc6801* p, const struct Arc6801Bus* b, int64_t until);  // (may not be called from its own bus)
void arc6801Line(struct Arc6801* p, bool low);  // its /IRQ1
void arc6801Nmi(struct Arc6801* p);             // an edge
void arc6801Capture(struct Arc6801* p, bool high);
void arc6801Strobe(struct Arc6801* p, const struct Arc6801Bus* b);  // port 3's input strobe
void arc6801Receive(struct Arc6801* p, uint8_t data);  // a byte has come in on its serial port
bool arc6801SendLine(const struct Arc6801* p, int64_t at);  // what its serial output is at a clock
int64_t arc6801BitCycles(const struct Arc6801* p);
void arc6801Frame(struct Arc6801* p, int64_t cycles);
void arc6801Loaded(struct Arc6801* p);

#endif
