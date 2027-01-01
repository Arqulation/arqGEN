/* Copyright (c) 2004-2025 ares team, Near et al
 * Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Ported from ares (ISC); see LICENSES/ISC-ares.txt. */
#ifndef ARQ_GEN_MD_H
#define ARQ_GEN_MD_H

#include "../common.h"
#include "pico.h"
#include "../compactdisc.h"
#include "../m24c.h"
#include "m68k.h"  // Arqulators' cpu/m68k
#include "../sn76489.h"
#include "../ym2612.h"
#include "../z80.h"

// Sega Mega Drive, ares's (ares/md). The 68000 drives: the Z80, the two sound chips and the VDP each
// keep a clock and are run when the 68000's passes theirs, until they are ahead again, which is the
// order ares's threads run in. The VDP stops between its slots and the Z80 anywhere in an instruction
// (apu.c), as they do there.

enum { MD_NTSC_J, MD_NTSC_U, MD_PAL };
enum { MD_ACTIVE_CPU, MD_ACTIVE_APU, MD_ACTIVE_VDP };
enum { MD_BUS_APU = 1 << 0, MD_BUS_VDPFIFO = 1 << 1, MD_BUS_VDPDMA = 1 << 2 };
enum { MD_IRQ_RESET, MD_IRQ_EXTERNAL, MD_IRQ_HBLANK, MD_IRQ_VBLANK, MD_IRQ_PICO, MD_IRQ_FM, MD_IRQ_INT };
enum {
	MD_UP = 1 << 0, MD_DOWN = 1 << 1, MD_LEFT = 1 << 2, MD_RIGHT = 1 << 3, MD_A = 1 << 4, MD_B = 1 << 5, MD_C = 1 << 6, MD_START = 1 << 7,
	MD_X = 1 << 8, MD_Y = 1 << 9, MD_Z = 1 << 10, MD_MODE = 1 << 11,
	// the mouse's buttons
	MD_MOUSE_LEFT = 1 << 0, MD_MOUSE_RIGHT = 1 << 1, MD_MOUSE_MIDDLE = 1 << 2, MD_MOUSE_START = 1 << 3,
};
enum { MD_SCREEN_WIDTH = 1495 };
// Three buttons; six; the Mega Mouse; Sega's Team Player (four six-button pads in one port); EA's 4-Way
// Play (four three-button pads, in both ports at once). The last two aren't in ares.
// The light guns: Sega's Menacer and Konami's Justifier (two guns on one plug); not in ares either.
// Dempa's XE-1AP analog pad comes after them (MD_PAD_XE1AP: not a light gun, despite where it is), and
// Sega's Activator ring (not in ares either).
enum { MD_PAD_NONE, MD_PAD_CONTROL, MD_PAD_FIGHTING, MD_PAD_MOUSE, MD_PAD_TEAM_PLAYER, MD_PAD_4WAY_PLAY, MD_PAD_MENACER, MD_PAD_JUSTIFIER, MD_PAD_XE1AP,
       MD_PAD_ACTIVATOR };
// The Activator's beams broken, in pads[port] above a three-button pad's buttons: the low beams of its eight
// panels from bit 16, the high ones from bit 24.
enum { MD_ACTIVATOR_LOW = 16, MD_ACTIVATOR_HIGH = 24 };
// The XE-1AP's buttons (A' and B' are a second pair beside A and B), in pads[port].
enum {
	MD_XE_A = 1 << 0, MD_XE_B = 1 << 1, MD_XE_C = 1 << 2, MD_XE_D = 1 << 3, MD_XE_A2 = 1 << 4, MD_XE_B2 = 1 << 5,
	MD_XE_E1 = 1 << 6, MD_XE_E2 = 1 << 7, MD_XE_START = 1 << 8, MD_XE_SELECT = 1 << 9,
};
// A light gun's buttons (in pads[port], the Justifier's second gun's in pads[port + 4]).
enum { MD_GUN_TRIGGER = 1 << 0, MD_GUN_A = 1 << 1, MD_GUN_B = 1 << 2, MD_GUN_START = 1 << 3 };

