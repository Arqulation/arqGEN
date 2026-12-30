/* Copyright (c) 2004-2025 ares team, Near et al
 * Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Ported from ares (ISC); see LICENSES/ISC-ares.txt. */
#ifndef ARQ_GEN_MS_H
#define ARQ_GEN_MS_H

#include "../common.h"
#include "../sn76489.h"
#include "../z80.h"
#include "opll.h"

// Sega Master System and Game Gear, ares's (ares/ms).

enum { MS_MARK_III, MS_MASTER_SYSTEM_I, MS_MASTER_SYSTEM_II, MS_GAME_GEAR };
enum { MS_NTSC_J, MS_NTSC_U, MS_PAL };
enum {
	MS_BOARD_NONE, MS_BOARD_SEGA, MS_BOARD_CODEMASTERS, MS_BOARD_KOREA, MS_BOARD_ZEMINA, MS_BOARD_ZEMINA_NEMESIS,
	MS_BOARD_JANGGUN, MS_BOARD_HICOM, MS_BOARD_PAK4, MS_BOARD_HAP2000, MS_BOARD_K188IN1,
};
// A controller's buttons, and the console's (Pause on a Master System, Start on a Game Gear).
enum { MS_UP = 1, MS_DOWN = 2, MS_LEFT = 4, MS_RIGHT = 8, MS_1 = 16, MS_2 = 32, MS_PAUSE = 64, MS_START = 64, MS_RESET = 128 };
// A Mega Drive pad's other buttons (its B is 1), the paddle's and the Light Phaser's (1), and the
// mouse's (left 1, right 2).
enum { MS_A = 1 << 8, MS_C = 1 << 9, MS_X = 1 << 10, MS_Y = 1 << 11, MS_Z = 1 << 12, MS_MODE = 1 << 13, MS_MD_START = 1 << 14, MS_MIDDLE = 1 << 15 };
// What is plugged into a controller port (ares/ms/controller).
enum {
	MS_DEVICE_NONE, MS_DEVICE_GAMEPAD, MS_DEVICE_LIGHT_PHASER, MS_DEVICE_PADDLE, MS_DEVICE_SPORTS_PAD,
	MS_DEVICE_MD_CONTROL_PAD, MS_DEVICE_MD_FIGHTING_PAD, MS_DEVICE_MOUSE,
	MS_DEVICE_MASTER_TAP,  // a homebrew adapter for four pads (not in ares)
	MS_DEVICE_GRAPHIC_BOARD,  // Sega's drawing tablet (not in ares): the pen where gunX and gunY say, on it when gunOn
};
// The Graphic Board's pen pressed down (its two buttons are MS_1 and MS_2).
enum { MS_PEN = MS_MIDDLE };
enum { MS_SCREEN_WIDTH = 284, MS_SCREEN_HEIGHT_NTSC = 243, MS_SCREEN_HEIGHT_PAL = 288 };

// A pad's or the Game Gear's D-pad: opposite directions held together give the one pressed last.
struct MsDpad {
	u8 yHold, upLatch, downLatch, xHold, leftLatch, rightLatch;
};

struct MsCart {
	u8 board;
	u8* rom;
	u32 romSize, romMask;
	u8* ram;
	u32 ramSize, ramMask;
	// Sega: $fffc's bits, and the banks.
	u8 romBankUpper, romBankShift, ramBank2, ramEnableBank2, ramEnableBank3, romWriteEnable;
	// The banks, each board's own way (Sega: 0-2; Codemasters: 0-2; Korea, Hicom, Hap2000: 0; Zemina: 0-3
	// and fixed 4-5; Janggun: 0-5; pak4: 0-2 with its registers in reg).
	u8 romBank[6], reg[4], ramEnable;
	u16 bank16;  // K188in1's
};

