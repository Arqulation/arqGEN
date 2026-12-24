/* Copyright (c) 2004-2025 ares team, Near et al
 * Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Ported from ares (ISC); see LICENSES/ISC-ares.txt. */
#ifndef ARQ_GEN_SG_H
#define ARQ_GEN_SG_H

#include "../common.h"
#include "../sn76489.h"
#include "../z80.h"
#include "../../arqulators/snd/ay8910/ay8910.h"

// Sega SG-1000, ares's (ares/sg, with its TMS9918). The Z80 drives; the VDP and the PSG each keep a
// clock and are run when the Z80's passes theirs.

enum { SG_NTSC, SG_PAL };
// The console, the computer with its keyboard, or Tsukuda Original's Othello Multivision (an SG-1000 with
// its stick and a keypad on it, 2 KiB of RAM, and a built-in game where no cartridge is in).
// Or Coleco's ColecoVision (coleco.c), the same chips put together another way.
enum { SG_SG1000, SG_SC3000, SG_OMV, SG_COLECO };
enum { SG_UP = 1 << 0, SG_DOWN = 1 << 1, SG_LEFT = 1 << 2, SG_RIGHT = 1 << 3, SG_1 = 1 << 4, SG_2 = 1 << 5 };
enum { SG_SCREEN_WIDTH = 284, SG_SCREEN_HEIGHT = 243 };
enum { SG_BOARD_LINEAR, SG_BOARD_TAIWAN_A, SG_BOARD_TAIWAN_B };

struct SgVdp {
	// Where it is in its line: 0 at the start, 1 before pixel x, 2 after the pixels, 3 at the end.
	u8 stage;
	u32 x;
	u8 vram[16384];
	struct {
		struct {
			u8 nameTableAddress, colorTableAddress, patternTableAddress;
		} io;
		u8 color;
	} background;
	struct {
		struct {
			i32 x, y;
			u8 pattern, color;
		} objects[4];
		struct {
			u8 zoom, size, attributeTableAddress, patternTableAddress;
			u8 overflowIndex, overflow, collision;
		} io;
		u8 color;
	} sprite;
	struct {
		struct {
			u8 displayEnable, externalSync, colorBackground, colorForeground;
		} io;
		i32 output;  // the line being drawn, as an offset into the canvas (-1: none yet)
	} dac;
	struct {
		u8 enable, pending;
	} irqFrame;
	struct {
		u16 vcounter;
		u8 hcounter, controlLatch;
		u16 controlValue;
		u8 vramLatch, videoMode, vramMode;
	} io;
};

struct Sg {
	u8 region, model;
	double colorburst;
	// The Z80's clock in quarters of the console's (4, or 0 before it is set: as the console has it; 1 to
	// 16 for 25% to 400%), a speed-up or slow-down that isn't in ares.
	u8 cpuClock;

	struct Thread cpuThread, vdpThread, psgThread;
	struct Thread tapeThread;  // the SC-3000's tape, at its own rate
	// Every part that keeps time, at its place in ares's scheduler (NULL where there is none).
	struct Thread* threads[4];
	// The clock past which the VDP, left behind the Z80 while nothing could see it, has to be run (vdp.c).
	u64 vdpHorizon;

	struct Z80 z80;
	u8 ram[2048];  // 1 KiB on the SG-1000, 2 on the SC-3000
	bool nmiLine, irqLine;

	struct SgVdp vdp;
	struct {
		struct Sn76489 chip;
		double volume[16];
	} psg;

	struct {
		u8* rom;
		u32 romSize, romMask;
		u8 board;
		u8* ram;
		u32 ramSize, ramMask, ramEnd;
		bool oekaki;  // the Terebi Oekaki's: its tablet read through the cartridge (not in ares)
		u8 axis;      // the tablet's axis picked to read: 0 Y, 1 X
	} cart;
	// The Terebi Oekaki's pen, set by the frontend: where it is in the picture's pixels, and pressed on the
	// tablet (which senses it only then).
	struct {
		i16 x, y;
		bool down;
	} pen;

	struct {
		u8 yHold, upLatch, downLatch, xHold, leftLatch, rightLatch;
	} pad[2];
	// What each pad holds down (SG_* bits), set by the frontend.
	u8 pads[2];
	// The SC-3000's keyboard: the keys held in each of its seven rows, a bit for each of twelve columns
	// (see sgKeyName), set by the frontend.
	u16 keys[7];
	// The SC-3000's 8255: how its ports are set, what was written to them, and the keyboard row picked.
	struct {
		u8 portCLowerInput, portBInput, groupBMode, portCHigherInput, portAInput, groupAMode;
		u8 portA, portB, portC;
		u8 inputSelect;
	} ppi;
	// The SC-3000's tape: whether each of its samples is high, how many there are and which plays next,
	// and whether it is playing.
	struct {
		u8* high;
		u32 length, position, frequency;
		bool playing, output;
	} tape;