struct MdPixel {
	u8 color, priority, backdrop;
};

struct MdVdpSlot {
	u8 target;    // read/write flag and the VRAM/VSRAM/CRAM select
	u32 address;
	u16 data;
	u8 upper, lower, latency;
};

struct MdU128 {
	u64 lo, hi;
};

struct MdLayer {
	u16 hscroll, vscroll, generatorAddress, nametableAddress;
	struct {
		u16 address, hmask, vmask, hscroll, vscroll;
	} attributes;
	u8 pixels[352];  // each: colour (palette and index) in bits 0-5, priority in bit 7
	struct MdU128 colors, extras;
	u8 windowed[2];
	struct {
		u16 address;
		u8 hflip, palette, priority;
	} mappings[2];
};

// Fast: what one line of the picture is drawn from (vdp.c's fastLine), as it starts: so the drawing can be
// left to a thread of its own (vdpthread.c), with its own copy of the VDP's memories.
// A line of the 32X's as it was in its frame buffer when it started (m32xLineTake).
struct M32xLine {
	u8 mode, shift;
	bool recolored;  // (palette: the colours from this line on)
	u16 flip;
	u16 words[320];
	u16 palette[256];
};

struct MdLine {
	u32* out;  // where its first column goes on the canvas; for a CRAM dot, where the dot goes
	u8 dot;    // a CRAM dot (its colour in "color") instead of a line
	u8 wide, h40, top, den, interlace, field, shadowHighlight, background, vramMode;
	u8 compact;  // drawn a dot a pixel from out (a compact row: see MD_COMPACT)
	u8 hscrollMode, vscrollMode, nametableWidth, nametableHeight;
	u16 vcounter, color;
	struct {
		u16 hscroll, vscroll, nametable, generator;
	} layers[2];
	u16 windowNametable, windowHoffset, windowVoffset;
	u8 windowHdirection, windowVdirection;
	u8 tileVscroll, hidden;  // mdEnhance's, as the line starts
	u8 sprites[320];  // the line's sprite pixels, drawn as it starts
	bool c2;          // an arcade board's, with its colours as the line starts (c2.h)
	u16 c2Pens[128];
	// The 32X's picture over it (Fast and Balanced): put over the line m32xOffset dots from out, m32xDots to a
	// pixel (m32xLineDraw).
	u8 m32x, m32xDots;
	u16 m32xOffset;
	struct M32xLine m32xLine;
};

struct MdVdp {
	// Where its line is: the case to go on from (0: a new line), and what the line keeps between slots.
	u32 pc;
	i32 block, cycle;
	bool den, top;
	bool fastLine;  // the line under way was started in Fast, which drew it at once (vdp.c's fastLine)

	struct {
		struct Sn76489 chip;
		struct {
			u8 volumeOverride, volumeChannel;
		} test;
		double volume[16];
	} psg;

	struct {
		struct {
			u8 enable, pending;
		} external;
		struct {
			u8 enable, pending, counter, frequency;
		} hblank;
		struct {
			u8 enable, pending, transitioned;
		} vblank;
		u8 delay;
	} irq;

	struct {
		struct MdVdpSlot slot;
	} prefetch;
	struct {
		struct MdVdpSlot slots[4];
	} fifo;
	struct {
		u8 active, mode;
		u32 source;
		u16 length, data;
		u8 wait, read, enable, preload;
	} dma;

	struct {
		u8 hscrollMode;
		u16 hscrollAddress;
		u8 vscrollMode, nametableWidth, nametableHeight;
	} layers;
	struct {
		struct {
			u16 hoffset;
			u8 hdirection;
			u16 voffset;
			u8 vdirection;
		} latch, io;
		u16 nametableAddress;
	} window;
	struct MdLayer layerA, layerB;

