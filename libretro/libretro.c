/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
#include "libretro.h"
#include "options.h"
#include "osk.h"
#include "patch.h"
#include "stickdpad.h"

#include "archive.h"
#include "compactdisc.h"
#include "md/c2.h"
#include "md/m32x.h"
#include "md/hd.h"
#include "md/mcd.h"
#include "md/md.h"
#include "ms/ms.h"
#include "ms/segacrypt.h"
#include "sg/sg.h"

#include "composite.h"
#include "crc32.h"
#include "files.h"
#include "inplace.h"
#include "linkmode.h"
#include "unpack.h"
#include "gamekind.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#if defined(__aarch64__)
#include <arm_neon.h>
#endif
#include <time.h>

// The libretro core: a game for any of the systems, its controllers, the picture as ares shows it and
// the chips' sound mixed at one rate.

static retro_environment_t environment;
static retro_video_refresh_t videoRefresh;
static retro_audio_sample_batch_t audioBatch;
static retro_input_poll_t inputPoll;
static retro_input_state_t frontendInput;

// What the frontend's players press: nothing on the first one's pad, mouse and touch screen while the keyboard on
// the screen has them.
static i16 inputState(unsigned port, unsigned device, unsigned index, unsigned id) {
	return port == 0 && device != RETRO_DEVICE_KEYBOARD && oskTakesPad() ? 0 : frontendInput(port, device, index, id);
}
static retro_log_printf_t logPrintf;

enum { SYSTEM_NONE, SYSTEM_MD, SYSTEM_MCD, SYSTEM_32X, SYSTEM_MS, SYSTEM_GG, SYSTEM_SG, SYSTEM_SC };
static int systemKind;
static bool loaded;
static struct CompactDisc* disc;
static char gamePath[4096];
// The name the game is known by for which console it's for: its path's, or in an archive its file's
static char kindPath[4096];
// A disc in a .zip or .7z, open while it plays
static struct Archive* archive;
static char archivePath[4096];  // the file it is
static bool oskWanted = true;  // the on-screen keyboard, by its option

static bool megaDrive(void) {
	return systemKind == SYSTEM_MD || systemKind == SYSTEM_MCD || systemKind == SYSTEM_32X;
}

// Why a game didn't load, in the log and on screen (Arqulators' files.h).
#define loadError(...) arqLoadError(environment, logPrintf, "arqGEN", __VA_ARGS__)

static u8* systemFile(const char* name, size_t* size) {
	return arqSystemFile(environment, name, size);
}

// The game's path with another extension, if that file is there.
static bool sibling(const char* path, const char* extension, char* out, size_t size) {
	const char* dot = strrchr(path, '.');
	size_t base = dot ? (size_t) (dot - path) : strlen(path);
	if (base + strlen(extension) + 2 > size) {
		return false;
	}
	snprintf(out, size, "%.*s.%s", (int) base, path, extension);
	FILE* f = fopen(out, "rb");
	if (f) {
		fclose(f);
	}
	return f != NULL;
}

// Options.

#define PERCENTS { { "100%", NULL }, { "0%", NULL }, { "25%", NULL }, { "50%", NULL }, { "75%", NULL }, { "125%", NULL }, { "150%", NULL }, { "200%", NULL }, { NULL, NULL } }
#define CHANNEL_PERCENTS { { "100%", NULL }, { "0%", NULL }, { "10%", NULL }, { "20%", NULL }, { "30%", NULL }, { "40%", NULL }, { "50%", NULL }, { "60%", NULL }, { "70%", NULL }, { "80%", NULL }, { "90%", NULL }, { NULL, NULL } }
#define CHANNEL(key, label, category) { key, label, NULL, "This channel's volume.", NULL, category, CHANNEL_PERCENTS, "100%" }
#define FILTER_STEPS { { "60%", NULL }, { "5%", NULL }, { "10%", NULL }, { "15%", NULL }, { "20%", NULL }, { "25%", NULL }, { "30%", NULL }, { "35%", NULL }, { "40%", NULL }, { "45%", NULL }, { "50%", NULL }, { "55%", NULL }, { "65%", NULL }, { "70%", NULL }, { "75%", NULL }, { "80%", NULL }, { "85%", NULL }, { "90%", NULL }, { "95%", NULL }, { NULL, NULL } }

static struct retro_core_option_v2_definition optionDefinitions[] = {
	{ "arq_gen_mode", "Mode", NULL,
		"Exact runs as ares does, clock for clock. Balanced runs the Mega Drive a line at a time, as Genesis "
		"Plus GX does: much faster, with its timing as close as that, its picture and sound made on threads "
		"of their own. Fast is Balanced with the Mega CD's VDP left behind the 68000 while nothing could see "
		"it, and the 32X's SH-2s run in longer turns on their recompiler's leanest path. Saved states load in any mode. (The Master System, Game Gear and SG-1000 run "
		"as Exact in every mode.)",
		NULL, "system", { { "Fast", NULL }, { "Balanced", NULL }, { "Exact", NULL }, { NULL, NULL } }, "Fast" },
	{ "arq_gen_cpu_clock", "CPU Clock", NULL,
		"The main CPU's speed (the 68000, or the Z80 of the 8-bit systems) against the console's: faster "
		"for games that slow down, slower for those that run too fast. Everything else keeps the console's "
		"time. Not as the console is: a few games depend on the CPU's speed, so set it to 100% for them.",
		NULL, "system", { { "100%", NULL }, { "25%", NULL }, { "50%", NULL }, { "75%", NULL }, { "125%", NULL }, { "150%", NULL }, { "175%", NULL }, { "200%", NULL }, { "225%", NULL }, { "250%", NULL }, { "275%", NULL }, { "300%", NULL }, { "325%", NULL }, { "350%", NULL }, { "375%", NULL }, { "400%", NULL }, { NULL, NULL } }, "100%" },
	{ "arq_gen_region", "Region", NULL,
		"The console's region: NTSC-U and NTSC-J at 60 frames a second, PAL at 50. Auto follows the game. "
		"Changing it restarts the game.",
		NULL, "system", { { "Auto", NULL }, { "NTSC-U", NULL }, { "NTSC-J", NULL }, { "PAL", NULL }, { NULL, NULL } }, "Auto" },
	{ "arq_gen_ms_model", "Master System Model", NULL,
		"The console Master System games run on. The Mark III and first Master System have the first VDP, "
		"with its quirks. Changing it restarts the game.",
		NULL, "system", { { "Master System", NULL }, { "Master System II", NULL }, { "Mark III", NULL }, { NULL, NULL } }, "Master System" },
	{ "arq_gen_sg_console", "SG-1000 Console (applies on restart)", NULL,
		"The console SG-1000 games run on: the SG-1000, or Tsukuda Original's Othello Multivision, with 2 KiB "
		"of RAM and a keypad (the keyboard's 1 to 0 and A to H). A .omv game always runs on the Multivision.",
		NULL, "system", { { "SG-1000", NULL }, { "Othello Multivision", NULL }, { NULL, NULL } }, "SG-1000" },
	{ "arq_gen_bios", "Master System and Game Gear BIOS", NULL,
		"The console's own startup from the system folder (bios_U.sms, bios_E.sms or bios_J.sms by region, "
		"bios.sms, bios.gg) before the game. Changing it restarts the game.",
		NULL, "system", { { "Off", NULL }, { "On", NULL }, { NULL, NULL } }, "Off" },
	{ "arq_gen_tmss", "Mega Drive TMSS", NULL,
		"A later Mega Drive's startup screen (bios_MD.bin from the system folder) before the game, as the "
		"consoles that check for the licence show it. Changing it restarts the game.",
		NULL, "system", { { "Off", NULL }, { "On", NULL }, { NULL, NULL } }, "Off" },
	{ "arq_gen_pico", "Sega Pico", NULL,
		"Whether a game is a Pico one: as its header says, or always (for a prototype that doesn't say so), "
		"or never. Changing it restarts the game.",
		NULL, "system", { { "Auto", NULL }, { "Always", NULL }, { "Never", NULL }, { NULL, NULL } }, "Auto" },
	{ "arq_gen_pico_keyboard", "Keyboard Pico", NULL,
		"The Pico's keyboard, typed on the frontend's keyboard: plugged in for the games made for it, or "
		"always, or never. Changing it restarts the game.",
		NULL, "system", { { "Auto", NULL }, { "On", NULL }, { "Off", NULL }, { NULL, NULL } }, "Auto" },
	{ "arq_gen_c2_refresh", "System C2 Refresh Rate (applies on restart)", NULL,
		"The arcade board's frames a second: about 61, as its games set up the picture chip, or 60 for a "
		"60 Hz screen to show without skips. At 60 Hz the games run 1.7% slower, with their sound at its own pitch.",
		NULL, "system", { { "61 Hz", NULL }, { "60 Hz", NULL }, { NULL, NULL } }, "61 Hz" },
	{ "arq_gen_tape", "SC-3000 Tape Deck", NULL,
		"The SC-3000's cassette deck: its tape is a .wav or .bit beside the cartridge with the cartridge's "
		"name, or the subsystem's. Record keeps what the computer sends to the tape, and as it stops it is "
		"written to the save folder's arqGEN/Tapes as a .wav and put in the deck, wound back. Rewind winds "
		"the tape back and stops it.",
		NULL, "media", { { "Stop", NULL }, { "Play", NULL }, { "Record", NULL }, { "Rewind", NULL }, { NULL, NULL } }, "Stop" },
	{ "arq_gen_cd_32x", "Mega CD 32X", NULL,
		"A 32X on the console with the Mega CD: for the discs made for both, or for every disc, or for none. "
		"It needs the 32X's boot ROMs in the system folder (32X_G_BIOS.BIN, 32X_M_BIOS.BIN and "
		"32X_S_BIOS.BIN). Changing it restarts the game.",
		NULL, "system", { { "Auto", NULL }, { "On", NULL }, { "Off", NULL }, { NULL, NULL } }, "Auto" },
	{ "arq_gen_32x_cpu", "32X CPU", NULL,
		"What runs the 32X's two processors in Balanced and Fast. The recompiler is the fastest. The block "
		"interpreter is what runs where a system allows no recompiler. The pure interpreter goes an instruction "
		"at a time and is the slowest, as Exact always does. The two are for finding out why a game goes wrong.",
		NULL, "system", { { "Recompiler", NULL }, { "Block Interpreter", NULL }, { "Pure Interpreter", NULL }, { NULL, NULL } }, "Recompiler" },
	{ "arq_gen_threads", "Threads", NULL,
		"Balanced and Fast make the picture and the sound on threads of their own, as the device's cores "
		"allow. Off keeps them on the main thread, for devices whose cores are busy.",
		NULL, "system_performance", { { "On", NULL }, { "Off", NULL }, { NULL, NULL } }, "On" },
	{ "arq_gen_frameskip", "Frameskip", NULL,
		"Frames whose picture isn't made, for a device too slow for a game: Auto skips one when the sound is "
		"about to run dry, a number skips that many of each few. Balanced and Fast leave a skipped frame's "
		"drawing out; Exact still draws it, leaving out only what is made from it.",
		NULL, "system_performance", { { "Off", NULL }, { "Auto", NULL }, { "1", "1 of 2" }, { "2", "2 of 3" }, { "3", "3 of 4" }, { "4", "4 of 5" }, { NULL, NULL } }, "Off" },
	{ "arq_gen_aspect", "Aspect Ratio", NULL,
		"The console's own pixel shape, 4:3 as a TV showed it, or square pixels.",
		NULL, "video", { { "Pixel shape", "Console pixels" }, { "4:3", NULL }, { "1:1", "Square pixels" }, { NULL, NULL } }, "Pixel shape" },
	{ "arq_gen_borders", "Borders", NULL,
		"The border round the picture, as a TV showed some of it: all of it, or only above and below or at "
		"the sides.",
		NULL, "video", { { "Hidden", NULL }, { "Top and bottom", NULL }, { "Sides", NULL }, { "Shown", NULL }, { NULL, NULL } }, "Hidden" },
	{ "arq_gen_hd_chip", "HD Sega CD Graphics Chip", NULL,
		"The Sega CD's graphics chip, which rotates and scales pictures, drawing them 2 to 4 times finer each "
		"way, and the lines that show them drawn as finely (the others made larger). Balanced and Fast, "
		"without the NTSC filter, borders or interlace. Takes more CPU time, and memory for 4x.",
		NULL, "video", { { "Off", NULL }, { "2x", NULL }, { "3x", NULL }, { "4x", NULL }, { NULL, NULL } }, "Off" },
	{ "arq_gen_left_bar", "Master System Left Bar", NULL,
		"The blank column many Master System games leave on the left when they scroll, hidden, or both "
		"sides cut to keep the picture centred.",
		NULL, "video", { { "Shown", NULL }, { "Left", "Hidden" }, { "Both sides", "Hidden, both sides" }, { NULL, NULL } }, "Shown" },
	{ "arq_gen_gg_extended", "Game Gear Wider Screen", NULL,
		"The Game Gear's whole picture, 256 by 192, of which its screen shows the middle.",
		NULL, "video", { { "Off", NULL }, { "On", NULL }, { NULL, NULL } }, "Off" },
	{ "arq_gen_gg_link", "Gear-to-Gear Link Mode (applies on restart)", NULL,
		"Two Game Gears on the Gear-to-Gear cable, for games two play. Together: both on every device, the second "
		"playing the same game with the frontend's second pad (two on one device, or RetroArch's netplay, which "
		"keeps them in step); the Two Game Gears subsystem gives it a game of its own, and its save is kept in the "
		"save folder's arqGEN/Player 2. Separate: one Game Gear on each device, joined through RetroArch's netplay.",
		NULL, "link", { { "Off", NULL }, { "Together", NULL }, { "Separate", NULL }, { NULL, NULL } }, "Off" },
	{ "arq_gen_gg_link_timing", "Separate Timing (applies on restart)", NULL,
		"With Link Mode Separate. Exact: both run half a frame at a time and agree on what was sent, so it comes "
		"in exactly when a real cable would bring it; the network's delay slows both, so it wants a short ping. "
		"Standard: each Game Gear runs at its own pace, and what one sends comes in when "
		"the network brings it, a frame or more late, which many games don't take. Both players should pick the same.",
		NULL, "link", { { "Exact", NULL }, { "Standard", NULL }, { NULL, NULL } }, "Exact" },
	{ "arq_gen_gg_screens", "Linked Screens", NULL,
		"The two Game Gears' screens side by side (one above the other when two wide ones don't fit), one above "
		"the other, or one alone, which is then the one heard.",
		NULL, "link", { { "Side by side", NULL }, { "Top and bottom", NULL }, { "Player 1", "Player 1 only" }, { "Player 2", "Player 2 only" }, { NULL, NULL } },
		"Side by side" },
	{ "arq_gen_interlace", "Interlace Mode 2", NULL,
		"The Mega Drive's double-resolution interlaced mode: both fields woven together, or the one drawn last.",
		NULL, "video", { { "Double field", NULL }, { "Single field", NULL }, { NULL, NULL } }, "Double field" },
	{ "arq_gen_ntsc_filter", "NTSC Filter", NULL,
		"The picture as a TV made it from the console's composite or S-Video signal: colours bleeding "
		"into each other, which some games' dithering counts on.",
		NULL, "video", { { "Off", NULL }, { "Composite", NULL }, { "S-Video", NULL }, { NULL, NULL } }, "Off" },
	{ "arq_gen_lcd_ghosting", "LCD Ghosting", NULL,
		"Each frame blended with the one before, as the Game Gear's and Nomad's slow screens showed them.",
		NULL, "video", { { "Off", NULL }, { "On", NULL }, { NULL, NULL } }, "Off" },
	{ "arq_gen_3d", "3-D Glasses", NULL,
		"A 3-D Master System game's frames for one eye only, the other's left out (they come in turn, and "
		"flicker without the glasses), or all of them.",
		NULL, "video", { { "One eye", NULL }, { "Other eye", NULL }, { "Both eyes", NULL }, { NULL, NULL } }, "One eye" },
	{ "arq_gen_sprite_limit", "Sprite Limit", NULL,
		"Off draws every sprite on a line, past the 20 (16 on a narrow screen) the console has time for, "
		"which games flicker to get round. Balanced and Fast only; games see the console's limits as before.",
		NULL, "video_extras", { { "On", NULL }, { "Off", NULL }, { NULL, NULL } }, "On" },
	{ "arq_gen_tile_vscroll", "Per-Tile Vertical Scroll", NULL,
		"Where a game scrolls its columns up and down two tiles at a time, each column's second tile "
		"scrolled halfway to the next column's, for smoother slopes. Balanced and Fast only.",
		NULL, "video_extras", { { "Off", NULL }, { "On", NULL }, { NULL, NULL } }, "Off" },
	{ "arq_gen_layer_a", "Layer A", NULL, "The Mega Drive's front tile layer, shown or left out. Balanced and Fast only.",
		NULL, "video_extras", { { "Shown", NULL }, { "Hidden", NULL }, { NULL, NULL } }, "Shown" },
	{ "arq_gen_layer_b", "Layer B", NULL, "The Mega Drive's back tile layer, shown or left out. Balanced and Fast only.",
		NULL, "video_extras", { { "Shown", NULL }, { "Hidden", NULL }, { NULL, NULL } }, "Shown" },
	{ "arq_gen_layer_window", "Window", NULL, "The Mega Drive's fixed window over layer A, shown or left out. Balanced and Fast only.",
		NULL, "video_extras", { { "Shown", NULL }, { "Hidden", NULL }, { NULL, NULL } }, "Shown" },
	{ "arq_gen_layer_sprites", "Sprites", NULL, "The Mega Drive's sprites, shown or left out. Balanced and Fast only.",
		NULL, "video_extras", { { "Shown", NULL }, { "Hidden", NULL }, { NULL, NULL } }, "Shown" },
	{ "arq_gen_mono", "Mono", NULL, "Both speakers the same.", NULL, "audio", { { "Off", NULL }, { "On", NULL }, { NULL, NULL } }, "Off" },
	{ "arq_gen_fm_chip", "FM Chip", NULL,
		"The Mega Drive's FM chip. The first consoles' YM2612 has a buzz in quiet notes (its DAC's \"ladder "
		"effect\"), which some music was made around; the later consoles' YM3438 is clean. Full precision is "
		"the YM3438 with every bit its operators make, past the 9 its DAC keeps: not as any console is.",
		NULL, "audio", { { "YM2612", "YM2612 (first consoles)" }, { "YM3438", "YM3438 (later consoles)" }, { "Full", "Full precision" }, { NULL, NULL } }, "YM2612" },
	{ "arq_gen_audio_filter", "Audio Filter", NULL,
		"A low-pass filter that softens the chips' sharp edges, or an equaliser of three bands.",
		NULL, "audio", { { "Off", NULL }, { "Low-pass", NULL }, { "EQ", NULL }, { NULL, NULL } }, "Off" },
	{ "arq_gen_lowpass", "Low-Pass Strength", NULL, "How much the low-pass filter softens.", NULL, "audio", FILTER_STEPS, "60%" },
	{ "arq_gen_eq_low", "EQ Low", NULL, "The equaliser's bass.", NULL, "audio", CHANNEL_PERCENTS, "100%" },
	{ "arq_gen_eq_mid", "EQ Mid", NULL, "The equaliser's middle.", NULL, "audio", CHANNEL_PERCENTS, "100%" },
	{ "arq_gen_eq_high", "EQ High", NULL, "The equaliser's treble.", NULL, "audio", CHANNEL_PERCENTS, "100%" },
	{ "arq_gen_psg_volume", "PSG Volume", NULL, "The SN76489's volume.", NULL, "audio", PERCENTS, "100%" },
	{ "arq_gen_fm_volume", "FM Volume", NULL, "The YM2612's (or the Master System's YM2413's) volume.", NULL, "audio", PERCENTS, "100%" },
	{ "arq_gen_cd_volume", "CD Volume", NULL, "The Mega CD's PCM chip and its CD audio, an MD+ game's tracks, and a Pico's speech.", NULL, "audio", PERCENTS, "100%" },
	{ "arq_gen_pwm_volume", "PWM Volume", NULL, "The 32X's sound.", NULL, "audio", PERCENTS, "100%" },
	CHANNEL("arq_gen_psg_0", "PSG Tone 1", "audio_channels"), CHANNEL("arq_gen_psg_1", "PSG Tone 2", "audio_channels"),
	CHANNEL("arq_gen_psg_2", "PSG Tone 3", "audio_channels"), CHANNEL("arq_gen_psg_3", "PSG Noise", "audio_channels"),
	CHANNEL("arq_gen_fm_0", "YM2612 Channel 1", "audio_channels"), CHANNEL("arq_gen_fm_1", "YM2612 Channel 2", "audio_channels"),
	CHANNEL("arq_gen_fm_2", "YM2612 Channel 3", "audio_channels"), CHANNEL("arq_gen_fm_3", "YM2612 Channel 4", "audio_channels"),
	CHANNEL("arq_gen_fm_4", "YM2612 Channel 5", "audio_channels"), CHANNEL("arq_gen_fm_5", "YM2612 Channel 6 (and samples)", "audio_channels"),
	CHANNEL("arq_gen_opll_0", "YM2413 Channel 1", "audio_channels"), CHANNEL("arq_gen_opll_1", "YM2413 Channel 2", "audio_channels"),
	CHANNEL("arq_gen_opll_2", "YM2413 Channel 3", "audio_channels"), CHANNEL("arq_gen_opll_3", "YM2413 Channel 4", "audio_channels"),
	CHANNEL("arq_gen_opll_4", "YM2413 Channel 5", "audio_channels"), CHANNEL("arq_gen_opll_5", "YM2413 Channel 6", "audio_channels"),
	CHANNEL("arq_gen_opll_6", "YM2413 Channel 7 (or bass drum)", "audio_channels"), CHANNEL("arq_gen_opll_7", "YM2413 Channel 8 (or hi-hat and snare)", "audio_channels"),
	CHANNEL("arq_gen_opll_8", "YM2413 Channel 9 (or tom and cymbal)", "audio_channels"),
	{ "arq_gen_pad", "Mega Drive Pads", NULL,
		"The pads in both ports when the frontend asks for a plain one: six buttons, or three, which a few "
		"games need.",
		NULL, "input", { { "6-Button", NULL }, { "3-Button", NULL }, { NULL, NULL } }, "6-Button" },
	{ "arq_gen_multitap", "Team Player", NULL,
		"Auto: a Team Player in port 1 for a game whose header says it takes one, so four can play. Applies when "
		"a game next starts.",
		NULL, "input", { { "Off", NULL }, { "Auto", NULL }, { NULL, NULL } }, "Off" },
	{ "arq_gen_multitap", "Team Player", NULL,
		"Auto: a Team Player in port 1 for a game whose header says it takes one, so four can play. Applies when "
		"a game next starts.",
		NULL, "input", { { "Off", NULL }, { "Auto", NULL }, { NULL, NULL } }, "Off" },
	{ "arq_gen_left_stick_dpad", "Left Stick as D-Pad", NULL, "The left stick presses the D-pad too. Off: the game ignores the left stick.",
		NULL, "input", { { "On", NULL }, { "Off", NULL }, { NULL, NULL } }, "On" },
	{ "arq_gen_osk", "On-Screen Keyboard", NULL,
		"L3 opens a keyboard or keypad on the screen, on the machines that have one: the SC-3000, the Adam, the ColecoVision, "
		"the Othello Multivision and the Keyboard Pico. Each stick moves over its half and L2 and R2 type; or the D-pad and A, "
		"or two fingers on a touch screen. Y holds a key, X deletes, Start enters, L and R change pages. On a ColecoVision "
		"pad 1's L2 is then the keypad's 0.",
		NULL, "input", { { "On", NULL }, { "Off", NULL }, { NULL, NULL } }, "On" },
	{ "arq_gen_osk_thumbs", "Two-Thumb Typing", NULL,
		"How two thumbs type on the keyboard on the screen. Sticks: each moves over its half, L2 and R2 type. Buttons: the "
		"D-pad moves over the left half and the face buttons over the right one, L and R type, L2 deletes, R2 holds a key.",
		NULL, "input", { { "Sticks", NULL }, { "Buttons", NULL }, { NULL, NULL } }, "Sticks" },
	{ "arq_gen_osk_type", "Keyboard Typing Buttons", NULL,
		"Which shoulder buttons type on the keyboard on the screen. Auto: L2 and R2 with the sticks, L and R with Two-Thumb Typing "
		"on Buttons. The other two then change its pages, or with Buttons delete and hold a key.",
		NULL, "input", { { "auto", "Auto" }, { "l_r", "L and R" }, { "l2_r2", "L2 and R2" }, { NULL, NULL } }, "auto" },
	{ "arq_gen_osk_opacity", "Keyboard Opacity", NULL,
		"How much of the picture the keyboard on the screen hides: at 100% nothing shows through its keys.",
		NULL, "input", { OSK_OPACITY_VALUES, { NULL, NULL } }, "50" },
	{ "arq_gen_osk_place", "Keyboard Position", NULL,
		"Whether the keyboard on the screen is at the bottom of the picture, or at the top, for a game that shows what matters at the bottom. R3, or a finger on its handle, moves it to the other end until the game is closed.",
		NULL, "input", { { "bottom", "Bottom" }, { "top", "Top" }, { NULL, NULL } }, "bottom" },
	{ "arq_gen_paddle_speed", "Paddle and Sports Pad Speed", NULL, "How far a turn of the stick or a move of the mouse turns the paddle or rolls the Sports Pad.",
		NULL, "input", { { "100%", NULL }, { "25%", NULL }, { "50%", NULL }, { "75%", NULL }, { "150%", NULL }, { "200%", NULL }, { "300%", NULL }, { NULL, NULL } }, "100%" },
	{ "arq_gen_mouse_invert", "Mouse Up and Down", NULL, "The mouse's up and down as they are, or the other way round.",
		NULL, "input_guns", { { "Normal", NULL }, { "Inverted", NULL }, { NULL, NULL } }, "Normal" },
	{ "arq_gen_crosshair", "Light Gun Crosshair", NULL, "A crosshair where the Light Phaser points.",
		NULL, "input_guns", { { "Off", NULL }, { "On", NULL }, { NULL, NULL } }, "Off" },
	{ "arq_gen_gun_offset_x", "Light Gun Offset Across", NULL,
		"Where a Mega Drive light gun's shots land against where it points, in steps of two pixels: for a "
		"game whose shots land to one side.",
		NULL, "input_guns", { { "0", NULL }, { "-8", NULL }, { "-6", NULL }, { "-4", NULL }, { "-2", NULL }, { "-1", NULL }, { "1", NULL }, { "2", NULL }, { "4", NULL }, { "6", NULL }, { "8", NULL }, { NULL, NULL } }, "0" },
	{ "arq_gen_gun_offset_y", "Light Gun Offset Down", NULL,
		"The same, in lines, for a game whose shots land above or below.",
		NULL, "input_guns", { { "0", NULL }, { "-16", NULL }, { "-8", NULL }, { "-4", NULL }, { "-2", NULL }, { "2", NULL }, { "4", NULL }, { "8", NULL }, { "16", NULL }, { NULL, NULL } }, "0" },
	{ "arq_gen_lock_on", "Lock-On Cartridge", NULL,
		"A Mega Drive game played under a cartridge plugged in on top: a lock-on cartridge (its ROM as "
		"sk.bin in the system folder, and its second chip as sk2chip.bin for the game that uses it), or an "
		"Action Replay (areplay.bin), whose menu comes first. Changing it restarts the game.",
		NULL, "media", { { "Off", NULL }, { "On", "Lock-on cartridge (sk.bin)" }, { "Action Replay", "Action Replay (areplay.bin)" }, { NULL, NULL } }, "Off" },
	{ "arq_gen_replay_switch", "Action Replay Switch", NULL,
		"The Action Replay's switch: the codes entered in its menu are in the game while it is On.",
		NULL, "media", { { "On", NULL }, { "Off", NULL }, { NULL, NULL } }, "On" },
	{ "arq_gen_archives", "Archives", NULL,
		"How a disc in a .zip or .7z is read. In Place reads it from the archive as it is (a .7z, or a CHD "
		"inside, goes to RAM). RAM refuses a disc it has no room for; Compressed RAM needs about a quarter "
		"less. Applies when a game next starts.",
		NULL, "media", { { "In Place", NULL }, { "RAM", NULL }, { "RAM, compressed", "Compressed RAM" }, { "Storage", NULL }, { NULL, NULL } }, "In Place" },
	{ "arq_gen_cd_bram", "Mega CD Backup RAM", NULL,
		"The Mega CD's own save memory kept for each game, or one for each BIOS region shared by every "
		"game (scd_U.brm, scd_E.brm or scd_J.brm in the save folder), as the console has it. Changing it "
		"restarts the game.",
		NULL, "media", { { "Per game", NULL }, { "Per BIOS", NULL }, { NULL, NULL } }, "Per game" },
	{ "arq_gen_cd_ram_cart", "Mega CD RAM Cartridge", NULL,
		"A backup RAM cartridge (512 KiB) in the slot when a disc is played alone, kept in scd_cart.brm in "
		"the save folder for every game, as the one cartridge is. Changing it restarts the game.",
		NULL, "media", { { "Off", NULL }, { "On", NULL }, { NULL, NULL } }, "Off" },
	{ "arq_gen_vgm", "VGM Log", NULL,
		"The music recorded as the game writes it to the PSG, YM2612 and YM2413, into a .vgm file in the save "
		"folder (named for the game and the time it starts), until this is turned Off again.",
		NULL, "advanced", { { "Off", NULL }, { "On", NULL }, { NULL, NULL } }, "Off" },
	{ NULL, NULL, NULL, NULL, NULL, NULL, { { NULL, NULL } }, NULL },
};

static struct retro_core_option_v2_category categories[] = {
	{ "system", "System", "The console's mode, region and model, its startup and the CPU's clock." },
	{ "system_performance", "System: Performance", "What trades the device's cores for speed." },
	{ "video", "Video", "The picture's shape and edges, and the screen or TV it is shown on." },
	{ "video_extras", "Video: Beyond the Console", "In Balanced and Fast: every sprite, finer scrolling, and the picture's layers one by one." },
	{ "audio", "Audio", "The filters, and each chip's volume." },
	{ "audio_channels", "Audio: Channels", "Each sound chip channel's volume." },
	{ "input", "Input", "The pads and the paddle." },
	{ "input_guns", "Input: Light Guns and Mice", "The mouse, and where the light guns' shots land." },
	{ "link", "Link Cable", "Two Game Gears on the Gear-to-Gear cable." },
	{ "media", "Media and Saves", "Cartridges plugged in on top, and the Mega CD's save memory." },
	{ "advanced", "Advanced", "Logging the music." },
	{ NULL, NULL, NULL },
};

static struct retro_core_options_v2 options = {categories, optionDefinitions};

static const struct OptionChoice percents[] = {
	{"0%", 0}, {"5%", 5}, {"10%", 10}, {"15%", 15}, {"20%", 20}, {"25%", 25}, {"30%", 30}, {"35%", 35}, {"40%", 40}, {"45%", 45},
	{"50%", 50}, {"55%", 55}, {"60%", 60}, {"65%", 65}, {"70%", 70}, {"75%", 75}, {"80%", 80}, {"85%", 85}, {"90%", 90}, {"95%", 95},
	{"100%", 100}, {"125%", 125}, {"150%", 150}, {"175%", 175}, {"200%", 200}, {"225%", 225}, {"250%", 250}, {"275%", 275},
	{"300%", 300}, {"325%", 325}, {"350%", 350}, {"375%", 375}, {"400%", 400},
};

static double psgVolume = 1, fmVolume = 1, cdVolume = 1, pwmVolume = 1;
static int bordersMode;  // 0 hidden, 1 top and bottom, 2 sides, 3 all
static int leftBar;      // 0 shown, 1 the left hidden, 2 both sides cut
static bool ggExtended, singleField, lcdGhosting, mono, invertMouse, crosshair;
static int ntscFilter;   // COMPOSITE_*
static bool turned;      // an arcade screen that stands upright: the frontend is asked to turn the picture
                         // (RetroArch takes the shape as turned even where its Allow Rotate is off)