	// The picture, 284 by 243, each dot one of the TMS9918's sixteen colours (see sgColor).
	u32* canvas;
	u32* picture;
	u32 drawnFirst, drawnLast;  // the rows of canvas drawn on since the frame began (none: first > last)
	bool frame;

	void (*psgSample)(double sample);
};

extern struct Sg sg;

bool sgLoad(const u8* rom, size_t size, int region);
// The machine games loaded from now on run on (SG_SG1000 or SG_SC3000).
void sgSetModel(int model);
// A save state of the game running now, taken between frames, and loaded into the same game in this build
// (false if it isn't one).
size_t sgStateSize(void);
void sgStateSave(u8* state);
bool sgStateLoad(const u8* state, size_t size);
// A tape in the SC-3000's deck for games loaded from now on, as ares's mia reads one: a .bit file (bits
// as the characters 0 and 1, and gaps as spaces) or a .wav file. False if it isn't one; NULL: no tape.
bool sgSetTape(const u8* data, size_t size, bool wav);
// The deck's buttons: playing or stopped, and back to the start.
void sgTapePlay(bool playing);
void sgTapeRewind(void);
// A tape put in the deck now, stopped at its start (and for games loaded from now on), as sgSetTape reads one.
bool sgTapeInsert(const u8* data, size_t size, bool wav);
// Recording: the cassette line (the 8255's port C bit 4) taken 44100 times a second while it's on, kept as
// samples high (1) or low (0) until the next recording starts; at most half an hour of them.
void sgTapeRecord(bool on);
const u8* sgTapeRecorded(u32* count);
// The SC-3000 key at a row and column of its keyboard, by ares's names for them ("" where there is none).
// The Z80 at quarters (1 to 16) of its clock from now on, for the game running (see cpuClock).
void sgSetCpuClock(int quarters);
const char* sgKeyName(unsigned row, unsigned column);
void sgUnload(void);
void sgPower(void);
// Runs to the end of the instruction the frame ended in: sg.picture is it.
void sgRunFrame(void);
u32 sgColor(u32 index);  // 0x00rrggbb

// The Othello Multivision's keypad (SG_KEY_* bits), set by the frontend: 1 to 8, 9 (#), 0 (*), and A to H.
enum {
	SG_KEY_1 = 1 << 0, SG_KEY_2 = 1 << 1, SG_KEY_3 = 1 << 2, SG_KEY_4 = 1 << 3, SG_KEY_5 = 1 << 4, SG_KEY_6 = 1 << 5,
	SG_KEY_7 = 1 << 6, SG_KEY_8 = 1 << 7, SG_KEY_9 = 1 << 8, SG_KEY_0 = 1 << 9, SG_KEY_A = 1 << 10, SG_KEY_B = 1 << 11,
	SG_KEY_C = 1 << 12, SG_KEY_D = 1 << 13, SG_KEY_E = 1 << 14, SG_KEY_F = 1 << 15, SG_KEY_G = 1 << 16, SG_KEY_H = 1 << 17,
};
extern u32 sgKeypad;

// sf7000.c: the SF-7000 disk unit under the SC-3000 (not in ares).
struct Sf7000Fdc {
	u8 phase;
	u8 command[9], commandAt;
	u8 result[7], resultLength, resultAt;
	u8 cylinder;              // where the head is
	u8 c, h, r, n, eot;       // the sector the command is at, and the track's last it may go to
	u32 at, left;             // where in the disk the next byte is, and how many are left of the sector
	u8 format[4];             // the sector ID being given while a track is formatted
	bool seekPending;
	u8 seekStatus;
	bool ending;              // the last sector moved, waiting for the terminal count until endAt (cycles)
	u64 endAt;
};
struct Sf7000 {
	u8 ram[65536];
	u8 portA, portB, portC, ppiControl, ppiOutputs;  // the 8255's (ppiOutputs: a mode has been set)
	u64 cycles;               // the Z80's, for where the disk is in its turn
	struct Sf7000Fdc fdc;
};
extern struct Sf7000 sf7000;
extern bool sf7000On;
// The SF-7000's IPL ROM, for SC-3000 games loaded from now on: their data is then the disk in its drive
// (.sf7: 40 tracks of 16 sectors of 256 bytes, in order). NULL: none.
void sgSetSf7000(const u8* rom, size_t size);
// The disk in the SF-7000's drive and its size, as it is now (written to by the computer); NULL if none.
u8* sgDisk(size_t* size);
bool sf7000Wanted(void);
void sf7000Insert(const u8* image, size_t size);
void sf7000Unload(void);
void sf7000Power(void);
u8 sf7000Read(u16 address);
void sf7000Write(u16 address, u8 data);
u8 sf7000In(u16 address);
void sf7000Out(u16 address, u8 data);
size_t sf7000StateSize(void);
void sf7000StateSave(u8* state);
void sf7000StateLoad(const u8* state);