	struct {
		u16 generatorAddress, nametableAddress;
		u8 collision, overflow;
		u8 pixels[512];  // as a layer's
		struct {
			u16 y;
			u8 link, height, width;
		} cache[80];
		struct {
			u8 valid, width, height;
			u16 address;
			u8 hflip, palette, priority;
			u16 x;
		} mappings[21];
		u8 mappingCount, maskCheck, maskActive, patternIndex, patternSlice, patternCount;
		u8 visible[20];
		u8 visibleLink, visibleCount, visibleStop;
		struct {
			u8 disablePhase1, disablePhase2, disablePhase3;
		} test;
	} sprite;

	struct {
		struct {
			u8 disableLayers, forceLayer;
		} test;
		// The line being drawn and where on it, as offsets into the canvas (-1: a blanked line).
		i32 pixels, active;
	} dac;

	struct {
		u16 memory[65536];
		u8 mode, refreshing;
	} vram;
	struct {
		u16 memory[40];
	} vsram;
	struct {
		struct {
			u8 active;
			u16 data;
		} bus;
		u16 memory[64];
	} cram;

	struct {
		u8 latch, target, ready, pending;
		u32 address;
		u8 increment;
	} command;

	struct {
		u8 displayOverlayEnable, counterLatch, videoMode4, leftColumnBlank;
		u8 videoMode5, overscan, displayEnable;
		u8 backgroundColor;
		u8 displayWidth, interlaceMode, shadowHighlightEnable, externalColorEnable, hsync, vsync, clockSelect;
	} io;
	struct {
		u8 address;
	} test;
	struct {
		u8 interlace, overscan;                       // each frame
		u8 displayWidth, clockSelect, displayEnable;  // each line
	} latch;
	struct {
		u16 counterLatchValue;
		u8 hcounter;
		u16 vcounter;
		u8 field, hblank, vblank, refreshing, rambusy, edclkPos;
		u16 topline, bottomline;
	} state;
};

struct MdPort {
	u8 control, dataLatch, dataLines, serialControl, serialTxBuffer, serialRxBuffer;
	u8 device;  // MD_PAD_*
	u8 select, yHold, upLatch, downLatch, xHold, leftLatch, rightLatch;
	// The six-button pad's: which read of the sequence it is at, and the microseconds left before it starts over.
	u8 counter;
	u32 timeout;  // the mouse's too: its clocks (2 MHz) left before it answers
	// The mouse's lines and the nibbles it sends: TH, TR, TL, which nibble, and the ten of them.
	u8 th, tr, tl, index;
	u8 status[10];
};

struct MdCart {
	u16* rom;        // big-endian words, with a power of two of them allocated
	u32 romSize;     // in words
	u32 romMask;
	u8* ram;         // the save RAM: words (two bytes each, high first) or bytes
	u32 ramSize;     // in its units
	u32 ramMask;
	u8 ramMode;      // 0 none, 1 word, 2 upper, 3 lower
	u32 sramAddr, sramSize;
	u8 romBank[8];
	u8 ramEnable, ramWritable, eepromEnable;
	u8 board;        // MD_BOARD_*
	u16* upmem;      // a lock-on cartridge's second ROM, at $300000 while $a130f1 bit 0 is set
	// An Action Replay plugged in on top: its ROM (32 KiB, twice over) at $000000 until its menu starts
	// the game, its registers (word writes at $010000: four patches of a data word and a 23-bit word
	// address, and the mode at 3), and its switch; the ROM words its patches replaced.
	u16* replayRom;
	u16 replayRegs[13];
	u8 replayGame, replaySwitch, replayPatched;
	u32 replayAddress[4];
	u16 replayOld[4];
	struct M24c* m24c;  // the save EEPROM, if there is one
	u8 rsda, wsda, wscl;
	u8 jcartSelect;
	struct {
		u8 bank, size, enable;
	} realtec;
	u8 t5740Mode;  // the T-5740 board's mode, as last written at $a13001
	// The T-5740 board's SPI EEPROM (an M95320's 4 KiB, in ram): its pins as last written (select,
	// clock, hold), the bit it drives, and where it is in a command.
	struct {
		u8 select, clock, hold, out;
		u8 state, opcode, in, inBits, outByte, outBits, status, pageCount;
		u16 address;
		u8 page[32];
	} spi;
};