struct MsVdp {
	u8 vram[0x4000];
	u16 cram[32];  // Master System: 6 bits; Game Gear: 12
	u8 revision;   // 1: 315-5124 (SMS1); 2: 315-5246 (SMS2, Game Gear)
	struct {
		u8 code;
		u16 address;
		u8 displayEnable, videoMode;
		u32 vcounter, hcounter;
		u16 ccounter;  // the C-sync counter
	} io;
	struct {
		u8 control;
		u32 hcounter;
		u8 vram, cram;
	} latch;
	struct {
		struct {
			u8 enable, pending, counter, coincidence;
		} line;
		struct {
			u8 enable, pending;
		} frame;
	} irq;
	struct {
		struct {
			u8 hscrollLock, vscrollLock, nameTableAddress, colorTableAddress, patternTableAddress, hscroll, vscroll;
		} io;
		struct {
			u8 hscroll, vscroll;
		} latch;
		struct {
			u8 color, palette, priority;
		} output;
	} background;
	struct {
		struct {
			i16 x, y;
			u8 pattern, color;
		} objects[8];
		struct {
			u8 zoom, size, shift, attributeTableAddress, patternTableAddress, overflowIndex, overflow, collision;
		} io;
		struct {
			u8 color;
		} output;
	} sprite;
	struct {
		struct {
			u8 externalSync, leftClip, backdropColor;
		} io;
		u32* output;
	} dac;
	// Where its line is: the clock of 684 it does next, whether the line draws, and whether the line
	// before still has its end to do (ares's thread, stopped there).
	u32 position;
	u8 drawing, ended, y;
};

struct Ms {
	u8 model, region;
	bool gameGearMs;  // a Master System game on a Game Gear
	bool hasOpll;     // the FM unit, in Japanese consoles
	double colorburst;
	// The Z80's clock in quarters of the console's (4, or 0 before it is set: as the console has it; 1 to
	// 16 for 25% to 400%), a speed-up or slow-down that isn't in ares.
	u8 cpuClock;

	struct Thread cpuThread, vdpThread, psgThread, opllThread;
	struct Thread deviceThread[2];  // a paddle's, Sports Pad's, six-button pad's or mouse's own clock
	// Every part that keeps time, at its place in ares's scheduler (NULL where there is none).
	struct Thread* threads[6];
	// The clock past which the VDP, left behind the CPU while nothing could see it, has to be run (vdp.c).
	u64 vdpHorizon;
	struct Z80 z80;
	u8 ram[0x2000];
	struct {
		u8 nmiLine, irqLine;
	} state;
	struct {
		u8 ioEnable, biosEnable, ramEnable, cardEnable, cartridgeEnable, expansionEnable, mdr, pullup, pulldown;
	} bus;
	// The Game Gear's serial port. unknown is port $05's bits 3-5: an NMI as a byte comes in, and
	// the serial transmitter and receiver on PC4 and PC5 in place of the parallel lines.
	struct {
		u8 parallelData, dataDirection, nmiEnable, transmitData, receiveData, transmitFull, receiveFull, framingError, unknown, baudRate;
	} sio;
	// On the Gear-to-Gear cable (not in ares): the time this console has run since the frame began
	// (THREAD_SECOND a second, the same for both), when the byte it sends has gone out, and the bytes
	// on their way to it, each due as its last bit arrives.
	struct {
		u64 time, sentAt;
		u64 due[4];
		u8 byte[4];
		u8 coming;
	} link;
	struct {
		u8* rom;
		u32 mask;
		u8 romBank[3];
	} bios;
	struct MsCart cart;
	struct MsVdp vdp;
	struct {
		struct Sn76489 chip;
		u8 mute, enable;
		double volume[16];
	} psg;
	struct {
		struct Opll chip;  // the YM2413, Arqulators' (snd/opll)
		u8 mute, spare[7];
	} opll;
	struct {
		u8 trDirection, thDirection, trLevel, thLevel;
		struct MsDpad dpad;
	} port[2];
	// The console's own controls as last read (ares's nodes' values), and the Game Gear's D-pad.
	struct {
		u8 pause, reset, start;
		struct MsDpad dpad;
	} controls;