static int aspect;       // 0 the console's pixels, 1 4:3, 2 square
static int audioFilter;  // 0 off, 1 low-pass, 2 EQ
static double lowpass, eqLow = 1, eqMid = 1, eqHigh = 1, paddleSpeed = 1;
static u8 psgGains[4], fmGains[6], opllGains[9];
static bool sixButtons = true;
static bool vgmWanted, replaySwitch = true;
static int cpuQuarters = 4;  // the CPU Clock option, in quarters of the console's
static int gunOffsetX, gunOffsetY;
static int frameskip;  // 0 off, -1 Auto, else frames skipped of each one more
static int eyeShown;  // the 3-D glasses' eye whose frames are shown (bit 0 of the shutters), or -1: both
static u8 hdWanted = 1;  // the HD Sega CD Graphics Chip option's scale (1: off)
static int linkScreens;  // on the Gear-to-Gear cable: 0 side by side, 1 one above the other, 2 player 1's alone, 3 player 2's

static bool leftStickDpad = true;

static int percent(const char* key) {
	return optionChoice(environment, key, percents, sizeof(percents) / sizeof(percents[0]), 100);
}

static void readOptions(void) {
	optionsRefresh(environment);
	arq_genMode = optionIs(environment, "arq_gen_mode", "Exact") ? MODE_EXACT : optionIs(environment, "arq_gen_mode", "Balanced") ? MODE_BALANCED : MODE_FAST;
	m32xCpu = optionIs(environment, "arq_gen_32x_cpu", "Pure Interpreter") ? M32X_STEPS : optionIs(environment, "arq_gen_32x_cpu", "Block Interpreter") ? M32X_BLOCKS : M32X_RECOMPILER;
	mdPagesLost();
	mdRenderThreads(!optionIs(environment, "arq_gen_threads", "Off"));
	psgVolume = percent("arq_gen_psg_volume") / 100.0;
	fmVolume = percent("arq_gen_fm_volume") / 100.0;
	cdVolume = percent("arq_gen_cd_volume") / 100.0;
	pwmVolume = percent("arq_gen_pwm_volume") / 100.0;
	bordersMode = optionIs(environment, "arq_gen_borders", "Top and bottom") ? 1 : optionIs(environment, "arq_gen_borders", "Sides") ? 2
	              : optionIs(environment, "arq_gen_borders", "Shown") ? 3 : 0;
	mdSparseDots = bordersMode < 2;
	leftBar = optionIs(environment, "arq_gen_left_bar", "Left") ? 1 : optionIs(environment, "arq_gen_left_bar", "Both sides") ? 2 : 0;
	ggExtended = optionIs(environment, "arq_gen_gg_extended", "On");
	linkScreens = optionIs(environment, "arq_gen_gg_screens", "Top and bottom") ? 1 : optionIs(environment, "arq_gen_gg_screens", "Player 1") ? 2
	              : optionIs(environment, "arq_gen_gg_screens", "Player 2") ? 3 : 0;
	singleField = optionIs(environment, "arq_gen_interlace", "Single field");
	hdWanted = optionIs(environment, "arq_gen_hd_chip", "2x") ? 2 : optionIs(environment, "arq_gen_hd_chip", "3x") ? 3 : optionIs(environment, "arq_gen_hd_chip", "4x") ? 4 : 1;
	aspect = optionIs(environment, "arq_gen_aspect", "4:3") ? 1 : optionIs(environment, "arq_gen_aspect", "1:1") ? 2 : 0;
	lcdGhosting = optionIs(environment, "arq_gen_lcd_ghosting", "On");
	ntscFilter = optionIs(environment, "arq_gen_ntsc_filter", "Composite") ? COMPOSITE : optionIs(environment, "arq_gen_ntsc_filter", "S-Video") ? COMPOSITE_SVIDEO : COMPOSITE_OFF;
	audioFilter = optionIs(environment, "arq_gen_audio_filter", "Low-pass") ? 1 : optionIs(environment, "arq_gen_audio_filter", "EQ") ? 2 : 0;
	lowpass = percent("arq_gen_lowpass") / 100.0;
	eqLow = percent("arq_gen_eq_low") / 100.0;
	eqMid = percent("arq_gen_eq_mid") / 100.0;
	eqHigh = percent("arq_gen_eq_high") / 100.0;
	mono = optionIs(environment, "arq_gen_mono", "On");
	frameskip = optionIs(environment, "arq_gen_frameskip", "Auto") ? -1 : optionIs(environment, "arq_gen_frameskip", "1") ? 1 : optionIs(environment, "arq_gen_frameskip", "2") ? 2
	            : optionIs(environment, "arq_gen_frameskip", "3") ? 3 : optionIs(environment, "arq_gen_frameskip", "4") ? 4 : 0;
	ym2612Chip = mdC2 || optionIs(environment, "arq_gen_fm_chip", "YM3438") ? YM2612_YM3438 : optionIs(environment, "arq_gen_fm_chip", "Full") ? YM2612_FULL : YM2612_DISCRETE;
	mdEnhance.allSprites = optionIs(environment, "arq_gen_sprite_limit", "Off");
	mdEnhance.tileVscroll = optionIs(environment, "arq_gen_tile_vscroll", "On");
	mdEnhance.hidden = (u8) ((optionIs(environment, "arq_gen_layer_a", "Hidden") ? MD_HIDE_A : 0) | (optionIs(environment, "arq_gen_layer_b", "Hidden") ? MD_HIDE_B : 0) |
	                         (optionIs(environment, "arq_gen_layer_window", "Hidden") ? MD_HIDE_WINDOW : 0) | (optionIs(environment, "arq_gen_layer_sprites", "Hidden") ? MD_HIDE_SPRITES : 0));
	invertMouse = optionIs(environment, "arq_gen_mouse_invert", "Inverted");
	crosshair = optionIs(environment, "arq_gen_crosshair", "On");
	paddleSpeed = percent("arq_gen_paddle_speed") / 100.0;
	sixButtons = !optionIs(environment, "arq_gen_pad", "3-Button");
	leftStickDpad = !optionIs(environment, "arq_gen_left_stick_dpad", "Off");
	oskWanted = !optionIs(environment, "arq_gen_osk", "Off");
	oskPadThumbs(optionIs(environment, "arq_gen_osk_thumbs", "Buttons"));
	oskTypeWith(optionIs(environment, "arq_gen_osk_type", "l_r") ? OSK_TYPE_L_R : optionIs(environment, "arq_gen_osk_type", "l2_r2") ? OSK_TYPE_L2_R2 : OSK_TYPE_AUTO);
	const char* opacity = optionValue(environment, "arq_gen_osk_opacity");
	oskOpacity(opacity ? (unsigned) atoi(opacity) : 50);
	oskAtTop(optionIs(environment, "arq_gen_osk_place", "top"));
	vgmWanted = optionIs(environment, "arq_gen_vgm", "On");
	cpuQuarters = percent("arq_gen_cpu_clock") / 25;
	replaySwitch = !optionIs(environment, "arq_gen_replay_switch", "Off");
	eyeShown = optionIs(environment, "arq_gen_3d", "Both eyes") ? -1 : optionIs(environment, "arq_gen_3d", "Other eye") ? 1 : 0;
	const char* offset = optionValue(environment, "arq_gen_gun_offset_x");
	gunOffsetX = offset ? atoi(offset) : 0;
	offset = optionValue(environment, "arq_gen_gun_offset_y");
	gunOffsetY = offset ? atoi(offset) : 0;
	static const char* const psgKeys[] = {"arq_gen_psg_0", "arq_gen_psg_1", "arq_gen_psg_2", "arq_gen_psg_3"};
	static const char* const fmKeys[] = {"arq_gen_fm_0", "arq_gen_fm_1", "arq_gen_fm_2", "arq_gen_fm_3", "arq_gen_fm_4", "arq_gen_fm_5"};
	static const char* const opllKeys[] = {"arq_gen_opll_0", "arq_gen_opll_1", "arq_gen_opll_2", "arq_gen_opll_3", "arq_gen_opll_4",
	                                       "arq_gen_opll_5", "arq_gen_opll_6", "arq_gen_opll_7", "arq_gen_opll_8"};
	for (int n = 0; n < 4; ++n) {
		psgGains[n] = (u8) percent(psgKeys[n]);
	}
	for (int n = 0; n < 6; ++n) {
		fmGains[n] = (u8) percent(fmKeys[n]);
	}
	for (int n = 0; n < 9; ++n) {
		opllGains[n] = (u8) percent(opllKeys[n]);
	}
}

// The CPU Clock chosen, into the game running (or a state just loaded).
static void applyCpuClock(void) {
	if (systemKind == SYSTEM_MS || systemKind == SYSTEM_GG) {
		msSetCpuClock(cpuQuarters);
	} else if (systemKind == SYSTEM_SG || systemKind == SYSTEM_SC) {
		sgSetCpuClock(cpuQuarters);
	} else if (systemKind) {
		mdSetCpuClock(cpuQuarters);
	}
}

// The chips' channels at the volumes chosen (100% leaves the sound as the chips make it).
static void applyGains(void) {
	if (megaDrive() && md.cart.replayRom && md.cart.replaySwitch != replaySwitch) {
		mdActionReplaySwitch(replaySwitch);
	}
	if (systemKind == SYSTEM_MS || systemKind == SYSTEM_GG) {
		memcpy(ms.psg.chip.gain, psgGains, 4);
		memcpy(ms.opll.chip.gain, opllGains, 9);
	} else if (systemKind == SYSTEM_SG || systemKind == SYSTEM_SC) {
		memcpy(sg.psg.chip.gain, psgGains, 4);
	} else if (systemKind) {
		memcpy(md.vdp.psg.chip.gain, psgGains, 4);
		memcpy(md.opn2.chip.gain, fmGains, 6);
	}
}

// Sound: each chip's samples this frame, made into the frame's share at one rate and added together.

enum { RATE = 48000, STREAMS = 7 };
enum { STREAM_PSG, STREAM_FM, STREAM_PCM, STREAM_CDDA, STREAM_PWM, STREAM_MDPLUS, STREAM_OPLL };

struct Stream {
	float* samples;  // left and right in turn
	size_t count, capacity;
	float lastLeft, lastRight;
};

static struct Stream streams[STREAMS];
static double rateShare;  // the fraction of an output sample left over from the frames before
static double framesPerSecond = 60;
static i16 sound[2 * 4096];

// Frameskip: Auto goes by how full the frontend's sound buffer is, asking it for some frames' worth of
// latency to have room to see it falling.
static bool audioActive, audioUnderrun, statusGiven;
static unsigned audioOccupancy;

static void RETRO_CALLCONV audioStatus(bool active, unsigned occupancy, bool underrun) {
	audioActive = active, audioOccupancy = occupancy, audioUnderrun = underrun;
}

static void frameskipApply(void) {
	bool want = frameskip < 0;
	if (want == statusGiven) {
		return;
	}
	struct retro_audio_buffer_status_callback status = {audioStatus};
	statusGiven = environment(RETRO_ENVIRONMENT_SET_AUDIO_BUFFER_STATUS_CALLBACK, want ? &status : NULL) && want;
	unsigned latency = statusGiven ? (unsigned) (6000.0 / framesPerSecond) : 0;  // (six frames)
	environment(RETRO_ENVIRONMENT_SET_MINIMUM_AUDIO_LATENCY, &latency);
	audioActive = false;
}

// Whether this frame's picture is left out: never more than three running under Auto, so the picture moves.
static bool frameskipNow(void) {
	static unsigned skipped;
	static int canDupe = -1;
	if (canDupe < 0) {
		bool dupe = false;
		canDupe = environment(RETRO_ENVIRONMENT_GET_CAN_DUPE, &dupe) && dupe;
	}
	bool skip = false;
	if (frameskip > 0) {
		skip = skipped < (unsigned) frameskip;
	} else if (frameskip < 0 && statusGiven && audioActive) {
		skip = (audioUnderrun || audioOccupancy < 33) && skipped < 3;
	}
	skip = skip && canDupe;
	skipped = skip ? skipped + 1 : 0;
	return skip;
}

static void streamPut(struct Stream* s, double left, double right) {
	if (s->count == s->capacity) {
		size_t capacity = s->capacity ? s->capacity * 2 : 8192;
		float* grown = realloc(s->samples, capacity * 2 * sizeof(float));
		if (!grown) {
			return;
		}
		s->samples = grown, s->capacity = capacity;
	}
	s->samples[s->count * 2] = (float) left;
	s->samples[s->count * 2 + 1] = (float) right;
	s->count++;
}

static void streamAdd(int which, double left, double right) {
	streamPut(&streams[which], left, right);
}

// Player 2's Game Gear's sound on the cable, mixed with player 1's (not in a state: it starts from silence).
static struct Stream linkStream;

static void psgStereoTwo(double left, double right) {
	streamPut(&linkStream, left, right);
}

static void psgMono(double sample) {
	streamAdd(STREAM_PSG, sample, sample);
}

// A sample count times (steps of a PSG in which nothing heard changes).
static void streamRepeat(struct Stream* s, double left, double right, u32 count) {
	if (s->count + count > s->capacity) {
		size_t capacity = s->capacity ? s->capacity : 8192;
		while (capacity < s->count + count) {
			capacity *= 2;
		}
		float* grown = realloc(s->samples, capacity * 2 * sizeof(float));
		if (!grown) {
			return;
		}
		s->samples = grown, s->capacity = capacity;
	}
	float* to = s->samples + s->count * 2;
	for (u32 n = 0; n < count; ++n) {
		to[n * 2] = (float) left;
		to[n * 2 + 1] = (float) right;
	}
	s->count += count;
}

static void psgRepeat(double sample, u32 count) {
	streamRepeat(&streams[STREAM_PSG], sample, sample, count);
}

static void psgStereoRepeat(double left, double right, u32 count) {
	streamRepeat(&streams[STREAM_PSG], left, right, count);
}

static void psgStereoRepeatTwo(double left, double right, u32 count) {
	streamRepeat(&linkStream, left, right, count);
}

static void picoMono(double sample) {
	streamAdd(STREAM_PCM, sample, sample);
}

static void psgStereo(double left, double right) {
	streamAdd(STREAM_PSG, left, right);
}

static void opllMono(double sample) {
	streamAdd(STREAM_OPLL, sample, sample);
}

static void fmStereo(double left, double right) {
	streamAdd(STREAM_FM, left, right);
}

// A System C2's sound is mono: the YM3438's left output, on both sides.
static void fmC2(double left, double right) {
	(void) right;
	streamAdd(STREAM_FM, left, left);
}

// (As loud beside the YM3438 as in MAME's mix of the board, measured.)
static void speechC2(double sample) {
	picoMono(sample * 1.4);
}

static void pcmStereo(double left, double right) {
	streamAdd(STREAM_PCM, left, right);
}

static void cddaStereo(double left, double right) {
	streamAdd(STREAM_CDDA, left, right);
}

static void pwmStereo(double left, double right) {
	streamAdd(STREAM_PWM, left, right);
}

static void mdplusStereo(double left, double right) {
	streamAdd(STREAM_MDPLUS, left, right);
}

// A stream's frame stretched or squeezed to "out" samples: each the average of the samples it covers when
// there are more of them, or between the two nearest when fewer; added into mix at its volume.
static void streamMix(struct Stream* s, float* mix, size_t out, double volume) {
	size_t in = s->count;
	if (!in) {
		for (size_t n = 0; n < out; ++n) {
			mix[n * 2] += s->lastLeft * (float) volume;
			mix[n * 2 + 1] += s->lastRight * (float) volume;
		}
		return;
	}
	double step = (double) in / (double) out;
	for (size_t n = 0; n < out; ++n) {
		double from = n * step, to = from + step;
		float left = 0, right = 0;
		if (step >= 1) {
			size_t a = (size_t) from, b = (size_t) to;
			b = b > in ? in : b;
			for (size_t k = a; k < b; ++k) {
				left += s->samples[k * 2], right += s->samples[k * 2 + 1];
			}
			if (b > a) {
				left /= (float) (b - a), right /= (float) (b - a);
			}
		} else {
			double at = from - 0.5 + step * 0.5;
			ptrdiff_t k = (ptrdiff_t) floor(at);
			float t = (float) (at - (double) k);
			float l0 = k < 0 ? s->lastLeft : s->samples[(size_t) k * 2], r0 = k < 0 ? s->lastRight : s->samples[(size_t) k * 2 + 1];
			size_t k1 = (size_t) (k + 1) < in ? (size_t) (k + 1) : in - 1;
			left = l0 + (s->samples[k1 * 2] - l0) * t;
			right = r0 + (s->samples[k1 * 2 + 1] - r0) * t;
		}
		mix[n * 2] += left * (float) volume;
		mix[n * 2 + 1] += right * (float) volume;
	}
	s->lastLeft = s->samples[(in - 1) * 2];
	s->lastRight = s->samples[(in - 1) * 2 + 1];
	s->count = 0;
}

// The filters chosen, and mono: a one-pole low-pass, or three bands split at 880 Hz and 5 kHz.
static void shapeSound(float* mix, size_t out) {
	static float lowLeft, lowRight, eqState[2][2];
	if (audioFilter == 1) {
		float keep = (float) lowpass, take = 1 - keep;
		for (size_t n = 0; n < out; ++n) {
			lowLeft = lowLeft * keep + mix[n * 2] * take;
			lowRight = lowRight * keep + mix[n * 2 + 1] * take;
			mix[n * 2] = lowLeft, mix[n * 2 + 1] = lowRight;
		}
	} else if (audioFilter == 2) {
		const float pi = 3.14159265f;
		float lowCut = 1 - expf(-2 * pi * 880 / RATE), highCut = 1 - expf(-2 * pi * 5000 / RATE);
		for (size_t n = 0; n < out * 2; ++n) {
			float* state = eqState[n & 1];
			float x = mix[n];
			state[0] += lowCut * (x - state[0]);   // below 880 Hz
			state[1] += highCut * (x - state[1]);  // below 5 kHz
			float low = state[0], mid = state[1] - state[0], high = x - state[1];
			mix[n] = low * (float) eqLow + mid * (float) eqMid + high * (float) eqHigh;
		}
	}
	if (mono) {
		for (size_t n = 0; n < out; ++n) {
			mix[n * 2] = mix[n * 2 + 1] = (mix[n * 2] + mix[n * 2 + 1]) / 2;
		}
	}
}

static void soundFrame(void) {
	rateShare += RATE / framesPerSecond;
	size_t out = (size_t) rateShare;
	rateShare -= (double) out;
	out = out > 4096 ? 4096 : out;
	static float mix[2 * 4096];
	memset(mix, 0, out * 2 * sizeof(float));
	bool active[STREAMS] = {false};
	active[STREAM_PSG] = active[STREAM_FM] = systemKind != SYSTEM_SG && systemKind != SYSTEM_SC;
	active[STREAM_PSG] = true;
	active[STREAM_OPLL] = (systemKind == SYSTEM_MS) && ms.hasOpll;
	active[STREAM_FM] = systemKind == SYSTEM_MD || systemKind == SYSTEM_MCD || systemKind == SYSTEM_32X;
	active[STREAM_PCM] = active[STREAM_CDDA] = systemKind == SYSTEM_MCD;
	active[STREAM_PCM] |= systemKind == SYSTEM_MD && (mdPico || mdC2);  // (the Pico's speech, or the arcade board's)
	active[STREAM_PWM] = systemKind == SYSTEM_32X || (systemKind == SYSTEM_MCD && md.mega32X);
	active[STREAM_MDPLUS] = systemKind == SYSTEM_MD && md.megasd.disc;
	// on the cable, the two Game Gears each at half, or the one shown alone
	double const psgShare = msLinked && linkScreens < 2 ? 0.5 : 1;
	active[STREAM_PSG] = active[STREAM_PSG] && !(msLinked && linkScreens == 3);
	const double volumes[STREAMS] = {psgVolume * psgShare, fmVolume, cdVolume, cdVolume, pwmVolume, cdVolume, fmVolume};
	for (int n = 0; n < STREAMS; ++n) {
		if (active[n]) {
			streamMix(&streams[n], mix, out, volumes[n]);
		}
		streams[n].count = 0;
	}
	if (msLinked && linkScreens != 2) {
		streamMix(&linkStream, mix, out, psgVolume * psgShare);
	}
	linkStream.count = 0;
	shapeSound(mix, out);
	for (size_t n = 0; n < out * 2; ++n) {
		float v = mix[n] * 32768.0f;
		sound[n] = (i16) (v > 32767 ? 32767 : v < -32768 ? -32768 : v);
	}
	audioBatch(sound, out);
}

// VGM logs: the chips' writes with the waits between them, in samples at 44100 Hz. A write's time is the
// frame's start and the samples its chip has made this frame.

static FILE* vgm;
static double vgmFrameStart, vgmLast;  // in samples
static u32 vgmWritten;                 // the samples waited so far
static double psgRate, fmRate, opllRate;

static void vgmByte(u8 value) {
	fputc(value, vgm);
}

static void vgmWait(void) {
	while (vgmLast - vgmWritten >= 1) {
		u32 wait = (u32) (vgmLast - vgmWritten);
		wait = wait > 65535 ? 65535 : wait;
		if (wait <= 16) {
			vgmByte((u8) (0x70 + wait - 1));
		} else if (wait == 735 || wait == 882) {
			vgmByte(wait == 735 ? 0x62 : 0x63);
		} else {
			vgmByte(0x61), vgmByte((u8) wait), vgmByte((u8) (wait >> 8));
		}
		vgmWritten += wait;
	}
}

static void vgmWrite(int chip, u8 address, u8 data) {
	const struct Stream* clock = &streams[chip == SOUND_YM2612_0 || chip == SOUND_YM2612_1 ? STREAM_FM : chip == SOUND_YM2413 ? STREAM_OPLL : STREAM_PSG];
	double rate = chip == SOUND_YM2612_0 || chip == SOUND_YM2612_1 ? fmRate : chip == SOUND_YM2413 ? opllRate : psgRate;
	double now = vgmFrameStart + (double) clock->count * 44100.0 / rate;
	vgmLast = now > vgmLast ? now : vgmLast;
	vgmWait();
	static const u8 commands[] = {[SOUND_SN76489] = 0x50, [SOUND_GG_STEREO] = 0x4f, [SOUND_YM2612_0] = 0x52, [SOUND_YM2612_1] = 0x53, [SOUND_YM2413] = 0x51};
	vgmByte(commands[chip]);
	if (chip != SOUND_SN76489 && chip != SOUND_GG_STEREO) {
		vgmByte(address);
	}
	vgmByte(data);
}

// Link Mode Separate's Exact timing: a Game Gear going back to run part of its frame again takes its sound
// and its log back too.
static void ggSoundAgain(bool back) {
	static struct Stream sounded;
	static double last;
	static u32 written;
	static long at;
	struct Stream* const s = &streams[STREAM_PSG];
	if (!back) {
		sounded = *s, last = vgmLast, written = vgmWritten, at = vgm ? ftell(vgm) : 0;
		return;
	}
	s->count = sounded.count, s->lastLeft = sounded.lastLeft, s->lastRight = sounded.lastRight;
	if (vgm) {
		vgmLast = last, vgmWritten = written;
		fseek(vgm, at, SEEK_SET);
	}
}

static void put32(u8* at, u32 value) {
	at[0] = (u8) value, at[1] = (u8) (value >> 8), at[2] = (u8) (value >> 16), at[3] = (u8) (value >> 24);
}

static void vgmStart(void) {
	const char* folder = NULL;
	if (!environment(RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY, &folder) || !folder) {
		return;
	}
	const char* name = strrchr(gamePath, '/') ? strrchr(gamePath, '/') + 1 : gamePath;
	const char* dot = strrchr(name, '.');
	char path[4096];
	time_t now = time(NULL);
	struct tm* local = localtime(&now);
	char stamp[32];
	strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", local);
	snprintf(path, sizeof(path), "%s/%.*s-%s.vgm", folder, dot ? (int) (dot - name) : (int) strlen(name), name, stamp);
	if (!(vgm = fopen(path, "wb"))) {
		return;
	}
	bool pal = megaDrive() ? md.region == MD_PAL : systemKind == SYSTEM_SG || systemKind == SYSTEM_SC ? sg.region == SG_PAL : ms.region == MS_PAL;
	double master = megaDrive() ? (pal ? 53203424.0 : 53693175.0) : (pal ? 3546893.0 : 3579545.0);
	double psgClock = megaDrive() ? master / 15 : master;
	psgRate = psgClock / 16;
	fmRate = master / 7 / 144;
	opllRate = master / 72;
	u8 header[0x80] = {'V', 'g', 'm', ' '};
	put32(header + 0x08, 0x151);
	put32(header + 0x0c, (u32) psgClock);
	if (systemKind == SYSTEM_MS && ms.hasOpll) {
		put32(header + 0x10, (u32) master);
	}
	put32(header + 0x24, pal ? 50 : 60);
	bool sg1000 = systemKind == SYSTEM_SG || systemKind == SYSTEM_SC;
	header[0x28] = sg1000 ? 0x06 : 0x09;  // the noise's feedback taps and register width
	header[0x2a] = sg1000 ? 15 : 16;
	if (megaDrive()) {
		put32(header + 0x2c, (u32) (master / 7));
	}
	put32(header + 0x34, 0x80 - 0x34);
	fwrite(header, 1, sizeof(header), vgm);
	vgmFrameStart = vgmLast = 0, vgmWritten = 0;
	soundWrite = vgmWrite;
	// the chips' registers as they are now are not known to the log; it starts from the next writes
}

static void vgmStop(void) {
	soundWrite = NULL;
	if (!vgm) {
		return;
	}
	vgmLast = vgmFrameStart;
	vgmWait();
	vgmByte(0x66);
	long size = ftell(vgm);
	u8 field[4];
	put32(field, (u32) (size - 4));
	fseek(vgm, 0x04, SEEK_SET), fwrite(field, 1, 4, vgm);
	put32(field, vgmWritten);
	fseek(vgm, 0x18, SEEK_SET), fwrite(field, 1, 4, vgm);
	fclose(vgm);
	vgm = NULL;
}

// The picture, in RGB565, at most 1495 / 4 dots wide and twice 294 lines; three times as wide through
// the NTSC filter.

enum { OUTPUT_WIDTH = 376, OUTPUT_HEIGHT = 588, FILTERED_WIDTH = COMPOSITE_SCALE * OUTPUT_WIDTH };
static u16 output[OUTPUT_WIDTH * OUTPUT_HEIGHT];
static u16 previous[OUTPUT_WIDTH * OUTPUT_HEIGHT];  // the last frame before blending, for LCD ghosting
static unsigned previousWidth, previousHeight;
static u16 filtered[FILTERED_WIDTH * OUTPUT_HEIGHT];
static bool frameField;
static u16* colors;      // every value a dot of the picture can have, as RGB565
static u32 colorCount;
static u8 mdRed[32], mdGreen[32], mdBlue[32];

static u16 rgb565(u32 rgb) {
	return (u16) ((rgb >> 8 & 0xf800) | (rgb >> 5 & 0x07e0) | (rgb >> 3 & 0x001f));
}

static void makeColors(void) {
	free(colors);
	colorCount = systemKind == SYSTEM_MD || systemKind == SYSTEM_MCD || systemKind == SYSTEM_32X ? 65536 : systemKind == SYSTEM_GG ? 4096 : 64;
	colors = malloc(colorCount * sizeof(u16));
	for (u32 n = 0; n < colorCount; ++n) {
		u32 rgb;
		if (colorCount == 65536) {
			rgb = mdColor(n);
		} else if (systemKind == SYSTEM_GG) {
			rgb = (n & 15) * 17 << 16 | (n >> 4 & 15) * 17 << 8 | (n >> 8 & 15) * 17;
		} else if (systemKind == SYSTEM_SG || systemKind == SYSTEM_SC) {
			rgb = sgColor(n);
		} else {
			rgb = (n & 3) * 85 << 16 | (n >> 2 & 3) * 85 << 8 | (n >> 4 & 3) * 85;
		}
		colors[n] = rgb565(rgb);
	}
	if (colorCount == 65536) {
		// A Mega Drive dot's red, green and blue fields, by its mode (shadow, normal, highlight) and level
		for (u32 mode = 0; mode < 4; ++mode) {
			for (u32 v = 0; v < 8; ++v) {
				mdRed[mode * 8 + v] = (u8) (colors[mode << 9 | v] >> 11);
				mdGreen[mode * 8 + v] = (u8) (colors[mode << 9 | v << 3] >> 5 & 63);
				mdBlue[mode * 8 + v] = (u8) (colors[mode << 9 | v << 6] & 31);
			}
		}
	}
}

// A row's dots (every stride'th) as RGB565: Mega Drive dots sixteen at a time from the fields' tables
// where the device can, the rest from colors.
static void convertRow(u16* to, const u32* from, u32 stride, u32 count) {
	u32 c = 0;
#if defined(__aarch64__)
	uint8x16x2_t red = vld1q_u8_x2(mdRed), green = vld1q_u8_x2(mdGreen), blue = vld1q_u8_x2(mdBlue);
	for (; c + 16 <= count; c += 16) {
		uint16x8_t lo, hi;
		if (stride == 1) {
			uint32x4x4_t d = vld1q_u32_x4(from + c);
			lo = vcombine_u16(vmovn_u32(d.val[0]), vmovn_u32(d.val[1]));
			hi = vcombine_u16(vmovn_u32(d.val[2]), vmovn_u32(d.val[3]));
		} else {
			uint32x4x4_t a = vld4q_u32(from + (size_t) c * 4), b = vld4q_u32(from + (size_t) c * 4 + 16);
			uint32x4x4_t e = vld4q_u32(from + (size_t) c * 4 + 32), f = vld4q_u32(from + (size_t) c * 4 + 48);
			lo = vcombine_u16(vmovn_u32(a.val[0]), vmovn_u32(b.val[0]));
			hi = vcombine_u16(vmovn_u32(e.val[0]), vmovn_u32(f.val[0]));
		}
		if (vmaxvq_u16(vorrq_u16(lo, hi)) >= 0x800) {  // (a 32X dot among them)
			for (u32 k = 0; k < 16; ++k) {
				to[c + k] = colors[from[(size_t) (c + k) * stride] & 0xffff];
			}
			continue;
		}
		uint8x16_t level = vcombine_u8(vmovn_u16(lo), vmovn_u16(hi));
		uint8x16_t mode = vandq_u8(vcombine_u8(vshrn_n_u16(lo, 6), vshrn_n_u16(hi, 6)), vdupq_n_u8(0x18));
		uint8x16_t r = vqtbl2q_u8(red, vorrq_u8(vandq_u8(level, vdupq_n_u8(7)), mode));
		uint8x16_t g = vqtbl2q_u8(green, vorrq_u8(vandq_u8(vshrq_n_u8(level, 3), vdupq_n_u8(7)), mode));
		uint8x16_t b = vqtbl2q_u8(blue, vandq_u8(vcombine_u8(vshrn_n_u16(lo, 6), vshrn_n_u16(hi, 6)), vdupq_n_u8(31)));
		uint16x8_t outLo = vorrq_u16(vorrq_u16(vshlq_n_u16(vmovl_u8(vget_low_u8(r)), 11), vshlq_n_u16(vmovl_u8(vget_low_u8(g)), 5)), vmovl_u8(vget_low_u8(b)));
		uint16x8_t outHi = vorrq_u16(vorrq_u16(vshlq_n_u16(vmovl_high_u8(r), 11), vshlq_n_u16(vmovl_high_u8(g), 5)), vmovl_high_u8(b));
		vst1q_u16(to + c, outLo);
		vst1q_u16(to + c + 8, outHi);
	}
#endif
	for (; c < count; ++c) {
		to[c] = colors[from[(size_t) c * stride] & 0xffff];
	}
}

struct Shown {
	unsigned width, height;
	double aspect;  // of the picture as the console's pixels shape it
	const u16* pixels;
	size_t pitch;
};