// T5740: a 2010 independent role-playing game's: its last three 512 KiB banks chosen at $a13003, 05 and 07,
// and an SPI EEPROM.
enum { MD_BOARD_STANDARD, MD_BOARD_JCART, MD_BOARD_REALTEC, MD_BOARD_SVP, MD_BOARD_T5740 };

// The SVP cartridge's SSP1601 and what goes with it (svp.c).
struct MdSvp {
	u8 stage, irqBit;
	u16 op, value;
	u16 RAM[512];
	u16 FRAME[6];
	u16 X, Y;
	u32 A;
	u16 ST, STACK, PC;
	u32 P;
	u8 R[8];
	u8 IRQ;
	bool haveRom;
	u16 srom[1024];   // its own ROM, if there is a copy of it
	u16 iram[1024];
	u16 dram[65536];  // shared with the 68000
	u16 PM0, PM1, PM2, XST, PM4, PM5;
	u32 PMC;
	u32 PMAC[2][6];
	u32 STATUS;
	u16 WRAM;
};

// MD+: the CD audio of a MegaSD cartridge (megasd.c).
struct MdMegasd {
	struct CompactDisc* disc;  // the tracks; NULL: the cartridge isn't one
	bool open;
	u16 result;
	u8 buffer[2048];
	u8 state;
	i32 sector, end, loopSector;
	u32 sample;
	bool loop;
	u16 volume;  // 0 to 0x400
	u16 fadeVolume;
	u32 fadeTotal, fadeLeft;
	u8 data[2352];
	double counter;
};

struct Md {
	u8 region;
	bool megaCD;  // a Mega CD is attached (mcd.h), with or without a cartridge
	bool mega32X;  // the game is a 32X one, and the 32X is on top (m32x.h)
	double frequency;
	// The 68000's clock in quarters of the console's (4, or 0 before it is set: as the console has it; 1 to
	// 16 for 25% to 400%), a speed-up or slow-down that isn't in ares.
	u8 cpuClock;

	struct Thread cpuThread, apuThread, opn2Thread, vdpThread, psgThread;
	struct Thread padThread[2];  // a six-button pad keeps time
	struct Thread cartThread;    // and so does an SVP cartridge
	// Every part that keeps time, in the order ares's scheduler has them: its place there is where its
	// clock starts. The first is the cartridge, which is left out (NULL) unless it does something.
	struct Thread* threads[12];
	u32 threadCount;
	// The VDP may be left behind the 68000 while it does nothing anything else sees (vdp.c, quietUntil):
	// vdpDue is where ares would have it by now, vdpUntil where a run of it stops, and vdpHorizon the
	// clock past which it has to be run again (0: it keeps step).
	u64 vdpDue, vdpUntil, vdpHorizon;
	bool vdpLazy;
	u8 active;
	struct {
		u32 acquired;
	} bus;

	struct {
		struct M68000 m68k;
		u16 ram[32768];
		u16 tmss[1024];  // the boot ROM of later consoles, which a register puts in place of the cartridge
		struct {
			u8 version, romEnable, vdpEnable[2];
		} io;
		struct {
			int ram, external;
		} refresh;
		struct {
			u32 interruptPending;
			int stolenMcycles;
		} state;
		int cyclesUntilFullSync, minCyclesBetweenSyncs;
	} cpu;