	// What is held now: each controller's buttons, and the console's (on a Game Gear, Start: its other
	// buttons are pad[0]'s). The frontend sets them before each frame, with the paddle's position, the Sports
	// Pad's speed and the mouse's movement since it was last read (-32768 to 32767; right and down are
	// positive, as is a paddle turned clockwise).
	u32 pad[2];
	u8 console;
	i32 axisX[2], axisY[2];
	// Where a Light Phaser points: a pixel of the picture (x 0-255, y from its first line), when gunOn.
	// Without it the phaser sees no light, as ares's does.
	i16 gunX[2], gunY[2];
	u8 gunOn[2], gunLatched[2];
	// The pads in a Master Tap, which reads the one its count (moved on by each fall of TH) is at.
	u32 tapPad[2][4];
	// The 3-D glasses' shutters as last set ($fff8-$fffb, bit 0: which eye is open), with bit 7 once a
	// game has set them. For the frontend; nothing else reads it.
	u8 glasses;
	// The devices in the ports (MS_DEVICE_*) and what each keeps.
	struct {
		u8 type;
		u8 th, tr, tl, select, counter, index, secondNibble, value;
		u8 status[10];
		u32 timeout;
		struct MsDpad dpad;
	} device[2];
	// The picture: 284 wide, 243 or 288 lines, each pixel a colour (6 bits on a Master System, 12 on a
	// Game Gear). picture is the frame last finished, canvas the one being drawn.
	u32 screens[2][MS_SCREEN_WIDTH * MS_SCREEN_HEIGHT_PAL];
	u32* canvas;
	u32* picture;
	u32 drawnFirst, drawnLast;  // the rows of canvas drawn on since the frame began (none: first > last)
	bool frame;
	// The sound chips' samples as they are made: the PSG's (one value on a Master System, left and
	// right on a Game Gear) at colorburst / 16 Hz, and the FM unit's at colorburst / 72 Hz.
	void (*psgSample)(double left, double right);
	void (*psgRepeat)(double left, double right, u32 count);  // (else psgSample count times)
	void (*opllSample)(double sample);
};

// The consoles: player 1's, and player 2's Game Gear on the Gear-to-Gear cable (not in ares). ms is the
// one running now, which is player 1's but while player 2's runs; everything here works on it.
extern struct Ms msConsoles[2];
extern struct Ms* msNow;
#define ms (*msNow)

// Whether the two Game Gears are on the cable: msLinkStart, once both games are loaded (msNow set to
// each in turn for msLoad), puts player 2's half a frame on from player 1's, as the two consoles would
// never be in step, and joins them; msLinkStop takes player 2's away and unloads it.
extern bool msLinked;
void msLinkStart(void);
void msLinkStop(void);
// Both consoles restarted, player 2's half a frame on again.
void msLinkPower(void);
// The cable to a Game Gear on another device instead (Link Mode Separate, Arqulators' common/cable.h,
// in ticks of 1 << 31 a second), or NULL: msCableFrameEnd after each of its frames. msLinkPort: the
// port is on a cable, either way.
struct ArqCable;
extern bool msLinkPort;
void msCableSet(const struct ArqCable* cable);
u64 msCableLookahead(void);
u64 msCableInterval(void);
// The sound made since an interval's start is made again: false marks the start, true goes back to it.
extern void (*msSoundAgain)(bool back);
void msCableFrameEnd(void);
// Player 1's frame, with player 2's console running alongside it: player 2's picture is its last
// finished, as it is half a frame on.
void msLinkRunFrame(void);

// What mia knows of a game by its SHA-256: the regions it runs on (bits 1 << MS_NTSC_J ...), its
// board, save RAM and controllers.
struct MsGame {
	u8 regions, board;
	u32 ram;
	bool paddle, sportsPad, msMode;  // msMode: run on a Game Gear in its Master System mode
	bool graphicBoard;  // Sega's drawing software, for the Graphic Board
};
void msIdentify(const u8* rom, size_t size, bool gameGear, bool smsExtension, struct MsGame* game);
// The region ares's frontend picks by default: NTSC-U when the game runs there, else the first of
// NTSC-J, NTSC-U and PAL it lists.
int msRegion(u8 regions);