static int shownLeft, shownTop;  // where the picture shown starts on an 8-bit system's canvas
static int mdShownLeft = 105, mdShownTop = 11, mdActiveTop = 11;  // and on the Mega Drive's (in 1495ths and lines)
static unsigned mdShownWidth = 1280, mdShownRows = 224;
static bool wasInterlaced;   // the last frame drawn was, so its other field is in output to weave with
static unsigned wovenWidth;  // and this wide
static unsigned shownWidth = 256, shownHeight = 192;

// The part of the canvas shown: ares's active area, with as much of the border as chosen.
// A Mega Drive picture's rows as RGB565 into output: run on the drawing thread where there is one.
struct PictureRows {
	const u32* canvas;
	u32 rows, first, step, x, width;
	bool weave;
	u32 drawn;
	u16* hd;  // HD Sega CD Graphics Chip: the picture made mdHdScale times larger here as well (NULL: not)
};

static struct PictureRows picture;
static bool pictureLater;  // being made on the drawing thread

// A row of the picture as RGB565.
static void pictureRow(const struct PictureRows* p, const u32* canvas, u32 r) {
	u32 const at = p->first + r * p->step;
	u16* to = output + (size_t) r * OUTPUT_WIDTH;
	if (at >= md.rows) {
		// (240 lines asked for on an NTSC console: more than its frame has left, and interlaced, than the canvas)
		memset(to, 0, p->width * sizeof(u16));
		return;
	}
	const u32* row = canvas + (size_t) at * MD_SCREEN_WIDTH;
	u32 compact = row[MD_SCREEN_WIDTH - 1];
	if (compact == MD_COMPACT + 320 && p->width == 320) {
		convertRow(to, row, 1, 320);
	} else if (compact == MD_COMPACT + 256 && p->width == 320) {
		// (as the canvas's dots would show it: 320 columns from 256 pixels)
		for (u32 c = 0; c < 320; ++c) {
			to[c] = colors[row[c * 4 / 5] & 0xffff];
		}
	} else {
		convertRow(to, row + p->x, 4, p->width);
	}
}

// The rows are made as their lines are drawn (on the drawing thread, or by Balanced as it runs), as the last
// picture was shown (ahead): the picture's job then makes only those not made, or all of them if the
// picture isn't shown as the last was or isn't the canvas its lines went to.
static struct PictureRows ahead;
static bool aheadValid;
static const u32* aheadCanvas;  // the canvas the lines since the last picture went to
static u8 aheadMade[OUTPUT_HEIGHT];

static void lineDrawn(const struct MdLine* l) {
	if (!aheadValid) {
		return;
	}
	size_t size = (size_t) MD_SCREEN_WIDTH * md.rows;
	const u32* canvas = (size_t) (l->out - md.canvas) < size ? md.canvas : (size_t) (l->out - md.picture) < size ? md.picture : NULL;
	if (!canvas || (aheadCanvas && canvas != aheadCanvas)) {
		return;  // (the next picture's first line, drawn before this one's job: its row made by the next job)
	}
	aheadCanvas = canvas;
	u32 at = (u32) ((size_t) (l->out - canvas) / MD_SCREEN_WIDTH);
	if (at < ahead.first || (at - ahead.first) % ahead.step) {
		return;
	}
	u32 r = (at - ahead.first) / ahead.step;
	if (r >= ahead.rows || r >= OUTPUT_HEIGHT || (ahead.weave && (r & 1) != ahead.drawn)) {
		return;
	}
	if (l->dot) {
		aheadMade[r] = 0;  // (made again with the dot)
		return;
	}
	pictureRow(&ahead, canvas, r);
	aheadMade[r] = 1;
}

// HD Sega CD Graphics Chip: the picture mdHdScale times larger each way, its rows drawn finer where they
// were, the others' pixels made larger (from output, made first).
static u16* hdPictures[2];
static u32 hdPictureNext;

// Four pixels made five across a row of count (a multiple of 40): pixel c from c * 4 / 5.
static void stretchRow(u16* to, const u16* from, u32 count) {
	u32 c = 0;
#if defined(__aarch64__)
	// (the bytes of the 40 pixels from 32, eight a vector)
	static const u8 pick[5][16] = {
		{0, 1, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 8, 9, 10, 11},
		{12, 13, 14, 15, 16, 17, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25},
		{24, 25, 26, 27, 28, 29, 30, 31, 32, 33, 32, 33, 34, 35, 36, 37},
		{38, 39, 40, 41, 40, 41, 42, 43, 44, 45, 46, 47, 48, 49, 48, 49},
		{50, 51, 52, 53, 54, 55, 56, 57, 56, 57, 58, 59, 60, 61, 62, 63},
	};
	for (; c + 40 <= count; c += 40) {
		uint8x16x4_t in = vld1q_u8_x4((const u8*) (from + c * 4 / 5));
		for (u32 v = 0; v < 5; ++v) {
			vst1q_u8((u8*) (to + c + v * 8), vqtbl4q_u8(in, vld1q_u8(pick[v])));
		}
	}
#endif
	for (; c < count; ++c) {
		to[c] = from[c * 4 / 5];
	}
}

static void hdPicture(const struct PictureRows* p) {
	u32 const n = mdHdScale, width = 320 * n;
	int slot = mdHdSlotOf(p->canvas);
	for (u32 r = 0; r < p->rows && r < OUTPUT_HEIGHT; ++r) {
		u32 canvasRow = p->first + r * p->step, drawn = mdHdRowWidth(slot, canvasRow);
		u16* to = p->hd + (size_t) r * n * width;
		if (drawn) {
			const u32* from = mdHdRow((u32) slot, canvasRow);
			for (u32 j = 0; j < n; ++j, to += width, from += drawn * n) {
				if (drawn == 320) {
					convertRow(to, from, 1, width);
				} else {
					// (256 pixels across the 320's width, as the canvas's dots have them)
					static u16 narrow[256 * MD_HD_MOST];
					convertRow(narrow, from, 1, drawn * n);
					stretchRow(to, narrow, width);
				}
			}
			continue;
		}
		const u16* row = output + (size_t) r * OUTPUT_WIDTH;
		u32 c = 0;
#if defined(__aarch64__)
		for (; c < 320; c += 8) {
			uint16x8_t v = vld1q_u16(row + c);
			if (n == 2) {
				vst2q_u16(to + c * 2, ((uint16x8x2_t) {{v, v}}));
			} else if (n == 3) {
				vst3q_u16(to + c * 3, ((uint16x8x3_t) {{v, v, v}}));
			} else {
				vst4q_u16(to + c * 4, ((uint16x8x4_t) {{v, v, v, v}}));
			}
		}
#endif
		for (; c < 320; ++c) {
			for (u32 i = 0; i < n; ++i) {
				to[c * n + i] = row[c];
			}
		}
		for (u32 j = 1; j < n; ++j) {
			memcpy(to + (size_t) j * width, to, width * sizeof(u16));
		}
	}
}

// The HD chip as the options and the game have it: from the next frame, the drawing thread stopped first.
static void applyHd(void) {
	bool live = loaded && systemKind == SYSTEM_MCD && arq_genMode != MODE_EXACT && ntscFilter == COMPOSITE_OFF && hdWanted > 1;
	if (live == mdHdLive && (!live || hdWanted == mdHdScale)) {
		return;
	}
	mdRenderSync();
	if (live && !hdPictures[0]) {
		for (int n = 0; n < 2; ++n) {
			hdPictures[n] = malloc((size_t) 320 * MD_HD_MOST * OUTPUT_HEIGHT / 2 * MD_HD_MOST * sizeof(u16));
		}
	}
	if (!live || !hdPictures[0] || !hdPictures[1] || !mdHdSet(hdWanted, true)) {
		mdHdSet(1, false);
	}
}

static void pictureRows(void* arg) {
	const struct PictureRows* p = arg;
	bool made = aheadValid && aheadCanvas == p->canvas && ahead.rows == p->rows && ahead.first == p->first &&
	            ahead.step == p->step && ahead.x == p->x && ahead.width == p->width && ahead.weave == p->weave && (!p->weave || ahead.drawn == p->drawn);
	for (u32 r = 0; r < p->rows && r < OUTPUT_HEIGHT; ++r) {
		if (p->weave && (r & 1) != p->drawn) {
			continue;
		}
		if (!(made && aheadMade[r])) {
			pictureRow(p, p->canvas, r);
		}
	}
	if (p->hd) {
		hdPicture(p);
	}
	ahead = *p;
	// (Balanced draws its lines here, the 32X's dots straight on the canvas)
	aheadValid = mdRenderThreaded || (arq_genMode != MODE_EXACT && !md.mega32X), aheadCanvas = NULL;
	memset(aheadMade, 0, sizeof(aheadMade));
}

// The picture made, where the drawing thread was making it.
static void pictureDone(void) {
	if (pictureLater) {
		mdRenderJobDone();
		pictureLater = false;
	}
}

static struct Shown drawPicture(void) {
	struct Shown shown = {0, 0, 4.0 / 3.0, output, OUTPUT_WIDTH * sizeof(u16)};
	bool tall = bordersMode == 1 || bordersMode == 3, wide = bordersMode >= 2;
	if (systemKind == SYSTEM_MD || systemKind == SYSTEM_MCD || systemKind == SYSTEM_32X) {
		bool interlace = md.vdp.latch.interlace;
		bool pal = md.region == MD_PAL;
		u32 x = 105, width = 1280, y, height;
		if (wide) {
			x = 40, width = 1495 - 80;
		}
		if (tall) {
			y = 0, height = pal ? 294 : 243;
		} else {
			height = md.vdp.latch.overscan ? 240 : 224;
			y = pal ? 30 + 8 * !md.vdp.latch.overscan : 11;
		}
		u32 scale = interlace ? 2 : 1;
		u32 rows = height * scale, first = y * scale, step = 1;
		if (interlace && singleField) {
			rows = height, step = 2, first += md.vdp.state.field ^ 1;
		}
		shown.width = width / 4, shown.height = rows;
		mdShownLeft = (int) x, mdShownWidth = width;
		mdShownTop = (int) y, mdShownRows = height;  // in lines, not the canvas's interlaced rows
		mdActiveTop = pal ? 30 + 8 * !md.vdp.latch.overscan : 11;
		// Woven, a frame has only its own field's lines (each is drawn on a fresh canvas): the other
		// field's are kept from the frame before.
		bool weave = interlace && !singleField && wasInterlaced && shown.width == wovenWidth;
		u32 drawn = md.vdp.state.field ^ 1;
		wasInterlaced = interlace, wovenWidth = shown.width;
		picture = (struct PictureRows) {md.shown, rows, first, step, x, shown.width, weave, drawn, NULL};
		if (mdHdLive && !wide && !tall && !interlace && hdPictures[0]) {
			picture.hd = hdPictures[hdPictureNext ^= 1];
		}
		pictureLater = mdRenderJob(pictureRows, &picture);  // (on the drawing thread, whose own the rows are)
		if (!pictureLater) {
			pictureRows(&picture);
		}
		// 320 dots of H40 make a 4:3 picture 224 lines high; the borders keep that pixel shape
		shown.aspect = (double) shown.width / (double) height * (4.0 / 3.0) / (320.0 / 224.0);
		if (picture.hd) {
			shown.pixels = picture.hd;
			shown.width *= mdHdScale, shown.height *= mdHdScale;
			shown.pitch = shown.width * sizeof(u16);
		}
		return shown;
	}
	const u32* picture;
	u32 canvasWidth = 284, x, y, width, height;
	double pixelAspect = (4.0 / 3.0) / (256.0 / 192.0);
	if (systemKind == SYSTEM_SG || systemKind == SYSTEM_SC) {
		picture = sg.picture;
		x = 13, y = 27, width = 256, height = 192;
		if (wide) {
			x = 0, width = 284;
		}
		if (tall) {
			y = 0, height = 243;
		}
	} else {
		picture = ms.picture;
		u32 screenHeight = (u32) msScreenHeight();
		x = 13, y = 27, width = 284 - 28, height = screenHeight - 51;
		if (ms.region == MS_PAL) {
			y += 21, height -= 13;
		}
		if (systemKind == SYSTEM_GG) {
			pixelAspect = 1;  // 160 by 144 makes 10:9
			if (ms.gameGearMs) {
				x = 21, y = 27, width = 248, height = 200;
			} else if (!ggExtended) {
				x = 61, y = 51, width = 160, height = 144;
			}
		} else {
			if (wide) {
				x = 0, width = 284;
			}
			if (tall) {
				y = 0, height = screenHeight;
			}
			if (leftBar && !wide) {
				x += 8, width -= leftBar == 2 ? 16 : 8;
			}
		}
	}
	shownLeft = (int) x, shownTop = (int) y;
	u32 mask = colorCount - 1;
	for (u32 r = 0; r < height; ++r) {
		const u32* from = picture + (size_t) (y + r) * canvasWidth + x;
		u16* to = output + (size_t) r * OUTPUT_WIDTH;
		for (u32 c = 0; c < width; ++c) {
			to[c] = colors[from[c] & mask];
		}
	}
	shown.width = width, shown.height = height;
	shownWidth = width, shownHeight = height;
	shown.aspect = (double) width / (double) height * pixelAspect;
	return shown;
}

// The two Game Gears' screens on the cable: side by side (one above the other when two wide ones don't
// fit), one above the other, or one alone. Where one is smaller the other's side is black.
static u16 linkPicture[OUTPUT_WIDTH * OUTPUT_HEIGHT];

static struct Shown drawLinked(void) {
	if (linkScreens >= 2) {
		msNow = &msConsoles[linkScreens - 2];
		struct Shown shown = drawPicture();
		msNow = &msConsoles[0];
		return shown;
	}
	msNow = &msConsoles[1];
	struct Shown two = drawPicture();
	for (u32 r = 0; r < two.height; ++r) {
		memcpy(linkPicture + (size_t) r * OUTPUT_WIDTH, output + (size_t) r * OUTPUT_WIDTH, two.width * sizeof(u16));
	}
	msNow = &msConsoles[0];
	struct Shown shown = drawPicture();
	bool const side = linkScreens == 0 && shown.width + two.width <= OUTPUT_WIDTH;
	if (!side && shown.height + two.height > OUTPUT_HEIGHT) {
		return shown;
	}
	u32 const x = side ? shown.width : 0, y = side ? 0 : shown.height;
	u32 const width = side ? shown.width + two.width : shown.width > two.width ? shown.width : two.width;
	u32 const height = side ? (shown.height > two.height ? shown.height : two.height) : shown.height + two.height;
	for (u32 r = 0; r < height; ++r) {
		u16* row = output + (size_t) r * OUTPUT_WIDTH;
		bool const oneRow = r < shown.height, twoRow = r >= y && r - y < two.height;
		u32 const oneEnd = oneRow ? shown.width : 0;
		if (twoRow) {
			memcpy(row + x, linkPicture + (size_t) (r - y) * OUTPUT_WIDTH, two.width * sizeof(u16));
		}
		u32 const twoStart = twoRow ? x : width, twoEnd = twoRow ? x + two.width : width;
		for (u32 c = oneEnd; c < width; ++c) {
			if (c < twoStart || c >= twoEnd) {
				row[c] = 0;
			}
		}
	}
	double const pixel = shown.aspect / ((double) shown.width / shown.height);
	shown.width = width, shown.height = height;
	shown.aspect = (double) width / height * pixel;
	return shown;
}

// Each pixel the average of this frame's and the last's, as a slow LCD shows them.
static void ghost(const struct Shown* shown) {
	bool same = shown->width == previousWidth && shown->height == previousHeight;
	for (u32 r = 0; r < shown->height; ++r) {
		u16* row = output + (size_t) r * OUTPUT_WIDTH;
		u16* last = previous + (size_t) r * OUTPUT_WIDTH;
		for (u32 c = 0; c < shown->width; ++c) {
			u16 now = row[c];
			if (same) {
				u16 before = last[c];
				row[c] = (u16) (((now ^ before) & 0xf7de) >> 1) + (now & before);
			}
			last[c] = now;
		}
	}
	previousWidth = shown->width, previousHeight = shown->height;
}

// The picture as a TV decoded it from the signal, three pixels to a dot.
static void filterPicture(struct Shown* shown) {
	if (shown->width > COMPOSITE_MOST) {
		return;
	}
	bool pal = systemKind == SYSTEM_MS || systemKind == SYSTEM_GG ? ms.region == MS_PAL
	           : systemKind == SYSTEM_SG || systemKind == SYSTEM_SC ? sg.region == SG_PAL : md.region == MD_PAL;
	u32 width = shown->width * COMPOSITE_SCALE;
	for (u32 r = 0; r < shown->height; ++r) {
		compositeLine(ntscFilter, pal, r, pal ? 0 : frameField, output + (size_t) r * OUTPUT_WIDTH, shown->width, false, filtered + (size_t) r * width);
	}
	frameField = !frameField;
	shown->width = width;
	shown->pixels = filtered;
	shown->pitch = width * sizeof(u16);
}

// The light guns' aims, as the frontend gives them over the picture (0 to 65535; -1 off the screen).
static int aimX[4] = {-1, -1, -1, -1}, aimY[4] = {-1, -1, -1, -1};

static void drawCrosshair(const struct Shown* shown, int gun) {
	if (aimX[gun] < 0 || aimY[gun] < 0) {
		return;
	}
	int x = aimX[gun] * (int) shown->width / 65536, y = aimY[gun] * (int) shown->height / 65536;
	for (int d = -4; d <= 4; ++d) {
		if (x + d >= 0 && x + d < (int) shown->width) {
			output[(size_t) y * OUTPUT_WIDTH + (size_t) (x + d)] ^= 0xffff;
		}
		if (d && y + d >= 0 && y + d < (int) shown->height) {
			output[(size_t) (y + d) * OUTPUT_WIDTH + (size_t) x] ^= 0xffff;
		}
	}
}

// Controllers. RETRO_DEVICE_JOYPAD itself means the pad the game expects: on a Mega Drive the kind the
// option picks, on a Master System the paddle or Sports Pad for a game made for one.

enum {
	DEVICE_MD3 = RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_JOYPAD, 0),
	DEVICE_MD6 = RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_JOYPAD, 1),
	DEVICE_MS_PAD = RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_JOYPAD, 2),
	DEVICE_MS_MD3 = RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_JOYPAD, 3),
	DEVICE_MS_MD6 = RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_JOYPAD, 4),
	DEVICE_TEAM_PLAYER = RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_JOYPAD, 5),
	DEVICE_4WAY_PLAY = RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_JOYPAD, 6),
	DEVICE_MASTER_TAP = RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_JOYPAD, 7),
	DEVICE_ACTIVATOR = RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_JOYPAD, 8),
	DEVICE_COLECO_HAND = RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_JOYPAD, 9),
	DEVICE_SUPER_ACTION = RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_JOYPAD, 10),
	DEVICE_MOUSE = RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_MOUSE, 0),
	DEVICE_PADDLE = RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_ANALOG, 0),
	DEVICE_SPORTS_PAD = RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_ANALOG, 1),
	DEVICE_XE1AP = RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_ANALOG, 2),
	DEVICE_WHEEL = RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_ANALOG, 3),
	DEVICE_ROLLER = RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_ANALOG, 4),
	DEVICE_PHASER = RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_LIGHTGUN, 0),
	DEVICE_MENACER = RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_LIGHTGUN, 1),
	DEVICE_JUSTIFIER = RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_LIGHTGUN, 2),
	DEVICE_GRAPHIC_BOARD = RETRO_DEVICE_SUBCLASS(RETRO_DEVICE_POINTER, 0),
};

static unsigned portDevice[2] = {RETRO_DEVICE_JOYPAD, RETRO_DEVICE_JOYPAD};
static int plugged[2];      // what each port has, as the system names it
static bool gameTeamPlayer;  // a Team Player in port 1, for a game whose header says it takes one
static bool gamePaddle, gameSportsPad, gameGraphicBoard;
static double paddlePosition[2];

// What the frontend's device for a port is on this system.
static int deviceFor(unsigned port) {
	unsigned device = portDevice[port];
	if (megaDrive()) {
		// the 4-Way Play is in both ports when either has it
		if (device == DEVICE_4WAY_PLAY || portDevice[port ^ 1] == DEVICE_4WAY_PLAY) {
			return MD_PAD_4WAY_PLAY;
		}
		if (port == 0 && device == RETRO_DEVICE_JOYPAD && gameTeamPlayer) {
			return MD_PAD_TEAM_PLAYER;
		}
		return device == RETRO_DEVICE_NONE ? MD_PAD_NONE : device == DEVICE_MD3 ? MD_PAD_CONTROL : device == DEVICE_MD6 ? MD_PAD_FIGHTING
		       : device == DEVICE_MOUSE ? MD_PAD_MOUSE : device == DEVICE_TEAM_PLAYER ? MD_PAD_TEAM_PLAYER
		       : device == DEVICE_MENACER ? MD_PAD_MENACER : device == DEVICE_JUSTIFIER ? MD_PAD_JUSTIFIER
		       : device == DEVICE_XE1AP ? MD_PAD_XE1AP
		       : device == DEVICE_ACTIVATOR ? MD_PAD_ACTIVATOR
		       : sixButtons ? MD_PAD_FIGHTING : MD_PAD_CONTROL;
	}
	switch (device) {
	case RETRO_DEVICE_NONE: return MS_DEVICE_NONE;
	case DEVICE_MS_PAD: return MS_DEVICE_GAMEPAD;
	case DEVICE_MS_MD3: return MS_DEVICE_MD_CONTROL_PAD;
	case DEVICE_MS_MD6: return MS_DEVICE_MD_FIGHTING_PAD;
	case DEVICE_MOUSE: return MS_DEVICE_MOUSE;
	case DEVICE_PADDLE: return MS_DEVICE_PADDLE;
	case DEVICE_SPORTS_PAD: return MS_DEVICE_SPORTS_PAD;
	case DEVICE_PHASER: return MS_DEVICE_LIGHT_PHASER;
	case DEVICE_MASTER_TAP: return MS_DEVICE_MASTER_TAP;
	case DEVICE_GRAPHIC_BOARD: return MS_DEVICE_GRAPHIC_BOARD;
	}
	return port == 0 && gamePaddle ? MS_DEVICE_PADDLE : port == 0 && gameSportsPad ? MS_DEVICE_SPORTS_PAD
	       : port == 0 && gameGraphicBoard ? MS_DEVICE_GRAPHIC_BOARD : MS_DEVICE_GAMEPAD;
}

// The header's list of the devices a Mega Drive game takes, at 0x190: '4' is the Team Player.
static bool headerTakesTeamPlayer(void) {
	if (!md.cart.rom || md.cart.romSize < 0x200 >> 1) {
		return false;
	}
	for (unsigned n = 0x190; n < 0x1a0; ++n) {
		if ((u8) (md.cart.rom[n >> 1] >> (n & 1 ? 0 : 8)) == '4') {
			return true;
		}
	}
	return false;
}

// The devices chosen, into the game running (the SG-1000 has pads only, the ColecoVision plugColeco's).
static void plugColeco(void);

static void plugDevices(void) {
	if (systemKind == SYSTEM_SG && sg.model == SG_COLECO) {
		plugColeco();
		return;
	}
	if (systemKind == SYSTEM_SG || systemKind == SYSTEM_SC || systemKind == SYSTEM_GG || !systemKind) {
		return;
	}
	for (unsigned port = 0; port < 2; ++port) {
		int device = deviceFor(port);
		if (device != plugged[port]) {
			plugged[port] = device;
			if (megaDrive()) {
				mdPlug((int) port, device);
			} else {
				msPlug((int) port, device);
			}
		}
	}
	if (megaDrive()) {
		plugged[0] = md.ports[0].device, plugged[1] = md.ports[1].device;
	}
}

// The keyboard on the screen: the machine's own keys, or its controllers' keypads.
enum { OSK_SC3000, OSK_ADAM, OSK_OMV, OSK_PICO, OSK_COLECO_1, OSK_COLECO_2 };

// (a key's code: its row and column)
#define K(label, row, x, width, line, column) { label, row, x, width, OSK_SC3000, (line) << 4 | (column) }
static const struct OskKey scKeys[] = {
	K("1\n!", 0, 0, 2, 0, 0), K("2\n\"", 0, 2, 2, 1, 0), K("3\n#", 0, 4, 2, 2, 0), K("4\n$", 0, 6, 2, 3, 0), K("5\n%", 0, 8, 2, 4, 0),
	K("6\n&", 0, 10, 2, 5, 0), K("7\n'", 0, 12, 2, 6, 0), K("8\n(", 0, 14, 2, 0, 8), K("9\n)", 0, 16, 2, 1, 8), K("0", 0, 18, 2, 2, 8),
	K("-\n=", 0, 20, 2, 3, 8), K("\3\n\4", 0, 22, 2, 4, 8), K("YEN\n|", 0, 24, 3, 5, 8), K("BREAK", 0, 27, 5, 6, 8),
	K("FUNC", 1, 0, 3, 5, 11), K("Q", 1, 3, 2, 0, 1), K("W", 1, 5, 2, 1, 1), K("E", 1, 7, 2, 2, 1), K("R", 1, 9, 2, 3, 1), K("T", 1, 11, 2, 4, 1),
	K("Y", 1, 13, 2, 5, 1), K("U", 1, 15, 2, 6, 1), K("I", 1, 17, 2, 0, 7), K("O", 1, 19, 2, 1, 7), K("P", 1, 21, 2, 2, 7),
	K("@\n`", 1, 23, 2, 3, 7), K("[\n\5", 1, 25, 2, 4, 7), K("DEL\nINS", 1, 27, 5, 3, 4),
	K("CTRL", 2, 0, 4, 6, 10), K("A", 2, 4, 2, 0, 2), K("S", 2, 6, 2, 1, 2), K("D", 2, 8, 2, 2, 2), K("F", 2, 10, 2, 3, 2), K("G", 2, 12, 2, 4, 2),
	K("H", 2, 14, 2, 5, 2), K("J", 2, 16, 2, 6, 2), K("K", 2, 18, 2, 0, 6), K("L", 2, 20, 2, 1, 6), K(";\n+", 2, 22, 2, 2, 6),
	K(":\n*", 2, 24, 2, 3, 6), K("]\n\6", 2, 26, 2, 4, 6), K("CR", 2, 28, 4, 5, 6),
	K("SHIFT\n\1", 3, 0, 5, 6, 11), K("Z", 3, 5, 2, 0, 3), K("X", 3, 7, 2, 1, 3), K("C", 3, 9, 2, 2, 3), K("V", 3, 11, 2, 3, 3),
	K("B", 3, 13, 2, 4, 3), K("N", 3, 15, 2, 5, 3), K("M", 3, 17, 2, 6, 3), K(",\n<", 3, 19, 2, 0, 5), K(".\n>", 3, 21, 2, 1, 5),
	K("/\n?", 3, 23, 2, 2, 5), K("PI", 3, 25, 2, 3, 5), K("^", 3, 27, 2, 6, 6), K("SHF\n\1", 3, 29, 3, 6, 11),
	K("GRPH", 4, 0, 4, 6, 9), K("ENG", 4, 4, 3, 0, 4), K("SPACE", 4, 7, 14, 1, 4), K("HOME\nCLR", 4, 21, 4, 2, 4),
	K("{", 4, 25, 2, 5, 5), K("~", 4, 27, 2, 4, 5), K("}", 4, 29, 2, 6, 5),
};
#undef K
#define K(label, row, x, width, line, column) { label, row, x, width, OSK_ADAM, (line) << 4 | (column) }
static const struct OskKey adamTyping[] = {
	K("ESC", 0, 0, 3, 7, 1), K("I", 0, 3, 3, 0, 1), K("II", 0, 6, 3, 0, 2), K("III", 0, 9, 3, 0, 3), K("IV", 0, 12, 3, 0, 4), K("V", 0, 15, 3, 0, 5),
	K("VI", 0, 18, 3, 0, 6), K("WILD", 0, 21, 4, 0, 0), K("UNDO", 0, 25, 4, 0, 7), K("CLR", 0, 29, 3, 7, 7),
	K("1\n!", 1, 0, 2, 1, 0), K("2\n@", 1, 2, 2, 1, 1), K("3\n#", 1, 4, 2, 1, 2), K("4\n$", 1, 6, 2, 1, 3), K("5\n%", 1, 8, 2, 1, 4),
	K("6\n_", 1, 10, 2, 1, 5), K("7\n&", 1, 12, 2, 1, 6), K("8\n*", 1, 14, 2, 1, 7), K("9\n(", 1, 16, 2, 5, 0), K("0\n)", 1, 18, 2, 5, 1),
	K("-\n`", 1, 20, 2, 5, 2), K("+\n=", 1, 22, 2, 5, 3), K("\3\n\4", 1, 24, 2, 5, 4), K("BKSP", 1, 26, 6, 8, 4),
	K("TAB", 2, 0, 3, 2, 0), K("Q", 2, 3, 2, 2, 1), K("W", 2, 5, 2, 2, 2), K("E", 2, 7, 2, 2, 3), K("R", 2, 9, 2, 2, 4), K("T", 2, 11, 2, 2, 5),
	K("Y", 2, 13, 2, 2, 6), K("U", 2, 15, 2, 2, 7), K("I", 2, 17, 2, 6, 0), K("O", 2, 19, 2, 6, 1), K("P", 2, 21, 2, 6, 2),
	K("[\n\5", 2, 23, 2, 6, 3), K("]\n\6", 2, 25, 2, 6, 4), K("\\\n|", 2, 27, 5, 7, 0),
	K("LOCK", 3, 0, 4, 11, 0), K("A", 3, 4, 2, 3, 0), K("S", 3, 6, 2, 3, 1), K("D", 3, 8, 2, 3, 2), K("F", 3, 10, 2, 3, 3), K("G", 3, 12, 2, 3, 4),
	K("H", 3, 14, 2, 3, 5), K("J", 3, 16, 2, 3, 6), K("K", 3, 18, 2, 3, 7), K("L", 3, 20, 2, 5, 5), K(";\n:", 3, 22, 2, 5, 6),
	K("'\n\"", 3, 24, 2, 5, 7), K("RETURN", 3, 26, 6, 6, 7),
	K("SHIFT\n\1", 4, 0, 5, 10, 0), K("Z", 4, 5, 2, 4, 0), K("X", 4, 7, 2, 4, 1), K("C", 4, 9, 2, 4, 2), K("V", 4, 11, 2, 4, 3),
	K("B", 4, 13, 2, 4, 4), K("N", 4, 15, 2, 4, 5), K("M", 4, 17, 2, 4, 6), K(",\n<", 4, 19, 2, 4, 7), K(".\n>", 4, 21, 2, 6, 5),
	K("/\n?", 4, 23, 2, 6, 6), K("^", 4, 27, 2, 8, 0), K("SHF\n\1", 4, 29, 3, 10, 0),
	K("CTRL", 5, 0, 4, 9, 0), K("SPACE", 5, 4, 17, 7, 4), K("HOME", 5, 21, 4, 12, 0),
	K("{", 5, 25, 2, 8, 3), K("~", 5, 27, 2, 8, 2), K("}", 5, 29, 2, 8, 1),
};
static const struct OskKey adamEditing[] = {
	K("MOVE\nCOPY", 0, 0, 4, 7, 6), K("STORE\nGET", 0, 4, 4, 8, 6), K("CLEAR", 0, 8, 4, 7, 7),
	K("INSERT", 1, 0, 4, 7, 5), K("DELETE", 1, 4, 4, 8, 5), K("PRINT", 1, 8, 4, 8, 7),
};
#undef K
// (a keypad's: which of its keys)
#define K(label, row, x, target, key) { label, row, x, 2, target, key }
static const struct OskKey omvKeys[] = {
	K("A", 0, 0, OSK_OMV, 10), K("B", 0, 2, OSK_OMV, 11), K("C", 0, 4, OSK_OMV, 12), K("D", 0, 6, OSK_OMV, 13), K("E", 0, 8, OSK_OMV, 14),
	K("F", 0, 10, OSK_OMV, 15), K("G", 0, 12, OSK_OMV, 16), K("H", 0, 14, OSK_OMV, 17),
	K("1", 1, 0, OSK_OMV, 0), K("2", 1, 2, OSK_OMV, 1), K("3", 1, 4, OSK_OMV, 2), K("4", 1, 6, OSK_OMV, 3), K("5", 1, 8, OSK_OMV, 4),
	K("6", 1, 10, OSK_OMV, 5), K("7", 1, 12, OSK_OMV, 6), K("8", 1, 14, OSK_OMV, 7),
	K("9", 2, 0, OSK_OMV, 8), K("0", 2, 2, OSK_OMV, 9),
};
#define KEYPAD(to)                                                             \
	K("1", 0, 0, to, 1), K("2", 0, 2, to, 2), K("3", 0, 4, to, 3),             \
	K("4", 1, 0, to, 4), K("5", 1, 2, to, 5), K("6", 1, 4, to, 6),             \
	K("7", 2, 0, to, 7), K("8", 2, 2, to, 8), K("9", 2, 4, to, 9),             \
	K("*", 3, 0, to, 10), K("0", 3, 2, to, 0), K("#", 3, 4, to, 11)
