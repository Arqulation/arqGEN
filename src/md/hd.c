/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
#include "hd.h"

#include "md.h"

#include <stdlib.h>
#include <string.h>

u8 mdHdScale = 1;
bool mdHdLive;
bool mdHdKept;

// Word RAM's pixels in its 2 Mbit mode, in cells of 64 (a tile: 8 rows of 8).
enum { PIXELS = 0x80000, CELLS = PIXELS / 64 };

static u8 room;       // the scale the memory is for (0: none)
static u8* samples;   // each pixel's room squared samples
static u8 touched[CELLS];
static u16 touchedList[CELLS];
static u32 touchedCount;

// The tiles kept, the latest ENTRIES of them in turn, found by their contents' key.
enum { ENTRIES = 4096, SLOTS = 16384, PROBES = 8 };
struct Entry {
	u16 low[16];
	u64 key;
};
static struct Entry entries[ENTRIES];
static u8* tiles;  // ENTRIES tiles of (8 x room) squared samples
static u32 nextEntry;
static u16 slots[SLOTS];  // an entry + 1 (0: empty)

// A job's tiles, made when it ends and kept with the others after the lines given before it are drawn
// (on the drawing thread, in turn with them, where there is one): no line sees them half made, or early.
static struct Entry staged[CELLS];
static u8* stagedTiles;  // CELLS tiles of (8 x room) squared samples
static u32 stagedCount;  // (0 again once kept: read by the main thread, set by the drawing thread)

// The finer rows: two canvases' (the one being drawn and the last picture), found by the canvas.
static u32* rows[2];
static const u32* rowsOf[2];
static u16* rowWidth[2];
static u32 rowCount;

static u64 keyOf(const u16* w) {
	u64 a, b, c, d;
	memcpy(&a, w, 8);
	memcpy(&b, w + 4, 8);
	memcpy(&c, w + 8, 8);
	memcpy(&d, w + 12, 8);
	u64 k = a * 0x9e3779b97f4a7c15ull ^ (b + 0x632be59bd9b4e019ull) * 0xc2b2ae3d27d4eb4full;
	k ^= (c * 0x165667b19e3779f9ull) ^ (d + 0x27d4eb2f165667c5ull) * 0x94d049bb133111ebull;
	return k ^ k >> 29;
}

void mdHdReset(void) {
	memset(slots, 0, sizeof(slots));
	memset(touched, 0, sizeof(touched));
	touchedCount = 0;
	stagedCount = 0;
	nextEntry = 0;
	mdHdKept = false;
	if (samples) {
		memset(samples, 0, (size_t) PIXELS * room * room);
	}
	for (int s = 0; s < 2; ++s) {
		rowsOf[s] = NULL;
		if (rowWidth[s]) {
			memset(rowWidth[s], 0, rowCount * sizeof(u16));
		}
	}
}

void mdHdFree(void) {
	free(samples);
	free(tiles);
	free(stagedTiles);
	stagedTiles = NULL;
	for (int s = 0; s < 2; ++s) {
		free(rows[s]);
		free(rowWidth[s]);
		rows[s] = NULL, rowWidth[s] = NULL;
	}
	samples = tiles = NULL;
	room = 0;
	mdHdScale = 1;
	mdHdLive = false;
}

bool mdHdSet(u8 scale, bool live) {
	if (scale < 2 || !live) {
		mdHdScale = 1;
		mdHdLive = false;
		return true;
	}
	if (scale > MD_HD_MOST) {
		scale = MD_HD_MOST;
	}
	u32 want = md.rows / 2;  // (not interlaced: a row a line)
	if (scale != room || want != rowCount) {
		mdHdFree();
		size_t n = (size_t) scale * scale;
		samples = calloc(PIXELS, n);
		tiles = malloc((size_t) ENTRIES * 64 * n);
		stagedTiles = malloc((size_t) CELLS * 64 * n);
		rowCount = want;
		bool ok = samples && tiles && stagedTiles;
		for (int s = 0; s < 2 && ok; ++s) {
			rows[s] = malloc((size_t) rowCount * scale * 320 * scale * sizeof(u32));
			rowWidth[s] = calloc(rowCount, sizeof(u16));
			ok = rows[s] && rowWidth[s];
		}
		if (!ok) {
			mdHdFree();
			return false;
		}
		room = scale;
		mdHdReset();
	}
	mdHdScale = scale;
	mdHdLive = true;
	return true;
}

u8* mdHdPixel(u32 address) {
	address &= PIXELS - 1;
	u32 cell = address >> 6;
	if (!touched[cell]) {
		touched[cell] = 1;
		touchedList[touchedCount++] = (u16) cell;
	}
	return &samples[(size_t) address * room * room];
}