	struct {
		struct Z80 z80;
		u8 ram[8192];
		u8 nmiLine, intLine, resLine, busreqLine, busreqLatch;
		u16 bank;
		// An instruction stopped part way is run again from its start when the Z80 is next run: start is
		// the Z80 as it was, and the first "done" things it does are skipped, its reads answered from
		// the log (apu.c).
		struct Z80 start;
		bool running;        // an instruction is under way
		u32 done, at;        // bus events finished in it; the one this run is at
		u32 stage;           // where the event under way stopped (0: not started)
		u32 logged, logAt;
		u8 log[64];
		Yield yield;
	} apu;

	struct {
		struct Ym2612 chip;
		bool stepped;
	} opn2;

	struct MdVdp vdp;
	struct MdPort ports[3];
	// The pads in a 4-Way Play, and which of them port A reads (TH, TR and TL as port B last set them with
	// up and down both low).
	struct MdPort taps[4];
	u8 wayLatch;
	struct MdCart cart;
	struct MdSvp svp;
	struct MdMegasd megasd;

	// The picture: 1495 dots a line, as ares's screen has them (each a colour's index: see mdColor).
	u32 rows;
	u32* canvas;   // being drawn
	u32* picture;  // the frame last finished
	u32* shown;    // the frame mdRunFrame returned with
	u32 drawnFirst, drawnLast;  // the rows of canvas drawn on since the frame began (none: first > last)
	// Frames finished and not yet returned. The 68000 can sit in one instruction (held off the bus by a
	// long DMA) while more than one goes by; those before the last are kept in "held".
	u32 pending;
	u32** held;
	u32 heldCount, heldAt, heldCapacity;

	// What each pad holds down (MD_* bits), set by the frontend; for a mouse, its buttons (MD_MOUSE_*) and
	// how far it has moved since the game last read it (right and down are positive). A Team Player's four
	// pads are pads[4 * port] on, a 4-Way Play's pads[0] to [3].
	u32 pads[8];
	i32 mouseX[2], mouseY[2];
	// Where a light gun points (a pixel of the picture: x across the active width, y from its first
	// line), for the gun in each port (and the Justifier's second, at [2] and [3]) while gunOn; and how
	// far the light lags the beam, in H counter steps and lines. Which Justifier gun port B reads.
	i16 gunX[4], gunY[4];
	u8 gunOn[4];
	i16 gunLagH, gunLagV;
	// An XE-1AP's stick across and down and its throttle, 0 to 255 (128 in the middle).
	u8 xeAxis[2][3];
	u8 justifierGun, justifierLines;

	// For the tools: called before each of the 68000's instructions (with its PC and a mix of its state).
	void (*trace)(u32 pc, u32 extra);
	void (*psgSample)(double sample);
	void (*opn2Sample)(double left, double right);
	void (*megasdSample)(double left, double right);  // MD+ audio, at 44100 Hz
};

extern struct Md md;

static inline bool mdGun(int device) {
	return device == MD_PAD_MENACER || device == MD_PAD_JUSTIFIER;
}