static const struct OskKey colecoKeys1[] = { KEYPAD(OSK_COLECO_1) }, colecoKeys2[] = { KEYPAD(OSK_COLECO_2) };
#undef KEYPAD
#undef K
// (a PS/2 keyboard's: its set 2 code)
#define K(label, row, x, width, code) { label, row, x, width, OSK_PICO, code }
static const struct OskKey picoKeys[] = {
	K("ESC", 0, 0, 3, 0x76), K("1\n!", 0, 3, 2, 0x16), K("2\n\"", 0, 5, 2, 0x1e), K("3\n#", 0, 7, 2, 0x26), K("4\n$", 0, 9, 2, 0x25), K("5\n%", 0, 11, 2, 0x2e),
	K("6\n&", 0, 13, 2, 0x36), K("7\n'", 0, 15, 2, 0x3d), K("8\n(", 0, 17, 2, 0x3e), K("9\n)", 0, 19, 2, 0x46), K("0", 0, 21, 2, 0x45),
	K("-\n=", 0, 23, 2, 0x4e), K("\3\n\4", 0, 25, 2, 0x55), K("YEN\n|", 0, 27, 3, 0x6a), K("BS", 0, 30, 2, 0x66),
	K("Q", 1, 4, 2, 0x15), K("W", 1, 6, 2, 0x1d), K("E", 1, 8, 2, 0x24), K("R", 1, 10, 2, 0x2d), K("T", 1, 12, 2, 0x2c), K("Y", 1, 14, 2, 0x35),
	K("U", 1, 16, 2, 0x3c), K("I", 1, 18, 2, 0x43), K("O", 1, 20, 2, 0x44), K("P", 1, 22, 2, 0x4d), K("@\n`", 1, 24, 2, 0x54), K("[\n\5", 1, 26, 2, 0x5b),
	K("ENTER", 1, 28, 4, 0x5a),
	K("CAPS", 2, 0, 4, 0x58), K("A", 2, 4, 2, 0x1c), K("S", 2, 6, 2, 0x1b), K("D", 2, 8, 2, 0x23), K("F", 2, 10, 2, 0x2b), K("G", 2, 12, 2, 0x34),
	K("H", 2, 14, 2, 0x33), K("J", 2, 16, 2, 0x3b), K("K", 2, 18, 2, 0x42), K("L", 2, 20, 2, 0x4b), K(";\n+", 2, 22, 2, 0x4c), K(":\n*", 2, 24, 2, 0x52),
	K("]\n\6", 2, 26, 2, 0x5d), K("INS", 2, 28, 4, 0x81),
	K("SHIFT\n\1", 3, 0, 5, 0x12), K("Z", 3, 5, 2, 0x1a), K("X", 3, 7, 2, 0x22), K("C", 3, 9, 2, 0x21), K("V", 3, 11, 2, 0x2a), K("B", 3, 13, 2, 0x32),
	K("N", 3, 15, 2, 0x31), K("M", 3, 17, 2, 0x3a), K(",\n<", 3, 19, 2, 0x41), K(".\n>", 3, 21, 2, 0x49), K("/\n?", 3, 23, 2, 0x4a), K("\\\n_", 3, 25, 3, 0x51),
	K("DEL", 3, 28, 4, 0x85),
	// (the Japanese keys around the space bar, as F1 to F4 have them on the frontend's keyboard)
	K("F1", 4, 2, 3, 0x67), K("SPACE", 4, 5, 14, 0x29), K("F2", 4, 19, 3, 0x64), K("F3", 4, 22, 3, 0x13), K("F4", 4, 25, 3, 0x17),
};
#undef K
#define PAGE(name, title, keys, erase, enter) static const struct OskPage name = { title, keys, sizeof(keys) / sizeof(*keys), erase, enter }
PAGE(scPage, "KEYBOARD", scKeys, "DEL", "CR");
PAGE(adamPage, "KEYBOARD", adamTyping, "BKSP", "RETURN");
PAGE(adamEditPage, "EDITING", adamEditing, NULL, NULL);
PAGE(omvPage, "KEYPAD", omvKeys, NULL, NULL);
PAGE(colecoPage1, "KEYPAD 1", colecoKeys1, NULL, NULL);
PAGE(colecoPage2, "KEYPAD 2", colecoKeys2, NULL, NULL);
PAGE(picoKeyPage, "KEYBOARD", picoKeys, "BS", "ENTER");
#undef PAGE

// Gives the keyboard on the screen the machine's pages: none for one with no keys of its own. True where that
// changed whether it has any.
static bool useOsk(void) {
	static const struct OskPage* const scPages[] = { &scPage };
	static const struct OskPage* const adamPages[] = { &adamPage, &adamEditPage, &colecoPage1, &colecoPage2 };
	static const struct OskPage* const colecoPages[] = { &colecoPage1, &colecoPage2 };
	static const struct OskPage* const omvPages[] = { &omvPage };
	static const struct OskPage* const picoPages[] = { &picoKeyPage };
	bool const had = oskHas();
	if (!loaded || !oskWanted) {
		oskUse(NULL, 0);
	} else if (systemKind == SYSTEM_SC) {
		oskUse(scPages, 1);
	} else if (systemKind == SYSTEM_SG && sg.model == SG_COLECO) {
		adamOn ? oskUse(adamPages, 4) : oskUse(colecoPages, 2);
	} else if (systemKind == SYSTEM_SG && sg.model == SG_OMV) {
		oskUse(omvPages, 1);
	} else if (megaDrive() && !mdC2 && mdPicoKeyboard) {
		oskUse(picoPages, 1);
	} else {
		oskUse(NULL, 0);
	}
	return had != oskHas();
}

static u8 picoDown[32];  // the Keyboard Pico's keys down this frame, a bit for each code

static void pressOsk(const struct OskKey* key) {
	switch (key->target) {
	case OSK_SC3000: sg.keys[key->code >> 4] |= (u16) (1u << (key->code & 15)); break;
	case OSK_ADAM: adamKeys[key->code >> 4] |= (u16) (1u << (key->code & 15)); break;
	case OSK_OMV: sgKeypad |= 1u << key->code; break;
	case OSK_PICO: picoDown[key->code >> 3] |= (u8) (1u << (key->code & 7)); break;
	default: colecoKeys[key->target - OSK_COLECO_1] |= (u16) (1u << key->code); break;
	}
}

static bool held(unsigned port, unsigned id) {
	return inputState(port, RETRO_DEVICE_JOYPAD, 0, id) != 0;
}

// The players (a bit each) whose left stick presses their D-pad: those with a pad or a joystick, on a port
// where nothing reads the stick itself.
static unsigned stickPlayers;

// A D-pad's direction (or any button), from the D-pad or the stick.
static bool pressed(unsigned player, unsigned id) {
	return held(player, id) || ((stickPlayers >> player & 1) && (stickDpadHeld(inputState, player) >> id & 1));
}

static unsigned findStickPlayers(void) {
	if (!leftStickDpad) {
		return 0;
	}
	if (mdC2) {
		// (its wheels are switches for left and right, which nothing else on the stick turns)
		unsigned const kind = c2Set->kind;
		return kind == C2_DIAL || kind == C2_POPCORN ? 0 : kind == C2_JOY || kind == C2_OOPARTS ? 3 : 1;
	}
	if (megaDrive() && mdPico) {
		return 0;
	}
	if (msSystemE) {
		return se.kind == SE_JOY ? 3 : 0;
	}
	if (systemKind == SYSTEM_SG && sg.model == SG_COLECO) {
		return (colecoDevice[0] == COLECO_HAND ? 1 : 0) | (colecoDevice[1] == COLECO_HAND ? 2 : 0);
	}
	if (systemKind == SYSTEM_SG || systemKind == SYSTEM_SC) {
		return sg.cart.oekaki ? 2 : 3;
	}
	if (systemKind == SYSTEM_GG) {
		return 3;  // (its own pad, and player 2's on the cable: a state has no devices for it)
	}
	// The frontend's players in turn, as readMdPorts() and readPads() take them.
	unsigned players = 0, player = 0;
	for (unsigned port = 0; port < 2; ++port) {
		int const device = plugged[port];
		unsigned count = 1;
		bool pad;
		if (megaDrive()) {
			count = device == MD_PAD_TEAM_PLAYER ? 4 : device == MD_PAD_4WAY_PLAY ? (port ? 0 : 4) : device == MD_PAD_JUSTIFIER ? 2 : 1;
			pad = device == MD_PAD_CONTROL || device == MD_PAD_FIGHTING || device == MD_PAD_TEAM_PLAYER || device == MD_PAD_4WAY_PLAY || device == MD_PAD_ACTIVATOR;
		} else {
			count = device == MS_DEVICE_MASTER_TAP ? 4 : 1;
			pad = device == MS_DEVICE_GAMEPAD || device == MS_DEVICE_MD_CONTROL_PAD || device == MS_DEVICE_MD_FIGHTING_PAD || device == MS_DEVICE_MASTER_TAP;
		}
		players |= pad ? ((1u << count) - 1) << player : 0;
		player += count;
	}
	return players;
}

static u32 mdButtons(unsigned port) {
	u32 pad = 0;
	pad |= pressed(port, RETRO_DEVICE_ID_JOYPAD_UP) ? MD_UP : 0;
	pad |= pressed(port, RETRO_DEVICE_ID_JOYPAD_DOWN) ? MD_DOWN : 0;
	pad |= pressed(port, RETRO_DEVICE_ID_JOYPAD_LEFT) ? MD_LEFT : 0;
	pad |= pressed(port, RETRO_DEVICE_ID_JOYPAD_RIGHT) ? MD_RIGHT : 0;
	pad |= held(port, RETRO_DEVICE_ID_JOYPAD_Y) ? MD_A : 0;
	pad |= held(port, RETRO_DEVICE_ID_JOYPAD_B) ? MD_B : 0;
	pad |= held(port, RETRO_DEVICE_ID_JOYPAD_A) ? MD_C : 0;
	pad |= held(port, RETRO_DEVICE_ID_JOYPAD_L) ? MD_X : 0;
	pad |= held(port, RETRO_DEVICE_ID_JOYPAD_X) ? MD_Y : 0;
	pad |= held(port, RETRO_DEVICE_ID_JOYPAD_R) ? MD_Z : 0;
	pad |= held(port, RETRO_DEVICE_ID_JOYPAD_SELECT) ? MD_MODE : 0;
	pad |= held(port, RETRO_DEVICE_ID_JOYPAD_START) ? MD_START : 0;
	return pad;
}

// The mouse's movement this frame, and its buttons.
static void mouseInput(unsigned port, i32* x, i32* y, bool* left, bool* right, bool* middle) {
	*x = inputState(port, RETRO_DEVICE_MOUSE, 0, RETRO_DEVICE_ID_MOUSE_X);
	*y = inputState(port, RETRO_DEVICE_MOUSE, 0, RETRO_DEVICE_ID_MOUSE_Y);
	if (invertMouse) {
		*y = -*y;
	}
	*left = inputState(port, RETRO_DEVICE_MOUSE, 0, RETRO_DEVICE_ID_MOUSE_LEFT) != 0;
	*right = inputState(port, RETRO_DEVICE_MOUSE, 0, RETRO_DEVICE_ID_MOUSE_RIGHT) != 0;
	*middle = inputState(port, RETRO_DEVICE_MOUSE, 0, RETRO_DEVICE_ID_MOUSE_MIDDLE) != 0;
}

static i32 stick(unsigned port, unsigned axis) {
	return inputState(port, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT, axis);
}

static i32 clampAxis(double value, double most) {
	return (i32) (value > most ? most : value < -most ? -most : value);
}

// The SC-3000's keys by the frontend's: row, column and the keys that press it.
static const struct {
	u8 row, column;
	unsigned keys[2];
} keyMap[] = {
	{0, 0, {RETROK_1}}, {1, 0, {RETROK_2}}, {2, 0, {RETROK_3}}, {3, 0, {RETROK_4}}, {4, 0, {RETROK_5}}, {5, 0, {RETROK_6}}, {6, 0, {RETROK_7}},
	{0, 1, {RETROK_q}}, {1, 1, {RETROK_w}}, {2, 1, {RETROK_e}}, {3, 1, {RETROK_r}}, {4, 1, {RETROK_t}}, {5, 1, {RETROK_y}}, {6, 1, {RETROK_u}},
	{0, 2, {RETROK_a}}, {1, 2, {RETROK_s}}, {2, 2, {RETROK_d}}, {3, 2, {RETROK_f}}, {4, 2, {RETROK_g}}, {5, 2, {RETROK_h}}, {6, 2, {RETROK_j}},
	{0, 3, {RETROK_z}}, {1, 3, {RETROK_x}}, {2, 3, {RETROK_c}}, {3, 3, {RETROK_v}}, {4, 3, {RETROK_b}}, {5, 3, {RETROK_n}}, {6, 3, {RETROK_m}},
	{0, 4, {RETROK_RALT}}, {1, 4, {RETROK_SPACE}}, {2, 4, {RETROK_HOME}}, {3, 4, {RETROK_BACKSPACE, RETROK_DELETE}},
	{0, 5, {RETROK_COMMA}}, {1, 5, {RETROK_PERIOD}}, {2, 5, {RETROK_SLASH}}, {3, 5, {RETROK_END}}, {4, 5, {RETROK_DOWN}}, {5, 5, {RETROK_LEFT}}, {6, 5, {RETROK_RIGHT}},
	{0, 6, {RETROK_k}}, {1, 6, {RETROK_l}}, {2, 6, {RETROK_SEMICOLON}}, {3, 6, {RETROK_QUOTE}}, {4, 6, {RETROK_BACKSLASH}}, {5, 6, {RETROK_RETURN, RETROK_KP_ENTER}}, {6, 6, {RETROK_UP}},
	{0, 7, {RETROK_i}}, {1, 7, {RETROK_o}}, {2, 7, {RETROK_p}}, {3, 7, {RETROK_LEFTBRACKET}}, {4, 7, {RETROK_RIGHTBRACKET}},
	{0, 8, {RETROK_8}}, {1, 8, {RETROK_9}}, {2, 8, {RETROK_0}}, {3, 8, {RETROK_MINUS}}, {4, 8, {RETROK_EQUALS}}, {5, 8, {RETROK_BACKQUOTE}}, {6, 8, {RETROK_ESCAPE}},
	{6, 9, {RETROK_LALT}}, {6, 10, {RETROK_LCTRL, RETROK_RCTRL}}, {6, 11, {RETROK_LSHIFT, RETROK_RSHIFT}}, {5, 11, {RETROK_TAB}},
};

// The Keyboard Pico's keys (a Japanese keyboard's, PS/2 set 2 codes) by the frontend's, where they sit on
// a US one: the keys right of P and L as they are on a Japanese keyboard, yen on the backquote, ro on Tab;
// the Japanese keys below the space bar on F1 to F4.
static const struct {
	u8 code;
	unsigned keys[2];
} picoKeyMap[] = {
	{0x16, {RETROK_1}}, {0x1e, {RETROK_2}}, {0x26, {RETROK_3}}, {0x25, {RETROK_4}}, {0x2e, {RETROK_5}}, {0x36, {RETROK_6}}, {0x3d, {RETROK_7}},
	{0x3e, {RETROK_8}}, {0x46, {RETROK_9}}, {0x45, {RETROK_0}}, {0x4e, {RETROK_MINUS}}, {0x55, {RETROK_EQUALS}}, {0x6a, {RETROK_BACKQUOTE}},
	{0x15, {RETROK_q}}, {0x1d, {RETROK_w}}, {0x24, {RETROK_e}}, {0x2d, {RETROK_r}}, {0x2c, {RETROK_t}}, {0x35, {RETROK_y}}, {0x3c, {RETROK_u}},
	{0x43, {RETROK_i}}, {0x44, {RETROK_o}}, {0x4d, {RETROK_p}}, {0x54, {RETROK_LEFTBRACKET}}, {0x5b, {RETROK_RIGHTBRACKET}},
	{0x1c, {RETROK_a}}, {0x1b, {RETROK_s}}, {0x23, {RETROK_d}}, {0x2b, {RETROK_f}}, {0x34, {RETROK_g}}, {0x33, {RETROK_h}}, {0x3b, {RETROK_j}},
	{0x42, {RETROK_k}}, {0x4b, {RETROK_l}}, {0x4c, {RETROK_SEMICOLON}}, {0x52, {RETROK_QUOTE}}, {0x5d, {RETROK_BACKSLASH}},
	{0x1a, {RETROK_z}}, {0x22, {RETROK_x}}, {0x21, {RETROK_c}}, {0x2a, {RETROK_v}}, {0x32, {RETROK_b}}, {0x31, {RETROK_n}}, {0x3a, {RETROK_m}},
	{0x41, {RETROK_COMMA}}, {0x49, {RETROK_PERIOD}}, {0x4a, {RETROK_SLASH}}, {0x51, {RETROK_TAB}}, {0x29, {RETROK_SPACE}},
	{0x76, {RETROK_ESCAPE}}, {0x58, {RETROK_CAPSLOCK}}, {0x12, {RETROK_LSHIFT, RETROK_RSHIFT}}, {0x66, {RETROK_BACKSPACE}},
	{0x81, {RETROK_INSERT}}, {0x85, {RETROK_DELETE}}, {0x5a, {RETROK_RETURN, RETROK_KP_ENTER}},
	{0x67, {RETROK_F1}}, {0x64, {RETROK_F2, RETROK_HOME}}, {0x13, {RETROK_F3}}, {0x17, {RETROK_F4}},
};

static void readPicoKeyboard(void) {
	memset(picoDown, 0, sizeof(picoDown));
	for (size_t n = 0; n < sizeof(picoKeyMap) / sizeof(picoKeyMap[0]); ++n) {
		for (int k = 0; k < 2; ++k) {
			if (picoKeyMap[n].keys[k] && inputState(0, RETRO_DEVICE_KEYBOARD, 0, picoKeyMap[n].keys[k])) {
				picoDown[picoKeyMap[n].code >> 3] |= (u8) (1u << (picoKeyMap[n].code & 7));
			}
		}
	}
	oskForEachDown(pressOsk);
	picoKeyboardKeys(picoDown);
}

static void readKeyboard(void) {
	u16 keys[7] = {0};
	for (size_t n = 0; n < sizeof(keyMap) / sizeof(keyMap[0]); ++n) {
		for (int k = 0; k < 2; ++k) {
			if (keyMap[n].keys[k] && inputState(0, RETRO_DEVICE_KEYBOARD, 0, keyMap[n].keys[k])) {
				keys[keyMap[n].row] |= (u16) (1u << keyMap[n].column);
			}
		}
	}
	memcpy(sg.keys, keys, sizeof(keys));
}

// The Adam's keys by the frontend's, by row and column. SmartKeys I to VI are F1 to F6, WILD CARD F7, UNDO F8,
// HOME (the middle of its arrows) F9, and MOVE/COPY, STORE/GET, CLEAR, INSERT, DELETE and PRINT the keys
// between the letters and the number pad.
static const struct {
	u8 row, column;
	unsigned keys[2];
} adamKeyMap[] = {
	{0, 0, {RETROK_F7}}, {0, 1, {RETROK_F1}}, {0, 2, {RETROK_F2}}, {0, 3, {RETROK_F3}}, {0, 4, {RETROK_F4}}, {0, 5, {RETROK_F5}}, {0, 6, {RETROK_F6}}, {0, 7, {RETROK_F8}},
	{1, 0, {RETROK_1}}, {1, 1, {RETROK_2}}, {1, 2, {RETROK_3}}, {1, 3, {RETROK_4}}, {1, 4, {RETROK_5}}, {1, 5, {RETROK_6}}, {1, 6, {RETROK_7}}, {1, 7, {RETROK_8}},
	{2, 0, {RETROK_TAB}}, {2, 1, {RETROK_q}}, {2, 2, {RETROK_w}}, {2, 3, {RETROK_e}}, {2, 4, {RETROK_r}}, {2, 5, {RETROK_t}}, {2, 6, {RETROK_y}}, {2, 7, {RETROK_u}},
	{3, 0, {RETROK_a}}, {3, 1, {RETROK_s}}, {3, 2, {RETROK_d}}, {3, 3, {RETROK_f}}, {3, 4, {RETROK_g}}, {3, 5, {RETROK_h}}, {3, 6, {RETROK_j}}, {3, 7, {RETROK_k}},
	{4, 0, {RETROK_z}}, {4, 1, {RETROK_x}}, {4, 2, {RETROK_c}}, {4, 3, {RETROK_v}}, {4, 4, {RETROK_b}}, {4, 5, {RETROK_n}}, {4, 6, {RETROK_m}}, {4, 7, {RETROK_COMMA}},
	{5, 0, {RETROK_9}}, {5, 1, {RETROK_0}}, {5, 2, {RETROK_MINUS}}, {5, 3, {RETROK_EQUALS}}, {5, 4, {RETROK_BACKQUOTE}}, {5, 5, {RETROK_l}}, {5, 6, {RETROK_SEMICOLON}}, {5, 7, {RETROK_QUOTE}},
	{6, 0, {RETROK_i}}, {6, 1, {RETROK_o}}, {6, 2, {RETROK_p}}, {6, 3, {RETROK_LEFTBRACKET}}, {6, 4, {RETROK_RIGHTBRACKET}}, {6, 5, {RETROK_PERIOD}}, {6, 6, {RETROK_SLASH}}, {6, 7, {RETROK_RETURN, RETROK_KP_ENTER}},
	{7, 0, {RETROK_BACKSLASH}}, {7, 1, {RETROK_ESCAPE}}, {7, 4, {RETROK_SPACE}}, {7, 5, {RETROK_INSERT}}, {7, 6, {RETROK_HOME}}, {7, 7, {RETROK_PAGEUP}},
	{8, 0, {RETROK_UP}}, {8, 1, {RETROK_RIGHT}}, {8, 2, {RETROK_DOWN}}, {8, 3, {RETROK_LEFT}}, {8, 4, {RETROK_BACKSPACE}}, {8, 5, {RETROK_DELETE}}, {8, 6, {RETROK_END}}, {8, 7, {RETROK_PAGEDOWN}},
	{9, 0, {RETROK_LCTRL, RETROK_RCTRL}}, {10, 0, {RETROK_LSHIFT, RETROK_RSHIFT}}, {11, 0, {RETROK_CAPSLOCK}}, {12, 0, {RETROK_F9}},
};

static void readAdamKeyboard(void) {
	u16 rows[ADAM_KEY_ROWS] = {0};
	for (size_t n = 0; n < sizeof(adamKeyMap) / sizeof(adamKeyMap[0]); ++n) {
		for (int k = 0; k < 2; ++k) {
			if (adamKeyMap[n].keys[k] && inputState(0, RETRO_DEVICE_KEYBOARD, 0, adamKeyMap[n].keys[k])) {
				rows[adamKeyMap[n].row] |= (u16) (1u << adamKeyMap[n].column);
			}
		}
	}
	memcpy(adamKeys, rows, sizeof(rows));
}

// The Othello Multivision's keypad, on the keyboard's 1 to 0 and A to H (or the number pad's digits).
static void readKeypad(void) {
	static const unsigned keys[18][2] = {
		{RETROK_1, RETROK_KP1}, {RETROK_2, RETROK_KP2}, {RETROK_3, RETROK_KP3}, {RETROK_4, RETROK_KP4}, {RETROK_5, RETROK_KP5},
		{RETROK_6, RETROK_KP6}, {RETROK_7, RETROK_KP7}, {RETROK_8, RETROK_KP8}, {RETROK_9, RETROK_KP9}, {RETROK_0, RETROK_KP0},
		{RETROK_a}, {RETROK_b}, {RETROK_c}, {RETROK_d}, {RETROK_e}, {RETROK_f}, {RETROK_g}, {RETROK_h},
	};
	u32 held = 0;
	for (unsigned n = 0; n < 18; ++n) {
		for (int k = 0; k < 2; ++k) {
			if (keys[n][k] && inputState(0, RETRO_DEVICE_KEYBOARD, 0, keys[n][k])) {
				held |= 1u << n;
			}
		}
	}
	sgKeypad = held;
}

// The ColecoVision controllers' keypads: 1 to 9 where the right stick points, as they're laid out (5, the
// middle, is R3), 0 L3, * L and # R, with 1 to 4 on Start, Select, Y and X too, for choosing a game's
// skill; player 1's on the keyboard as well (the number pad's only on an Adam, which has the rest).
static void readColecoKeypads(void) {
	static const struct {
		u8 key, button;
	} buttons[] = {
		{1, RETRO_DEVICE_ID_JOYPAD_START}, {2, RETRO_DEVICE_ID_JOYPAD_SELECT}, {3, RETRO_DEVICE_ID_JOYPAD_Y}, {4, RETRO_DEVICE_ID_JOYPAD_X},
		{5, RETRO_DEVICE_ID_JOYPAD_R3}, {0, RETRO_DEVICE_ID_JOYPAD_L3}, {10, RETRO_DEVICE_ID_JOYPAD_L}, {11, RETRO_DEVICE_ID_JOYPAD_R},
	};
	static const unsigned keys[12][2] = {
		{RETROK_0, RETROK_KP0}, {RETROK_1, RETROK_KP1}, {RETROK_2, RETROK_KP2}, {RETROK_3, RETROK_KP3}, {RETROK_4, RETROK_KP4},
		{RETROK_5, RETROK_KP5}, {RETROK_6, RETROK_KP6}, {RETROK_7, RETROK_KP7}, {RETROK_8, RETROK_KP8}, {RETROK_9, RETROK_KP9},
		{RETROK_MINUS, RETROK_KP_MULTIPLY}, {RETROK_EQUALS, RETROK_KP_DIVIDE},
	};
	for (unsigned port = 0; port < 2; ++port) {
		u16 down = 0;
		for (size_t n = 0; n < sizeof(buttons) / sizeof(buttons[0]); ++n) {
			// (pad 1's L3 opens the keyboard on the screen, where there is one: its 0 is on L2, but for a Super Action's purple)
			unsigned button = buttons[n].button;
			if (button == RETRO_DEVICE_ID_JOYPAD_L3 && port == 0 && oskHas()) {
				if (colecoDevice[0] == COLECO_SUPER_ACTION) {
					continue;
				}
				button = RETRO_DEVICE_ID_JOYPAD_L2;
			}
			down |= held(port, button) ? (u16) (1u << buttons[n].key) : 0;
		}
		int const x = inputState(port, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_RIGHT, RETRO_DEVICE_ID_ANALOG_X);
		int const y = inputState(port, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_RIGHT, RETRO_DEVICE_ID_ANALOG_Y);
		// (past half way, in one of eight directions: an axis counts from two fifths of the other)
		int const ax = abs(x), ay = abs(y);
		if (ax > 16384 || ay > 16384) {
			int const column = ax * 5 > ay * 2 ? (x > 0 ? 2 : 0) : 1, row = ay * 5 > ax * 2 ? (y > 0 ? 2 : 0) : 1;
			down |= (u16) (1u << (row * 3 + column + 1));
		}
		for (unsigned n = 0; port == 0 && n < 12; ++n) {
			if ((!adamOn && inputState(0, RETRO_DEVICE_KEYBOARD, 0, keys[n][0])) || inputState(0, RETRO_DEVICE_KEYBOARD, 0, keys[n][1])) {
				down |= (u16) (1u << n);
			}
		}
		// (a Super Action Controller's purple and blue)
		if (colecoDevice[port] == COLECO_SUPER_ACTION) {
			down |= (u16) ((held(port, RETRO_DEVICE_ID_JOYPAD_L2) ? 1u << 12 : 0) | (held(port, RETRO_DEVICE_ID_JOYPAD_R2) ? 1u << 13 : 0));
		}
		colecoKeys[port] = down;
	}
}

// What each port of the ColecoVision has: what was chosen for it, or what the game was made for. The roller is
// on both ports when either has it.
static void plugColeco(void) {
	int const game = colecoGameDevice();
	for (unsigned port = 0; port < 2; ++port) {
		switch (portDevice[port]) {
		case DEVICE_COLECO_HAND: colecoDevice[port] = COLECO_HAND; break;
		case DEVICE_SUPER_ACTION: colecoDevice[port] = COLECO_SUPER_ACTION; break;
		case DEVICE_WHEEL: colecoDevice[port] = COLECO_WHEEL; break;
		case DEVICE_ROLLER: colecoDevice[port] = COLECO_ROLLER; break;
		default: colecoDevice[port] = (u8) (game == COLECO_WHEEL && port == 1 ? COLECO_HAND : game); break;
		}
	}
	if (colecoDevice[0] == COLECO_ROLLER || colecoDevice[1] == COLECO_ROLLER) {
		colecoDevice[0] = colecoDevice[1] = COLECO_ROLLER;
	}
}

// The spinners: the left stick turns them, or the mouse, and the D-pad where the controller has no stick of its
// own. With a wheel in player 1's port, its pedal is B or R2, and player 1's keypad, right button and Up and Down
// are the second port's controller's too, which such games start and change gear with.
static void readColecoSpinners(void) {
	enum { SPIN_MOST = 200 };  // notches a second
	double turn[2] = {0, 0};
	for (unsigned port = 0; port < 2; ++port) {
		u8 const device = colecoDevice[port];
		if (device == COLECO_HAND || (device == COLECO_ROLLER && port)) {
			continue;
		}
		bool const pad = device != COLECO_SUPER_ACTION;
		i32 const sticks[2] = {stick(port, RETRO_DEVICE_ID_ANALOG_X), stick(port, RETRO_DEVICE_ID_ANALOG_Y)};
		double x = abs(sticks[0]) > 4096 ? sticks[0] / 32768.0 * SPIN_MOST : 0, y = abs(sticks[1]) > 4096 ? sticks[1] / 32768.0 * SPIN_MOST : 0;
		if (pad) {
			x += (held(port, RETRO_DEVICE_ID_JOYPAD_RIGHT) - held(port, RETRO_DEVICE_ID_JOYPAD_LEFT)) * SPIN_MOST / 2;
			y += (held(port, RETRO_DEVICE_ID_JOYPAD_DOWN) - held(port, RETRO_DEVICE_ID_JOYPAD_UP)) * SPIN_MOST / 2;
		}
		x += inputState(port, RETRO_DEVICE_MOUSE, 0, RETRO_DEVICE_ID_MOUSE_X) * 30;
		y += inputState(port, RETRO_DEVICE_MOUSE, 0, RETRO_DEVICE_ID_MOUSE_Y) * 30;
		turn[port] = x;
		if (device == COLECO_ROLLER) {
			turn[1] = y;
		}
	}
	colecoSpin[0] = (i16) clampAxis(turn[0] * paddleSpeed, 1000), colecoSpin[1] = (i16) clampAxis(turn[1] * paddleSpeed, 1000);
	if (colecoDevice[0] == COLECO_WHEEL) {
		sg.pads[1] |= sg.pads[0] & (SG_UP | SG_DOWN | SG_2);
		colecoKeys[1] |= colecoKeys[0];
		sg.pads[0] = held(0, RETRO_DEVICE_ID_JOYPAD_B) || held(0, RETRO_DEVICE_ID_JOYPAD_R2) ? SG_1 : 0;
	}
}

