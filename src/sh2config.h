/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * The 32X's side of the SH-2 core (Arqulators cpu/sh2): what the core calls, and where it finds the
 * machine's state (md/m32x.c). */
#ifndef SH2CONFIG_H
#define SH2CONFIG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// The bus controller's three areas (A: the external address; DB: the data bus in and out): the boot
// ROMs and the 32X's registers, the cartridge and the frame buffer, and SDRAM.
void m32xBusCs0(unsigned which, uint32_t A, uint32_t* DB, unsigned size, bool write, int32_t* dmaHax);
void m32xBusCs12(unsigned which, uint32_t A, uint32_t* DB, unsigned size, bool write, int32_t* dmaHax);
void m32xBusCs3(uint32_t A, uint32_t* DB, unsigned size, bool write, int32_t* dmaHax);
#define SH2_BUS_CS0(c, A, DB, size, write, burstHax, dmaHax) ((void) (burstHax), m32xBusCs0((c)->which, (A), (DB), (size), (write), (dmaHax)))
#define SH2_BUS_CS12(c, A, DB, size, write, burstHax, dmaHax) ((void) (burstHax), m32xBusCs12((c)->which, (A), (DB), (size), (write), (dmaHax)))
#define SH2_BUS_CS3(c, A, DB, size, write, burstHax, dmaHax) ((void) (burstHax), m32xBusCs3((A), (DB), (size), (write), (dmaHax)))

// x86-64 runs AArch64's compiled code, so that Fast plays alike on both (netplay between them).
#define SH2_X64_AS_A64
#define SH2_TS_DISABLED 0x7FFFFFFF
void m32xDmaEvent(unsigned which, int32_t ts);
#define SH2_DMA_EVENT(c, ts) m32xDmaEvent((c)->which, (ts))

// The DMA request lines: the 68000's queue (channel 0) and the sound's timer (1, a transfer a tick).
bool m32xDreq(unsigned which, unsigned ch);
void m32xDack(unsigned which, unsigned ch);
#define SH2_DREQ(c, ch) m32xDreq((c)->which, (ch))
#define SH2_DACK(c, ch) m32xDack((c)->which, (ch))

#define SH2_SCI_LINK

// SDRAM's clocks: Sega gives 12 a line at most and 2 a write; a console's own are nearer 10 (a line in the row
// it has open) and 2, one write right after another.
#define SH2_SDRAM_READ 10
#define SH2_SDRAM_WRITE 2
#define SH2_SDRAM_RECOVERY 0

extern int m32xSh2Mode;
#define SH2_MODE m32xSh2Mode
// (Fast's turns are long: each costs the switch from one CPU to the other and back. A write to the ports both use
// still brings the slave up to it first: SH2_SYNC_WRITE.)
#define SH2_TURN() (m32xSh2Mode == SH2_MODE_TURBO ? 1024 : m32xSh2Mode <= SH2_MODE_FAST ? 256 : m32xSh2Mode == SH2_MODE_BALANCED ? 64 : 0)
#define SH2_NO_DMA_PENALTY 0
// Balanced and Fast: the clocks a CPU that empties its cache takes to load its next code again: eight lines
// of SDRAM, 12 clocks each. (A game's slave otherwise answers the 68000 before that has read back its own clear
// of the port, and it clears the answer too.)
#define SH2_PURGE_CLOCKS 96

