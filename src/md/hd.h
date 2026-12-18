/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

// HD graphics chip (Mega-CD, Balanced and Fast): the chip's rotated and scaled images drawn again
// mdHdScale times finer each way, and lines whose layers show its tiles drawn at that scale.
//
// The chip's finer image is kept by the tiles it drew, looked up by their low-resolution contents: a tile
// in VRAM with the same 32 bytes as one the chip drew lately is drawn from the finer one, however the
// game copied it there (DMA or the 68000's own writes). Tiles of one colour aren't kept (they'd match
// everywhere). Nothing of it is in save states: the tiles kept stay kept across loads, runahead and
// rewind, and a tile the chip draws after a load is kept as it is drawn.

#include "../common.h"

enum { MD_HD_MOST = 4 };

extern u8 mdHdScale;  // 1: off; 2 to MD_HD_MOST
extern bool mdHdLive; // a Mega-CD game with the scale above 1 (lines are looked at for the chip's tiles)
extern bool mdHdKept; // the chip has drawn a tile worth keeping since the game started (or the scale was set)

// The scale from the next frame; false if there's no memory for it (and it stays off).
bool mdHdSet(u8 scale, bool live);
void mdHdReset(void);  // forget the chip's images (a new scale or game)
void mdHdFree(void);

// mcd.c: the samples of word RAM's pixel at address (mdHdScale squared of them, a row at a time), the
// pixel marked as drawn by the chip's job; and the job's end, when its tiles are kept.
u8* mdHdPixel(u32 address);
void mdHdJobDone(const u16* wram);

// vdp.c: the finer tile (8 x mdHdScale pixels each way, a row at a time) whose low-resolution contents
// are these 16 words, or NULL.
const u8* mdHdTile(const u16* words);

// The finer rows of the canvas: the row a line at out goes to (false: not one of the canvases), its
// mdHdScale rows of width x mdHdScale pixels (colour numbers, as the canvas's), and the row marked as
// drawn finer or not.
bool mdHdRowOf(const u32* out, u32* slot, u32* row);
u32* mdHdRow(u32 slot, u32 row);
void mdHdRowSet(u32 slot, u32 row, u32 width);  // width 0: not drawn finer
// The finer rows of a canvas, or NULL; and a row's width when it was drawn finer (0: it wasn't).
int mdHdSlotOf(const u32* canvas);
u32 mdHdRowWidth(int slot, u32 row);