// A Mega Drive light gun: its buttons, and where it points on the picture (the lag the gun's light has,
// for the Menacer, and the calibration chosen).
static void readGun(unsigned player, unsigned gun) {
	bool offscreen = inputState(player, RETRO_DEVICE_LIGHTGUN, 0, RETRO_DEVICE_ID_LIGHTGUN_IS_OFFSCREEN) != 0;
	int x = inputState(player, RETRO_DEVICE_LIGHTGUN, 0, RETRO_DEVICE_ID_LIGHTGUN_SCREEN_X) + 32768;
	int y = inputState(player, RETRO_DEVICE_LIGHTGUN, 0, RETRO_DEVICE_ID_LIGHTGUN_SCREEN_Y) + 32768;
	md.pads[gun < 2 ? gun : gun + 2] = (inputState(player, RETRO_DEVICE_LIGHTGUN, 0, RETRO_DEVICE_ID_LIGHTGUN_TRIGGER) ? MD_GUN_TRIGGER : 0) |
	                                   (inputState(player, RETRO_DEVICE_LIGHTGUN, 0, RETRO_DEVICE_ID_LIGHTGUN_AUX_A) ? MD_GUN_A : 0) |
	                                   (inputState(player, RETRO_DEVICE_LIGHTGUN, 0, RETRO_DEVICE_ID_LIGHTGUN_AUX_B) ? MD_GUN_B : 0) |
	                                   (inputState(player, RETRO_DEVICE_LIGHTGUN, 0, RETRO_DEVICE_ID_LIGHTGUN_START) ? MD_GUN_START : 0);
	aimX[gun] = offscreen ? -1 : x, aimY[gun] = offscreen ? -1 : y;
	md.gunOn[gun] = !offscreen;
	bool wide = md.vdp.latch.displayWidth == 1;
	md.gunX[gun] = (i16) ((mdShownLeft + x * (int) mdShownWidth / 65536 - 105) / (wide ? 4 : 5));
	md.gunY[gun] = (i16) (mdShownTop + y * (int) mdShownRows / 65536 - mdActiveTop);
	md.gunLagH = (i16) ((md.ports[gun & 1].device == MD_PAD_MENACER ? 64 : 0) + gunOffsetX);
	md.gunLagV = (i16) gunOffsetY;
}

// The frontend's players in turn: one for each port, or four for a Team Player or the 4-Way Play.
// The Pico's tablet: its d-pad and red button (B); the pen moved by the left stick, the mouse or a touch,
// pressed by A, the mouse's left button or the touch; the storyware's pages turned by L and R; the pen moved
// from the page to the drawing pad and off the tablet by Select. It starts off the tablet, as a game expects
// it while it shows its title, and comes down on the page as it is first moved or pressed.
static float penX = 160, penY = 112;
static bool penOnPad, penLifted, picoHeld[3];

static void picoMessage(const char* text) {
	struct retro_message message = {text, 120};
	environment(RETRO_ENVIRONMENT_SET_MESSAGE, &message);
}

static void readPico(void) {
	u8 buttons = 0;
	buttons |= held(0, RETRO_DEVICE_ID_JOYPAD_UP) ? PICO_UP : 0;
	buttons |= held(0, RETRO_DEVICE_ID_JOYPAD_DOWN) ? PICO_DOWN : 0;
	buttons |= held(0, RETRO_DEVICE_ID_JOYPAD_LEFT) ? PICO_LEFT : 0;
	buttons |= held(0, RETRO_DEVICE_ID_JOYPAD_RIGHT) ? PICO_RIGHT : 0;
	buttons |= held(0, RETRO_DEVICE_ID_JOYPAD_B) ? PICO_RED : 0;
	bool press = held(0, RETRO_DEVICE_ID_JOYPAD_A) || inputState(0, RETRO_DEVICE_MOUSE, 0, RETRO_DEVICE_ID_MOUSE_LEFT);
	// The stick (a full push crosses the screen in about a second and a half)
	int ax = inputState(0, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_X);
	int ay = inputState(0, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_Y);
	int mx = inputState(0, RETRO_DEVICE_MOUSE, 0, RETRO_DEVICE_ID_MOUSE_X);
	int my = inputState(0, RETRO_DEVICE_MOUSE, 0, RETRO_DEVICE_ID_MOUSE_Y);
	bool moved = abs(ax) > 4000 || abs(ay) > 4000 || mx || my;
	penX += (abs(ax) > 4000 ? ax : 0) / 32768.0f * 4.0f + (float) mx;
	penY += (abs(ay) > 4000 ? ay : 0) / 32768.0f * 4.0f + (float) my;
	if (inputState(0, RETRO_DEVICE_POINTER, 0, RETRO_DEVICE_ID_POINTER_PRESSED)) {
		penX = (inputState(0, RETRO_DEVICE_POINTER, 0, RETRO_DEVICE_ID_POINTER_X) + 32768) * 320.0f / 65536.0f;
		penY = (inputState(0, RETRO_DEVICE_POINTER, 0, RETRO_DEVICE_ID_POINTER_Y) + 32768) * 224.0f / 65536.0f;
		press = true;
	}
	if (penLifted && (moved || press)) {
		penLifted = false;
	}
	penX = penX < 0 ? 0 : penX > 319 ? 319 : penX;
	penY = penY < 0 ? 0 : penY > 223 ? 223 : penY;
	buttons |= press ? PICO_PEN : 0;
	pico.buttons = buttons;
	// Pages and the pen's place, as each button goes down
	bool now[3] = {held(0, RETRO_DEVICE_ID_JOYPAD_L), held(0, RETRO_DEVICE_ID_JOYPAD_R), held(0, RETRO_DEVICE_ID_JOYPAD_SELECT)};
	char text[64];
	if (now[0] && !picoHeld[0] && pico.page > 0) {
		pico.page--;
		snprintf(text, sizeof(text), pico.page ? "Storyware page %u" : "Storyware closed", pico.page);
		picoMessage(text);
	}
	if (now[1] && !picoHeld[1] && pico.page < 6) {
		pico.page++;
		snprintf(text, sizeof(text), "Storyware page %u", pico.page);
		picoMessage(text);
	}
	if (now[2] && !picoHeld[2]) {
		// the storyware, the drawing pad, off the tablet, and round again
		bool down = !penLifted;
		penLifted = down && penOnPad;
		penOnPad = down && !penOnPad;
		picoMessage(penLifted ? "Pen off the tablet" : penOnPad ? "Pen on the drawing pad" : "Pen on the storyware");
	}
	memcpy(picoHeld, now, sizeof(now));
	pico.penX = (u16) ((PICO_PEN_LEFT + (int) penX) | (penLifted ? PICO_PEN_LIFTED : 0));
	pico.penY = (u16) (((penOnPad ? PICO_PAD_TOP : PICO_PAGE_TOP) + (int) (penY * 251.0f / 223.0f)) | (penLifted ? PICO_PEN_LIFTED : 0));
}

static void readMdPorts(void) {
	unsigned player = 0;
	for (unsigned port = 0; port < 2; ++port) {
		if (plugged[port] == MD_PAD_TEAM_PLAYER || (plugged[port] == MD_PAD_4WAY_PLAY && port == 0)) {
			for (unsigned n = 0; n < 4; ++n) {
				md.pads[(plugged[port] == MD_PAD_TEAM_PLAYER ? 4 * port : 0) + n] = mdButtons(player++);
			}
		} else if (plugged[port] == MD_PAD_MOUSE) {
			i32 x, y;
			bool left, right, middle;
			mouseInput(player, &x, &y, &left, &right, &middle);
			md.mouseX[port] = x, md.mouseY[port] = y;
			md.pads[port] = (left ? MD_MOUSE_LEFT : 0) | (right ? MD_MOUSE_RIGHT : 0) | (middle ? MD_MOUSE_MIDDLE : 0) |
			                (held(player, RETRO_DEVICE_ID_JOYPAD_START) ? MD_MOUSE_START : 0);
			++player;
		} else if (plugged[port] == MD_PAD_MENACER || plugged[port] == MD_PAD_JUSTIFIER) {
			for (int gun = 0; gun < (plugged[port] == MD_PAD_JUSTIFIER ? 2 : 1); ++gun) {
				readGun(player++, port + 2 * (unsigned) gun);
			}
		} else if (plugged[port] == MD_PAD_XE1AP) {
			// the left stick, the right stick's up and down as the throttle; A, B, C, D on the face
			// buttons, A' and B' on the shoulders, E1 and E2 on the second shoulders
			static const unsigned buttons[][2] = {
				{RETRO_DEVICE_ID_JOYPAD_Y, MD_XE_A}, {RETRO_DEVICE_ID_JOYPAD_B, MD_XE_B}, {RETRO_DEVICE_ID_JOYPAD_A, MD_XE_C},
				{RETRO_DEVICE_ID_JOYPAD_X, MD_XE_D}, {RETRO_DEVICE_ID_JOYPAD_L, MD_XE_A2}, {RETRO_DEVICE_ID_JOYPAD_R, MD_XE_B2},
				{RETRO_DEVICE_ID_JOYPAD_L2, MD_XE_E1}, {RETRO_DEVICE_ID_JOYPAD_R2, MD_XE_E2},
				{RETRO_DEVICE_ID_JOYPAD_START, MD_XE_START}, {RETRO_DEVICE_ID_JOYPAD_SELECT, MD_XE_SELECT},
			};
			u32 pad = 0;
			for (size_t n = 0; n < sizeof(buttons) / sizeof(buttons[0]); ++n) {
				pad |= held(player, buttons[n][0]) ? buttons[n][1] : 0;
			}
			md.pads[port] = pad;
			md.xeAxis[port][0] = (u8) ((stick(player, RETRO_DEVICE_ID_ANALOG_X) + 32768) >> 8);
			md.xeAxis[port][1] = (u8) ((stick(player, RETRO_DEVICE_ID_ANALOG_Y) + 32768) >> 8);
			md.xeAxis[port][2] = (u8) ((32767 - inputState(player, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_RIGHT, RETRO_DEVICE_ID_ANALOG_Y)) >> 8);
			++player;
		} else if (plugged[port] == MD_PAD_ACTIVATOR) {
			// The eight panels' beams: Up, Right, Down, Left, then Y, X, B and A; low ones alone, high ones
			// with R held, both with L. As a pad (for a game that doesn't ask it for its beams) it is the pad.
			static const unsigned panels[8] = {RETRO_DEVICE_ID_JOYPAD_UP, RETRO_DEVICE_ID_JOYPAD_RIGHT, RETRO_DEVICE_ID_JOYPAD_DOWN, RETRO_DEVICE_ID_JOYPAD_LEFT,
			                                   RETRO_DEVICE_ID_JOYPAD_Y, RETRO_DEVICE_ID_JOYPAD_X, RETRO_DEVICE_ID_JOYPAD_B, RETRO_DEVICE_ID_JOYPAD_A};
			bool high = held(player, RETRO_DEVICE_ID_JOYPAD_R), both = held(player, RETRO_DEVICE_ID_JOYPAD_L);
			u32 beams = 0;
			for (unsigned n = 0; n < 8; ++n) {
				if (pressed(player, panels[n])) {
					beams |= (high && !both ? 0u : 1u) << (MD_ACTIVATOR_LOW + n) | (high || both ? 1u : 0u) << (MD_ACTIVATOR_HIGH + n);
				}
			}
			md.pads[port] = (mdButtons(player++) & 0xff) | beams;
		} else if (plugged[port] != MD_PAD_4WAY_PLAY) {
			md.pads[port] = mdButtons(player++);
		}
	}
}

// A drawing tablet's pen (the Graphic Board's, the Terebi Oekaki's), in the 8-bit picture's pixels: put
// down where the screen is touched, or moved by the mouse or the left stick; pressed by the touch, the
// mouse's left button or R. True while it is pressed.
static float tabletX[2] = {128, 128}, tabletY[2] = {96, 96};

static bool readTablet(unsigned port, unsigned player, i16* x, i16* y) {
	i32 ax = stick(player, RETRO_DEVICE_ID_ANALOG_X), ay = stick(player, RETRO_DEVICE_ID_ANALOG_Y);
	tabletX[port] += (abs(ax) > 4000 ? ax : 0) / 32768.0f * 3.0f + (float) inputState(player, RETRO_DEVICE_MOUSE, 0, RETRO_DEVICE_ID_MOUSE_X);
	tabletY[port] += (abs(ay) > 4000 ? ay : 0) / 32768.0f * 3.0f + (float) inputState(player, RETRO_DEVICE_MOUSE, 0, RETRO_DEVICE_ID_MOUSE_Y);
	bool press = held(player, RETRO_DEVICE_ID_JOYPAD_R) || inputState(player, RETRO_DEVICE_MOUSE, 0, RETRO_DEVICE_ID_MOUSE_LEFT);
	if (inputState(player, RETRO_DEVICE_POINTER, 0, RETRO_DEVICE_ID_POINTER_PRESSED)) {
		i32 px = inputState(player, RETRO_DEVICE_POINTER, 0, RETRO_DEVICE_ID_POINTER_X) + 32768;
		i32 py = inputState(player, RETRO_DEVICE_POINTER, 0, RETRO_DEVICE_ID_POINTER_Y) + 32768;
		tabletX[port] = (float) (shownLeft + px * (int) shownWidth / 65536 - 13);
		tabletY[port] = (float) (shownTop + py * (int) shownHeight / 65536 - (systemKind == SYSTEM_MS && ms.region == MS_PAL ? 48 : 27));
		press = true;
	}
	tabletX[port] = tabletX[port] < 0 ? 0 : tabletX[port] > 255 ? 255 : tabletX[port];
	tabletY[port] = tabletY[port] < 0 ? 0 : tabletY[port] > 191 ? 191 : tabletY[port];
	*x = (i16) tabletX[port], *y = (i16) tabletY[port];
	return press;
}

static void readMsPort(unsigned port, unsigned player) {
	u32 pad = 0;
	pad |= pressed(player, RETRO_DEVICE_ID_JOYPAD_UP) ? MS_UP : 0;
	pad |= pressed(player, RETRO_DEVICE_ID_JOYPAD_DOWN) ? MS_DOWN : 0;
	pad |= pressed(player, RETRO_DEVICE_ID_JOYPAD_LEFT) ? MS_LEFT : 0;
	pad |= pressed(player, RETRO_DEVICE_ID_JOYPAD_RIGHT) ? MS_RIGHT : 0;
	pad |= held(player, RETRO_DEVICE_ID_JOYPAD_B) ? MS_1 : 0;
	pad |= held(player, RETRO_DEVICE_ID_JOYPAD_A) ? MS_2 : 0;
	ms.axisX[port] = ms.axisY[port] = 0;
	switch (plugged[port]) {
	case MS_DEVICE_MD_CONTROL_PAD:
	case MS_DEVICE_MD_FIGHTING_PAD: {
		u32 md6 = mdButtons(player);
		pad = (md6 & MD_UP ? MS_UP : 0) | (md6 & MD_DOWN ? MS_DOWN : 0) | (md6 & MD_LEFT ? MS_LEFT : 0) | (md6 & MD_RIGHT ? MS_RIGHT : 0) |
		      (md6 & MD_B ? MS_1 : 0) | (md6 & MD_C ? MS_C : 0) | (md6 & MD_A ? MS_A : 0) | (md6 & MD_X ? MS_X : 0) |
		      (md6 & MD_Y ? MS_Y : 0) | (md6 & MD_Z ? MS_Z : 0) | (md6 & MD_MODE ? MS_MODE : 0) | (md6 & MD_START ? MS_MD_START : 0);
		break;
	}
	case MS_DEVICE_MOUSE: {
		i32 x, y;
		bool left, right, middle;
		mouseInput(player, &x, &y, &left, &right, &middle);
		ms.axisX[port] = x, ms.axisY[port] = y;
		pad = (left ? MS_1 : 0) | (right ? MS_2 : 0) | (middle ? MS_MIDDLE : 0) | (held(player, RETRO_DEVICE_ID_JOYPAD_START) ? MS_MD_START : 0);
		break;
	}
	case MS_DEVICE_PADDLE: {
		// The stick turns it (or the D-pad, or the mouse); its button is 1, or the mouse's left button.
		double turn = stick(player, RETRO_DEVICE_ID_ANALOG_X) / 32768.0;
		turn += (pad & MS_RIGHT ? 1 : 0) - (pad & MS_LEFT ? 1 : 0);
		i32 x = inputState(player, RETRO_DEVICE_MOUSE, 0, RETRO_DEVICE_ID_MOUSE_X);
		paddlePosition[port] += (turn * 1024 + x * 256) * paddleSpeed;
		paddlePosition[port] = clampAxis(paddlePosition[port], 32767);
		ms.axisX[port] = (i32) paddlePosition[port];
		pad &= MS_1;
		pad |= inputState(player, RETRO_DEVICE_MOUSE, 0, RETRO_DEVICE_ID_MOUSE_LEFT) ? MS_1 : 0;
		break;
	}
	case MS_DEVICE_SPORTS_PAD: {
		// The stick rolls the ball (or the D-pad, or the mouse); its buttons are 1 and 2.
		double x = stick(player, RETRO_DEVICE_ID_ANALOG_X) / 32768.0 * 60, y = stick(player, RETRO_DEVICE_ID_ANALOG_Y) / 32768.0 * 60;
		x += (pad & MS_RIGHT ? 30 : 0) - (pad & MS_LEFT ? 30 : 0);
		y += (pad & MS_DOWN ? 30 : 0) - (pad & MS_UP ? 30 : 0);
		x += inputState(player, RETRO_DEVICE_MOUSE, 0, RETRO_DEVICE_ID_MOUSE_X);
		y += inputState(player, RETRO_DEVICE_MOUSE, 0, RETRO_DEVICE_ID_MOUSE_Y);
		ms.axisX[port] = clampAxis(x * paddleSpeed, 60), ms.axisY[port] = clampAxis(y * paddleSpeed, 60);
		pad &= MS_1 | MS_2;
		break;
	}
	case MS_DEVICE_GRAPHIC_BOARD: {
		bool press = readTablet(port, player, &ms.gunX[port], &ms.gunY[port]);
		ms.gunOn[port] = 1;
		pad = (pad & (MS_1 | MS_2)) | (press ? MS_PEN : 0);
		break;
	}
	case MS_DEVICE_LIGHT_PHASER: {
		bool offscreen = inputState(player, RETRO_DEVICE_LIGHTGUN, 0, RETRO_DEVICE_ID_LIGHTGUN_IS_OFFSCREEN) != 0;
		pad = inputState(player, RETRO_DEVICE_LIGHTGUN, 0, RETRO_DEVICE_ID_LIGHTGUN_TRIGGER) ? MS_1 : 0;
		int x = inputState(player, RETRO_DEVICE_LIGHTGUN, 0, RETRO_DEVICE_ID_LIGHTGUN_SCREEN_X) + 32768;
		int y = inputState(player, RETRO_DEVICE_LIGHTGUN, 0, RETRO_DEVICE_ID_LIGHTGUN_SCREEN_Y) + 32768;
		aimX[port] = offscreen ? -1 : x, aimY[port] = offscreen ? -1 : y;
		// the screen's point on the canvas, and on the picture as the VDP counts it
		ms.gunOn[port] = !offscreen;
		ms.gunX[port] = (i16) (shownLeft + x * (int) shownWidth / 65536 - 13);
		ms.gunY[port] = (i16) (shownTop + y * (int) shownHeight / 65536 - (ms.region == MS_PAL ? 48 : 27));
		break;
	}
	}
	ms.pad[port] = pad;
}

static void readSystemE(void);
static void readC2(void);

static void giveDescriptors(bool always);

static void readPads(void) {
	inputPoll();
	giveDescriptors(false);
	if (oskHas()) {
		oskUpdate(oskButtons(frontendInput, 0, frontendInput(0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L3) != 0));
	}
	for (int n = 0; n < 4; ++n) {
		aimX[n] = aimY[n] = -1;
	}
	if (mdC2) {
		readC2();
		return;
	}
	if (megaDrive()) {
		readMdPorts();
	}
	if (megaDrive() && mdPico) {
		readPico();
	}
	if (megaDrive() && mdPicoKeyboard) {
		readPicoKeyboard();
	}
	if (msSystemE) {
		readSystemE();
		return;
	}
	unsigned msPlayer = 0;  // the frontend's players in turn: four for a Master Tap
	for (unsigned port = 0; port < 2; ++port) {
		if (megaDrive()) {
			continue;
		} else if (systemKind == SYSTEM_SG || systemKind == SYSTEM_SC) {
			u8 pad = 0;
			pad |= pressed(port, RETRO_DEVICE_ID_JOYPAD_UP) ? SG_UP : 0;
			pad |= pressed(port, RETRO_DEVICE_ID_JOYPAD_DOWN) ? SG_DOWN : 0;
			pad |= pressed(port, RETRO_DEVICE_ID_JOYPAD_LEFT) ? SG_LEFT : 0;
			pad |= pressed(port, RETRO_DEVICE_ID_JOYPAD_RIGHT) ? SG_RIGHT : 0;
			pad |= held(port, RETRO_DEVICE_ID_JOYPAD_B) ? SG_1 : 0;
			pad |= held(port, RETRO_DEVICE_ID_JOYPAD_A) ? SG_2 : 0;
			sg.pads[port] = pad;
			if (port == 0 && sg.cart.oekaki) {
				sg.pen.down = readTablet(0, 0, &sg.pen.x, &sg.pen.y);
			}
		} else if (plugged[port] == MS_DEVICE_MASTER_TAP) {
			for (int n = 0; n < 4; ++n) {
				u32 pad = 0;
				pad |= pressed(msPlayer, RETRO_DEVICE_ID_JOYPAD_UP) ? MS_UP : 0;
				pad |= pressed(msPlayer, RETRO_DEVICE_ID_JOYPAD_DOWN) ? MS_DOWN : 0;
				pad |= pressed(msPlayer, RETRO_DEVICE_ID_JOYPAD_LEFT) ? MS_LEFT : 0;
				pad |= pressed(msPlayer, RETRO_DEVICE_ID_JOYPAD_RIGHT) ? MS_RIGHT : 0;
				pad |= held(msPlayer, RETRO_DEVICE_ID_JOYPAD_B) ? MS_1 : 0;
				pad |= held(msPlayer, RETRO_DEVICE_ID_JOYPAD_A) ? MS_2 : 0;
				ms.tapPad[port][n] = pad;
				++msPlayer;
			}
		} else {
			readMsPort(port, msPlayer++);
		}
	}
	if (systemKind == SYSTEM_SC) {
		readKeyboard();
		oskForEachDown(pressOsk);
	}
	if (systemKind == SYSTEM_SG && sg.model == SG_OMV) {
		readKeypad();
		oskForEachDown(pressOsk);
	}
	if (systemKind == SYSTEM_SG && sg.model == SG_COLECO) {
		readColecoKeypads();
		if (adamOn) {
			readAdamKeyboard();
		}
		oskForEachDown(pressOsk);
		readColecoSpinners();
	}
	if (systemKind == SYSTEM_MS) {
		bool pause = plugged[0] == MS_DEVICE_GAMEPAD || plugged[0] == MS_DEVICE_PADDLE || plugged[0] == MS_DEVICE_SPORTS_PAD
		             ? held(0, RETRO_DEVICE_ID_JOYPAD_START) : held(0, RETRO_DEVICE_ID_JOYPAD_L2);
		ms.console = (u8) ((pause ? MS_PAUSE : 0) | (held(0, RETRO_DEVICE_ID_JOYPAD_SELECT) ? MS_RESET : 0));
	} else if (systemKind == SYSTEM_GG) {
		ms.console = held(0, RETRO_DEVICE_ID_JOYPAD_START) ? MS_START : 0;  // the console's, as the core reads it
		if (msLinked) {
			// player 2's Game Gear, with the frontend's second pad
			msConsoles[1].pad[0] = msConsoles[0].pad[1];
			msConsoles[1].console = held(1, RETRO_DEVICE_ID_JOYPAD_START) ? MS_START : 0;
		}
	}
}

#define DPAD(port)                                                                       \
	{ port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_UP, "Up" },                   \
	{ port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_DOWN, "Down" },               \
	{ port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_LEFT, "Left" },               \
	{ port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_RIGHT, "Right" }

static const struct retro_input_descriptor mdDescriptors[] = {
#define PAD(port)                                                                       \
	DPAD(port),                                                                         \
	{ port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_Y, "A" },                    \
	{ port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_B, "B" },                    \
	{ port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_A, "C" },                    \
	{ port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L, "X" },                    \
	{ port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_X, "Y" },                    \
	{ port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R, "Z" },                    \
	{ port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_SELECT, "Mode" },            \
	{ port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_START, "Start" }
	PAD(0), PAD(1), PAD(2), PAD(3), PAD(4), PAD(5), PAD(6), PAD(7),
#undef PAD
	{ 0, 0, 0, 0, NULL },
};

static const struct retro_input_descriptor picoDescriptors[] = {
	DPAD(0),
	{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_B, "Red Button" },
	{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_A, "Pen Press" },
	{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L, "Page Back" },
	{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R, "Page On" },
	{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_SELECT, "Pen: Storyware / Drawing Pad" },
	{ 0, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_X, "Pen X" },
	{ 0, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_Y, "Pen Y" },
	{ 0, 0, 0, 0, NULL },
};

static const struct retro_input_descriptor msDescriptors[] = {
#define PAD(port)                                                                       \
	DPAD(port),                                                                         \
	{ port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_B, "1" },                    \
	{ port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_A, "2" },                    \
	{ port, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_X, "Paddle / Sports Pad X" }, \
	{ port, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_Y, "Sports Pad Y" }
	PAD(0), PAD(1),
#undef PAD
	{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_START, "Pause (Start on a Game Gear)" },
	{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L2, "Pause (with a Mega Drive pad)" },
	{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_SELECT, "Reset" },
	{ 1, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_START, "Start (player 2's Game Gear on the cable)" },
	{ 0, 0, 0, 0, NULL },
};

static const struct retro_input_descriptor sgDescriptors[] = {
#define PAD(port)                                                                       \
	DPAD(port),                                                                         \
	{ port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_B, "1" },                    \
	{ port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_A, "2" }
	PAD(0), PAD(1),
#undef PAD
	{ 0, 0, 0, 0, NULL },
};

// The ColecoVision's (readColecoKeypads has the keypad's).
static const struct retro_input_descriptor colecoDescriptors[] = {
#define PAD(port)                                                                       \
	DPAD(port),                                                                         \
	{ port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_B, "Left Button" },          \
	{ port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_A, "Right Button" },         \
	{ port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_START, "Keypad 1" },         \
	{ port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_SELECT, "Keypad 2" },        \
	{ port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_Y, "Keypad 3" },             \
	{ port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_X, "Keypad 4" },             \
	{ port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R3, "Keypad 5" },            \
	{ port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L3, "Keypad 0" },            \
	{ port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L, "Keypad *" },             \
	{ port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R, "Keypad #" },             \
	{ port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L2, "Purple (Super Action)" }, \
	{ port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R2, "Blue (Super Action), Pedal (Wheel)" }, \
	{ port, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_X, "Spinner, Wheel or Roller X" }, \
	{ port, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_Y, "Roller Y" }, \
	{ port, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_RIGHT, RETRO_DEVICE_ID_ANALOG_X, "Keypad 1-9" }, \
	{ port, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_RIGHT, RETRO_DEVICE_ID_ANALOG_Y, "Keypad 1-9" }
	PAD(0), PAD(1),
#undef PAD
	{ 0, 0, 0, 0, NULL },
};

// System E's (readSystemE): each player's stick or dial and two buttons, a coin and Start; player 1's
// wheel and pedal, where the set has them, and the service button and test switch.
static const struct retro_input_descriptor seDescriptors[] = {
#define PAD(port)                                                                       \
	DPAD(port),                                                                         \
	{ port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_B, "1" },                    \
	{ port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_A, "2" },                    \
	{ port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_SELECT, "Coin" },            \
	{ port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_START, "Start" }
	PAD(0), PAD(1),
#undef PAD
	{ 0, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_X, "Wheel" },
	{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R2, "Pedal" },
	{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L3, "Service" },
	{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R3, "Test" },
	{ 0, 0, 0, 0, NULL },
};

// System C2's (readC2), by the kind of its controls.
#define C2_SYSTEM                                                                       \
	{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_SELECT, "Coin" },               \
	{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L3, "Service" },                \
	{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R3, "Test" },                   \
	{ 0, 0, 0, 0, NULL }
static const struct retro_input_descriptor c2Descriptors[] = {
#define PAD(port)                                                                       \
	DPAD(port),                                                                         \
	{ port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_B, "1" },                    \
	{ port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_A, "2" },                    \
	{ port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_Y, "3" },                    \
	{ port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_START, "Start" }
	PAD(0), PAD(1),
#undef PAD
	{ 1, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_SELECT, "Coin" },
	C2_SYSTEM,
};
static const struct retro_input_descriptor c2DialDescriptors[] = {
#define PAD(port)                                                                       \
	{ port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_LEFT, "Dial Left" },         \
	{ port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_RIGHT, "Dial Right" },       \
	{ port, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_X, "Dial" }, \
	{ port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_B, "1" },                    \
	{ port, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_START, "Start" }
	PAD(0), PAD(1),
#undef PAD
	{ 1, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_SELECT, "Coin" },
	C2_SYSTEM,
};
static const struct retro_input_descriptor c2CarDescriptors[] = {
	{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_LEFT, "Wheel Left" },
	{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_RIGHT, "Wheel Right" },
	{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_B, "Accelerator" },
	{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_A, "Jump" },
	{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_Y, "Siren" },
	{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_X, "Turbo" },
	{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L, "Turn Signal Left" },
	{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R, "Turn Signal Right" },
	C2_SYSTEM,
};
static const struct retro_input_descriptor c2WheelDescriptors[] = {
	{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_LEFT, "Wheel Left" },
	{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_RIGHT, "Wheel Right" },
	{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_B, "1" },
	{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_A, "2" },
	{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_Y, "Lever" },
	C2_SYSTEM,
};
static const struct retro_input_descriptor c2LeverDescriptors[] = {
	{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_LEFT, "Left" },
	{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_RIGHT, "Right" },
	{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_B, "Shot" },
	{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_A, "Transform" },
	{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_Y, "Lever" },
	C2_SYSTEM,
};
static const struct retro_input_descriptor c2PopcornDescriptors[] = {
	{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_B, "Handle A" },
	{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_A, "Handle B" },
	{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_Y, "Relay" },
	{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_X, "Coin Block" },
	{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L, "Sensor" },
	{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_START, "Cup 1" },
	{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_R, "Cup 2" },
	C2_SYSTEM,
};
static const struct retro_input_descriptor c2ClubDescriptors[] = {
	{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_LEFT, "Left" },
	{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_RIGHT, "Right" },
	{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_B, "OK" },
	{ 0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_A, "Cancel" },
	C2_SYSTEM,
};
static const struct retro_input_descriptor* const c2AllDescriptors[] = {
	[C2_JOY] = c2Descriptors, [C2_DIAL] = c2DialDescriptors, [C2_CAR] = c2CarDescriptors, [C2_WHEEL] = c2WheelDescriptors,
	[C2_OOPARTS] = c2Descriptors, [C2_CLUB] = c2ClubDescriptors, [C2_POPCORN] = c2PopcornDescriptors, [C2_LEVER] = c2LeverDescriptors,
};
#undef C2_SYSTEM
#undef DPAD