// md.c
bool mdLoad(const u8* rom, size_t size, const char* name, int region);  // region: MD_* or -1 to pick
// A System C or C2 board's program (c2Load, which goes on from here), with its crystal's Hz (0: the console's).
bool mdLoadC2(const u8* rom, size_t size, double crystal);
u32 mdCpuDivider(void);  // the crystal's clocks in one of the 68000's
void mdSetPads(int first, int second);
// A Mega CD backup RAM cartridge (512 KiB) in the slot of discs loaded from now on, and its memory (NULL
// if there is none) for a frontend to keep in a file. Not in ares.
void mdSetRamCart(bool on);
// The 68000 at quarters (1 to 16) of its clock from now on, for the game running (see cpuClock).
void mdSetCpuClock(int quarters);
u8* mdRamCart(size_t* size);
// The game loaded, under a lock-on cartridge: its 2 MiB at $000000, the game's ROM (2 MiB or less,
// repeated) at $200000, and its second ROM (256 KiB, optional) at $300000 while $a130f1 bit 0 is set.
// Not in ares. False (and the game alone) if the game is too big or on a board of its own.
bool mdLockOn(const u8* top, size_t topSize, const u8* chip, size_t chipSize);
// An Action Replay (its 32 KiB ROM) plugged in on top of the game loaded, and its switch: the codes
// entered in its menu are in the game while it is on. Not in ares.
bool mdActionReplay(const u8* rom, size_t size);
void mdActionReplaySwitch(bool on);
// A different device (MD_PAD_*) plugged into a port of the game running now.
void mdPlug(int port, int device);
// What a game keeps when the power is off: the cartridge's save RAM or EEPROM, and a Mega CD's backup RAM
// (8 KiB). NULL (and a size of 0) if there is none. A frontend copies a save file into it after loading
// the game, and writes it out before unloading it.
u8* mdSaveMemory(size_t* size);
u8* mdBackupRam(size_t* size);
// A save state of the game running now (with its Mega CD or 32X), taken between frames, and loaded into
// the same game, with the same parts plugged in, in this build. Load is false if the state isn't one.
size_t mdStateSize(void);
void mdStateSave(u8* state);
// Whether play goes on from a save exactly as from loading it (run-ahead and netplay need it; true unless
// the frontend says a save is an ordinary one). Where the recompilers' runs end depends on which blocks
// are linked, so a load and such a save both put the links as for code compiled afresh (the code itself
// stays: only the RAM's goes at a load, and all of it if the state maps the cartridge otherwise).
extern bool mdSavesReplay;
bool mdStateLoad(const u8* state, size_t size);
// A copy of the TMSS boot ROM (2 KiB) for games loaded from now on. NULL: none (it reads as all ones).
void mdSetTmssRom(const u8* rom);
// Whether the console is one with the TMSS (it starts in the boot ROM, which shows the licence and
// unlocks the VDP), for games loaded from now on.
void mdSetTmss(bool on);
// A Mega CD with its BIOS (128 KiB) and the disc in it, which is closed when another game is loaded.
// A 32X game, with the 32X's three ROMs: the 68000's vectors (256 bytes) and the two SH-2s' (2048, 1024).
bool mdLoad32x(const u8* rom, size_t size, const char* name, const u8* vectors, const u8* master, const u8* slave, int region);
bool mdLoadCd(const u8* bios, size_t size, struct CompactDisc* disc, int region);
// The same with a 32X on the console (its three boot ROMs as mdLoad32x takes them), for the discs that use both.
bool mdLoadCd32x(const u8* bios, size_t size, struct CompactDisc* disc, int region, const u8* vectors, const u8* master, const u8* slave);
bool mdDiscWants32x(struct CompactDisc* disc);  // whether a disc is one of those
// A cartridge that starts, with a Mega CD attached as well ("mode 1": the cartridge uses the CD unit).
bool mdLoadCartCd(const u8* rom, size_t size, const char* name, const u8* bios, size_t biosSize, struct CompactDisc* disc, int region);
// A cartridge with the audio tracks of an MD+ game (a MegaSD cartridge's; megasd.c). The disc is closed
// when another game is loaded.
bool mdLoadCartMdPlus(const u8* rom, size_t size, const char* name, struct CompactDisc* disc, int region);
// A copy of the SVP chip's own ROM (2 KiB): games loaded from now on use it. NULL: none, and the chip
// starts as that ROM is seen to leave it (svp.c).
void mdSetSvpRom(const u8* rom);  // MD_PAD_*: the pads games loaded from now on find plugged in
void mdUnload(void);
void mdSetPico(int mode);  // whether a game is a Pico one: 0 by its header, 1 always, 2 never
void mdSetPicoKeyboard(int mode);  // whether a Pico game has the Keyboard Pico: 0 if it's made for it, 1 always, 2 never
void mdPower(bool reset);
// Runs to the end of the instruction a frame ended in (or returns at once with a frame that ended in
// the same instruction as the one before): md.shown is the frame.
void mdRunFrame(void);
void mdCpuWait(u32 clocks);
u16 mdBusRead(unsigned upper, unsigned lower, u32 address, u16 data);
void mdBusWrite(unsigned upper, unsigned lower, u32 address, u16 data);
// The bus without the wait for the refresh, which the Z80 takes in its own steps: Begin gives the
// clocks to wait (0: none, and no End).
int mdBusRefreshBegin(u32 address);
void mdBusRefreshEnd(u32 address);
u16 mdBusAccessRead(unsigned upper, unsigned lower, u32 address, u16 data);
void mdBusAccessWrite(unsigned upper, unsigned lower, u32 address, u16 data);
u16 mdCartStandardRead(unsigned upper, unsigned lower, u32 address, u16 data);  // the cartridge under a 32X
void mdCartStandardWrite(unsigned upper, unsigned lower, u32 address, u16 data);
void mdCartHblank(bool line);
void mdCartVblank(bool line);
u32 mdColor(u32 index);  // a dot of the picture as 0x00rrggbb
// Balanced and Fast: whether lines may be drawn as compact rows, the frontend showing no side borders. A
// compact row holds its line's pixels (320 or 256) from its first dot, and its last dot is MD_COMPACT
// plus how many: no colour is that high.
extern bool mdSparseDots;