// SDRAM, 256 KiB (2^18) at 0x06000000.
extern uint16_t m32xSdram[0x20000];
#define SH2_JIT_RAM m32xSdram
#define SH2_JIT_RAM_BITS 18
// Balanced and Fast where the recompiler can't run: the quick loop. (SDRAM doesn't repeat in its area.)
#define SH2_QUICK
#define SH2_QUICK_RAM(A) (((A) & 0xDFFC0000) == 0x06000000)
// Plain memory (A: the low 27 bits): SDRAM, and the cartridge's ROM up to its end or its save RAM.
extern uint32_t m32xRomPlain;
#define SH2_PLAIN(A) (((A) & 0x07FC0000) == 0x06000000 || ((A) >= 0x02000000 && (A) < 0x02000000 + m32xRomPlain))
// The cartridge's part of it, for compiled code: from here, this long.
#define SH2_JIT_ROM 0x02000000u
#define SH2_JIT_ROM_SIZE m32xRomPlain
// Writes of the frame buffer past the cache, most of what a game writes over the bus: the bus's time
// after one that starts at t.
int32_t m32xFramebufferWrite(uint32_t A, uint32_t V, unsigned size, int32_t t);
#define SH2_DIRECT_WRITE(A) ((A) >> 25 == 0x24000000u >> 25)
#define SH2_DIRECT_WRITE_AT(A, V, size, t) m32xFramebufferWrite((A), (V), (size), (t))
// For compiled code, while such writes are to plain memory: where the words are (NULL: they aren't), and from when.
// Of one with address bit 17 set, a zero byte doesn't go through; nor of a byte. Each word takes the bus this long.
struct M32xWindow {
	uint16_t* words;
	int32_t from;
};
extern struct M32xWindow m32xWindow;
#define SH2_WINDOW m32xWindow
#define SH2_WINDOW_TIME 4
// Each CPU's own boot ROM over the first 64 KiB (code up to 0x3fff).
extern uintptr_t m32xBootMap[2];
#define SH2_FETCH_MAP(c, A) (((A) & 0x1FFF0000) ? SH7095_FastMap[(A) >> SH7095_EXT_MAP_GRAN_BITS] : m32xBootMap[(c)->which] - ((A) & 0xE0000000))
#define SH2_FETCH_OWN 0x1FFF0000
#define SH2_CODE(A) (SH2_PLAIN(A) || (A) < 0x4000)
// The communication ports, which only a write changes.
#define SH2_POLL_PORTS 0x20004020u
uint16_t m32xPort(unsigned which, uint32_t A);  // (what this CPU's next read gives)
// Balanced and Fast: the slave sees what is in them before the master writes over it. (At power-on a game has
// both wait for the same word from the 68000, and the master clears it as soon as it has it.)
#define SH2_SYNC_WRITE(A) (((A) & 0x07FFFFF0) == 0x4020)
#define SH2_SYNC_READ 1
#define SH2_POLL_PORT(which, A) m32xPort((which), (A))
// SDRAM (cached and cache-through), which only the SH-2s write while a slice runs (their DMA runs
// between slices).
#define SH2_POLL_RAM_MASK 0xDFFC0000u
#define SH2_POLL_RAM_BASE 0x06000000u
// The VDP's registers, where FEN moves with the time alone while a slice runs.
int32_t m32xPollUntil(unsigned which, uint32_t A, int32_t from);
#define SH2_POLL_TIMED 0x20004100u
#define SH2_POLL_UNTIL(W, A, from) m32xPollUntil((W), (A), (from))
// Fast: such a register's word as a read at t gives it, and the time up to which it stays; false for one
// whose word isn't known here. Bits: what the time moves.
bool m32xPollWord(uint32_t A, int32_t t, uint16_t* word, int32_t* until);
#define SH2_POLL_TIMED_WORD(W, A, t, word, until) m32xPollWord((A), (t), (word), (until))
#define SH2_POLL_TIMED_BITS 2
// And the sound's queues, whose full and empty bits move with its samples.
#define SH2_SPIN_TIMED(A) ((A) >> 4 == SH2_POLL_TIMED >> 4 || (A) >> 4 == 0x20004030u >> 4)
#define SH2_SPIN_TIMED_BITS(A) ((A) & 0x100 ? SH2_POLL_TIMED_BITS : 0xc000)

static inline __attribute__((format(printf, 1, 2))) void m32xSh2Dbg(const char* format, ...) {
	(void) format;
}
#define SH2_DBG(...) m32xSh2Dbg(__VA_ARGS__)

struct M32xState;
void m32xStateBytes(struct M32xState* sm, bool load, void* p, size_t n);
#define SH2_STATE struct M32xState
#define SH2_STATE_BYTES(sm, load, p, n) m32xStateBytes((sm), (load), (p), (n))

#endif