// The frontend's names for the controls: the system's, with each player's left stick named by what it does,
// the D-pad's directions where it presses them. Given again when that changes (an option, a device).
static void giveDescriptors(bool always) {
	enum { MOST = 160, PLAYERS = 8 };
	static struct retro_input_descriptor given[MOST];
	static char names[PLAYERS][2][48];  // (kept: the frontend keeps the pointers)
	unsigned const players = findStickPlayers();
	if (players == stickPlayers && !always) {
		return;
	}
	stickPlayers = players;
	const struct retro_input_descriptor* d = mdC2 ? c2AllDescriptors[c2Set->kind] : megaDrive() && mdPico ? picoDescriptors : megaDrive() ? mdDescriptors
	                                       : msSystemE ? seDescriptors : (systemKind == SYSTEM_SG || systemKind == SYSTEM_SC) && sg.model == SG_COLECO ? colecoDescriptors
	                                       : systemKind == SYSTEM_SG || systemKind == SYSTEM_SC ? sgDescriptors : msDescriptors;
	const char* ways[PLAYERS][4] = {{NULL}};  // up, down, left, right
	unsigned n = 0;
	if (oskHas()) {
		given[n++] = (struct retro_input_descriptor) {0, RETRO_DEVICE_JOYPAD, 0, RETRO_DEVICE_ID_JOYPAD_L3, "On-Screen Keyboard"};
	}
	for (; d->description && n < MOST - 1 - 2 * PLAYERS; ++d) {
		if (oskHas() && d->device == RETRO_DEVICE_JOYPAD && d->port == 0 && d->id == RETRO_DEVICE_ID_JOYPAD_L3) {
			continue;
		}
		bool const stick = d->device == RETRO_DEVICE_ANALOG && d->index == RETRO_DEVICE_INDEX_ANALOG_LEFT;
		if (stick && (players >> d->port & 1)) {
			continue;
		}
		if (d->device == RETRO_DEVICE_JOYPAD && d->port < PLAYERS && d->id >= RETRO_DEVICE_ID_JOYPAD_UP && d->id <= RETRO_DEVICE_ID_JOYPAD_RIGHT) {
			ways[d->port][d->id - RETRO_DEVICE_ID_JOYPAD_UP] = d->description;
		}
		given[n++] = *d;
		if (oskHas() && systemKind == SYSTEM_SG && sg.model == SG_COLECO && d->device == RETRO_DEVICE_JOYPAD && d->port == 0 && d->id == RETRO_DEVICE_ID_JOYPAD_L2) {
			given[n - 1].description = "Keypad 0, Purple (Super Action)";
		}
	}
	for (unsigned port = 0; port < PLAYERS; ++port) {
		for (unsigned axis = 0; axis < 2; ++axis) {  // (RETRO_DEVICE_ID_ANALOG_X, then Y)
			const char* const* const way = &ways[port][axis ? 0 : 2];
			if ((players >> port & 1) && way[0] && way[1]) {
				snprintf(names[port][axis], sizeof(names[port][axis]), "%s / %s", way[0], way[1]);
				given[n++] = (struct retro_input_descriptor) {port, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT, axis, names[port][axis]};
			}
		}
	}
	given[n] = (struct retro_input_descriptor) {0, 0, 0, 0, NULL};
	environment(RETRO_ENVIRONMENT_SET_INPUT_DESCRIPTORS, given);
}

// The devices each system's ports take.
static void giveControllerInfo(void) {
	static const struct retro_controller_description mdDevices[] = {
		{ "Auto", RETRO_DEVICE_JOYPAD },
		{ "3-Button Pad", DEVICE_MD3 },
		{ "6-Button Pad", DEVICE_MD6 },
		{ "Mega Mouse", DEVICE_MOUSE },
		{ "Team Player", DEVICE_TEAM_PLAYER },
		{ "4-Way Play", DEVICE_4WAY_PLAY },
		{ "Menacer", DEVICE_MENACER },
		{ "Justifier", DEVICE_JUSTIFIER },
		{ "XE-1AP", DEVICE_XE1AP },
		{ "Activator", DEVICE_ACTIVATOR },
		{ "None", RETRO_DEVICE_NONE },
	};
	static const struct retro_controller_description msDevices[] = {
		{ "Auto", RETRO_DEVICE_JOYPAD },
		{ "Control Pad", DEVICE_MS_PAD },
		{ "Paddle", DEVICE_PADDLE },
		{ "Sports Pad", DEVICE_SPORTS_PAD },
		{ "Light Phaser", DEVICE_PHASER },
		{ "Mega Drive 3-Button Pad", DEVICE_MS_MD3 },
		{ "Mega Drive 6-Button Pad", DEVICE_MS_MD6 },
		{ "Mega Mouse", DEVICE_MOUSE },
		{ "Master Tap", DEVICE_MASTER_TAP },
		{ "Graphic Board", DEVICE_GRAPHIC_BOARD },
		{ "None", RETRO_DEVICE_NONE },
	};
	static const struct retro_controller_description colecoDevices[] = {
		{ "Auto", RETRO_DEVICE_JOYPAD },
		{ "Hand Controller", DEVICE_COLECO_HAND },
		{ "Super Action Controller", DEVICE_SUPER_ACTION },
		{ "Steering Wheel", DEVICE_WHEEL },
		{ "Roller Controller", DEVICE_ROLLER },
	};
	static const struct retro_controller_description padOnly[] = {
		{ "Control Pad", RETRO_DEVICE_JOYPAD },
	};
	static struct retro_controller_info ports[9];
	if (megaDrive()) {
		// players 3 to 8, on a Team Player or the 4-Way Play
		for (int n = 2; n < 8; ++n) {
			ports[n] = (struct retro_controller_info) {padOnly, 1};
		}
		ports[0] = ports[1] = (struct retro_controller_info) {mdDevices, 11};
		ports[8] = (struct retro_controller_info) {NULL, 0};
	} else {
		ports[0] = ports[1] = systemKind == SYSTEM_MS ? (struct retro_controller_info) {msDevices, 11}
		           : systemKind == SYSTEM_SG && sg.model == SG_COLECO ? (struct retro_controller_info) {colecoDevices, 5} : (struct retro_controller_info) {padOnly, 1};
		ports[2] = (struct retro_controller_info) {NULL, 0};
		if (systemKind == SYSTEM_MS) {
			// players 3 to 8, on a Master Tap
			for (int n = 2; n < 8; ++n) {
				ports[n] = (struct retro_controller_info) {padOnly, 1};
			}
			ports[8] = (struct retro_controller_info) {NULL, 0};
		}
	}
	environment(RETRO_ENVIRONMENT_SET_CONTROLLER_INFO, ports);
}

// Cheats: Game Genie and Pro Action Replay codes, and address:value. Those for RAM are written into it
// each frame; those for ROM patch it (a Master System Game Genie code with a compare value patches each
// bank where the byte matches), and are taken out again when the cheats change.

// RetroArch's database has lists of more than a thousand cheats, and cheats of up to some 60 codes.
enum { CHEATS_MOST = 2048, CODES_MOST = 4096 };
static struct Cheat {
	u32 address;
	u16 data;
	bool ram;
	bool byte;  // (Mega Drive: one byte of the word)
} cheats[CODES_MOST];
static int cheatCount;
static struct Patch {
	u32 offset;
	u16 old;
} patches[CODES_MOST];
static int patchCount;