// Balanced and Fast: what the picture may show beyond the console (the frontend's options). Sprites past a
// line's limit (16 or 20, and 256 or 320 pixels' worth) drawn; in the two-column vertical scroll each
// column's second tile scrolled halfway to the next column's, for smoother slopes; and layers left out
// (bits: MD_HIDE_*), for looking at a picture's parts.
enum { MD_HIDE_A = 1, MD_HIDE_B = 2, MD_HIDE_SPRITES = 4, MD_HIDE_WINDOW = 8 };
struct MdEnhance {
	bool allSprites, tileVscroll;
	u8 hidden;
};
extern struct MdEnhance mdEnhance;
// Balanced and Fast: this frame's picture isn't wanted (frameskip): its lines aren't drawn, but their sprites
// are still looked through for the collision and overflow flags a game reads.
extern bool mdSkipPicture;
// The 68000's page table for Balanced and Fast emptied (the mode changed): made again as needed.
void mdPagesLost(void);
enum { MD_COMPACT = 0x10000 };

static inline void mdCpuRaise(unsigned interrupt) {
	md.cpu.state.interruptPending |= 1u << interrupt;
}

static inline bool mdCpuLower(unsigned interrupt) {
	if (!(md.cpu.state.interruptPending >> interrupt & 1)) {
		return false;
	}
	md.cpu.state.interruptPending &= ~(1u << interrupt);
	return true;
}

// megasd.c
u16 mdMegasdRead(u32 address, u16 data);
bool mdMegasdWrite(unsigned upper, unsigned lower, u32 address, u16 data);
void mdMegasdSample(void);
void mdMegasdPower(void);

// svp.c
extern u64 mdSvpUntil;  // the 68000's clock when the rest last caught up with it: how far the chip is to be run
void mdSvpSync(void);
void mdSvpPower(void);
u32 mdSvpBootClocks(void);
u16 mdSvpRead(u32 address, u16 data);
void mdSvpWrite(unsigned upper, unsigned lower, u32 address, u16 data);
u16 mdSvpReadIO(u32 address, u16 data);
void mdSvpWriteIO(u32 address, u16 data);
void mdSvpHblank(bool line);

// apu.c
void mdApuRun(void);
void mdApuPower(bool reset);
// After a state is loaded: the Z80 checked (z80Loaded).
void mdApuLoaded(void);
void mdApuSetRES(unsigned line);
u8 mdApuRead(u16 address);  // for the 68000, which holds the Z80's bus
void mdApuWrite(u16 address, u8 data);

static inline bool mdApuBusGrantedCPU(void) {
	return md.apu.resLine & md.apu.busreqLatch;
}