// coleco.c: the ColecoVision, with a Super Game Module in it.
enum { COLECO_LINEAR, COLECO_MEGACART, COLECO_XIN1, COLECO_ACTIVISION, COLECO_FLASH };
struct Coleco {
	u8 board;
	u8 stick;            // the controllers read their stick (1) or their keypad (0)
	u8 nmiLevel;         // the VDP's interrupt line as it was
	u8 ramOn, biosOff;   // the module's RAM at $2000-$7fff, and in the BIOS's place
	u8 ayUsed;
	u16 bank, banks;
	u8 slots[4];         // the flash cartridge's 8 KiB banks,
	u8 flashHigh;        // its writes' top address line,
	u8 flashStep;        // and how far into a command they are
	struct Ay8910 ay;
	// Each port's spinner (colecoSpin): samples until its next notch, and how long the last one's pulse and
	// interrupt still last.
	u16 spinWait[2];
	u8 spinPulse[2], spinIrq[2], spinBack[2];
	u8 ram[32768];
};
extern struct Coleco coleco;
// The keys each controller's keypad holds down, set by the frontend: bit n for 0 to 9, 10 for * and 11 for #.
// (sg.pads has its stick, SG_1 its left button and SG_2 its right.) Bits 12 and 13 are a Super Action
// Controller's purple and blue buttons.
extern u16 colecoKeys[2];
// What each port has, set by the frontend: a wheel is the driving module, its pedal SG_1. The roller sits
// between both ports and two hand controllers. colecoSpin is how fast each port's spinner turns, in notches a
// second, right and down positive: a Super Action Controller's, the wheel, or the roller's x and y.
enum { COLECO_HAND, COLECO_SUPER_ACTION, COLECO_WHEEL, COLECO_ROLLER };
extern u8 colecoDevice[2];
extern i16 colecoSpin[2];
int colecoGameDevice(void);  // the one the game in the console was made for
void colecoTick(void);       // once for each of the SN76489's samples
// The console holds the Z80 a clock longer at each opcode fetch, and while the SN76489 takes a byte (its READY
// line). ares does neither: off, for comparing with it.
extern bool colecoWaits;
enum { COLECO_PSG_WAIT = 32 };
// The ColecoVision's BIOS (8 KiB), for games loaded from now on; it doesn't run without.
void sgSetColecoBios(const u8* rom, size_t size);
bool colecoBiosSet(void);
void colecoInsert(size_t size, const u8 sha256[32]);
void colecoPower(void);
void colecoLoaded(void);
// A board that isn't told by the cartridge (colecoInsert), and the EEPROM on it (m24c.h).
void colecoBoard(int board, int eeprom, size_t size);
// What the cartridge keeps with the power off: its EEPROM, or the flash it's made of. NULL if it keeps nothing.
u8* colecoSave(size_t* size);
u32 colecoStateSize(void);
u8* colecoStateSave(u8* to);
void colecoStateLoad(const u8* from);
u8 colecoRead(u16 address);
void colecoWrite(u16 address, u8 data);
u8 colecoIn(u16 address);
void colecoOut(u16 address, u8 data);
void colecoVdpLine(bool line);
double colecoAySample(void);

// adam.c: Coleco's Adam, a ColecoVision as a computer.
enum { ADAM_KEY_ROWS = 13 };
extern bool adamOn;
extern u16 adamKeys[ADAM_KEY_ROWS];  // the keys held in each row of its keyboard, set by the frontend: bit n for column n
// One of its nine ROM chips, told by its CRC-32 (false if it's none of them), for games loaded from now on; it
// needs them all, and the ColecoVision's BIOS.
bool adamRom(const u8* data, size_t size);
bool adamRomsSet(void);
bool adamMedia(size_t size);         // whether something of this size is a data pack (256 KiB) or a disk (160 KiB, or 320 with that drive's ROM)
void sgSetAdam(bool on);             // ColecoVision games loaded from now on are those
void adamInsert(const u8* data, size_t size);
void adamUnload(void);
u8* adamSaved(size_t* size);         // the tape or disk as the computer has written it, or NULL
struct Thread* adamPower(void);
void adamRun(void);
u8 adamRead(u16 address);
void adamWrite(u16 address, u8 data);
bool adamIn(u16 address, u8* data);
bool adamOut(u16 address, u8 data);
u32 adamStateSize(void);
void adamStateSave(u8* to);
void adamStateLoad(const u8* from);
u8 colecoBiosRead(u16 address);

// vdp.c
void sgVdpRun(void);
void sgVdpPower(void);
void sgVdpLoaded(void);
u8 sgVdpStatus(void);
u8 sgVdpDataRead(void);
void sgVdpDataWrite(u8 data);
void sgVdpControl(u8 data);

#endif