// model and region as above; rom is copied. save: the save RAM's contents, or NULL for new (0xff).
bool msLoad(int model, int region, const u8* rom, size_t size, const struct MsGame* game, const u8* save, size_t saveSize);
void msUnload(void);
void msPower(void);
// The devices plugged into the two controller ports (MS_DEVICE_*), for games loaded from now on.
void msSetDevices(int first, int second);
// A different device (MS_DEVICE_*) plugged into a port of the game running now.
void msPlug(int port, int device);
// The Z80 at quarters (1 to 16) of its clock from now on, for the game running (see cpuClock).
void msSetCpuClock(int quarters);
// A save state of the game running now, taken between frames, and loaded into the same game with the same
// devices in this build (false if it isn't one). On the cable, both consoles'.
size_t msStateSize(void);
void msStateSave(u8* state);
bool msStateLoad(const u8* state, size_t size);
// The cartridge's save RAM (NULL and 0 if it has none), to be written out before unloading.
u8* msSaveMemory(size_t* size);
// A copy of the console's BIOS for games loaded from now on (NULL: none, the cartridge runs at once).
void msSetBios(const u8* rom, size_t size);
// Set by the frontend when it shows a Game Gear game's own screen and no more (160 by 144 of the 256 by
// 192 the VDP makes): the VDP then draws only that, and the rest of the picture is left blank. Sprite
// collisions are still found on whole lines.
extern bool msScreenOnly;
// Runs to the end of the frame: ms.picture is it.
void msRunFrame(void);
int msScreenHeight(void);

// systeme.c: Sega's System E arcade board, a Z80 with two of the Master System's VDPs (the front one in
// msConsoles[0], the back in msConsoles[1]) and two PSGs. Its controls: a stick and two buttons for each
// player, a wheel and pedal (an ADC on the 8255), or a dial (a µPD4701 on it).
enum { SE_JOY, SE_WHEEL, SE_DIAL };
struct SystemE {
	struct Thread cpuThread, psgThread;
	struct Z80 z80;
	u8 ram[0x4000];
	u8 vramOut[2][0x4000];  // each VDP's bank of video RAM not in its vram now
	u8 vramIn[2];           // which bank each VDP has in its vram
	u8 bank;                // port $f7
	struct Sn76489 psg[2];
	double volume[16];
	u8 kind;
	// Set by the frontend: ports $e0 to $e2 (low where held), the DIP switches, the wheel (0x20 left to
	// 0xe0 right) and pedal (0 to 0xff), and the dial's buttons (µPD4701's: 1 middle, 2 right, 4 left).
	u8 inputs[3], dsw[2], analog[2];
	u8 ppiB, ppiC;
	struct {
		u16 count[2], start[2], latch[2];
		u8 switches, latchSwitches;
	} dial;
};
extern struct SystemE se;
extern bool msSystemE;
// A colour bit set in the pictures where it is a palette's colour 0 (0: never; for System E's mixing).
extern u32 msTransparent;
// The board's ROM laid out as MAME has it (32 KiB fixed, the banks from $10000), the opcodes an
// encrypted CPU decrypts differently laid out the same (NULL: none), the controls and the DIP switches.
bool systemELoad(const u8* rom, size_t size, const u8* decrypted, size_t decryptedSize, int kind, u8 dsw1, u8 dsw2);
void systemEUnload(void);
void systemEPower(void);
void systemELoaded(void);
void systemERunFrame(void);
void systemEDial(int axis, int delta);

// cart.c
u8 msCartRead(u16 address, u8 data);
void msCartWrite(u16 address, u8 data);
// Where the CPU reads a 1 KB page from the cartridge (address its start), when it's plain memory: its
// first byte; msPagePass when the cartridge leaves the bus alone there; NULL when a read needs msCartRead.
const u8* msCartPage(u16 address);
extern const u8 msPagePass[1];
void msCartPower(void);
// vdp.c
void msVdpLoaded(void);
void msVdpPower(void);
void msVdpRun(void);
u8 msVdpVcounterQuery(void);
u8 msVdpHcounterQuery(void);
void msVdpHcounterLatch(void);
void msVdpBeam(int* line, int* dot);  // the line and pixel being drawn
void msVdpLatchDot(int dot);          // the H counter as it is at that pixel, latched
u8 msVdpDataRead(void);
u8 msVdpStatus(void);
void msVdpDataWrite(u8 data);
void msVdpControl(u8 data);
// ms.c, for the VDP: the frame is done (the controls are read there, as ares reads them).
void msFrameEvent(void);

#endif