static int hexDigit(char c) {
	return c >= '0' && c <= '9' ? c - '0' : c >= 'A' && c <= 'F' ? c - 'A' + 10 : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

// Hex digits from text, skipping the separators named; false if anything else is there.
static bool hexValue(const char* text, size_t length, const char* skip, u32* value) {
	*value = 0;
	for (size_t n = 0; n < length; ++n) {
		if (strchr(skip, text[n])) {
			continue;
		}
		int digit = hexDigit(text[n]);
		if (digit < 0) {
			return false;
		}
		*value = *value << 4 | (u32) digit;
	}
	return true;
}

static void patchRom(u32 offset, u16 data) {
	if (patchCount == CODES_MOST) {
		return;
	}
	if (megaDrive()) {
		if (offset >> 1 >= md.cart.romSize) {
			return;
		}
		patches[patchCount++] = (struct Patch) {offset >> 1, md.cart.rom[offset >> 1]};
		md.cart.rom[offset >> 1] = data;
		mdRomChanged();
		return;
	}
	u8* rom = systemKind == SYSTEM_SG || systemKind == SYSTEM_SC ? sg.cart.rom : ms.cart.rom;
	u32 size = systemKind == SYSTEM_SG || systemKind == SYSTEM_SC ? sg.cart.romSize : ms.cart.romSize;
	if (offset < size) {
		patches[patchCount++] = (struct Patch) {offset, rom[offset]};
		rom[offset] = (u8) data;
	}
}

static void unpatchRom(void) {
	while (patchCount) {
		struct Patch* p = &patches[--patchCount];
		if (megaDrive()) {
			md.cart.rom[p->offset] = p->old;
			mdRomChanged();
		} else {
			(systemKind == SYSTEM_SG || systemKind == SYSTEM_SC ? sg.cart.rom : ms.cart.rom)[p->offset] = (u8) p->old;
		}
	}
}

static const char genieLetters[] = "ABCDEFGHJKLMNPRSTVWXYZ0123456789";

// A Mega Drive code: ABCD-EFGH (Game Genie) or AAAAAA:DDDD.
static bool mdCheat(const char* code, struct Cheat* cheat) {
	size_t length = strlen(code);
	u32 address = 0, data = 0;
	if (length == 9 && code[4] == '-') {
		for (int i = 0, at = 0; i < 8; ++i, ++at) {
			at += i == 4;
			char c = code[at] >= 'a' && code[at] <= 'z' ? (char) (code[at] - 32) : code[at];
			const char* letter = c ? strchr(genieLetters, c) : NULL;
			if (!letter) {
				return false;
			}
			u32 n = (u32) (letter - genieLetters);
			switch (i) {
			case 0: data |= n << 3; break;
			case 1: data |= n >> 2, address |= (n & 3) << 14; break;
			case 2: address |= n << 9; break;
			case 3: address |= (n & 15) << 20 | (n >> 4) << 8; break;
			case 4: data |= (n & 1) << 12, address |= (n >> 1) << 16; break;
			case 5: data |= (n & 1) << 15 | (n >> 1) << 8; break;
			case 6: data |= (n >> 3) << 13, address |= (n & 7) << 5; break;
			case 7: address |= n; break;
			}
		}
	} else if (length >= 8 && length <= 11 && code[6] == ':') {
		if (!hexValue(code, 6, "", &address) || !hexValue(code + 7, length - 7, "", &data)) {
			return false;
		}
	} else {
		return false;
	}
	// Four digits are a word, 00xx too (its high byte is written as zero); one or two are a byte. At an odd
	// address 00xx is that byte alone.
	bool byte = code[4] != '-' && (length < 10 || ((address & 1) && data < 0x100));
	*cheat = (struct Cheat) {address & 0xffffff, (u16) data, (address & 0xffffff) >= 0xe00000, byte};
	return true;
}

// A Master System, Game Gear or SG-1000 code: DDA-AAA or DDA-AAA-CCC (Game Genie), 00AA-AADD (Pro
// Action Replay) or AAAA:DD.
static bool msCheat(const char* code, struct Cheat* cheat, int* compare) {
	size_t length = strlen(code);
	u32 address, data, ref;
	*compare = -1;
	if ((length == 7 || length == 11) && code[3] == '-') {
		// the address's top digit is inverted; the compare value's two digits are at 8 and 10, rotated
		// right twice and XORed with $ba
		u32 high;
		if (!hexValue(code, 2, "", &data) || !hexValue(code + 2, 4, "-", &address) || !hexValue(code + 6, 1, "", &high)) {
			return false;
		}
		address |= (high ^ 15) << 12;
		if (length == 11) {
			u32 first, second;
			if (code[7] != '-' || !hexValue(code + 8, 1, "", &first) || !hexValue(code + 10, 1, "", &second)) {
				return false;
			}
			ref = first << 4 | second;
			*compare = (int) (((ref >> 2) | (ref & 3) << 6) ^ 0xba);
		}
		*cheat = (struct Cheat) {address, (u16) data, false, true};
		return true;
	}
	if (length == 9 && code[4] == '-') {
		if (!hexValue(code + 2, 5, "-", &address) || !hexValue(code + 7, 2, "", &data)) {
			return false;
		}
	} else if (length == 7 && code[4] == ':') {
		if (!hexValue(code, 4, "", &address) || !hexValue(code + 5, 2, "", &data)) {
			return false;
		}
	} else {
		return false;
	}
	*cheat = (struct Cheat) {address, (u16) data, address >= 0xc000, true};
	return true;
}

// A word with one of its bytes, the one at this address, replaced.
static u16 withByte(u16 word, u32 address, u16 data) {
	return (u16) (address & 1 ? (word & 0xff00) | (data & 0xff) : (word & 0x00ff) | (data & 0xff) << 8);
}

static void addCheat(const char* code) {
	struct Cheat cheat;
	int compare = -1;
	bool ok = megaDrive() ? mdCheat(code, &cheat) : msCheat(code, &cheat, &compare);
	if (!ok) {
		if (logPrintf) {
			logPrintf(RETRO_LOG_WARN, "arqGEN: can't read the cheat %s\n", code);
		}
		return;
	}
	if (cheat.ram) {
		if (cheatCount < CODES_MOST) {
			cheats[cheatCount++] = cheat;
		}
		return;
	}
	if (megaDrive()) {
		if (cheat.byte && cheat.address >> 1 < md.cart.romSize) {
			cheat.data = withByte(md.cart.rom[cheat.address >> 1], cheat.address, cheat.data);
		}
		patchRom(cheat.address & ~1u, cheat.data);
		return;
	}
	u8* rom = systemKind == SYSTEM_SG || systemKind == SYSTEM_SC ? sg.cart.rom : ms.cart.rom;
	u32 size = systemKind == SYSTEM_SG || systemKind == SYSTEM_SC ? sg.cart.romSize : ms.cart.romSize;
	if (compare < 0) {
		patchRom(cheat.address, cheat.data);
		return;
	}
	for (u32 offset = cheat.address & 0x3fff; offset < size; offset += 0x4000) {
		if (rom[offset] == compare) {
			patchRom(offset, cheat.data);
		}
	}
}

static void writeCheats(void) {
	for (int n = 0; n < cheatCount; ++n) {
		const struct Cheat* c = &cheats[n];
		if (megaDrive()) {
			u16 word = md.cpu.ram[c->address >> 1 & 0x7fff];
			mdRamPoke(c->address, c->byte ? withByte(word, c->address, c->data) : c->data);
		} else if (systemKind == SYSTEM_SG || systemKind == SYSTEM_SC) {
			sg.ram[c->address & (sg.model == SG_SC3000 ? 0x7ff : 0x3ff)] = (u8) c->data;
		} else {
			ms.ram[c->address & 0x1fff] = (u8) c->data;
		}
	}
}

static char* cheatText[CHEATS_MOST];  // those turned on, the others NULL

static void forgetCheats(void) {
	for (int n = 0; n < CHEATS_MOST; ++n) {
		free(cheatText[n]);
		cheatText[n] = NULL;
	}
}

// The cheats as the frontend has them now, applied again from the unpatched ROM.
static void applyCheats(void) {
	unpatchRom();
	cheatCount = 0;
	for (int n = 0; n < CHEATS_MOST; ++n) {
		char* const text = cheatText[n] ? strdup(cheatText[n]) : NULL;
		if (!text) {
			continue;
		}
		for (char* code = strtok(text, "+ ,;\t\n"); code; code = strtok(NULL, "+ ,;\t\n")) {
			addCheat(code);
		}
		free(text);
	}
}

// The discs of a game on more than one: an .m3u's lines (paths beside it), or the one disc.

enum { DISCS_MOST = 16 };
static char discPaths[DISCS_MOST][4096];
static struct CompactDisc* discs[DISCS_MOST];  // those opened; the one in the drive is the core's to close
static unsigned discCount, discIndex, initialIndex;
static bool discEjected;

static bool isDisc(const char* path) {
	static const char* const kinds[] = {"cue", "chd", "ccd", "iso", "mds", "ecm", "m3u"};
	for (size_t n = 0; n < sizeof(kinds) / sizeof(kinds[0]); ++n) {
		if (arqHasExtension(path, kinds[n])) {
			return true;
		}
	}
	return false;
}

// A list's text, with a zero after it: a file, or one in the archive that's open.
static char* readList(const char* path) {
	size_t size = 0;
	FILE* f = archiveFopen(path);
	if (!f) {
		return (char*) arqReadFile(path, &size);
	}
	enum { MOST = 65536 };
	char* text = malloc(MOST);
	if (text) {
		text[fread(text, 1, MOST - 1, f)] = 0;
	}
	fclose(f);
	return text;
}

static void readPlaylist(void) {
	discCount = discIndex = 0;
	discEjected = false;
	if (!arqHasExtension(gamePath, "m3u")) {
		snprintf(discPaths[discCount++], sizeof(discPaths[0]), "%s", gamePath);
		return;
	}
	char* text = readList(gamePath);
	const char* slash = strrchr(gamePath, '/');
	int folder = slash ? (int) (slash - gamePath + 1) : 0;
	// (in an archive at its top, "Game.zip#Game.m3u", the folder is the archive)
	size_t const outer = strlen(archivePath);
	if (archive && outer >= (size_t) folder && !strncmp(gamePath, archivePath, outer) && gamePath[outer] == '#') {
		folder = (int) outer + 1;
	}
	for (char* line = text ? strtok(text, "\r\n") : NULL; line && discCount < DISCS_MOST; line = strtok(NULL, "\r\n")) {
		while (*line == ' ' || *line == '\t') {
			++line;
		}
		if (!*line || *line == '#') {
			continue;
		}
		if (*line == '/') {
			snprintf(discPaths[discCount++], sizeof(discPaths[0]), "%s", line);
		} else {
			snprintf(discPaths[discCount++], sizeof(discPaths[0]), "%.*s%s", folder, gamePath, line);
		}
	}
	free(text);
	if (!discCount) {
		snprintf(discPaths[discCount++], sizeof(discPaths[0]), "%s", gamePath);
	}
	discIndex = initialIndex < discCount ? initialIndex : 0;
}

// The frontend's disc menu: the tray opened, another disc chosen, and the tray closed.
static bool setEjectState(bool ejected) {
	if (systemKind != SYSTEM_MCD || ejected == discEjected) {
		return systemKind == SYSTEM_MCD;
	}
	if (ejected) {
		for (unsigned n = 0; n < discCount; ++n) {
			discs[n] = discs[n] == mcd.disc ? NULL : discs[n];
		}
		discs[discIndex] = mcd.disc;
		mcd.disc = NULL;
	} else if (discIndex < discCount) {
		if (!discs[discIndex]) {
			discs[discIndex] = compactDiscOpen(discPaths[discIndex]);
		}
		mcd.disc = discs[discIndex];
	}
	discEjected = ejected;
	if (ejected) {
		mcdCddEject();
	} else {
		mcdCddInsert();
	}
	return true;
}

static bool getEjectState(void) {
	return discEjected;
}

static unsigned getImageIndex(void) {
	return discIndex;
}

static bool setImageIndex(unsigned index) {
	if (!discEjected && systemKind == SYSTEM_MCD) {
		return false;
	}
	discIndex = index;
	return true;
}

static unsigned getImageCount(void) {
	return discCount;
}

static bool replaceImageIndex(unsigned index, const struct retro_game_info* info) {
	if (index >= discCount) {
		return false;
	}
	if (discs[index] && discs[index] != mcd.disc) {
		compactDiscClose(discs[index]);
	}
	discs[index] = NULL;
	if (!info) {
		for (unsigned n = index; n + 1 < discCount; ++n) {
			memcpy(discPaths[n], discPaths[n + 1], sizeof(discPaths[0]));
			discs[n] = discs[n + 1];
		}
		discs[--discCount] = NULL;
		discIndex = discIndex > index ? discIndex - 1 : discIndex;
		return true;
	}
	snprintf(discPaths[index], sizeof(discPaths[0]), "%s", info->path ? info->path : "");
	return true;
}

static bool addImageIndex(void) {
	if (discCount == DISCS_MOST) {
		return false;
	}
	discPaths[discCount][0] = 0;
	discs[discCount++] = NULL;
	return true;
}

static bool setInitialImage(unsigned index, const char* path) {
	(void) path;
	initialIndex = index;
	return true;
}

static bool getImagePath(unsigned index, char* path, size_t length) {
	if (index >= discCount || !discPaths[index][0]) {
		return false;
	}
	snprintf(path, length, "%s", discPaths[index]);
	return true;
}

static bool getImageLabel(unsigned index, char* label, size_t length) {
	if (index >= discCount || !discPaths[index][0]) {
		return false;
	}
	const char* name = strrchr(discPaths[index], '/');
	snprintf(label, length, "%s", name ? name + 1 : discPaths[index]);
	return true;
}

// The discs opened besides the one in the drive (the core closes that one).
static void closeDiscs(void) {
	for (unsigned n = 0; n < DISCS_MOST; ++n) {
		if (discs[n] && discs[n] != mcd.disc) {
			compactDiscClose(discs[n]);
		}
		discs[n] = NULL;
	}
	discCount = 0;
}

// The frontend's side.

unsigned retro_api_version(void) {
	return RETRO_API_VERSION;
}

// The subsystem: two Game Gears on the cable, each with its own game.
enum { SUBSYSTEM_GG_LINK = 1, SUBSYSTEM_SC_TAPE };

void retro_set_environment(retro_environment_t cb) {
	environment = cb;
	struct retro_log_callback log;
	if (cb(RETRO_ENVIRONMENT_GET_LOG_INTERFACE, &log)) {
		logPrintf = log.log;
	}
	optionsGive(cb, &options);
	static struct retro_disk_control_ext_callback discControl = {
		setEjectState, getEjectState, getImageIndex, setImageIndex, getImageCount, replaceImageIndex, addImageIndex,
		setInitialImage, getImagePath, getImageLabel,
	};
	if (!cb(RETRO_ENVIRONMENT_SET_DISK_CONTROL_EXT_INTERFACE, &discControl)) {
		cb(RETRO_ENVIRONMENT_SET_DISK_CONTROL_INTERFACE, &discControl);
	}
	bool noGame = false;
	cb(RETRO_ENVIRONMENT_SET_SUPPORT_NO_GAME, &noGame);
	// RetroArch 1.22.2 extracts archives despite block_extract unless asked for their path
	static const struct retro_system_content_info_override archives[] = {{"zip|7z", true, false}, {NULL, false, false}};
	cb(RETRO_ENVIRONMENT_SET_CONTENT_INFO_OVERRIDE, (void*) archives);
	static const struct retro_subsystem_rom_info linkGames[] = {
		{ "Player 1's Game", "gg|zip|7z", true, true, true, NULL, 0 },
		{ "Player 2's Game", "gg|zip|7z", true, true, true, NULL, 0 },
	};
	static const struct retro_subsystem_rom_info tapeGame[] = {
		{ "Cartridge", "sc|zip|7z", true, true, true, NULL, 0 },
		{ "Tape", "wav|bit", true, false, true, NULL, 0 },
	};
	static const struct retro_subsystem_info subsystems[] = {
		{ "Two Game Gears (Gear-to-Gear Cable)", "gglink", linkGames, 2, SUBSYSTEM_GG_LINK },
		{ "SC-3000 with a Tape", "sctape", tapeGame, 2, SUBSYSTEM_SC_TAPE },
		{ NULL, NULL, NULL, 0, 0 },
	};
	cb(RETRO_ENVIRONMENT_SET_SUBSYSTEM_INFO, (void*) subsystems);
}

void retro_set_video_refresh(retro_video_refresh_t cb) {
	videoRefresh = cb;
}

void retro_set_audio_sample(retro_audio_sample_t cb) {
	(void) cb;
}

void retro_set_audio_sample_batch(retro_audio_sample_batch_t cb) {
	audioBatch = cb;
}

void retro_set_input_poll(retro_input_poll_t cb) {
	inputPoll = cb;
}

void retro_set_input_state(retro_input_state_t cb) {
	frontendInput = cb;
}

void retro_init(void) {
}

void retro_deinit(void) {
	statusGiven = false;  // (the frontend forgets the callback with the core)
	for (int n = 0; n < STREAMS; ++n) {
		free(streams[n].samples);
		streams[n] = (struct Stream) {0};
	}
	free(colors);
	colors = NULL;
}

void retro_get_system_info(struct retro_system_info* info) {
	memset(info, 0, sizeof(*info));
	info->library_name = "arqGEN";
	info->library_version = "1.3";
	info->valid_extensions = "md|gen|bin|smd|32x|cue|chd|ccd|iso|mds|ecm|m3u|sms|gg|sg|sc|sf7|omv|col|ddp|dsk|zip|7z";
	info->need_fullpath = true;
	info->block_extract = true;
}

void retro_get_system_av_info(struct retro_system_av_info* info) {
	memset(info, 0, sizeof(*info));
	bool megaDrive = systemKind == SYSTEM_MD || systemKind == SYSTEM_MCD || systemKind == SYSTEM_32X;
	info->geometry.base_width = megaDrive ? 320 : systemKind == SYSTEM_GG ? 160 : 256;
	info->geometry.base_height = megaDrive ? 224 : systemKind == SYSTEM_GG ? 144 : 192;
	info->geometry.max_width = FILTERED_WIDTH > 320 * MD_HD_MOST ? FILTERED_WIDTH : 320 * MD_HD_MOST;
	info->geometry.max_height = OUTPUT_HEIGHT > 240 * MD_HD_MOST ? OUTPUT_HEIGHT : 240 * MD_HD_MOST;
	info->geometry.aspect_ratio = systemKind == SYSTEM_GG ? 10.0f / 9.0f : turned ? 3.0f / 4.0f : 4.0f / 3.0f;  // (as it is seen, once turned)
	info->timing.fps = framesPerSecond;
	info->timing.sample_rate = RATE;
}

static void giveGeometry(unsigned width, unsigned height, double ratio) {
	static unsigned lastWidth, lastHeight;
	static double lastAspect;
	if (width == lastWidth && height == lastHeight && ratio == lastAspect) {
		return;
	}
	lastWidth = width, lastHeight = height, lastAspect = ratio;
	struct retro_game_geometry geometry = {width, height, FILTERED_WIDTH, OUTPUT_HEIGHT, (float) ratio};
	environment(RETRO_ENVIRONMENT_SET_GEOMETRY, &geometry);
}

void retro_set_controller_port_device(unsigned port, unsigned device) {
	if (port < 2) {
		portDevice[port] = device;
		if (loaded) {
			plugDevices();
		}
	}
}

static u8* game;
static size_t gameSize;

// A Master System BIOS by region, from the system folder.
static u8* msBios(int region, size_t* size) {
	static const char* const names[] = {"bios_J.sms", "bios_U.sms", "bios_E.sms"};
	u8* bios = systemFile(names[region], size);
	return bios ? bios : systemFile("bios.sms", size);
}

// Whether a cartridge is one for the 32X: by its name, or by its header, as they're often called .md or .bin.
// (On a Mega Drive alone it only says that it needs a 32X.)
static bool is32x(void) {
	return arqHasExtension(kindPath, "32x") || (gameSize >= 0x108 && !memcmp(game + 0x100, "SEGA 32X", 8));
}

static bool loadMd(void) {
	int region = -1;
	if (optionIs(environment, "arq_gen_region", "NTSC-U")) {
		region = MD_NTSC_U;
	} else if (optionIs(environment, "arq_gen_region", "NTSC-J")) {
		region = MD_NTSC_J;
	} else if (optionIs(environment, "arq_gen_region", "PAL")) {
		region = MD_PAL;
	}
	systemKind = SYSTEM_MD;
	mdSetRamCart(optionIs(environment, "arq_gen_cd_ram_cart", "On"));
	plugged[0] = deviceFor(0), plugged[1] = deviceFor(1);
	mdSetPads(plugged[0], plugged[1]);
	size_t size = 0;
	u8* tmss = optionIs(environment, "arq_gen_tmss", "On") ? systemFile("bios_MD.bin", &size) : NULL;
	mdSetTmss(tmss && size >= 2048);
	mdSetTmssRom(tmss && size >= 2048 ? tmss : NULL);
	free(tmss);
	u8* svp = systemFile("svp.bin", &size);
	mdSetSvpRom(svp && size >= 2048 ? svp : NULL);
	free(svp);
	md.psgSample = psgMono;
	mdLineDrawn = lineDrawn;
	mdPsgRepeat = psgRepeat;
	mdPicoSample = picoMono;
	mdSetPico(optionIs(environment, "arq_gen_pico", "Always") ? 1 : optionIs(environment, "arq_gen_pico", "Never") ? 2 : 0);
	mdSetPicoKeyboard(optionIs(environment, "arq_gen_pico_keyboard", "On") ? 1 : optionIs(environment, "arq_gen_pico_keyboard", "Off") ? 2 : 0);
	md.opn2Sample = fmStereo;
	md.megasdSample = mdplusStereo;
	const char* name = strrchr(gamePath, '/') ? strrchr(gamePath, '/') + 1 : gamePath;

	if (isDisc(kindPath)) {
		systemKind = SYSTEM_MCD;
		readPlaylist();
		disc = compactDiscOpen(discPaths[discIndex]);
		if (!disc) {
			loadError("Can't read the disc.");
			return false;
		}
		static u8 none[2];
		mdLoadCd(none, 0, disc, region);
		region = md.region;
		static const char* const names[] = {"bios_CD_J.bin", "bios_CD_U.bin", "bios_CD_E.bin"};
		u8* bios = systemFile(names[region], &size);
		if (!bios) {
			loadError("The Mega CD needs %s in the system folder.", names[region]);
			return false;
		}
		disc = compactDiscOpen(discPaths[discIndex]);  // the core has the first one now, and closes it on loading again
		mcd.pcmSample = pcmStereo;
		mcd.cddSample = cddaStereo;
		// A disc made for the Mega CD with a 32X gets the 32X too, if its boot ROMs are there (without
		// them it starts as any Mega CD disc, and says what it needs). So does a game with such a disc
		// among its others: one starts from a disc any Mega CD plays.
		bool always = optionIs(environment, "arq_gen_cd_32x", "On"), never = optionIs(environment, "arq_gen_cd_32x", "Off");
		bool wanted = always;
		for (unsigned n = 0; disc && !wanted && !never && n < discCount; ++n) {
			struct CompactDisc* one = n == discIndex ? disc : compactDiscOpen(discPaths[n]);
			wanted = one && mdDiscWants32x(one);
			if (one && one != disc) {
				compactDiscClose(one);
			}
		}
		if (disc && wanted) {
			size_t vectorsSize = 0, masterSize = 0, slaveSize = 0;
			u8* vectors = systemFile("32X_G_BIOS.BIN", &vectorsSize);
			u8* master = systemFile("32X_M_BIOS.BIN", &masterSize);
			u8* slave = systemFile("32X_S_BIOS.BIN", &slaveSize);
			bool have = vectors && master && slave && vectorsSize >= 256 && masterSize >= 2048 && slaveSize >= 1024;
			bool ok = false;
			if (have) {
				m32x.pwmSample = pwmStereo;
				ok = mdLoadCd32x(bios, size, disc, region, vectors, master, slave);
			} else if (always) {
				loadError("The 32X needs 32X_G_BIOS.BIN, 32X_M_BIOS.BIN and 32X_S_BIOS.BIN in the system folder.");
				compactDiscClose(disc);
				disc = NULL;
			}
			free(vectors), free(master), free(slave);
			if (have || always) {
				free(bios);
				return ok;
			}
		}
		bool ok = disc && mdLoadCd(bios, size, disc, region);
		free(bios);
		return ok;
	}
	if (is32x()) {
		systemKind = SYSTEM_32X;
		size_t vectorsSize = 0, masterSize = 0, slaveSize = 0;
		u8* vectors = systemFile("32X_G_BIOS.BIN", &vectorsSize);
		u8* master = systemFile("32X_M_BIOS.BIN", &masterSize);
		u8* slave = systemFile("32X_S_BIOS.BIN", &slaveSize);
		bool ok = vectors && master && slave && vectorsSize >= 256 && masterSize >= 2048 && slaveSize >= 1024;
		if (!ok) {
			loadError("The 32X needs 32X_G_BIOS.BIN, 32X_M_BIOS.BIN and 32X_S_BIOS.BIN in the system folder.");
		} else {
			m32x.pwmSample = pwmStereo;
			ok = mdLoad32x(game, gameSize, name, vectors, master, slave, region);
		}
		free(vectors), free(master), free(slave);
		return ok;
	}
	systemKind = SYSTEM_MD;
	// A cartridge with its CD beside it: an MD+ game's tracks (a cue sheet with REM LOOP or REM NOLOOP
	// in it, as the MegaSD reads them), or a Mega CD game in mode 1 (MSU-MD), which needs the CD BIOS.
	// The core closes the disc when it is done with it, or when the game doesn't load.
	char path[4096];
	bool cue = sibling(gamePath, "cue", path, sizeof(path));
	if (cue || sibling(gamePath, "chd", path, sizeof(path))) {
		bool megasd = false;
		size_t cueSize = 0;
		char* text = cue ? (char*) arqReadFile(path, &cueSize) : NULL;
		for (size_t n = 0; text && n + 8 <= cueSize; ++n) {
			if (!strncasecmp(text + n, "REM LOOP", 8) || (n + 10 <= cueSize && !strncasecmp(text + n, "REM NOLOOP", 10))) {
				megasd = true;
			}
		}
		free(text);
		if (megasd) {
			disc = compactDiscOpen(path);
			if (disc && mdLoadCartMdPlus(game, gameSize, name, disc, region)) {
				return true;
			}
		} else {
			static const char* const names[] = {"bios_CD_J.bin", "bios_CD_U.bin", "bios_CD_E.bin"};
			mdLoad(game, gameSize, name, region);
			u8* bios = systemFile(names[md.region], &size);
			disc = bios ? compactDiscOpen(path) : NULL;
			if (disc) {
				systemKind = SYSTEM_MCD;
				mcd.pcmSample = pcmStereo;
				mcd.cddSample = cddaStereo;
				bool ok = mdLoadCartCd(game, gameSize, name, bios, size, disc, md.region);
				free(bios);
				return ok;
			}
			free(bios);
		}
		disc = NULL;
	}
	if (!mdLoad(game, gameSize, name, region)) {
		return false;
	}
	// (Not under itself: the lock-on cartridge's own game, a 1994 platformer, known by the CRC-32 of its
	// header's domestic name.)
	if (optionIs(environment, "arq_gen_lock_on", "On") && !(gameSize >= 0x130 && arqCrc32(game + 0x120, 16) == 0x4b9ad626)) {
		size_t topSize = 0, chipSize = 0;
		u8* top = systemFile("sk.bin", &topSize);
		u8* chip = systemFile("sk2chip.bin", &chipSize);
		if (!top) {
			loadError("The lock-on cartridge needs sk.bin in the system folder.");
		} else if (!mdLockOn(top, topSize, chip, chipSize)) {
			loadError("This game can't go under the lock-on cartridge.");
		}
		free(top), free(chip);
	}
	if (optionIs(environment, "arq_gen_lock_on", "Action Replay")) {
		size_t size = 0;
		u8* rom = systemFile("areplay.bin", &size);
		if (!rom || !mdActionReplay(rom, size)) {
			loadError("The Action Replay needs its 32 KiB ROM as areplay.bin in the system folder.");
		}
		free(rom);
	}
	return true;
}

// Player 2's Game Gear on the cable: the subsystem's second game (linkGame), or player 1's. Its save is
// the core's own, in the save folder's arqGEN/Player 2, written when it changes: now and then while
// playing, and at the end.
static char linkGame[4096];
static char twoSavePath[4096];
static u64 twoSaveHash;
static unsigned twoSaveCheck;

static u64 hashBytes(const u8* bytes, size_t size) {
	u64 hash = 14695981039346656037ull;
	for (size_t n = 0; n < size; ++n) {
		hash = (hash ^ bytes[n]) * 1099511628211ull;
	}
	return hash;
}

static void twoSaveName(const char* gameFile) {
	const char* folder = NULL;
	twoSavePath[0] = 0;
	if (!environment(RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY, &folder) || !folder) {
		return;
	}
	const char* slash = strrchr(gameFile, '/');
	const char* name = slash ? slash + 1 : gameFile;
	const char* dot = strrchr(name, '.');
	int length = dot ? (int) (dot - name) : (int) strlen(name);
	length = length > 255 ? 255 : length;
	snprintf(twoSavePath, sizeof(twoSavePath), "%.3000s/arqGEN/Player 2/%.*s.srm", folder, length, name);
}

// The folders of a file's path made where they aren't.
static void makeFolders(const char* path) {
	char folder[4096];
	snprintf(folder, sizeof(folder), "%s", path);
	for (char* at = folder + 1; *at; ++at) {
		if (*at == '/') {
			*at = 0;
			mkdir(folder, 0755);
			*at = '/';
		}
	}
}

static void twoSaveWrite(void) {
	const struct Ms* two = &msConsoles[1];
	if (!msLinked || !twoSavePath[0] || !two->cart.ram) {
		return;
	}
	u64 const hash = hashBytes(two->cart.ram, two->cart.ramSize);
	if (hash == twoSaveHash) {
		return;
	}
	makeFolders(twoSavePath);
	FILE* file = fopen(twoSavePath, "wb");
	if (!file) {
		return;
	}
	bool const written = fwrite(two->cart.ram, 1, two->cart.ramSize, file) == two->cart.ramSize;
	if (fclose(file) == 0 && written) {
		twoSaveHash = hash;
	}
}

static bool startLink(int model, int region, const struct MsGame* firstGame) {
	const u8* rom = game;
	size_t size = gameSize;
	u8* own = NULL;
	struct MsGame identity = *firstGame;
	if (linkGame[0]) {
		if (archiveIs(linkGame)) {
			static const char* const cartridges[] = {"gg", "sms", NULL};
			char name[1024];
			own = unpackFile(linkGame, cartridges, name, sizeof(name), &size);
		} else {
			own = arqReadFile(linkGame, &size);
		}
		if (!own) {
			loadError("Can't read player 2's game.");
			return false;
		}
		rom = own;
		msIdentify(own, size, true, false, &identity);
	}
	twoSaveName(linkGame[0] ? linkGame : gamePath);
	size_t saveSize = 0;
	u8* save = twoSavePath[0] ? arqReadFile(twoSavePath, &saveSize) : NULL;
	msNow = &msConsoles[1];
	ms.psgSample = psgStereoTwo;
	ms.psgRepeat = psgStereoRepeatTwo;
	ms.opllSample = NULL;
	bool const ok = msLoad(model, region, rom, size, &identity, save, saveSize);
	if (!ok) {
		msUnload();
	}
	msNow = &msConsoles[0];
	free(save);
	free(own);
	if (!ok) {
		loadError("Can't load player 2's game.");
		return false;
	}
	twoSaveHash = msConsoles[1].cart.ram ? hashBytes(msConsoles[1].cart.ram, msConsoles[1].cart.ramSize) : 0;
	twoSaveCheck = 0;
	linkStream.count = 0;
	msLinkStart();
	return true;
}

// System E: MAME's sets, each ROM found by its CRC in the zip (or the parent set's zip beside it), laid
// out as MAME has them; the DIP switches as MAME's defaults are; the vertical ones turned.
struct SeRom {
	u32 crc, offset, size;
};
// The CPU: a plain Z80, an MC-8123 (with its key, a file of the set, and how much of the ROM it decrypts,
// all of it on a board that decrypts its banks too), or Sega's 315-5177.
enum { SE_PLAIN, SE_MC8123, SE_5177 };
static const struct SeGame {
	const char* name;
	const char* parent;
	u8 kind, start1, dsw2, turned, cpu;
	u32 region;
	struct SeRom roms[5];
	u32 keyCrc, decrypted;
} seGames[] = {
	{"hangonjr", NULL, SE_WHEEL, 0x10, 0xff, 0, 0, 0x30000,
	 {{0xd63925a7, 0x00000, 0x8000}, {0xee3caab3, 0x10000, 0x8000}, {0xd2ba9bc9, 0x18000, 0x8000}, {0xe14da070, 0x20000, 0x8000}, {0x3810cbf5, 0x28000, 0x8000}}},
	{"slapshtr", NULL, SE_JOY, 0x40, 0xff, 0, 0, 0x30000,
	 {{0x894adb04, 0x00000, 0x8000}, {0x61c938b6, 0x10000, 0x8000}, {0x8ee2951a, 0x18000, 0x8000}, {0x41482aa0, 0x20000, 0x8000}, {0xc67e1aef, 0x28000, 0x8000}}},
	{"transfrm", NULL, SE_JOY, 0x40, 0xfc, 0, 0, 0x30000,
	 {{0xccf1d123, 0x00000, 0x8000}, {0xdf0f639f, 0x10000, 0x8000}, {0x0f38ea96, 0x18000, 0x8000}, {0x9d485df6, 0x20000, 0x8000}, {0x0052165d, 0x28000, 0x8000}}},
	{"astrofl", "transfrm", SE_JOY, 0x40, 0xfc, 0, SE_5177, 0x30000,
	 {{0x66061137, 0x00000, 0x8000}, {0xdf0f639f, 0x10000, 0x8000}, {0x0f38ea96, 0x18000, 0x8000}, {0xf8c352d5, 0x20000, 0x8000}, {0x0052165d, 0x28000, 0x8000}}, 0, 0x8000},
	{"ridleofp", NULL, SE_DIAL, 0x40, 0xfe, 1, 0, 0x30000,
	 {{0x4404c7e7, 0x00000, 0x8000}, {0x35964109, 0x10000, 0x8000}, {0xfcda1dfa, 0x18000, 0x8000}, {0x0b87244f, 0x20000, 0x8000}, {0x14781e56, 0x28000, 0x8000}}},
	{"opaopa", NULL, SE_JOY, 0x40, 0xfd, 0, SE_MC8123, 0x30000,
	 {{0x024b1244, 0x00000, 0x8000}, {0x6bc41d6e, 0x10000, 0x8000}, {0x395c1d0a, 0x18000, 0x8000}, {0x4ca132a2, 0x20000, 0x8000}, {0xa165e2ef, 0x28000, 0x8000}}, 0xd6312538, 0x30000},
	{"opaopan", "opaopa", SE_JOY, 0x40, 0xfd, 0, 0, 0x30000,
	 {{0x101c5c6a, 0x00000, 0x8000}, {0x15203a42, 0x10000, 0x8000}, {0xb4e83340, 0x18000, 0x8000}, {0xc51aad27, 0x20000, 0x8000}, {0xbd0a6248, 0x28000, 0x8000}}},
	{"fantzn2", NULL, SE_JOY, 0x40, 0xfd, 0, SE_MC8123, 0x50000,
	 {{0x76db7b7b, 0x00000, 0x8000}, {0x57b45681, 0x10000, 0x10000}, {0xa231dc85, 0x20000, 0x10000}, {0x6f7a9f5f, 0x30000, 0x10000}, {0xb14db5af, 0x40000, 0x10000}}, 0xee43d0f0, 0x8000},
	{"tetrisse", NULL, SE_JOY, 0x40, 0xfd, 0, 0, 0x30000, {{0xef3c7a38, 0x00000, 0x8000}, {0x28b550bf, 0x10000, 0x8000}, {0x5aa114e9, 0x18000, 0x8000}}},
	{"megrescu", NULL, SE_DIAL, 0x40, 0xef, 1, 0, 0x30000,
	 {{0x490d0059, 0x00000, 0x8000}, {0x278caba8, 0x10000, 0x8000}, {0xbda242d1, 0x18000, 0x8000}, {0x56e36f85, 0x20000, 0x8000}, {0x5b74c767, 0x28000, 0x8000}}},
};
static const struct SeGame* seGame;

static u32 crc32Of(const u8* data, size_t size) {
	static u32 table[256];
	if (!table[1]) {
		for (u32 n = 0; n < 256; ++n) {
			u32 c = n;
			for (int k = 0; k < 8; ++k) {
				c = c & 1 ? 0xedb88320u ^ (c >> 1) : c >> 1;
			}
			table[n] = c;
		}
	}
	u32 crc = ~0u;
	for (size_t n = 0; n < size; ++n) {
		crc = table[(crc ^ data[n]) & 0xff] ^ (crc >> 8);
	}
	return ~crc;
}

// The ROMs of a zip that are a set's, put in its region (found: a bit for each).
static u32 seFill(const char* path, const struct SeGame* g, u8* region, u8 key[0x2000], u32 found) {
	struct InPlace* zip = inPlaceOpen(path);
	if (!zip) {
		return found;
	}
	for (int i = 0; i < inPlaceCount(zip); ++i) {
		struct InPlaceFile* f = inPlaceMember(zip, i);
		int64_t const size = f ? inPlaceFileSize(f) : 0;
		if (size <= 0 || size > 0x10000) {
			continue;
		}
		u8 bytes[0x10000];
		if (!inPlaceFileRead(f, 0, bytes, (size_t) size)) {
			continue;
		}
		u32 const crc = crc32Of(bytes, (size_t) size);
		for (int r = 0; r < 5; ++r) {
			if (g->roms[r].size && g->roms[r].crc == crc && g->roms[r].size == (u32) size) {
				memcpy(region + g->roms[r].offset, bytes, (size_t) size);
				found |= 1u << r;
			}
		}
		if (g->keyCrc && g->keyCrc == crc && size == 0x2000) {
			memcpy(key, bytes, 0x2000);
			found |= 1u << 5;
		}
	}
	inPlaceClose(zip);
	return found;
}

// The set a zip is (by its fixed code's ROM), or NULL.
static const struct SeGame* seIdentify(const char* path) {
	struct InPlace* zip = inPlaceOpen(path);
	if (!zip) {
		return NULL;
	}
	const struct SeGame* which = NULL;
	for (int i = 0; i < inPlaceCount(zip) && !which; ++i) {
		struct InPlaceFile* f = inPlaceMember(zip, i);
		if (!f || inPlaceFileSize(f) != 0x8000) {
			continue;
		}
		static u8 bytes[0x8000];
		if (!inPlaceFileRead(f, 0, bytes, sizeof(bytes))) {
			continue;
		}
		u32 const crc = crc32Of(bytes, sizeof(bytes));
		for (size_t n = 0; n < sizeof(seGames) / sizeof(seGames[0]); ++n) {
			which = seGames[n].roms[0].crc == crc ? &seGames[n] : which;
		}
	}
	inPlaceClose(zip);
	return which;
}

static bool loadSystemE(const struct SeGame* g) {
	u8* region = calloc(1, g->region);
	u8* opcodes = g->cpu != SE_PLAIN ? calloc(1, g->decrypted) : NULL;
	if (!region || (g->cpu != SE_PLAIN && !opcodes)) {
		free(region);
		free(opcodes);
		return false;
	}
	static u8 key[0x2000];
	u32 found = seFill(gamePath, g, region, key, 0);
	u32 wanted = g->keyCrc ? 1u << 5 : 0;
	for (int r = 0; r < 5; ++r) {
		wanted |= g->roms[r].size ? 1u << r : 0;
	}
	if (found != wanted && g->parent) {
		char parent[4096];
		const char* slash = strrchr(gamePath, '/');
		int const folder = slash ? (int) (slash - gamePath + 1) : 0;
		snprintf(parent, sizeof(parent), "%.*s%s.zip", folder, gamePath, g->parent);
		found = seFill(parent, g, region, key, found);
	}
	if (found != wanted) {
		free(region);
		free(opcodes);
		loadError(found == (wanted & ~(1u << 5)) ? "%s's key (its .key file) isn't in its zip%s."
		                                         : "Some of %s's ROMs aren't in its zip%s.", g->name, g->parent ? " or its parent's" : "");
		return false;
	}
	if (g->cpu == SE_MC8123) {
		mc8123Decode(key, region, opcodes, g->decrypted);
	} else if (g->cpu == SE_5177) {
		sega5177Decode(region, opcodes);
	}
	systemKind = SYSTEM_MS;
	msConsoles[0].psgSample = psgStereo;
	msConsoles[0].psgRepeat = NULL;
	msConsoles[1].psgSample = NULL;
	msConsoles[1].psgRepeat = NULL;
	bool const ok = systemELoad(region, g->region, opcodes, opcodes ? g->decrypted : 0, g->kind, 0xff, g->dsw2);
	free(region);
	free(opcodes);
	if (ok && g->turned) {
		unsigned rotation = 3;  // (90 degrees clockwise)
		environment(RETRO_ENVIRONMENT_SET_ROTATION, &rotation);
		turned = true;
	}
	seGame = ok ? g : NULL;
	return ok;
}

// System E's controls: each player's stick (or the wheel, pedal or dial) and two buttons, Select for a
// coin and Start; player 1's L3 the service button and R3 the test switch.
static void readSystemE(void) {
	u8 e0 = 0xff;
	for (unsigned port = 0; port < 2; ++port) {
		u8 pad = 0xff;
		pad &= pressed(port, RETRO_DEVICE_ID_JOYPAD_UP) ? (u8) ~0x01 : 0xff;
		pad &= pressed(port, RETRO_DEVICE_ID_JOYPAD_DOWN) ? (u8) ~0x02 : 0xff;
		pad &= pressed(port, RETRO_DEVICE_ID_JOYPAD_LEFT) ? (u8) ~0x04 : 0xff;
		pad &= pressed(port, RETRO_DEVICE_ID_JOYPAD_RIGHT) ? (u8) ~0x08 : 0xff;
		pad &= held(port, RETRO_DEVICE_ID_JOYPAD_B) ? (u8) ~0x10 : 0xff;
		pad &= held(port, RETRO_DEVICE_ID_JOYPAD_A) ? (u8) ~0x20 : 0xff;
		se.inputs[1 + port] = pad;
		e0 &= held(port, RETRO_DEVICE_ID_JOYPAD_SELECT) ? (u8) ~(1u << port) : 0xff;
		u8 const start = port ? 0x80 : seGame->start1;
		e0 &= held(port, RETRO_DEVICE_ID_JOYPAD_START) ? (u8) ~start : 0xff;
	}
	e0 &= held(0, RETRO_DEVICE_ID_JOYPAD_R3) ? (u8) ~0x04 : 0xff;
	e0 &= held(0, RETRO_DEVICE_ID_JOYPAD_L3) ? (u8) ~0x08 : 0xff;
	se.inputs[0] = e0;
	if (se.kind == SE_WHEEL) {
		// the wheel on the left stick (or the D-pad), the pedal on R2 (or B)
		int x = inputState(0, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_X);
		if (!x) {
			x = held(0, RETRO_DEVICE_ID_JOYPAD_LEFT) ? -32767 : held(0, RETRO_DEVICE_ID_JOYPAD_RIGHT) ? 32767 : 0;
		}
		se.analog[0] = (u8) (0x80 + x * 0x60 / 32768);
		int pedal = inputState(0, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_BUTTON, RETRO_DEVICE_ID_JOYPAD_R2);
		if (!pedal) {
			pedal = held(0, RETRO_DEVICE_ID_JOYPAD_B) || held(0, RETRO_DEVICE_ID_JOYPAD_R2) ? 32767 : 0;
		}
		se.analog[1] = (u8) (pedal * 255 / 32767);
	} else if (se.kind == SE_DIAL) {
		// each player's dial: the mouse, or the D-pad turning it steadily; B its left button, A its middle
		for (unsigned port = 0; port < 2; ++port) {
			int delta = inputState(port, RETRO_DEVICE_MOUSE, 0, RETRO_DEVICE_ID_MOUSE_X);
			delta += held(port, RETRO_DEVICE_ID_JOYPAD_LEFT) ? -6 : held(port, RETRO_DEVICE_ID_JOYPAD_RIGHT) ? 6 : 0;
			systemEDial((int) port, delta);
		}
		se.dial.switches = (u8) ((held(0, RETRO_DEVICE_ID_JOYPAD_B) ? 4 : 0) | (held(0, RETRO_DEVICE_ID_JOYPAD_A) ? 1 : 0));
	}
}

// A System C or C2 board's set (src/md/c2.c), its switches as MAME's defaults are.
static bool loadC2(const struct C2Set* set) {
	systemKind = SYSTEM_MD;
	mdSetPads(MD_PAD_NONE, MD_PAD_NONE);
	mdSetTmss(false);
	mdSetTmssRom(NULL);
	md.psgSample = psgMono;
	mdLineDrawn = lineDrawn;
	mdPsgRepeat = psgRepeat;
	md.opn2Sample = fmC2;
	mdC2Sample = speechC2;
	c2Hz60 = optionIs(environment, "arq_gen_c2_refresh", "60 Hz");
	char problem[256] = "Can't load the game.";
	if (!c2Load(gamePath, set, problem, sizeof(problem))) {
		loadError("%s", problem);
		return false;
	}
	ym2612Chip = YM2612_YM3438;
	unsigned rotation = 1;
	if (set->flags & C2_TURNED) {
		environment(RETRO_ENVIRONMENT_SET_ROTATION, &rotation);
		turned = true;
	}
	return true;
}

// Its controls: a stick and three buttons, or what the cabinet had. Select puts a coin in, player 1's L3 is
// the service button and R3 the test switch.
static void readC2(void) {
	static const struct {
		u8 id, bit;
	} joy[] = {{RETRO_DEVICE_ID_JOYPAD_B, 0x01}, {RETRO_DEVICE_ID_JOYPAD_A, 0x02}, {RETRO_DEVICE_ID_JOYPAD_Y, 0x04},
	           {RETRO_DEVICE_ID_JOYPAD_DOWN, 0x10}, {RETRO_DEVICE_ID_JOYPAD_UP, 0x20}, {RETRO_DEVICE_ID_JOYPAD_RIGHT, 0x40}, {RETRO_DEVICE_ID_JOYPAD_LEFT, 0x80}},
	  car[] = {{RETRO_DEVICE_ID_JOYPAD_Y, 0x01}, {RETRO_DEVICE_ID_JOYPAD_A, 0x02}, {RETRO_DEVICE_ID_JOYPAD_X, 0x08},
	           {RETRO_DEVICE_ID_JOYPAD_R, 0x10}, {RETRO_DEVICE_ID_JOYPAD_L, 0x20}, {RETRO_DEVICE_ID_JOYPAD_RIGHT, 0x40}, {RETRO_DEVICE_ID_JOYPAD_LEFT, 0x80}},
	  lever[] = {{RETRO_DEVICE_ID_JOYPAD_B, 0x01}, {RETRO_DEVICE_ID_JOYPAD_A, 0x02}, {RETRO_DEVICE_ID_JOYPAD_Y, 0x20},
	             {RETRO_DEVICE_ID_JOYPAD_RIGHT, 0x40}, {RETRO_DEVICE_ID_JOYPAD_LEFT, 0x80}, {0, 0}, {0, 0}},
	  popcorn[] = {{RETRO_DEVICE_ID_JOYPAD_Y, 0x01}, {RETRO_DEVICE_ID_JOYPAD_X, 0x02}, {RETRO_DEVICE_ID_JOYPAD_L, 0x04},
	               {RETRO_DEVICE_ID_JOYPAD_R, 0x10}, {RETRO_DEVICE_ID_JOYPAD_START, 0x20}, {RETRO_DEVICE_ID_JOYPAD_A, 0x40}, {RETRO_DEVICE_ID_JOYPAD_B, 0x80}},
	  club[] = {{RETRO_DEVICE_ID_JOYPAD_B, 0x10}, {RETRO_DEVICE_ID_JOYPAD_A, 0x20}, {RETRO_DEVICE_ID_JOYPAD_RIGHT, 0x40}, {RETRO_DEVICE_ID_JOYPAD_LEFT, 0x80}, {0, 0}, {0, 0}, {0, 0}};
	unsigned const kind = c2Set->kind;
	u8 service = 0;
	for (unsigned port = 0; port < 2; ++port) {
		u8 pad = 0;
		for (unsigned n = 0; n < sizeof(joy) / sizeof(joy[0]); ++n) {
			u8 const id = kind == C2_CAR ? car[n].id : kind == C2_LEVER ? lever[n].id : kind == C2_POPCORN ? popcorn[n].id : kind == C2_CLUB ? club[n].id : joy[n].id;
			u8 const bit = kind == C2_CAR ? car[n].bit : kind == C2_LEVER ? lever[n].bit : kind == C2_POPCORN ? popcorn[n].bit : kind == C2_CLUB ? club[n].bit : joy[n].bit;
			pad |= bit && pressed(port, id) ? bit : 0;
		}
		bool const second = port && kind != C2_JOY && kind != C2_DIAL && kind != C2_OOPARTS;
		c2Inputs.player[port] = second ? 0xff : (u8) ~pad;
		if (second) {
			break;
		}
		service |= held(port, RETRO_DEVICE_ID_JOYPAD_SELECT) ? 1u << port : 0;
		if (kind == C2_JOY || kind == C2_DIAL || kind == C2_OOPARTS) {
			service |= held(port, RETRO_DEVICE_ID_JOYPAD_START) ? 0x10u << port : 0;
		}
		if (kind == C2_DIAL || kind == C2_OOPARTS) {
			service |= held(port, kind == C2_DIAL ? RETRO_DEVICE_ID_JOYPAD_B : RETRO_DEVICE_ID_JOYPAD_Y) ? 0x40u << port : 0;
		}
		if (kind == C2_DIAL) {
			// the mouse, the stick or the D-pad turns it
			static u8 dial[2];
			int delta = inputState(port, RETRO_DEVICE_MOUSE, 0, RETRO_DEVICE_ID_MOUSE_X);
			delta += inputState(port, RETRO_DEVICE_ANALOG, RETRO_DEVICE_INDEX_ANALOG_LEFT, RETRO_DEVICE_ID_ANALOG_X) / 4096;
			delta += held(port, RETRO_DEVICE_ID_JOYPAD_LEFT) ? -5 : held(port, RETRO_DEVICE_ID_JOYPAD_RIGHT) ? 5 : 0;
			dial[port] = (u8) (dial[port] + delta);
			c2Inputs.player[port] = dial[port];
		}
	}
	if (kind == C2_CAR) {
		service |= held(0, RETRO_DEVICE_ID_JOYPAD_B) ? 0x10 : 0;
	} else if (kind == C2_WHEEL) {
		c2Inputs.player[0] |= 0xf8;
		c2Inputs.wheel = (u8) ~((pressed(0, RETRO_DEVICE_ID_JOYPAD_LEFT) ? 1 : 0) | (pressed(0, RETRO_DEVICE_ID_JOYPAD_RIGHT) ? 2 : 0));
	}
	service |= held(0, RETRO_DEVICE_ID_JOYPAD_R3) ? 0x04 : 0;
	service |= held(0, RETRO_DEVICE_ID_JOYPAD_L3) ? 0x08 : 0;
	c2Inputs.service = (u8) ~service;
}

static bool loadMs(void) {
	bool gg = arqHasExtension(kindPath, "gg");
	systemKind = gg ? SYSTEM_GG : SYSTEM_MS;
	struct MsGame identity;
	msIdentify(game, gameSize, gg, arqHasExtension(kindPath, "sms"), &identity);
	int region = msRegion(identity.regions);
	if (optionIs(environment, "arq_gen_region", "NTSC-U")) {
		region = MS_NTSC_U;
	} else if (optionIs(environment, "arq_gen_region", "NTSC-J")) {
		region = MS_NTSC_J;
	} else if (optionIs(environment, "arq_gen_region", "PAL")) {
		region = MS_PAL;
	}
	int model = gg ? MS_GAME_GEAR : MS_MASTER_SYSTEM_I;
	if (!gg && optionIs(environment, "arq_gen_ms_model", "Master System II")) {
		model = MS_MASTER_SYSTEM_II;
	} else if (!gg && optionIs(environment, "arq_gen_ms_model", "Mark III")) {
		model = MS_MARK_III;
	}
	size_t size = 0;
	u8* bios = NULL;
	if (optionIs(environment, "arq_gen_bios", "On")) {
		bios = gg ? systemFile("bios.gg", &size) : msBios(region, &size);
	}
	msSetBios(bios, size);
	free(bios);
	gamePaddle = identity.paddle, gameSportsPad = identity.sportsPad, gameGraphicBoard = identity.graphicBoard;
	plugged[0] = plugged[1] = MS_DEVICE_GAMEPAD;
	if (!gg) {
		plugged[0] = deviceFor(0), plugged[1] = deviceFor(1);
	}
	msSetDevices(plugged[0], plugged[1]);
	paddlePosition[0] = paddlePosition[1] = 0;
	ms.psgSample = psgStereo;
	ms.psgRepeat = psgStereoRepeat;
	ms.opllSample = opllMono;
	if (!msLoad(model, region, game, gameSize, &identity, NULL, 0)) {
		return false;
	}
	// a second Game Gear on the cable: the subsystem's must start; the option's is left out if it can't
	// (an older "On" is Together)
	if (gg && (linkGame[0] || optionIs(environment, "arq_gen_gg_link", "Together") || optionIs(environment, "arq_gen_gg_link", "On"))) {
		return startLink(model, region, &identity) || !linkGame[0];
	}
	// or the cable to one on another device, through netplay
	if (gg && optionIs(environment, "arq_gen_gg_link", "Separate")) {
		msSoundAgain = ggSoundAgain;
		arqCableSeparateInterval(msCableInterval());
		msCableSet(arqCableSeparate(environment, true, optionIs(environment, "arq_gen_gg_link_timing", "Exact"), msCableLookahead(),
			"arqGEN Gear-to-Gear 2", "Gear-to-Gear cable"));
	}
	return true;
}

// The SC-3000's tape: the subsystem's, or one beside the game with its name; the Tape Deck option its
// buttons, applied as it changes. A recording is written to the save folder's arqGEN/Tapes as it stops,
// and put in the deck.
static char tapePath[4096];
static int deckDone = -1;  // the Tape Deck option as last applied (-1: not yet, for this game)

static u8* readWhole(const char* path, size_t* size) {
	FILE* f = fopen(path, "rb");
	if (!f) {
		return NULL;
	}
	u8* data = NULL;
	long length = fseek(f, 0, SEEK_END) ? -1 : ftell(f);
	if (length >= 0 && length <= 512L << 20 && !fseek(f, 0, SEEK_SET) && (data = malloc(length ? (size_t) length : 1))) {
		if (fread(data, 1, (size_t) length, f) != (size_t) length) {
			free(data);
			data = NULL;
		}
		*size = (size_t) length;
	}
	fclose(f);
	return data;
}

static bool tapeFrom(const char* path, bool now) {
	size_t size = 0;
	u8* data = readWhole(path, &size);
	bool const wav = arqHasExtension(path, "wav");
	bool const ok = data && (now ? sgTapeInsert(data, size, wav) : sgSetTape(data, size, wav));
	free(data);
	return ok;
}

// A recording as a .wav (8-bit, 44100 Hz), in the save folder's arqGEN/Tapes, named for the game and
// numbered after those there; then in the deck.
static void recordingDone(void) {
	u32 count = 0;
	const u8* samples = sgTapeRecorded(&count);
	const char* folder = NULL;
	if (count < 4410 || !environment(RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY, &folder) || !folder) {
		return;  // (nothing to keep: under a tenth of a second)
	}
	const char* slash = strrchr(gamePath, '/');
	const char* name = slash ? slash + 1 : gamePath;
	const char* dot = strrchr(name, '.');
	int length = dot ? (int) (dot - name) : (int) strlen(name);
	length = length > 200 ? 200 : length;
	char path[4096];
	FILE* exists = NULL;
	for (int n = 1; n < 1000; ++n) {
		snprintf(path, sizeof(path), "%.3000s/arqGEN/Tapes/%.*s %d.wav", folder, length, name, n);
		if (!(exists = fopen(path, "rb"))) {
			break;
		}
		fclose(exists);
	}
	makeFolders(path);
	size_t const size = 44 + (size_t) count;
	u8* wav = malloc(size);
	if (!wav) {
		return;
	}
	static const u8 header[44] = {'R', 'I', 'F', 'F', 0, 0, 0, 0, 'W', 'A', 'V', 'E', 'f', 'm', 't', ' ', 16, 0, 0, 0, 1, 0, 1, 0,
	                              0x44, 0xac, 0, 0, 0x44, 0xac, 0, 0, 1, 0, 8, 0, 'd', 'a', 't', 'a', 0, 0, 0, 0};
	memcpy(wav, header, 44);
	for (int k = 0; k < 4; ++k) {
		wav[4 + k] = (u8) ((size - 8) >> (8 * k));
		wav[40 + k] = (u8) ((u32) count >> (8 * k));
	}
	for (u32 n = 0; n < count; ++n) {
		wav[44 + n] = samples[n] ? 0xe0 : 0x20;
	}
	FILE* file = fopen(path, "wb");
	bool written = file && fwrite(wav, 1, size, file) == size;
	if (file) {
		written = !fclose(file) && written;
	}
	if (written) {
		sgTapeInsert(wav, size, true);
	}
	char text[4200];
	snprintf(text, sizeof(text), written ? "Recorded to %s, now in the deck" : "Couldn't write %s", path);
	struct retro_message message = {text, 240};
	environment(RETRO_ENVIRONMENT_SET_MESSAGE, &message);
	free(wav);
}

static void tapeDeck(void) {
	if (systemKind != SYSTEM_SC) {
		return;
	}
	int const deck = optionIs(environment, "arq_gen_tape", "Play") ? 1 : optionIs(environment, "arq_gen_tape", "Record") ? 2
	                 : optionIs(environment, "arq_gen_tape", "Rewind") ? 3 : 0;
	if (deck == deckDone) {
		return;
	}
	sgTapeRecord(deck == 2);
	if (deckDone == 2) {
		recordingDone();
	}
	deckDone = deck;
	sgTapePlay(deck == 1);
	if (deck == 3) {
		sgTapeRewind();
	}
}

// The Adam's ROM chips, from MAME's zips in the system folder (or its adam folder), each told by its CRC-32.
static bool adamChips(void) {
	static const char* const zips[] = {"adam", "adam_kb", "adam_ddp", "adam_fdc", "adam_prn", "adam_fdc_320kb"};
	const char* folder = NULL;
	if (adamRomsSet() || !environment(RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY, &folder) || !folder) {
		return adamRomsSet();
	}
	for (unsigned n = 0; n < 2 * sizeof(zips) / sizeof(zips[0]); ++n) {
		char path[4096];
		snprintf(path, sizeof(path), "%.3900s/%s%s.zip", folder, n & 1 ? "adam/" : "", zips[n / 2]);
		struct InPlace* zip = inPlaceOpen(path);
		for (int i = 0; zip && i < inPlaceCount(zip); ++i) {
			static u8 chip[0x4000];
			struct InPlaceFile* f = inPlaceMember(zip, i);
			int64_t const size = f ? inPlaceFileSize(f) : 0;
			if (size > 0 && size <= (int64_t) sizeof(chip) && inPlaceFileRead(f, 0, chip, (size_t) size)) {
				adamRom(chip, (size_t) size);
			}
		}
		if (zip) {
			inPlaceClose(zip);
		}
	}
	return adamRomsSet();
}

// An SG-1000, SC-3000 or ColecoVision game: a cartridge, or a disk (.sf7) for the SC-3000 with the SF-7000 under
// it; or a tape or disk for Coleco's Adam.
static bool loadSg(void) {
	bool const disk = arqHasExtension(kindPath, "sf7");
	systemKind = arqHasExtension(kindPath, "sc") || disk ? SYSTEM_SC : SYSTEM_SG;
	bool const multivision = arqHasExtension(kindPath, "omv") || optionIs(environment, "arq_gen_sg_console", "Othello Multivision");
	bool const computer = arqHasExtension(kindPath, "ddp") || arqHasExtension(kindPath, "dsk");  // Coleco's Adam
	bool const colecoVision = arqHasExtension(kindPath, "col") || computer;
	sgSetModel(systemKind == SYSTEM_SC ? SG_SC3000 : colecoVision ? SG_COLECO : multivision ? SG_OMV : SG_SG1000);
	if (colecoVision) {
		size_t size = 0;
		u8* bios = systemFile("colecovision.rom", &size);
		if (!bios) {
			bios = systemFile("coleco.rom", &size);
		}
		sgSetColecoBios(bios, size);
		free(bios);
		if (!colecoBiosSet()) {
			loadError(computer ? "The Adam needs colecovision.rom and MAME's five adam*.zip in the system folder."
			                   : "The ColecoVision needs its BIOS (8 KiB) as colecovision.rom in the system folder.");
			return false;
		}
	}
	sgSetAdam(computer);
	if (computer) {
		if (!adamChips()) {
			loadError("The Adam needs MAME's five adam*.zip in the system folder.");
			return false;
		}
		if (!adamMedia(gameSize)) {
			loadError("Only Adam data packs of 256 KiB and disks of 160 KiB, or of 320 KiB with MAME's adam_fdc_320kb.zip, can be read.");
			return false;
		}
	}
	sgSetSf7000(NULL, 0);
	if (disk) {
		size_t size = 0;
		u8* ipl = systemFile("sf7000.rom", &size);
		if (!ipl) {
			loadError("The SF-7000 needs its IPL ROM as sf7000.rom in the system folder.");
			return false;
		}
		sgSetSf7000(ipl, size);
		free(ipl);
	}
	sg.psgSample = psgMono;
	sgSetTape(NULL, 0, false);
	deckDone = -1;
	if (systemKind == SYSTEM_SC) {
		char beside[4096];
		if (tapePath[0]) {
			if (!tapeFrom(tapePath, false)) {
				loadError("Can't read the tape.");
				return false;
			}
		} else if (sibling(gamePath, "wav", beside, sizeof(beside)) || sibling(gamePath, "bit", beside, sizeof(beside)) ||
		           sibling(gamePath, "WAV", beside, sizeof(beside)) || sibling(gamePath, "BIT", beside, sizeof(beside))) {
			tapeFrom(beside, false);
		}
	}
	bool const ok = sgLoad(game, gameSize, optionIs(environment, "arq_gen_region", "PAL") ? SG_PAL : SG_NTSC);
	if (ok && colecoVision) {
		plugColeco();
	}
	return ok;
}

// The Mega CD's backup RAM kept for each BIOS region in the save folder, read at loading and written at
// unloading, instead of the frontend keeping it for each game.
static bool sharedBram;

// The RAM cartridge's file, read at loading and written at unloading.
static void ramCartFile(bool load) {
	const char* folder = NULL;
	size_t size = 0;
	u8* memory = mdRamCart(&size);
	if (!memory || !environment(RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY, &folder) || !folder) {
		return;
	}
	char path[4096];
	snprintf(path, sizeof(path), "%s/scd_cart.brm", folder);
	FILE* file = fopen(path, load ? "rb" : "wb");
	if (!file) {
		return;
	}
	if (load) {
		u8* read = malloc(size);
		if (fread(read, 1, size, file) == size) {
			memcpy(memory, read, size);
		}
		free(read);
	} else {
		fwrite(memory, 1, size, file);
	}
	fclose(file);
}

static void biosBram(bool load) {
	const char* folder = NULL;
	size_t size = 0;
	u8* bram = mdBackupRam(&size);
	if (!bram || !environment(RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY, &folder) || !folder) {
		return;
	}
	static const char* const names[] = {"scd_J.brm", "scd_U.brm", "scd_E.brm"};
	char path[4096];
	snprintf(path, sizeof(path), "%s/%s", folder, names[md.region]);
	sharedBram = load;
	FILE* file = fopen(path, load ? "rb" : "wb");
	if (!file) {
		return;
	}
	if (load) {
		size_t read = fread(bram, 1, size, file);
		(void) read;
	} else {
		fwrite(bram, 1, size, file);
	}
	fclose(file);
}

// Where the Mega CD's and 32X's memories are, by the 68000's or the SH-2s' addresses, for achievements
// (the Mega CD's program RAM above them all, at $80020000, so that all of it can be reached); and the
// ColecoVision's, its Super Game Module's RAM above the Z80's addresses (at $10000, where
// achievements look for it), as it would hide the BIOS and the console's RAM.
static void giveMemoryMaps(void) {
	const u64 flags = RETRO_MEMDESC_SYSTEM_RAM;
	if (systemKind == SYSTEM_MCD) {
		static struct retro_memory_descriptor descriptors[4];
		descriptors[0] = (struct retro_memory_descriptor) {flags, md.cpu.ram, 0, 0xff0000, 0, 0, sizeof(md.cpu.ram), "68KRAM"};
		descriptors[1] = (struct retro_memory_descriptor) {flags, mcd.pram, 0, 0x80020000, 0, 0, sizeof(mcd.pram), "PRGRAM"};
		descriptors[2] = (struct retro_memory_descriptor) {flags, mcd.wram, 0, 0x200000, 0, 0, sizeof(mcd.wram), "WORDRAM"};
		descriptors[3] = (struct retro_memory_descriptor) {flags, m32xSdram, 0, 0x06000000, 0, 0, sizeof(m32xSdram), "SDRAM"};
		struct retro_memory_map map = {descriptors, md.mega32X ? 4 : 3};
		environment(RETRO_ENVIRONMENT_SET_MEMORY_MAPS, &map);
	} else if (systemKind == SYSTEM_32X) {
		static struct retro_memory_descriptor descriptors[2];
		descriptors[0] = (struct retro_memory_descriptor) {flags, md.cpu.ram, 0, 0xff0000, 0, 0, sizeof(md.cpu.ram), "68KRAM"};
		descriptors[1] = (struct retro_memory_descriptor) {flags, m32xSdram, 0, 0x06000000, 0, 0, sizeof(m32xSdram), "SDRAM"};
		struct retro_memory_map map = {descriptors, 2};
		environment(RETRO_ENVIRONMENT_SET_MEMORY_MAPS, &map);
	} else if (systemKind == SYSTEM_SG && sg.model == SG_COLECO && !adamOn) {
		// (a frontend wants each one's length a power of two)
		static struct retro_memory_descriptor descriptors[4];
		descriptors[0] = (struct retro_memory_descriptor) {flags, sg.ram, 0, 0x6000, 0, 0, 0x400, "RAM"};
		descriptors[1] = (struct retro_memory_descriptor) {flags, coleco.ram, 0, 0x10000, 0, 0, 0x2000, "SGMLOW"};
		descriptors[2] = (struct retro_memory_descriptor) {flags, coleco.ram, 0x2000, 0x12000, 0, 0, 0x2000, "SGMHIGH"};
		descriptors[3] = (struct retro_memory_descriptor) {flags, coleco.ram, 0x4000, 0x14000, 0, 0, 0x4000, "SGMHIGH"};
		struct retro_memory_map map = {descriptors, 4};
		environment(RETRO_ENVIRONMENT_SET_MEMORY_MAPS, &map);
	}
}

// A cartridge copied with a Super Magic Drive (.smd, or called .bin as well): 512 bytes of the copier's, then the
// game in blocks of 16 KiB, each with its odd bytes first and then its even ones. Put right here. One in several
// files, or cut off, is left as it is. (Bytes 8 and 9 are the copier's mark, and bit 6 of byte 2 says there's more.)
static void smdDecode(u8* rom, size_t* size) {
	enum { HEAD = 512, BLOCK = 16384, HALF = BLOCK / 2 };
	if (*size < HEAD + BLOCK || *size % BLOCK != HEAD || rom[8] != 0xaa || rom[9] != 0xbb || rom[2] & 0x40) {
		return;
	}
	// Only if a game's header comes out: "SEGA" at $100, or at $101 as a few have it
	char name[6];
	for (int n = 0; n < 6; ++n) {
		name[n] = (char) rom[HEAD + (n & 1 ? 0 : HALF) + 0x80 + n / 2];
	}
	if (memcmp(name, "SEGA", 4) && memcmp(name + 1, "SEGA", 4)) {
		return;
	}
	*size -= HEAD;
	static u8 block[BLOCK];
	for (size_t at = 0; at < *size; at += BLOCK) {
		memcpy(block, rom + HEAD + at, BLOCK);
		for (int n = 0; n < HALF; ++n) {
			rom[at + n * 2] = block[HALF + n];
			rom[at + n * 2 + 1] = block[n];
		}
	}
}

bool retro_load_game(const struct retro_game_info* info) {
	if (!info || !info->path) {
		return false;
	}
	readOptions();
	snprintf(gamePath, sizeof(gamePath), "%s", info->path);
	// a folder named like its playlist, with the playlist inside it
	struct stat folder;
	if (arqHasExtension(gamePath, "m3u") && !stat(gamePath, &folder) && S_ISDIR(folder.st_mode)) {
		const char* slash = strrchr(info->path, '/');
		snprintf(gamePath, sizeof(gamePath), "%s/%s", info->path, slash ? slash + 1 : info->path);
	}
	enum retro_pixel_format format = RETRO_PIXEL_FORMAT_RGB565;
	if (!environment(RETRO_ENVIRONMENT_SET_PIXEL_FORMAT, &format)) {
		return false;
	}
	snprintf(kindPath, sizeof(kindPath), "%s", gamePath);
	// A System E set (MAME's zip)
	seGame = NULL;
	turned = false;
	const struct SeGame* arcade = arqHasExtension(gamePath, "zip") ? seIdentify(gamePath) : NULL;
	const struct C2Set* board = !arcade && arqHasExtension(gamePath, "zip") ? c2Identify(gamePath) : NULL;  // or a System C2's
	// A game in a .zip or .7z: a cartridge read from it, or a disc opened in it as arqSAT's are
	if (!arcade && !board && archiveIs(gamePath)) {
		// (a .bin last: a disc's tracks are .bin files beside its cue sheet)
		static const char* const cartridges[] = {"md", "gen", "smd", "32x", "sms", "gg", "sg", "sc", "sf7", "omv", "col", "ddp", "dsk", NULL};
		// (and a cartridge dumped chip by chip, as MAME's software lists have the Pico's)
		static const char* const binary[] = {"bin", "ic1", "u1", "ic2", "rom", NULL};
		char name[1024];
		game = unpackFile(gamePath, cartridges, name, sizeof(name), &gameSize);
		if (!game) {
			char text[512];
			enum ArchiveMode const mode = optionIs(environment, "arq_gen_archives", "RAM") ? ARCHIVE_RAM
			                              : optionIs(environment, "arq_gen_archives", "RAM, compressed") ? ARCHIVE_RAM_COMPRESSED
			                              : optionIs(environment, "arq_gen_archives", "Storage") ? ARCHIVE_STORAGE : ARCHIVE_IN_PLACE;
			const char* saves = NULL;
			if (mode == ARCHIVE_STORAGE && !environment(RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY, &saves)) {
				saves = NULL;
			}
			archive = archiveOpen(gamePath, mode, saves, text, sizeof(text));
			if (archive) {
				if (archiveMode(archive) != ARCHIVE_IN_PLACE) {
					archiveDescribe(archive, text, sizeof(text));
					struct retro_message message = {text, 600};
					environment(RETRO_ENVIRONMENT_SET_MESSAGE, &message);
				}
				snprintf(archivePath, sizeof(archivePath), "%s", gamePath);
				snprintf(gamePath, sizeof(gamePath), "%s", archiveImage(archive));
				snprintf(kindPath, sizeof(kindPath), "%s", gamePath);
			} else if (!(game = unpackFile(gamePath, binary, name, sizeof(name), &gameSize))) {
				loadError("%s", text);
				return false;
			}
		}
		if (game) {
			snprintf(kindPath, sizeof(kindPath), "%s", name);
		}
	}
	bool cd = isDisc(kindPath);
	if (!cd && !game && !arcade && !board) {
		game = arqReadFile(gamePath, &gameSize);
	}
	if (!cd && !arcade && !board) {
		if (!game) {
			loadError("Can't read the game.");
			return false;
		}
		smdDecode(game, &gameSize);  // (before its patch, which is made for the game as it is on the cartridge)
		char patchName[256];
		void* data = game;
		if (patchGame(gamePath, &data, &gameSize, patchName, sizeof(patchName)) < 0) {
			loadError("The patch %s doesn't fit this game.", patchName);
		}
		game = data;
	}
	bool ok;
	if (arcade) {
		ok = loadSystemE(arcade);
	} else if (board) {
		ok = loadC2(board);
	} else if (arqHasExtension(kindPath, "sms") || arqHasExtension(kindPath, "gg")) {
		ok = loadMs();
	} else if (arqHasExtension(kindPath, "sg") || arqHasExtension(kindPath, "sc") || arqHasExtension(kindPath, "sf7") || arqHasExtension(kindPath, "omv") || arqHasExtension(kindPath, "col") ||
	           arqHasExtension(kindPath, "ddp") || arqHasExtension(kindPath, "dsk")) {
		ok = loadSg();
	} else {
		ok = loadMd();
	}
	if (!ok) {
		if (!disc && systemKind != SYSTEM_MCD) {
			loadError("Can't load the game.");
		}
		archiveClose(archive);
		archive = NULL;
		return false;
	}
	bool megaDrive = systemKind == SYSTEM_MD || systemKind == SYSTEM_MCD || systemKind == SYSTEM_32X;
	if (megaDrive) {
		// (A System C2's games use the VDP's own dot clock, a line of 420 dots of 8 clocks each.)
		framesPerSecond = mdC2 ? md.frequency / ((c2Hz60 ? 3420.0 : 3360.0) * 262.0) : md.region == MD_PAL ? 53203424.0 / (3420.0 * 313.0) : 53693175.0 / (3420.0 * 262.0);
	} else if (systemKind == SYSTEM_SG || systemKind == SYSTEM_SC) {
		framesPerSecond = sg.region == SG_PAL ? 3546895.0 / (228.0 * 313.0) : 3579545.0 / (228.0 * 262.0);
	} else {
		framesPerSecond = ms.region == MS_PAL ? 3546895.0 / (228.0 * 313.0) : 3579545.0 / (228.0 * 262.0);
	}
	makeColors();
	previousWidth = previousHeight = 0;
	giveDescriptors(true);
	giveControllerInfo();
	if (megaDrive && mdPico) {
		pico.page = 0;  // (the book shut: games show their title for its cover)
		penX = 160, penY = 112, penOnPad = false, penLifted = true;
		picoMessage("Pico: L and R turn the storyware's pages, Select moves the pen to the drawing pad and off the tablet");
	}
	if (systemKind == SYSTEM_MCD && optionIs(environment, "arq_gen_cd_bram", "Per BIOS")) {
		biosBram(true);
	}
	ramCartFile(true);
	applyGains();
	applyCpuClock();
	giveMemoryMaps();
	loaded = true;
	gameTeamPlayer = systemKind == SYSTEM_MD && optionIs(environment, "arq_gen_multitap", "Auto") && headerTakesTeamPlayer();
	if (gameTeamPlayer) {
		plugDevices();
	}
	if (useOsk()) {
		giveDescriptors(true);
	}
	applyHd();
	return true;
}

bool gameIs32x(void) {
	return loaded && systemKind == SYSTEM_32X;
}

const char* gameKind(bool* archived) {
	*archived = false;
	if (!loaded || archiveIs(kindPath)) {
		return "";
	}
	*archived = !archive && archiveIs(gamePath);
	return kindPath;
}

const char* gameDisc(void) {
	return loaded && archive && discCount ? discPaths[0] : NULL;
}

bool retro_load_game_special(unsigned type, const struct retro_game_info* info, size_t count) {
	if ((type != SUBSYSTEM_GG_LINK && type != SUBSYSTEM_SC_TAPE) || count != 2 || !info || !info[0].path || !info[1].path) {
		return false;
	}
	snprintf(type == SUBSYSTEM_GG_LINK ? linkGame : tapePath, sizeof(linkGame), "%s", info[1].path);
	bool const ok = retro_load_game(&info[0]);
	if (!ok) {
		linkGame[0] = tapePath[0] = 0;
	}
	return ok;
}

void retro_unload_game(void) {
	gameTeamPlayer = false;
	vgmStop();
	forgetCheats();
	patchCount = cheatCount = 0;
	if (sharedBram) {
		biosBram(false);
	}
	if (systemKind == SYSTEM_MCD) {
		ramCartFile(false);
	}
	if (systemKind == SYSTEM_MCD) {
		closeDiscs();
	}
	archiveClose(archive);
	archive = NULL;
	if (msSystemE) {
		systemEUnload();
		seGame = NULL;
	} else if (systemKind == SYSTEM_MS || systemKind == SYSTEM_GG) {
		twoSaveWrite();
		msLinkStop();
		msCableSet(NULL);
		arqCableSeparate(environment, false, false, 0, NULL, NULL);
		linkGame[0] = 0;
		msUnload();
	} else if (systemKind == SYSTEM_SG || systemKind == SYSTEM_SC) {
		if (deckDone == 2) {
			sgTapeRecord(false);
			recordingDone();
		}
		deckDone = -1;
		tapePath[0] = 0;
		sgUnload();
	} else if (systemKind) {
		mdRenderSync();
		mdHdFree();
		mdUnload();
	}
	for (int n = 0; n < 2; ++n) {
		free(hdPictures[n]);
		hdPictures[n] = NULL;
	}
	picture.hd = NULL;
	disc = NULL;  // closed by the core
	free(game);
	game = NULL;
	loaded = false;
	systemKind = SYSTEM_NONE;
	useOsk();
}

unsigned retro_get_region(void) {
	bool pal = systemKind == SYSTEM_MS || systemKind == SYSTEM_GG ? ms.region == MS_PAL : systemKind == SYSTEM_SG || systemKind == SYSTEM_SC ? sg.region == SG_PAL : md.region == MD_PAL;
	return pal ? RETRO_REGION_PAL : RETRO_REGION_NTSC;
}

static void runFrame(void);

// (Link Mode Separate's cable told where each frame begins and ends)
void retro_run(void) {
	arqCableFrameBegin();
	runFrame();
	arqCableFrameEnd();
}

static void runFrame(void) {
	bool updated = false;
	if (environment(RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE, &updated) && updated) {
		optionsForget();
		readOptions();
		applyHd();
		applyGains();
		applyCpuClock();
		if (loaded) {
			plugDevices();
			if (useOsk()) {
				giveDescriptors(true);
			}
		}
	}
	readPads();
	writeCheats();
	frameskipApply();
	static struct Shown lastShown;
	bool skip = frameskipNow() && lastShown.pixels;
	mdSkipPicture = skip;
	if (vgmWanted != (vgm != NULL)) {
		if (vgmWanted) {
			vgmStart();
			vgmWanted = vgm != NULL;
		} else {
			vgmStop();
		}
	}
	// a 3-D game's frame is for the eye its shutters were open for as it began
	bool otherEye = systemKind == SYSTEM_MS && eyeShown >= 0 && (ms.glasses & 0x80) && (ms.glasses & 1) != eyeShown;
	if (systemKind == SYSTEM_MS || systemKind == SYSTEM_GG) {
		msScreenOnly = systemKind == SYSTEM_GG && !ggExtended;
		if (msLinked) {
			msLinkRunFrame();
			if (++twoSaveCheck % 600 == 0) {
				twoSaveWrite();
			}
		} else {
			msRunFrame();
			msCableFrameEnd();
		}
	} else if (systemKind == SYSTEM_SG || systemKind == SYSTEM_SC) {
		if (updated || deckDone < 0) {
			tapeDeck();
		}
		sgRunFrame();
	} else {
		mdRunFrame();
	}
	if (vgm) {
		vgmFrameStart += 44100.0 / framesPerSecond;
	}
	mdSkipPicture = false;
	if (skip) {
		videoRefresh(NULL, lastShown.width, lastShown.height, lastShown.pitch);
		soundFrame();
		return;
	}
	if (otherEye && lastShown.pixels) {
		videoRefresh(lastShown.pixels, lastShown.width, lastShown.height, lastShown.pitch);
		soundFrame();
		return;
	}
	struct Shown shown = msLinked ? drawLinked() : drawPicture();
	// (the frame's sound mixed while the drawing thread makes the picture)
	bool soundDone = pictureLater;
	if (soundDone) {
		soundFrame();
		pictureDone();
	}
	if (lcdGhosting) {
		ghost(&shown);
	}
	for (int gun = 0; crosshair && shown.pixels != picture.hd && gun < 4; ++gun) {
		drawCrosshair(&shown, gun);
	}
	double ratio = aspect == 1 ? 4.0 / 3.0 : aspect == 2 ? (double) shown.width / shown.height : shown.aspect;
	if (turned) {
		ratio = 1 / ratio;
	}
	if (ntscFilter != COMPOSITE_OFF) {
		filterPicture(&shown);
	}
	giveGeometry(shown.width, shown.height, ratio);
	if (oskHas()) {
		oskDraw((u16*) shown.pixels, shown.pitch / sizeof(u16), shown.width, shown.height);
	}
	videoRefresh(shown.pixels, shown.width, shown.height, shown.pitch);
	lastShown = shown;
	if (!soundDone) {
		soundFrame();
	}
}

void retro_reset(void) {
	if (msSystemE) {
		systemEPower();
	} else if (systemKind == SYSTEM_MS || systemKind == SYSTEM_GG) {
		if (msLinked) {
			msLinkPower();
		} else {
			msPower();
		}
	} else if (systemKind == SYSTEM_SG || systemKind == SYSTEM_SC) {
		sgPower();
	} else {
		mdPower(true);
	}
}

// Save states: the system's own, after a header giving its length, then what the sound mixing carries
// from one frame to the next; padded to the size the frontend was told (a Master System or SG-1000
// state can be a little longer for the rows of a picture drawn on since the frame began; a Mega Drive
// state is the same length all game). After the mixing comes the keyboard on the screen, for the machines that can
// have one, whether or not its option is on; a state from before it leaves it closed.

enum { STATE_SLACK = 32 * 1495 * 4, MIXER = sizeof(double) + STREAMS * 2 * sizeof(float) };

static void mixerSave(u8* at) {
	memcpy(at, &rateShare, sizeof(rateShare));
	at += sizeof(rateShare);
	for (int n = 0; n < STREAMS; ++n) {
		memcpy(at, &streams[n].lastLeft, sizeof(float));
		memcpy(at + sizeof(float), &streams[n].lastRight, sizeof(float));
		at += 2 * sizeof(float);
	}
}

static void mixerLoad(const u8* at) {
	memcpy(&rateShare, at, sizeof(rateShare));
	at += sizeof(rateShare);
	for (int n = 0; n < STREAMS; ++n) {
		memcpy(&streams[n].lastLeft, at, sizeof(float));
		memcpy(&streams[n].lastRight, at + sizeof(float), sizeof(float));
		streams[n].count = 0;
		at += 2 * sizeof(float);
	}
}

static size_t stateSize(void) {
	return systemKind == SYSTEM_MS || systemKind == SYSTEM_GG ? msStateSize() : systemKind == SYSTEM_SG || systemKind == SYSTEM_SC ? sgStateSize() : mdStateSize();
}

static size_t oskSize(void) {
	return megaDrive() && !mdPicoKeyboard ? 0 : OSK_STATE_SIZE;
}

size_t retro_serialize_size(void) {
	return loaded ? stateSize() + 8 + MIXER + oskSize() + (megaDrive() ? 0 : STATE_SLACK) : 0;
}

bool retro_serialize(void* data, size_t size) {
	size_t need = stateSize();
	size_t const extra = MIXER + oskSize();
	if (!loaded || need + 8 + extra > size) {
		return false;
	}
	u8* at = data;
	u64 length = need;
	memcpy(at, &length, 8);
	mixerSave(at + 8 + need);
	if (oskSize()) {
		oskSave(at + 8 + need + MIXER);
	}
	// (an ordinary save, as for rewind, needn't replay exactly: the compiled code kept, for speed)
	int context = RETRO_SAVESTATE_CONTEXT_UNKNOWN;
	mdSavesReplay = !environment(RETRO_ENVIRONMENT_GET_SAVESTATE_CONTEXT, &context) || context != RETRO_SAVESTATE_CONTEXT_NORMAL;
	if (systemKind == SYSTEM_MS || systemKind == SYSTEM_GG) {
		msStateSave(at + 8);
	} else if (systemKind == SYSTEM_SG || systemKind == SYSTEM_SC) {
		sgStateSave(at + 8);
	} else {
		mdStateSave(at + 8);
	}
	memset(at + 8 + need + extra, 0, size - 8 - need - extra);
	return true;
}

bool retro_unserialize(const void* data, size_t size) {
	u64 length;
	if (!loaded || size < 8) {
		return false;
	}
	memcpy(&length, data, 8);
	if (length + MIXER > size - 8) {
		return false;
	}
	const u8* state = (const u8*) data + 8;
	mixerLoad(state + length);
	oskLoad(state + length + MIXER, size - 8 - (size_t) length - MIXER);
	previousWidth = previousHeight = 0;  // no ghost of a frame from before
	if (systemKind == SYSTEM_SG || systemKind == SYSTEM_SC) {
		bool loadedState = sgStateLoad(state, (size_t) length);
		applyCpuClock();
		return loadedState;
	}
	bool ok = systemKind == SYSTEM_MS || systemKind == SYSTEM_GG ? msStateLoad(state, (size_t) length) : mdStateLoad(state, (size_t) length);
	for (int n = 0; n < 2; ++n) {
		plugged[n] = megaDrive() ? md.ports[n].device : ms.device[n].type;  // the devices in the state
	}
	if (megaDrive() && md.cart.replayRom) {
		mdActionReplaySwitch(replaySwitch);
	}
	applyCpuClock();
	return ok;
}

void retro_cheat_reset(void) {
	forgetCheats();
	if (loaded) {
		applyCheats();
	}
}

void retro_cheat_set(unsigned index, bool enabled, const char* code) {
	if (index >= CHEATS_MOST || !code) {
		return;
	}
	free(cheatText[index]);
	cheatText[index] = enabled ? strdup(code) : NULL;
	if (loaded) {
		applyCheats();
	}
}

void* retro_get_memory_data(unsigned id) {
	size_t size = 0;
	if (id == RETRO_MEMORY_SAVE_RAM) {
		if (systemKind == SYSTEM_MS || systemKind == SYSTEM_GG) {
			return msSaveMemory(&size);
		}
		if (systemKind == SYSTEM_MCD) {
			return sharedBram ? NULL : mdBackupRam(&size);
		}
		if (systemKind == SYSTEM_MD || systemKind == SYSTEM_32X) {
			return mdSaveMemory(&size);
		}
		if (systemKind == SYSTEM_SG) {
			return adamOn ? adamSaved(&size) : colecoSave(&size);
		}
		if (systemKind == SYSTEM_SC) {
			return sgDisk(&size);  // (the SF-7000's disk, as the computer has written it)
		}
	}
	if (id == RETRO_MEMORY_SYSTEM_RAM) {
		if (systemKind == SYSTEM_MS || systemKind == SYSTEM_GG) {
			return ms.ram;
		}
		if (systemKind == SYSTEM_SG || systemKind == SYSTEM_SC) {
			return sf7000On ? sf7000.ram : sg.ram;
		}
		if (systemKind) {
			return md.cpu.ram;
		}
	}
	return NULL;
}

size_t retro_get_memory_size(unsigned id) {
	size_t size = 0;
	if (id == RETRO_MEMORY_SAVE_RAM) {
		if (systemKind == SYSTEM_MS || systemKind == SYSTEM_GG) {
			msSaveMemory(&size);
		} else if (systemKind == SYSTEM_MCD && !sharedBram) {
			mdBackupRam(&size);
		} else if (systemKind == SYSTEM_MD || systemKind == SYSTEM_32X) {
			mdSaveMemory(&size);
		} else if (systemKind == SYSTEM_SG) {
			adamOn ? adamSaved(&size) : colecoSave(&size);
		} else if (systemKind == SYSTEM_SC) {
			sgDisk(&size);
		}
		return size;
	}
	if (id == RETRO_MEMORY_SYSTEM_RAM) {
		if (systemKind == SYSTEM_MS || systemKind == SYSTEM_GG) {
			return sizeof(ms.ram);
		}
		if (systemKind == SYSTEM_SG || systemKind == SYSTEM_SC) {
			return sf7000On ? sizeof(sf7000.ram) : sg.model != SG_SG1000 && sg.model != SG_COLECO ? 2048 : 1024;
		}
		if (systemKind) {
			return sizeof(md.cpu.ram);
		}
	}
	return 0;
}