// The tiles staged put with the ones kept, the oldest made way for.
static void keep(void* unused) {
	(void) unused;
	size_t const size = (size_t) 64 * room * room;
	for (u32 k = 0; k < stagedCount; ++k) {
		const struct Entry* from = &staged[k];
		u32 e = nextEntry;
		nextEntry = (nextEntry + 1) % ENTRIES;
		entries[e] = *from;
		memcpy(&tiles[e * size], &stagedTiles[k * size], size);
		// An empty slot, or the one with the same contents (the latest drawing of them kept); the first
		// tried when all are taken.
		u32 at = (u32) from->key & (SLOTS - 1), use = at;
		for (u32 p = 0; p < PROBES; ++p) {
			u32 i = (at + p) & (SLOTS - 1);
			u16 held = slots[i];
			if (!held || (held - 1u != e && entries[held - 1].key == from->key && !memcmp(entries[held - 1].low, from->low, 32))) {
				use = i;
				break;
			}
		}
		slots[use] = (u16) (e + 1);
		mdHdKept = true;
	}
	__atomic_store_n(&stagedCount, 0, __ATOMIC_RELEASE);
}

void mdHdJobDone(const u16* wram) {
	if (__atomic_load_n(&stagedCount, __ATOMIC_ACQUIRE)) {
		mdRenderJobDone();  // (the last job's still to keep: rare, a job being long)
	}
	u32 const n = room, side = 8 * n;
	u32 count = 0;
	for (u32 t = 0; t < touchedCount; ++t) {
		u32 cell = touchedList[t];
		touched[cell] = 0;
		const u16* low = &wram[cell * 16];
		bool plain = true;
		for (u32 w = 0; w < 16 && plain; ++w) {
			plain = low[w] == low[0];
		}
		if (plain && (low[0] & 15) * 0x1111u == low[0]) {
			continue;  // one colour
		}
		memcpy(staged[count].low, low, sizeof(staged[count].low));
		staged[count].key = keyOf(low);
		u8* tile = &stagedTiles[(size_t) count * side * side];
		count++;
		for (u32 py = 0; py < 8; ++py) {
			for (u32 px = 0; px < 8; ++px) {
				u32 pixel = low[py * 2 + (px >> 2)] >> (12 - ((px & 3) << 2)) & 15;
				u8* s = &samples[((size_t) cell * 64 + py * 8 + px) * n * n];
				// (a pixel the chip didn't draw, or written since: its own colour throughout)
				bool own = s[0] == pixel;
				for (u32 j = 0; j < n; ++j) {
					u8* to = &tile[(py * n + j) * side + px * n];
					for (u32 i = 0; i < n; ++i) {
						to[i] = own ? s[j * n + i] : (u8) pixel;
					}
				}
			}
		}
	}
	touchedCount = 0;
	if (count) {
		stagedCount = count;
		if (!mdRenderJob(keep, NULL)) {
			keep(NULL);
		}
	}
}

const u8* mdHdTile(const u16* words) {
	u64 key = keyOf(words);
	u32 at = (u32) key & (SLOTS - 1);
	for (u32 p = 0; p < PROBES; ++p) {
		u16 held = slots[(at + p) & (SLOTS - 1)];
		if (!held) {
			return NULL;
		}
		const struct Entry* e = &entries[held - 1];
		if (e->key == key && !memcmp(e->low, words, 32)) {
			return &tiles[(size_t) (held - 1) * 64 * room * room];
		}
	}
	return NULL;
}

bool mdHdRowOf(const u32* out, u32* slot, u32* row) {
	size_t size = (size_t) MD_SCREEN_WIDTH * md.rows;
	const u32* base = (size_t) (out - md.canvas) < size ? md.canvas : (size_t) (out - md.picture) < size ? md.picture : NULL;
	if (!base || !rows[0]) {
		return false;
	}
	u32 r = (u32) ((size_t) (out - base) / MD_SCREEN_WIDTH);
	if (r >= rowCount) {
		return false;
	}
	int s = rowsOf[0] == base ? 0 : rowsOf[1] == base ? 1 : -1;
	if (s < 0) {
		// (the canvas's rows in the slot not holding the other canvas's)
		const u32* other = base == md.canvas ? md.picture : md.canvas;
		s = rowsOf[0] == other ? 1 : 0;
		rowsOf[s] = base;
		memset(rowWidth[s], 0, rowCount * sizeof(u16));
	}
	*slot = (u32) s, *row = r;
	return true;
}

u32* mdHdRow(u32 slot, u32 row) {
	return &rows[slot][(size_t) row * room * 320 * room];
}

void mdHdRowSet(u32 slot, u32 row, u32 width) {
	rowWidth[slot][row] = (u16) width;
}

int mdHdSlotOf(const u32* canvas) {
	return !rows[0] ? -1 : rowsOf[0] == canvas ? 0 : rowsOf[1] == canvas ? 1 : -1;
}

u32 mdHdRowWidth(int slot, u32 row) {
	return slot < 0 || row >= rowCount ? 0 : rowWidth[slot][row];
}