static inline bool mdApuBusOwnerCPU(void) {
	return md.apu.resLine & md.apu.busreqLine;
}

// vdp.c
void mdDrawLine(const struct MdLine* l, const u16* vram, const u16* vsram, const u16* cram);
void mdDrawLineLive(const struct MdLine* l);
void mdVdpRun(void);
void mdVdpSync(void);
bool mdVdpIrqNear(void);
u32 mdVdpIrqHeld(void);
u64 mdVdpStatusUntil(u16 status);
void mdVdpPower(bool reset);
void mdPsgRunTo(u64 until);
// The same PSG sample given count times (in place of md.psgSample's, where it is set as well).
extern void (*mdPsgRepeat)(double sample, u32 count);
void mdVdpLoaded(void);
void mdVdpUnsettle(void);
void mdVdpLineBusy(u64 busy[5], bool loaded);
// vdpthread.c
struct MdLine* mdLineNext(bool threaded);
void mdLineSubmit(struct MdLine* l);
void mdRenderVram(u32 address, u16 data);
void mdRenderVsram(u32 address, u16 data);
void mdRenderCram(u32 address, u16 data);
void mdRenderFence(void);
void mdRenderSync(void);
void mdRenderStop(void);
void mdRenderThreads(bool on);
bool mdRenderJob(void (*run)(void*), void* arg);
void mdRenderJobDone(void);
// Called on the drawing thread after each line (or CRAM dot) it draws, where set.
extern void (*mdLineDrawn)(const struct MdLine* l);
extern bool mdRenderThreaded;  // a thread is drawing
extern bool mdSoundThreaded;   // a thread makes the FM and the PSG (Fast's drawing one, or one of its own)
void mdRenderSoundStart(void);
// Balanced and Fast: the FM sound made on a thread (Fast's sound or drawing one, Balanced's own sound
// one): the main thread runs only the YM2612's timers (all its status shows) and gives the thread its
// writes and its samples to make, in order. A fence makes md.opn2.chip whole again. The same samples
// either way. (Not while a log is taking the chips' writes: soundWrite.)
static inline bool mdRenderFm(void) {
	return mdSoundThreaded && arq_genMode != MODE_EXACT && !soundWrite;
}
void mdRenderFmSample(void);
void mdRenderFmWrite(u16 address, u8 data);
void mdRenderFmPower(void);
// The PSG made there too, but with the test register's volume override.
static inline bool mdRenderPsg(void) {
	return mdRenderFm() && !md.vdp.psg.test.volumeOverride;
}
void mdRenderPsgRun(u32 steps);
void mdRenderPsgWrite(u8 data);
void mdPsgSteps(struct Sn76489* chip, u32 steps, bool override);
void mdOpn2RunTo(u64 until);
void mdOpn2Write(u16 address, u8 data);  // a write to the YM2612 at 0-3 (after mdOpn2RunTo)
void mdApuRunFast(void);
extern u64 mdSoundDue;
void mdCatchNow(void);
void mdRomChanged(void);                // by a cheat: nothing compiled from the cartridge is kept
void mdRamPoke(u32 address, u16 word);  // by a cheat
void mdClocksReduced(u64 reduce);
u16 mdVdpRead(unsigned upper, unsigned lower, u32 address, u16 data);
void mdVdpWrite(unsigned upper, unsigned lower, u32 address, u16 data);
void mdVdpIrqAcknowledge(unsigned level);
bool mdVdpRefreshing(u64 at);
u64 mdVdpRefreshUntil(u64 at);
// The data port in the steps the Z80 takes them in (it can stop while it waits).
void mdVdpReadDataBegin(void);
bool mdVdpPrefetchFull(void);
u16 mdVdpReadDataEnd(void);
void mdVdpWriteDataBegin(void);
bool mdVdpFifoFull(void);
void mdVdpWriteDataEnd(u16 data);

#endif
