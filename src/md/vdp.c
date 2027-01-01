/* Copyright (c) 2004-2025 ares team, Near et al
 * Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Ported from ares (ISC); see LICENSES/ISC-ares.txt. */
#include "md.h"

#include "hd.h"

#include "c2.h"
#include "m32x.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>
#if defined(__SSE2__) && !defined(ARQ_GEN_SCALAR)
#define VDP_SSE2
#include <emmintrin.h>
#elif defined(__ARM_NEON) && !defined(ARQ_GEN_SCALAR)
#define VDP_NEON
#include <arm_neon.h>
#endif

// Yamaha YM7101, ares's (ares/md/vdp), with the SN76489 inside it.

#define v md.vdp

bool mdSparseDots;
struct MdEnhance mdEnhance;
bool mdSkipPicture;
// Balanced and Fast: until when a fill or copy done at once still shows as under way, and when each of
// the FIFO's four last writes (written at once) would have left it, oldest first.
static u64 lineDmaBusy;
static u64 lineFifo[4];

// A state's: given to it, or taken from it (a time past what any transfer takes is a damaged state's).
void mdVdpLineBusy(u64 busy[5], bool loaded) {
	if (!loaded) {
		busy[0] = lineDmaBusy;
		memcpy(busy + 1, lineFifo, sizeof(lineFifo));
		return;
	}
	u64 const most = md.cpuThread.clock + (u64) md.vdpThread.scalar * (md.frequency / 4);
	lineDmaBusy = busy[0] < most ? busy[0] : 0;
	for (int n = 0; n < 4; n++) {
		lineFifo[n] = busy[n + 1] < most ? busy[n + 1] : 0;
	}
}

static inline u32 vcounter(void) {
	return v.state.vcounter;
}

static inline u32 hcounter(void) {
	return v.state.hcounter;
}

static inline bool displayEnable(void) {
	return v.latch.displayEnable && !v.state.vblank;
}

static inline bool h40(void) {
	return v.latch.displayWidth == 1;
}

static inline bool v28(void) {
	return v.io.overscan == 0;
}

static inline bool v30(void) {
	return v.io.overscan == 1;
}

static inline bool pal(void) {
	return md.region == MD_PAL;
}

static inline u32 visibleHeight(void) {
	return pal() ? 294 : 243;
}

// An 8-pixel row with its 4-bit pixels the other way round.
static inline u32 hflip(u32 data) {
	data = __builtin_bswap32(data);
	return (data >> 4 & 0x0f0f0f0f) | (data << 4 & 0xf0f0f0f0);
}

// The 128-bit shift registers of a layer's fetched pixels.
static inline void shiftIn(struct MdU128* x, u32 data) {
	x->hi = x->hi << 32 | x->lo >> 32;
	x->lo = x->lo << 32 | data;
}

// Four bits from "shift" up. A shift of 128 or more wraps, as it does in ares's build.
static inline u32 shiftOut(const struct MdU128* x, u32 shift) {
	shift &= 127;
	if (shift >= 64) {
		return (u32) (x->hi >> (shift - 64)) & 15;
	}
	return (u32) (shift ? x->lo >> shift | x->hi << (64 - shift) : x->lo) & 15;
}

// Memory.

// Balanced and Fast's sprites (fastSprites): the sprites in the order of their links, as the cache has them
// (made again after it changes), and the span of the sprite pixels drawn on since they were last cleared.
static struct {
	u8 id, height;
	u16 y;
} spriteOrder[80];
static u32 spriteOrderCount, spriteOrderInterlace, spriteOrderLimit;
static bool spriteOrderStale = true;
static u32 spriteDrawnFirst = 0, spriteDrawnEnd = 512;

static void spriteWrite(u32 address, u16 data) {
	u32 baseAddress = v.sprite.nametableAddress;
	if (h40()) {
		baseAddress &= ~0x1ffu;
	}
	address = (address - baseAddress) & 0xffff;
	if (address >= (h40() ? 80u : 64u) * 8 / 2) {
		return;
	}
	switch (address & 3) {
	case 0:
		v.sprite.cache[address >> 2].y = data & 0x3ff;
		spriteOrderStale = true;
		break;
	case 1:
		spriteOrderStale = true;
		v.sprite.cache[address >> 2].link = data & 0x7f;
		v.sprite.cache[address >> 2].height = data >> 8 & 3;
		v.sprite.cache[address >> 2].width = data >> 10 & 3;
		break;
	}
}

static inline u32 vramOffset(u32 address) {
	return ((address >> 1 & 0x7e00) | (address & 0x01fe) | (address >> 9 & 1)) & 0x7fff;
}

static inline u16 vramRead(u32 address) {
	address &= 0xffff;
	if (v.vram.mode == 0) {
		return v.vram.memory[address & 0x7fff];
	}
	u16 word = v.vram.memory[vramOffset(address)];
	u8 data = (u8) (address & 1 ? word >> 8 : word);
	return (u16) (data << 8 | data);
}

static void vramWrite(u32 address, u16 data) {
	address &= 0xffff;
	u32 offset = v.vram.mode == 0 ? address & 0x7fff : vramOffset(address);
	if (v.vram.mode == 0) {
		v.vram.memory[offset] = data;
	} else {
		u16* word = &v.vram.memory[offset];
		*word = address & 1 ? (u16) ((*word & 0x00ff) | (data & 0xff) << 8) : (u16) ((*word & 0xff00) | (data & 0xff));
	}
	if (mdRenderThreaded) {
		mdRenderVram(offset, v.vram.memory[offset]);
	}
	spriteWrite(address, data);
}

static inline u8 vramReadByte(u32 address) {
	address &= 0x1ffff;
	u16 word = vramRead(address >> 1);
	return (u8) (address & 1 ? word : word >> 8);
}

static void vramWriteByte(u32 address, u8 data) {
	address &= 0x1ffff;
	u16 word = vramRead(address >> 1);
	word = address & 1 ? (u16) ((word & 0xff00) | data) : (u16) ((word & 0x00ff) | data << 8);
	vramWrite(address >> 1, word);
}

static inline u16 vsramRead(u32 address) {
	address &= 63;
	if (address >= 40) {
		address = 0;
	}
	return v.vsram.memory[address];
}

static inline void vsramWrite(u32 address, u16 data) {
	address &= 63;
	if (address >= 40) {
		return;
	}
	v.vsram.memory[address] = data & 0x7ff;
	if (mdRenderThreaded) {
		mdRenderVsram(address, data & 0x7ff);
	}
}

static inline u16 cramColor(u32 address) {
	return v.cram.memory[address & 63];
}

static inline u16 cramRead(u32 address) {
	u16 data = v.cram.memory[address & 63];
	return (u16) (BITS(data, 0, 2) << 1 | BITS(data, 3, 5) << 5 | BITS(data, 6, 8) << 9);
}

static inline void cramWrite(u32 address, u16 data) {
	data = (u16) (BITS(data, 1, 3) << 0 | BITS(data, 5, 7) << 3 | BITS(data, 9, 11) << 6);
	v.cram.memory[address & 63] = data;
	if (mdRenderThreaded) {
		mdRenderCram(address, data);
	}
	v.cram.bus.data = data;
	v.cram.bus.active = 1;
}

// Interrupts.

static void irqPoll(void) {
	if (v.irq.delay) {
		v.irq.delay--;
		return;
	}
	if (v.irq.external.enable && v.irq.external.pending) {
		mdCpuRaise(MD_IRQ_EXTERNAL);
	} else {
		mdCpuLower(MD_IRQ_EXTERNAL);
	}
	if (v.irq.hblank.enable && v.irq.hblank.pending) {
		mdCpuRaise(MD_IRQ_HBLANK);
	} else {
		mdCpuLower(MD_IRQ_HBLANK);
	}
	if (v.irq.vblank.enable && v.irq.vblank.pending) {
		mdCpuRaise(MD_IRQ_VBLANK);
	} else {
		mdCpuLower(MD_IRQ_VBLANK);
	}
}

void mdVdpIrqAcknowledge(unsigned level) {
	mdVdpSync();
	if (level == 2) {
		v.irq.external.pending = 0;
	}
	if (level == 4) {
		// Acknowledging the horizontal interrupt cancels a vertical one that came with it.
		if (v.irq.vblank.pending && v.irq.vblank.enable) {
			v.irq.vblank.pending = 0;
		} else {
			v.irq.hblank.pending = 0;
		}
	}
	if (level == 6 && v.irq.vblank.enable) {
		v.irq.vblank.pending = 0;
	}
	if (arq_genMode != MODE_EXACT) {
		v.irq.delay = 0;
		irqPoll();
	}
}

// The prefetch slot and the FIFO.

static inline bool slotEmpty(const struct MdVdpSlot* slot) {
	return !slot->upper && !slot->lower;
}

static inline bool slotFull(const struct MdVdpSlot* slot) {
	return slot->upper && slot->lower;
}

static inline bool fifoEmpty(void) {
	return slotEmpty(&v.fifo.slots[0]);
}

static inline bool fifoFull(void) {
	return !slotEmpty(&v.fifo.slots[3]);
}

static bool prefetchRun(void) {
	struct MdVdpSlot* slot = &v.prefetch.slot;
	if (slotFull(slot)) {
		return false;
	}
	if (v.command.target == 0 && v.vram.mode == 0) {
		if (!slot->lower) {
			slot->lower = 1;
			slot->data = (u16) ((slot->data & 0xff00) | vramReadByte((v.command.address & ~1u) | 1));
			return true;
		}
		if (!slot->upper) {
			slot->data = (u16) ((slot->data & 0x00ff) | vramReadByte((v.command.address & ~1u) | 0) << 8);
			slot->upper = 1;
			v.command.ready = 1;
			return true;
		}
	}
	if (v.command.target == 0 && v.vram.mode == 1) {
		slot->lower = 1;
		slot->upper = 1;
		u8 data = vramReadByte(v.command.address | 1);
		slot->data = (u16) (data << 8 | data);
		v.command.ready = 1;
		return true;
	}
	if (v.command.target == 4) {
		slot->lower = 1;
		slot->upper = 1;
		slot->data = vsramRead(v.command.address >> 1);
		slot->data = (slot->data & 0x07ff) | (v.fifo.slots[0].data & 0xf800);
		v.command.ready = 1;
		return true;
	}
	if (v.command.target == 8) {
		slot->lower = 1;
		slot->upper = 1;
		slot->data = cramRead(v.command.address >> 1);
		slot->data = (slot->data & 0x0eee) | (v.fifo.slots[0].data & ~0x0eee);
		v.command.ready = 1;
		return true;
	}
	if (v.command.target == 12) {
		slot->lower = 1;
		slot->upper = 1;
		slot->data = (u16) ((slot->data & 0xff00) | vramReadByte(v.command.address ^ 1));
		slot->data = (u16) ((slot->data & 0x00ff) | (v.fifo.slots[0].data & 0xff00));
		v.command.ready = 1;
		return true;
	}
	slot->lower = 1;
	slot->upper = 1;
	v.command.ready = 1;
	return true;
}

static inline void prefetchRead(unsigned target) {
	if (target & 1) {
		return;
	}
	v.prefetch.slot.upper = 0;
	v.prefetch.slot.lower = 0;
}

static void fifoTick(void) {
	for (int n = 0; n < 4; ++n) {
		struct MdVdpSlot* slot = &v.fifo.slots[n];
		if (!slotEmpty(slot) && slot->latency > 0) {
			slot->latency--;
		}
	}
}

static void fifoAdvance(void) {
	struct MdVdpSlot* slots = v.fifo.slots;
	if (v.command.pending && v.dma.mode == 2) {
		// A fill's data comes from the next slot if this one isn't a VRAM write (a late fetch).
		v.dma.data = slots[0].target == 1 ? slots[0].data : slots[1].data;
		v.dma.read = 1;
		v.dma.wait = 0;
	}
	struct MdVdpSlot first = slots[0];
	slots[0] = slots[1];
	slots[1] = slots[2];
	slots[2] = slots[3];
	slots[3] = first;
}

static bool fifoRun(void) {
	struct MdVdpSlot* slots = v.fifo.slots;
	if (fifoEmpty()) {
		return false;
	}
	if (slots[0].latency > 0) {
		return false;
	}
	if (v.dma.active && v.dma.preload > 0) {
		return false;
	}
	if (slots[0].target == 1 && v.vram.mode == 0) {
		if (slots[0].lower) {
			slots[0].lower = 0;
			vramWriteByte(slots[0].address ^ 1, (u8) slots[0].data);
			return true;
		}
		if (slots[0].upper) {
			slots[0].upper = 0;
			vramWriteByte(slots[0].address, (u8) (slots[0].data >> 8));
			fifoAdvance();
			return true;
		}
	}
	// A write to "VRAM read" does nothing but take the time of one.
	if (slots[0].target == 0 && v.vram.mode == 0) {
		if (slots[0].lower) {
			slots[0].lower = 0;
			return true;
		}
		if (slots[0].upper) {
			slots[0].upper = 0;
			fifoAdvance();
			return true;
		}
	}
	if (slots[0].target == 1 && v.vram.mode == 1) {
		vramWriteByte(slots[0].address | 1, (u8) slots[0].data);
	} else if (slots[0].target == 3) {
		cramWrite(slots[0].address >> 1, slots[0].data);
	} else if (slots[0].target == 5) {
		vsramWrite(slots[0].address >> 1, slots[0].data);
	}
	slots[0].lower = 0;
	slots[0].upper = 0;
	fifoAdvance();
	return true;
}

// Into the first empty slot; the caller has waited for one.
static void fifoWrite(unsigned target, u32 address, u16 data) {
	for (int n = 0; n < 4; ++n) {
		struct MdVdpSlot* slot = &v.fifo.slots[n];
		if (slotEmpty(slot)) {
			slot->target = (u8) target;
			slot->address = address;
			slot->data = data;
			slot->upper = 1;
			slot->lower = 1;
			slot->latency = 2;
			return;
		}
	}
}

// DMA.

// Whether the 68000's bus is taken now for a transfer from it.
static void dmaSynchronize(void) {
	if (v.command.pending && !v.dma.wait && v.dma.mode <= 1) {
		v.dma.active = 1;
		md.bus.acquired |= MD_BUS_VDPDMA;
	} else {
		v.dma.active = 0;
		md.bus.acquired &= ~(u32) MD_BUS_VDPDMA;
	}
}

static void dmaFetch(void) {
	if (v.dma.active && !v.dma.read) {
		u32 address = (v.dma.mode & 1) << 23 | v.dma.source << 1;
		v.dma.data = mdBusRead(1, 1, address & 0xffffff, 0);
		v.dma.read = 1;
	}
}

static inline void dmaNext(void) {
	v.dma.source = (v.dma.source & ~0xffffu) | ((v.dma.source + 1) & 0xffff);
	v.command.address = (v.command.address + v.command.increment) & 0x1ffff;
}

static void dmaLoad(void) {
	v.dma.read = 0;
	fifoWrite(v.command.target, v.command.address, v.dma.data);
	dmaNext();
	if (--v.dma.length == 0) {
		v.command.pending = 0;
		v.dma.wait = 1;
		v.dma.preload = 0;
		dmaSynchronize();
	}
}

static void dmaFill(void) {
	switch (v.command.target) {
	case 1:
		vramWriteByte(v.command.address ^ 1, (u8) (v.dma.data >> 8));
		break;
	case 3:
		cramWrite(v.command.address >> 1, v.dma.data);
		break;
	case 5:
		vsramWrite(v.command.address >> 1, v.dma.data);
		break;
	}
	v.state.rambusy = 1;
	dmaNext();
	if (--v.dma.length == 0) {
		v.command.pending = 0;
		v.dma.wait = 1;
		dmaSynchronize();
	}
}

// Within VRAM.
static void dmaCopy(void) {
	if (!v.dma.read) {
		v.dma.read = 1;
		v.dma.data = vramReadByte(v.dma.source ^ 1);
		v.state.rambusy = 1;
		return;
	}
	v.dma.read = 0;
	vramWriteByte(v.command.address ^ 1, (u8) v.dma.data);
	v.state.rambusy = 1;
	dmaNext();
	if (--v.dma.length == 0) {
		v.command.pending = 0;
		v.dma.wait = 1;
		dmaSynchronize();
	}
}

static bool dmaRun(void) {
	if (v.command.pending && !v.dma.wait) {
		if (v.dma.mode <= 1 && !fifoFull() && v.dma.read) {
			dmaLoad();
			return true;
		} else if (v.dma.mode == 2 && fifoEmpty() && !v.state.rambusy) {
			dmaFill();
			return true;
		} else if (v.dma.mode == 3 && !v.state.rambusy) {
			dmaCopy();
			return true;
		}
	}
	return false;
}

// A free slot: the FIFO's, or else the prefetch's.
static void slot(void) {
	v.state.rambusy = 0;
	if (!(v.state.rambusy = fifoRun())) {
		v.state.rambusy = prefetchRun();
	}
}

// The scroll layers and the window.

static void hscrollFetch(void) {
	if (!displayEnable()) {
		slot();
		return;
	}
	static const u32 mask[] = {0u, 7u, ~7u, ~0u};
	u32 address = v.layers.hscrollAddress;
	address += ((u8) vcounter() & mask[v.layers.hscrollMode]) << 1;
	v.layerA.hscroll = vramRead(address++) & 0x3ff;
	v.layerB.hscroll = vramRead(address++) & 0x3ff;
}

static void vscrollFetch(void) {
	if (v.layers.vscrollMode == 1) {
		return;
	}
	v.layerA.vscroll = vsramRead(0) & 0x3ff;
	v.layerB.vscroll = vsramRead(1) & 0x3ff;
}

static void vscrollFetchColumn(i32 index) {
	if (v.layers.vscrollMode == 0) {
		return;
	}
	if (index == -1) {
		// The left-most partial column takes the last two entries ANDed (a bug of the hardware).
		u16 value = h40() ? vsramRead(38) & vsramRead(39) : 0;
		v.layerA.vscroll = v.layerB.vscroll = value & 0x3ff;
	} else {
		u32 address = (u32) index << 1;
		v.layerA.vscroll = vsramRead(address++) & 0x3ff;
		v.layerB.vscroll = vsramRead(address++) & 0x3ff;
	}
}

static void windowBegin(void) {
	v.window.latch = v.window.io;
}

static void windowAttributesFetch(i32 attributesIndex) {
	if (attributesIndex == -1) {
		v.layerA.windowed[0] = 0;
		v.layerA.windowed[1] = 0;
		return;
	}
	i32 x = attributesIndex << 4;
	i32 y = (i32) vcounter();
	v.layerA.windowed[0] = v.layerA.windowed[1];
	v.layerA.windowed[1] = ((x < v.window.latch.hoffset) ^ v.window.latch.hdirection) || ((y < v.window.latch.voffset) ^ v.window.latch.vdirection);
	if (!v.layerA.windowed[1]) {
		return;
	}
	v.layerA.attributes.address = (h40() ? v.window.nametableAddress & ~0x400 : v.window.nametableAddress) & 0x7fff;
	v.layerA.attributes.hmask = h40() ? 63 : 31;
	v.layerA.attributes.vmask = 31;
	v.layerA.attributes.hscroll = 0;
	v.layerA.attributes.vscroll = 0;
}

static void layerBegin(struct MdLayer* layer) {
	memset(layer->pixels, 0, sizeof(layer->pixels));
}

static void layerAttributesFetch(struct MdLayer* layer) {
	layer->attributes.address = layer->nametableAddress & 0x7fff;
	layer->attributes.hmask = (u16) (32 * (1 + v.layers.nametableWidth) - 1);
	layer->attributes.vmask = (u16) (32 * (1 + v.layers.nametableHeight) - 1);
	layer->attributes.hscroll = layer->hscroll;
	layer->attributes.vscroll = layer->vscroll;
	// The prohibited height 2 is height 3 without a6.
	if (v.layers.nametableHeight == 2) {
		layer->attributes.vmask = (u16) ((32 * (1 + 3) - 1) & ~(1 << 6));
	}
	// The prohibited width 2 repeats the first row.
	if (v.layers.nametableWidth == 2) {
		layer->attributes.hmask = 31;
		layer->attributes.vmask = 0;
	}
}

static void layerMappingFetch(struct MdLayer* layer, i32 mappingIndex) {
	if (!displayEnable()) {
		slot();
		return;
	}
	u32 interlace = v.io.interlaceMode == 3;
	i32 x = mappingIndex * 16;
	u32 y = vcounter();
	if (interlace) {
		y = y << 1 | v.state.field;
	}
	x -= layer->attributes.hscroll & ~15;
	y += layer->attributes.vscroll;
	i32 tileX = x >> 3 & layer->attributes.hmask;
	u32 tileY = y >> (3 + interlace) & layer->attributes.vmask;
	u32 address = (layer->attributes.address + ((tileY * (1u + layer->attributes.hmask) + (u32) tileX) & 0xfff)) & 0x7fff;
	for (int n = 0; n < 2; ++n) {
		u16 data = vramRead(address);
		address = (address + 1) & 0x7fff;
		u32 mapped = (BITS(data, 0, 10) << (4 + interlace)) & 0x7fff;
		layer->mappings[n].hflip = BIT(data, 11);
		layer->mappings[n].palette = BITS(data, 13, 14);
		layer->mappings[n].priority = BIT(data, 15);
		u32 pixelY = y & (7 + interlace * 8);
		if (BIT(data, 12)) {
			pixelY ^= 7 + interlace * 8;
		}
		layer->mappings[n].address = (u16) ((mapped + (pixelY << 1)) & 0x7fff);
		u32 extra = (u32) layer->mappings[n].priority << 2 | layer->mappings[n].palette;
		extra |= extra << 4;
		extra |= extra << 8;
		extra |= extra << 16;
		shiftIn(&layer->extras, extra);
	}
}

// Sixteen pixels from a row's colours and extras, the first in the top four bits of each: the colour,
// with the palette if it isn't 0, and the priority in bit 7.
static inline void unpackRow(u8* out, u64 colors, u64 extras) {
#if defined(VDP_SSE2)
	const __m128i low = _mm_set1_epi8(0x0f);
	__m128i x = _mm_cvtsi64_si128((long long) __builtin_bswap64(colors));
	__m128i c = _mm_unpacklo_epi8(_mm_and_si128(_mm_srli_epi16(x, 4), low), _mm_and_si128(x, low));
	x = _mm_cvtsi64_si128((long long) __builtin_bswap64(extras));
	__m128i e = _mm_unpacklo_epi8(_mm_and_si128(_mm_srli_epi16(x, 4), low), _mm_and_si128(x, low));
	__m128i solid = _mm_andnot_si128(_mm_cmpeq_epi8(c, _mm_setzero_si128()), _mm_set1_epi8(-1));
	__m128i palette = _mm_and_si128(_mm_slli_epi16(_mm_and_si128(e, _mm_set1_epi8(3)), 4), solid);
	__m128i priority = _mm_slli_epi16(_mm_and_si128(e, _mm_set1_epi8(4)), 5);
	_mm_storeu_si128((__m128i*) out, _mm_or_si128(_mm_or_si128(c, palette), priority));
#elif defined(VDP_NEON)
	uint8x8_t x = vcreate_u8(__builtin_bswap64(colors));
	uint8x8x2_t cz = vzip_u8(vshr_n_u8(x, 4), vand_u8(x, vdup_n_u8(0x0f)));
	uint8x16_t c = vcombine_u8(cz.val[0], cz.val[1]);
	x = vcreate_u8(__builtin_bswap64(extras));
	uint8x8x2_t ez = vzip_u8(vshr_n_u8(x, 4), vand_u8(x, vdup_n_u8(0x0f)));
	uint8x16_t e = vcombine_u8(ez.val[0], ez.val[1]);
	uint8x16_t palette = vandq_u8(vshlq_n_u8(vandq_u8(e, vdupq_n_u8(3)), 4), vtstq_u8(c, c));
	uint8x16_t priority = vshlq_n_u8(vandq_u8(e, vdupq_n_u8(4)), 5);
	vst1q_u8(out, vorrq_u8(vorrq_u8(c, palette), priority));
#else
	for (i32 index = 15; index >= 0; --index) {
		u32 color = (u32) (colors >> index * 4) & 15;
		u32 extra = (u32) (extras >> index * 4) & 15;
		if (color) {
			color |= (extra & 3) << 4;
		}
		*out++ = (u8) (color | (extra & 4) << 5);
	}
#endif
}

static void layerPatternFetch(struct MdLayer* layer, u32 patternIndex) {
	if (!displayEnable()) {
		slot();
		return;
	}
	u32 address = layer->mappings[patternIndex & 1].address;
	u16 hi = vramRead(layer->generatorAddress | address);
	address = (address + 1) & 0x7fff;
	u16 lo = vramRead(layer->generatorAddress | address);
	u32 data = (u32) hi << 16 | lo;
	if (layer->mappings[patternIndex & 1].hflip) {
		data = hflip(data);
	}
	shiftIn(&layer->colors, data);
	if (patternIndex & 1) {
		u32 pixelCount = (patternIndex >> 1) << 4;
		u32 fine = layer->attributes.hscroll & 15;
		if (!(layer->windowed[0] && !layer->windowed[1] && (layer->hscroll & 15))) {
			// The sixteen pixels are the 64 bits from the fine scroll up.
			u64 colors = fine ? layer->colors.lo >> fine * 4 | layer->colors.hi << (64 - fine * 4) : layer->colors.lo;
			u64 extras = fine ? layer->extras.lo >> fine * 4 | layer->extras.hi << (64 - fine * 4) : layer->extras.lo;
			unpackRow(&layer->pixels[pixelCount], colors, extras);
			return;
		}
		for (i32 index = 15; index >= 0; --index) {
			u32 shift = ((u32) index + (layer->attributes.hscroll & 15)) * 4;
			if (layer->windowed[0] && !layer->windowed[1] && (layer->hscroll & 15)) {
				// The left edge of a window with a fine scroll repeats the next column (a bug of the hardware).
				if (15 - index < (layer->hscroll & 15)) {
					shift += 64;
				}
			}
			shift &= 0xff;
			u32 color = shiftOut(&layer->colors, shift);
			u32 extra = shiftOut(&layer->extras, shift);
			if (color) {
				color |= (extra & 3) << 4;
			}
			layer->pixels[pixelCount++] = (u8) (color | (extra & 4) << 5);
		}
	}
}

// Sprites.

static inline u32 lineObjectLimit(void) {
	return v.latch.displayWidth ? 20 : 16;
}

static inline u32 frameObjectLimit(void) {
	return v.latch.displayWidth ? 80 : 64;
}

// The line a sprite is compared with: the counter as nine signed bits.
static inline i32 spriteY(u32 interlace) {
	i32 y = 129 + ((i32) (vcounter() << 23) >> 23);
	if (interlace) {
		y = y << 1 | v.state.field;
	}
	return y;
}

static void spriteBegin(void) {
	for (int n = 0; n < 21; ++n) {
		v.sprite.mappings[n].valid = 0;
	}
	v.sprite.mappingCount = 0;
}

static void spriteEnd(void) {
	for (int n = 0; n < 512; ++n) {
		v.sprite.pixels[n] &= 0x80;
	}
	v.sprite.visibleLink = 0;
	v.sprite.visibleCount = 0;
	v.sprite.visibleStop = 0;
	v.sprite.patternIndex = 0;
	v.sprite.patternSlice = 0;
	v.sprite.patternCount = 0;
	v.sprite.maskActive = 0;
}

static void spriteMappingFetch(void) {
	if (!displayEnable()) {
		slot();
		return;
	}
	if (v.sprite.test.disablePhase2) {
		return;
	}
	// The fetches wait while fewer sprites than the limit are on the line.
	if (v.sprite.visibleCount++ < lineObjectLimit()) {
		return;
	}
	u32 interlace = v.io.interlaceMode == 3;
	i32 y = spriteY(interlace);
	u32 id = v.sprite.visible[v.sprite.mappingCount];
	i32 height = (1 + v.sprite.cache[id].height) << (3 + interlace);
	u32 baseAddress = v.sprite.nametableAddress;
	if (h40()) {
		baseAddress &= ~0x1ffu;
	}
	u32 mapping = v.sprite.mappingCount++;
	u32 address = baseAddress + id * 4 + 2;
	u16 d2 = vramRead(address++);
	u16 d3 = vramRead(address++);
	v.sprite.mappings[mapping].valid = 1;
	v.sprite.mappings[mapping].width = v.sprite.cache[id].width;
	v.sprite.mappings[mapping].height = v.sprite.cache[id].height;
	u32 mapped = (BITS(d2, 0, 10) << (4 + interlace)) & 0x7fff;
	v.sprite.mappings[mapping].hflip = BIT(d2, 11);
	v.sprite.mappings[mapping].palette = BITS(d2, 13, 14);
	v.sprite.mappings[mapping].priority = BIT(d2, 15);
	v.sprite.mappings[mapping].x = d3 & 0x1ff;
	y = y - (v.sprite.cache[id].y & (interlace ? 1023 : 511));
	if (BIT(d2, 12)) {
		y = (height - 1) - y;
	}
	y &= 31;  // only five bits are looked at here
	mapped = (mapped + ((u32) (y >> (3 + interlace)) << (4 + interlace))) & 0x7fff;
	mapped = (mapped + (((u32) y & (7 + interlace * 8)) << 1)) & 0x7fff;
	v.sprite.mappings[mapping].address = (u16) mapped;
}

static void spritePatternFetch(void) {
	if (!displayEnable()) {
		slot();
		return;
	}
	if (v.sprite.test.disablePhase3) {
		v.sprite.mappings[v.sprite.patternIndex].valid = 0;
	}
	u32 interlace = v.io.interlaceMode == 3;
	if (v.sprite.mappings[v.sprite.patternIndex].valid) {
		__typeof__(v.sprite.mappings[0])* object = &v.sprite.mappings[v.sprite.patternIndex];
		u32 width = (1u + object->width) << 3;
		u32 height = (1u + object->height) << (3 + interlace);
		if (!v.sprite.maskActive) {
			if (v.sprite.maskCheck && !object->x) {
				v.sprite.maskActive = 1;
			} else {
				u32 x = v.sprite.patternSlice * 8u;
				if (object->hflip) {
					x = (width - 1) - x;
				}
				u32 tileX = x >> 3;
				u32 tileNumber = tileX * (height >> (3 + interlace));
				u32 tileAddress = (object->address + (tileNumber << (4 + interlace))) & 0x7fff;
				u16 hi = vramRead(v.sprite.generatorAddress | tileAddress);
				tileAddress = (tileAddress + 1) & 0x7fff;
				u16 lo = vramRead(v.sprite.generatorAddress | tileAddress);
				u32 data = (u32) hi << 16 | lo;
				if (object->hflip) {
					data = hflip(data);
				}
				for (u32 index = 0; index < 8; ++index) {
					u32 at = (object->x + v.sprite.patternSlice * 8u + index - 128) & 0x1ff;
					u32 color = data >> 28;
					data <<= 4;
					if (v.sprite.pixels[at] & 0xf) {
						if (color) {
							v.sprite.collision = 1;
						}
					} else {
						// A transparent pixel is written too (its palette shows in shadow/highlight).
						color |= (u32) object->palette << 4;
						v.sprite.pixels[at] = (u8) (color | object->priority << 7);
						spriteDrawnFirst = 0, spriteDrawnEnd = 512;
					}
				}
				if (object->x) {
					v.sprite.maskCheck = 1;
				}
			}
		}
		if (++v.sprite.patternSlice >= 1 + object->width) {
			v.sprite.patternSlice = 0;
			v.sprite.patternIndex++;
		}
	} else {
		v.sprite.maskCheck = 0;
	}
}

static void spriteScan(void) {
	if (!displayEnable()) {
		return;
	}
	u32 interlace = v.io.interlaceMode == 3;
	i32 y = spriteY(interlace);
	if (v.sprite.test.disablePhase1) {
		v.sprite.visibleStop = 1;
	}
	for (int index = 0; index < 2; ++index) {
		if (v.sprite.visibleStop) {
			break;
		}
		u32 id = v.sprite.visibleLink;
		v.sprite.visibleLink = v.sprite.cache[id].link;
		if (!v.sprite.visibleLink || v.sprite.visibleLink >= frameObjectLimit()) {
			v.sprite.visibleStop = 1;
		}
		i32 objectY = v.sprite.cache[id].y & (interlace ? 1023 : 511);
		i32 height = (1 + v.sprite.cache[id].height) << (3 + interlace);
		if (y < objectY) {
			continue;
		}
		if (y >= objectY + height) {
			continue;
		}
		v.sprite.visible[v.sprite.visibleCount++] = (u8) id;
		if (v.sprite.visibleCount >= lineObjectLimit()) {
			v.sprite.visibleStop = 1;
		}
	}
}

// The picture.

static inline void dacOutput(bool wide, u32 color) {
	u32* out = &md.canvas[v.dac.active];
	out[0] = color;
	out[1] = color;
	out[2] = color;
	out[3] = color;
	if (wide) {
		v.dac.active += 4;
		return;
	}
	out[4] = color;
	v.dac.active += 5;
}

static inline struct MdPixel pixelOf(u8 p) {
	return (struct MdPixel) {(u8) (p & 0x3f), (u8) (p >> 7), 0};
}

static inline bool pixelSolid(const struct MdPixel* p) {
	return p->color & 0xf;
}

static inline bool pixelAbove(const struct MdPixel* p) {
	return p->priority == 1 && pixelSolid(p);
}

// Sixteen pixels at a time (dacColumn, composeColumn, composeShadow): bytes, a mask being 0xff or 0.
#if defined(VDP_SSE2)
typedef __m128i V;
#define LOAD(p) _mm_loadu_si128((const __m128i*) (p))
#define AND(p, q) _mm_and_si128(p, q)
#define OR(p, q) _mm_or_si128(p, q)
#define ANDNOT(p, q) _mm_andnot_si128(q, p)  // p and not q
#define SOLID(p) _mm_xor_si128(_mm_cmpeq_epi8(_mm_and_si128(p, _mm_set1_epi8(0x0f)), _mm_setzero_si128()), _mm_set1_epi8(-1))
#define HIGH(p) _mm_cmplt_epi8(p, _mm_setzero_si128())
#define SET(n) _mm_set1_epi8((char) (n))
#define EQUAL(p, q) _mm_cmpeq_epi8(p, q)
#define ADD(p, q) _mm_add_epi8(p, q)
#define STORE(p, q) _mm_storeu_si128((__m128i*) (p), q)
#elif defined(VDP_NEON)
typedef uint8x16_t V;
#define LOAD(p) vld1q_u8(p)
#define AND(p, q) vandq_u8(p, q)
#define OR(p, q) vorrq_u8(p, q)
#define ANDNOT(p, q) vbicq_u8(p, q)
#define SOLID(p) vtstq_u8(p, vdupq_n_u8(0x0f))
#define HIGH(p) vtstq_u8(p, vdupq_n_u8(0x80))
#define SET(n) vdupq_n_u8((u8) (n))
#define EQUAL(p, q) vceqq_u8(p, q)
#define ADD(p, q) vaddq_u8(p, q)
#define STORE(p, q) vst1q_u8(p, q)
#endif

// A column's sixteen pixels as dacPixel draws them when neither shadow and highlight nor a test mode is on:
// which of the two layers, the sprites and the backdrop shows in each, then its colour.
static inline void dacColumn(bool wide, u32 x) {
	u8 index[16], backdrop[16];
#if defined(VDP_SSE2) || defined(VDP_NEON)
	V a = LOAD(&v.layerA.pixels[16 + x]), b = LOAD(&v.layerB.pixels[16 + x]), s = LOAD(&v.sprite.pixels[x]);
	V aSolid = SOLID(a), bSolid = SOLID(b), sSolid = SOLID(s);
	V aAbove = AND(aSolid, HIGH(a)), bAbove = AND(bSolid, HIGH(b)), sAbove = AND(sSolid, HIGH(s));
	V useA = OR(aAbove, ANDNOT(aSolid, bAbove));
	V useB = ANDNOT(bSolid, useA);
	V useS = OR(sAbove, ANDNOT(ANDNOT(sSolid, bAbove), aAbove));
	V shown = OR(AND(s, useS), ANDNOT(OR(AND(a, useA), AND(b, useB)), useS));
	V none = ANDNOT(ANDNOT(ANDNOT(SET(-1), useS), useA), useB);
	STORE(index, OR(ANDNOT(AND(shown, SET(0x3f)), none), AND(SET(v.io.backgroundColor & 0x3f), none)));
	STORE(backdrop, AND(none, SET(1)));
#else
	struct MdPixel g = {v.io.backgroundColor, 0, 1};
	for (u32 n = 0; n < 16; ++n) {
		struct MdPixel pa = pixelOf(v.layerA.pixels[16 + x + n]), pb = pixelOf(v.layerB.pixels[16 + x + n]);
		struct MdPixel ps = pixelOf(v.sprite.pixels[x + n]);
		const struct MdPixel* a = &pa;
		const struct MdPixel* b = &pb;
		const struct MdPixel* s = &ps;
		const struct MdPixel* bg = pixelAbove(a) || (pixelSolid(a) && !pixelAbove(b)) ? a : pixelSolid(b) ? b : &g;
		const struct MdPixel* fg = pixelAbove(s) || (pixelSolid(s) && !pixelAbove(b) && !pixelAbove(a)) ? s : bg;
		index[n] = fg->color & 0x3f;
		backdrop[n] = fg->backdrop;
	}
#endif
	u32* out = &md.canvas[v.dac.active];
	for (u32 n = 0; n < 16; ++n) {
		u32 color = (u32) backdrop[n] << 11 | 1 << 9 | cramColor(index[n]);
#if defined(VDP_SSE2)
		_mm_storeu_si128((__m128i*) out, _mm_set1_epi32((int) color));
#elif defined(VDP_NEON)
		vst1q_u32(out, vdupq_n_u32(color));
#else
		out[0] = color;
		out[1] = color;
		out[2] = color;
		out[3] = color;
#endif
		if (wide) {
			out += 4;
		} else {
			out[4] = color;
			out += 5;
		}
	}
	v.dac.active += wide ? 64 : 80;
}

// A System C2's dot: the VDP's pixel, which its board has the colour for (c2Pens: the layers' and the sprites'
// 64 apart).
static inline u16 c2Dot(u8 a8, u8 b8, u8 s8, u8 background, bool shadowHighlight, const u16* pens) {
	struct MdPixel const g = {background, 0, 1}, a = pixelOf(a8), b = pixelOf(b8), s = pixelOf(s8);
	const struct MdPixel* bg = pixelAbove(&a) || (pixelSolid(&a) && !pixelAbove(&b)) ? &a : pixelSolid(&b) ? &b : &g;
	bool sprite = pixelAbove(&s) || (pixelSolid(&s) && !pixelAbove(&b) && !pixelAbove(&a));
	u32 mode = 1;  // 0 shadow, 1 normal, 2 highlight
	if (shadowHighlight) {
		mode = a.priority || b.priority;
		if (sprite && (s.color == 0x3e || s.color == 0x3f)) {
			mode = s.color == 0x3e ? mode + 1 : 0;
			sprite = false;
		} else if (sprite) {
			mode = (s.color & 0xf) == 0xe ? 1 : mode | s.priority;
		}
	}
	u16 const color = pens[sprite ? 64 | (s.color & 63) : bg->color & 63];
	// (half, or half and half the way up)
	return mode == 1 ? color : (u16) (0x8000 | (color >> 1 & 0x3def) | (mode ? 0x4210 : 0));
}

static inline void dacPixel(bool wide, bool draw, u32 x) {
	if (mdC2) {
		const u16* const pens = c2PensNow();
		dacOutput(wide, draw ? c2Dot(v.layerA.pixels[16 + x], v.layerB.pixels[16 + x], v.sprite.pixels[x], v.io.backgroundColor, v.io.shadowHighlightEnable, pens)
		                     : pens[v.io.backgroundColor & 63]);
		return;
	}
	if (!draw) {
		dacOutput(wide, 5 << 9 | cramColor(v.io.backgroundColor));
		return;
	}
	struct MdPixel g = {v.io.backgroundColor, 0, 1};
	struct MdPixel a = pixelOf(v.layerA.pixels[16 + x]);
	struct MdPixel b = pixelOf(v.layerB.pixels[16 + x]);
	struct MdPixel s = pixelOf(v.sprite.pixels[x]);
	if (v.dac.test.disableLayers == 1) {
		if (v.dac.test.forceLayer == 1) {
			g = s;
		}
		if (v.dac.test.forceLayer == 2) {
			g = a;
		}
		if (v.dac.test.forceLayer == 3) {
			g = b;
		}
		a = (struct MdPixel) {0};
		b = (struct MdPixel) {0};
		s = (struct MdPixel) {0};
	}
	const struct MdPixel* bg = pixelAbove(&a) || (pixelSolid(&a) && !pixelAbove(&b)) ? &a : pixelSolid(&b) ? &b : &g;
	const struct MdPixel* fg = pixelAbove(&s) || (pixelSolid(&s) && !pixelAbove(&b) && !pixelAbove(&a)) ? &s : bg;
	struct MdPixel pixel = *fg;
	u32 mode = 1;  // 0 shadow, 1 normal, 2 highlight
	if (v.io.shadowHighlightEnable) {
		mode = a.priority || b.priority;
		if (fg == &s) {
			switch (s.color) {
			case 0x0e:
			case 0x1e:
			case 0x2e:
				mode = 1;
				break;
			case 0x3e:
				mode += 1;
				pixel = *bg;
				break;
			case 0x3f:
				mode = 0;
				pixel = *bg;
				break;
			default:
				mode |= s.priority;
				break;
			}
		}
	}
	if (v.dac.test.disableLayers == 0) {
		if (v.dac.test.forceLayer == 1) {
			if (pixel.backdrop) {
				pixel = s;
			}
			pixel.color &= s.color;
		}
		if (v.dac.test.forceLayer == 2) {
			if (pixel.backdrop) {
				pixel = a;
			}
			pixel.color &= a.color;
		}
		if (v.dac.test.forceLayer == 3) {
			if (pixel.backdrop) {
				pixel = b;
			}
			pixel.color &= b.color;
		}
	}
	dacOutput(wide, (u32) pixel.backdrop << 11 | mode << 9 | cramColor(pixel.color));
}

// Where a horizontal position is on the line being drawn, or -1.
static inline i32 pixelIndex(u32 hpos) {
	if (h40()) {
		if (hpos < 0x00d || hpos > 0x167) {
			return -1;
		}
		return (i32) (hpos - 0x00d) * 4;
	}
	if (hpos < 0x00b || hpos > 0x125) {
		return -1;
	}
	return (i32) (hpos - 0x00b) * 5;
}

static void fillBorder(u32 size, u32 narrowPosition, u32 widePosition) {
	if (v.dac.pixels < 0) {
		return;
	}
	i32 index = pixelIndex(h40() ? widePosition : narrowPosition);
	u32 px = mdC2 ? c2PensNow()[v.io.backgroundColor & 63] : 5 << 9 | cramColor(v.io.backgroundColor);
	u32* const row = &md.canvas[v.dac.pixels + index];
	for (u32 n = 0, count = size * (h40() ? 4u : 5u); n < count; ++n) {
		row[n] = px;
	}
}

// A write to the palette shows as a dot.
static void dacDot(u32 hpos, u32 color) {
	if (v.dac.pixels < 0 || mdC2) {
		return;
	}
	i32 index = pixelIndex(hpos & 0x1ff);
	if (index < 0) {
		return;
	}
	u32 px = 5 << 9 | (color & 0x1ff);
	u32* out = &md.canvas[v.dac.pixels + index];
	if (arq_genMode != MODE_EXACT && mdSkipPicture) {
		return;
	}
	if (arq_genMode != MODE_EXACT && !md.mega32X) {
		// (After the line it is on, which the thread draws; or here, as a line is, so that the picture's
		// row made with the line is made again.)
		struct MdLine* l = mdLineNext(true);
		l->dot = 1, l->out = out, l->color = (u16) color, l->h40 = h40();
		mdLineSubmit(l);
		return;
	}
	out[0] = px;
	out[1] = px;
	out[2] = px;
	out[3] = px;
	if (h40()) {
		return;
	}
	out[4] = px;
}

// The line of the canvas this line of the frame is drawn on (-1: none), with its side margins filled.
static i32 linePixels(void) {
	u32 y = vcounter();
	if (!pal() && y >= 0x0e8 && y < 0x1f5) {
		return -1;
	}
	if (pal() && v.latch.overscan && y >= 0x108 && y < 0x1e2) {
		return -1;
	}
	if (pal() && !v.latch.overscan && y >= 0x100 && y < 0x1da) {
		return -1;
	}
	// The counter's jump over the vertical sync.
	if (!pal() && y >= 0x0e8) {
		y = (y - (0x1f5 - 0x0e8)) & 0x1ff;
	}
	if (pal() && y >= 0x108) {
		y = (y - (0x1e2 - 0x108)) & 0x1ff;
	}
	// The top border.
	if (!pal()) {
		y = (y + 11) & 0x1ff;
	}
	if (pal()) {
		y = (y + 38 - 8 * v.latch.overscan) & 0x1ff;
	}
	y = y % visibleHeight();
	u32 yScale = v.latch.interlace ? 2 : 1;
	u32* output = md.canvas + y * yScale * MD_SCREEN_WIDTH;
	if (v.latch.interlace) {
		output += v.state.field * MD_SCREEN_WIDTH;
	}
	const u32 extra = 40;  // the border ares leaves for the LaserActive
	if (h40()) {
		// The 320-wide line is a little shorter, so its sides are blank.
		for (u32 n = 0; n < 13 + extra; ++n) {
			output[n] = 5 << 9;
		}
		for (u32 n = 0; n < 14 + extra; ++n) {
			output[MD_SCREEN_WIDTH - 14 - extra + n] = 5 << 9;
		}
		return (i32) (output - md.canvas) + 13 + (i32) extra;
	}
	for (u32 n = 0; n < extra; ++n) {
		output[n] = 5 << 9;
	}
	for (u32 n = 0; n < extra; ++n) {
		output[MD_SCREEN_WIDTH - extra + n] = 5 << 9;
	}
	return (i32) (output - md.canvas) + (i32) extra;
}

static void updateScreenParams(void) {
	if (!pal() && v28()) {
		v.state.topline = 0x1e5, v.state.bottomline = 0x0ea;
	}
	if (!pal() && v30()) {
		v.state.topline = 0x000, v.state.bottomline = 0x1ff;
	}
	if (pal() && v28()) {
		v.state.topline = 0x1ca, v.state.bottomline = 0x102;
	}
	if (pal() && v30()) {
		v.state.topline = 0x1d2, v.state.bottomline = 0x10a;
	}
}

// The counters.

static void vblankSet(bool line) {
	v.irq.vblank.transitioned |= v.state.vblank ^ line;
	if (v.state.vblank > line) {
		v.state.topline = (u16) vcounter();
	}
	v.state.vblank = line;
}

static void vblankcheck(void) {
	if (v28()) {
		if (vcounter() == 0x0e0) {
			vblankSet(1);
		}
		if (vcounter() == 0x1ff) {
			vblankSet(0);
		}
	}
	if (v30()) {
		if (vcounter() == 0x0f0) {
			vblankSet(1);
		}
		if (vcounter() == 0x1ff) {
			vblankSet(0);
		}
	}
}

static void vtick(void) {
	if (v.state.vblank) {
		v.irq.hblank.counter = v.irq.hblank.frequency;
	} else if (v.irq.hblank.counter-- == 0) {
		v.irq.hblank.counter = v.irq.hblank.frequency;
		v.irq.hblank.pending = 1;
		v.irq.delay = h40() ? 3 : 2;  // 4-6 pixels (about six 68000 cycles)
	}
	if (vcounter() == v.state.bottomline) {
		v.state.vcounter = v.state.topline;
	} else {
		v.state.vcounter = (v.state.vcounter + 1) & 0x1ff;
	}
	vblankcheck();
}

static void hblankSet(bool line) {
	v.state.hblank = line;
	mdCartHblank(line);
}

static void vedge(void) {
	md.apu.intLine = 0;
	if (!v.irq.vblank.transitioned) {
		return;
	}
	v.irq.vblank.transitioned = 0;
	if (v.state.vblank == 0) {
		mdCartVblank(0);
	} else {
		mdCartVblank(1);
		md.apu.intLine = 1;
		if (mdC2) {
			mdCpuRaise(MD_IRQ_INT);  // (its board has the Z80's interrupt line at the 68000's level 6)
		}
		v.irq.vblank.pending = 1;
		v.irq.delay = h40() ? 3 : 2;
	}
}

static u16 liveCounters(void);

// A light gun's TH pulse as the beam passes where it points (with the light's lag): the external
// interrupt if the port asks for it, and the counters latched if they are set to be.
static u32 gunH(int x, bool wide) {
	int steps = wide ? 210 : 171, before = wide ? 0xb6 : 0x94;
	int index = ((x >> 1) + md.gunLagH) % steps;
	index += index < 0 ? steps : 0;
	return (u32) (index < before ? index : (wide ? 0xe4 : 0xe9) + index - before);
}

static void gunTick(bool wide) {
	for (int port = 0; port < 2; ++port) {
		u8 device = md.ports[port].device;
		int gun = device == MD_PAD_MENACER ? port : device == MD_PAD_JUSTIFIER ? port + 2 * md.justifierGun : -1;
		if (gun < 0 || !md.gunOn[gun] || vcounter() != (u32) (md.gunY[gun] + md.gunLagV) || hcounter() != gunH(md.gunX[gun], wide)) {
			continue;
		}
		if (md.ports[port].control & 0x80) {
			v.irq.external.pending = 1;
		}
		if (v.io.counterLatch) {
			v.state.counterLatchValue = liveCounters();
		}
	}
}

static inline void htick(bool wide) {
	v.state.hcounter++;
	if (wide) {
		if (hcounter() == 0x00) {
			vedge();
		} else if (hcounter() == 0x05) {
			hblankSet(0);
		} else if (hcounter() == 0xa5) {
			vtick();
		} else if (hcounter() == 0xb3) {
			hblankSet(1);
		} else if (hcounter() == 0xb6) {
			v.state.hcounter = 0xe4;
		}
	} else {
		if (hcounter() == 0x00) {
			vedge();
		} else if (hcounter() == 0x05) {
			hblankSet(0);
		} else if (hcounter() == 0x85) {
			vtick();
		} else if (hcounter() == 0x93) {
			hblankSet(1);
		} else if (hcounter() == 0x94) {
			v.state.hcounter = 0xe9;
		}
	}
	if (mdGun(md.ports[0].device) || mdGun(md.ports[1].device)) {
		gunTick(wide);
	}
	irqPoll();
}

// A slot is two pixels: DMA, then its clocks (after which the 68000 may have to run), then the rest.

static inline void slotClocks(bool wide) {
	// The external clock mixes two rates over the sync: 15 dots at MCLK/5 then 2 at MCLK/4.
	static const u8 EDCLK[17] = {5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 4, 4};
	u32 clocks;
	if ((wide && v.latch.clockSelect && hcounter() >= 0xe6 && hcounter() <= 0xf6) ||
	    (!wide && v.latch.clockSelect && hcounter() >= 0xec && hcounter() <= 0xfc)) {
		clocks = 0;
		for (int n = 0; n < 4; ++n) {
			clocks += EDCLK[v.state.edclkPos];
			v.state.edclkPos = (v.state.edclkPos + 1) % 17;
		}
	} else {
		clocks = wide ? 16 : 20;
	}
	md.vdpThread.clock += md.vdpThread.scalar * clocks;
}

static inline void tickBegin(bool wide) {
	// DMA comes first: the FIFO and the prefetch have the RAM before it.
	dmaRun();
	slotClocks(wide);
}

// Whether the slots go by with nothing under way (no DMA, an empty FIFO, no CRAM dot): then a slot is only its clocks, the counter and the line's events. Found at the end of each slot
// that isn't, and forgotten whenever anything outside reaches the VDP (mdVdpSync). Not in a state.
static bool settled;

// How many of the slots after this quiet one can go by with only their clocks and the counter: none that
// ticks a line event, none in the sync's external clock, none past where the run stops, and none while
// an interrupt is delayed or a light gun is plugged in. Not in a state: none are left when the VDP stops.
static u32 plain;

static inline u32 plainSlots(bool wide) {
	if (v.irq.delay || mdGun(md.ports[0].device) || mdGun(md.ports[1].device) || md.vdpUntil < md.vdpThread.clock) {
		return 0;
	}
	// (A delay that has just run out raises its interrupt at the next slot.)
	u32 raised = md.cpu.state.interruptPending;
	if ((raised >> MD_IRQ_EXTERNAL & 1) != (v.irq.external.enable && v.irq.external.pending)
	    || (raised >> MD_IRQ_HBLANK & 1) != (v.irq.hblank.enable && v.irq.hblank.pending)
	    || (raised >> MD_IRQ_VBLANK & 1) != (v.irq.vblank.enable && v.irq.vblank.pending)) {
		return 0;
	}
	// The events htick finds once the counter has moved on to them (after 0xff comes 0x100, the next 0).
	static const u16 events[2][5] = {{0x05, 0x85, 0x93, 0x94, 0x100}, {0x05, 0xa5, 0xb3, 0xb6, 0x100}};
	u32 h = hcounter(), next = 0x100;
	for (int n = 0; n < 5; ++n) {
		if (events[wide][n] > h) {
			next = events[wide][n];
			break;
		}
	}
	u32 count = next - h - 1;
	if (v.latch.clockSelect) {
		u32 from = wide ? 0xe6 : 0xec, to = wide ? 0xf6 : 0xfc;
		if (h <= to) {
			count = h >= from ? 0 : count < from - h ? count : from - h;
		}
	}
	u64 step = md.vdpThread.scalar * (wide ? 16 : 20);
	u64 room = md.vdpUntil - md.vdpThread.clock;
	return room < step * count ? (u32) (room / step) : count;
}

static inline void quietEnd(bool wide, bool refresh) {
	htick(wide);
	v.latch.displayEnable = v.io.displayEnable;
	v.vram.refreshing = refresh;
	v.state.rambusy = 1;
	plain = plainSlots(wide);
}

static inline void tickEnd(bool wide, bool refresh) {
	htick(wide);

	if (v.cram.bus.active) {
		dacDot(hcounter() * 2 + 1, v.cram.bus.data);
		// With the display off, back-to-back writes draw one long dot.
		if (displayEnable() || slotEmpty(&v.fifo.slots[0]) || v.fifo.slots[0].target != 3) {
			v.cram.bus.active = 0;
		} else {
			if (v.fifo.slots[0].latency > 1 || v.vram.refreshing) {
				v.cram.bus.data = cramColor(v.io.backgroundColor);
			}
			dacDot(hcounter() * 2 + 2, v.cram.bus.data);
		}
	}

	if (v.latch.displayEnable > v.io.displayEnable || fifoEmpty()) {
		v.latch.displayEnable = v.io.displayEnable;
	}

	if (refresh) {
		v.vram.refreshing = 1;
		// A DMA load starting on a refresh slot is aligned to it.
		if (v.dma.active && v.dma.preload > 0) {
			v.dma.preload = h40() ? 6 : 4;
		}
	} else {
		fifoTick();
		// With the display blanked a DMA load can fetch in every slot but a refresh and the one after.
		if (v.dma.active && !v.vram.refreshing) {
			dmaFetch();
		}
		v.vram.refreshing = 0;
		if (v.dma.active && v.dma.preload > 0) {
			v.dma.preload--;
		}
	}

	v.state.rambusy = 1;
	settled = !v.command.pending && !v.dma.active && !v.cram.bus.active && fifoEmpty();
}

static void frame(void) {
	mdRenderFence();
	// (No more than four frames wait to be returned: past that, one that never would be, as when something
	// keeps the 68000 from finishing a frame, is drawn over instead of kept.)
	bool keep = md.pending < 4;
	if (md.pending && keep) {
		// The frame before hasn't been returned yet: kept aside, since its buffer is drawn on next.
		if (md.heldAt == md.heldCount) {
			md.heldAt = md.heldCount = 0;
		}
		if (md.heldCount == md.heldCapacity) {
			md.held = realloc(md.held, sizeof(u32*) * ++md.heldCapacity);
			md.held[md.heldCount] = malloc(sizeof(u32) * MD_SCREEN_WIDTH * md.rows);
		}
		memcpy(md.held[md.heldCount++], md.picture, sizeof(u32) * MD_SCREEN_WIDTH * md.rows);
	}
	u32* swapped = md.canvas;
	md.canvas = md.picture;
	md.picture = swapped;
	md.pending += keep;
	// ares's screen clears a picture once it has been shown, so a frame is drawn on a blank one. (Fast
	// draws over the last picture but one: each row shown is drawn again unless the screen's size changes.)
	if (arq_genMode == MODE_EXACT) {
		memset(md.canvas, 0, sizeof(u32) * MD_SCREEN_WIDTH * md.rows);
	}
	if (md.cart.board == MD_BOARD_SVP) {
		mdSvpSync();
		mdSvpUntil = 0;
	}
	// As ares's scheduler does when it leaves for a frame: every clock back by the one furthest behind.
	u64 reduce = md.cpuThread.clock;
	for (u32 n = 0; n < md.threadCount; ++n) {
		if (md.threads[n] && md.threads[n]->clock - n < reduce) {
			reduce = md.threads[n]->clock - n;
		}
	}
	for (u32 n = 0; n < md.threadCount; ++n) {
		if (md.threads[n]) {
			md.threads[n]->clock -= reduce;
		}
	}
	md.vdpDue -= reduce;
	md.vdpUntil -= reduce;
	lineDmaBusy = lineDmaBusy > reduce ? lineDmaBusy - reduce : 0;
	for (int n = 0; n < 4; ++n) {
		lineFifo[n] = lineFifo[n] > reduce ? lineFifo[n] - reduce : 0;
	}
	mdClocksReduced(reduce);
	md.drawnFirst = ~0u, md.drawnLast = 0;
}

// The clock before which the VDP, left behind the 68000, does nothing that anything else could see, or 0
// if it can't be left behind now. It mustn't be raising or lowering an interrupt, nor have anything under
// way that the 68000 or the Z80 could be waiting on (a DMA, the FIFO, a read's prefetch, a hold of the
// bus), nor be on the line that ends a frame. Then it is quiet until a slot that ticks a line event (the
// Z80's interrupt at hcounter 0, the horizontal interrupt's count): each slot before that is 16 clocks
// or more, the one under way included.
static u64 quietUntil(void) {
	if (!(md.vdpLazy || (arq_genMode == MODE_FAST && md.megaCD && !md.mega32X)) || v.command.pending || v.dma.active || !fifoEmpty() || !slotFull(&v.prefetch.slot) || md.bus.acquired
	    || vcounter() == v.state.bottomline || v.irq.delay) {
		return 0;
	}
	u32 raised = md.cpu.state.interruptPending;
	if ((raised >> MD_IRQ_EXTERNAL & 1) != (v.irq.external.enable && v.irq.external.pending)
	    || (raised >> MD_IRQ_HBLANK & 1) != (v.irq.hblank.enable && v.irq.hblank.pending)
	    || (raised >> MD_IRQ_VBLANK & 1) != (v.irq.vblank.enable && v.irq.vblank.pending)) {
		return 0;
	}
	// htick's count: up to the count (0xa5 or 0x85), on to the jump (0xb6 to 0xe4, or 0x94 to 0xe9), up to 0
	u32 count = v.latch.displayWidth ? 0xa5 : 0x85, jump = v.latch.displayWidth ? 0xb6 : 0x94;
	u32 resume = v.latch.displayWidth ? 0xe4 : 0xe9, h = hcounter(), slots = 0;
	if (h < count) {
		slots = count - 1 - h;
	} else if (h < jump) {
		slots = jump - h + 0xff - resume;
	} else if (h >= resume) {
		slots = 0xff - h;
	}
	return slots ? md.vdpThread.clock + md.vdpThread.scalar * 16 * slots : 0;
}

// A column's sixteen pixels, from what its slots fetched.
static void columnPixels(bool wide, u32 block) {
	if (v.dac.pixels < 0) {
		return;
	}
	if (!v.den || v.top) {
		for (u32 pixel = 0; pixel < 16; ++pixel) {
			dacPixel(wide, false, block * 16 + pixel);
		}
	} else if (!mdC2 && !v.io.shadowHighlightEnable && !v.dac.test.disableLayers && !v.dac.test.forceLayer) {
		dacColumn(wide, block * 16);
	} else {
		for (u32 pixel = 0; pixel < 16; ++pixel) {
			dacPixel(wide, true, block * 16 + pixel);
		}
	}
}

// Fast: a line's layers and sprites drawn at once as it starts, from what the VDP holds then: what the
// slots would have fetched with nothing changing during the line (and the line before, for the sprites).
// What the slots draw over it (a CRAM write's dot) is drawn after. The scroll and window values are still
// latched in their own slots in the line before. The line is kept as an MdLine, which mdDrawLine draws from
// the VDP's memories or a thread's copies of them.

static inline u16 lineVram(const struct MdLine* l, const u16* vram, u32 address) {
	address &= 0xffff;
	if (!l->vramMode) {
		return vram[address & 0x7fff];
	}
	u16 word = vram[vramOffset(address)];
	u8 data = (u8) (address & 1 ? word >> 8 : word);
	return (u16) (data << 8 | data);
}

static inline u16 lineVsram(const u16* vsram, u32 address) {
	address &= 63;
	return vsram[address >= 40 ? 0 : address];
}

// A layer's pixels for the line, from 16 on, as layerPatternFetch leaves them (layer 0: A, with the window).
static void drawLayer(const struct MdLine* l, int which, u8* pixels, const u16* vram, const u16* vsram) {
	bool const a = which == 0;
	u32 const interlace = l->interlace;
	u32 const columns = l->wide ? 20 : 16;
	u32 const y = interlace ? (u32) l->vcounter << 1 | l->field : l->vcounter;
	u32 const hscroll = l->layers[which].hscroll;
	u32 hmask = 32 * (1u + l->nametableWidth) - 1, vmask = 32 * (1u + l->nametableHeight) - 1;
	if (l->nametableHeight == 2) {
		vmask = (32 * (1 + 3) - 1) & ~(1u << 6);
	}
	if (l->nametableWidth == 2) {
		hmask = 31, vmask = 0;
	}
	u32 const planeAddress = l->layers[which].nametable & 0x7fff;
	u32 const generator = l->layers[which].generator;
	u32 const windowAddress = (l->h40 ? l->windowNametable & ~0x400 : l->windowNametable) & 0x7fff;
	u32 const windowHmask = l->h40 ? 63 : 31;
	u32 const fullVscroll = l->layers[which].vscroll;
	// Without a window on the line, or the VRAM's 8-bit mode: each column's two tiles unpacked straight to
	// where the fine scroll puts them, a pattern row read whole. (A column starts at 16 + fine: the 16 before
	// pixels[16] take the column before the first and what it holds of the next.)
	bool window = false;
	for (u32 k = 0; a && k < columns; ++k) {
		window |= (((i32) k << 4 < l->windowHoffset) ^ l->windowHdirection) || (((i32) l->vcounter < l->windowVoffset) ^ l->windowVdirection);
	}
	if ((l->hidden & (a ? MD_HIDE_A : MD_HIDE_B)) && !window) {
		memset(pixels, 0, (columns + 2) * 16);
		return;
	}
	if (!l->vramMode && !window) {
		u32 const fine = hscroll & 15;
		for (i32 k = -1; k < (i32) columns; ++k) {
			u32 vscroll = fullVscroll;
			if (l->vscrollMode) {
				vscroll = k < 0 ? (l->h40 ? lineVsram(vsram, 38) & lineVsram(vsram, 39) : 0) & 0x3ff : lineVsram(vsram, (u32) k << 1 | !a) & 0x3ff;
			}
			i32 x = k * 16 - (i32) (hscroll & ~15u);
			u32 ly = y + vscroll;
			i32 tileX = x >> 3 & (i32) hmask;
			u32 tileY = ly >> (3 + interlace) & vmask;
			u32 mapAddress = (planeAddress + ((tileY * (1u + hmask) + (u32) tileX) & 0xfff)) & 0x7fff;
			u32 rows[2], extra[2];
			for (int n = 0; n < 2; ++n) {
				if (n && l->tileVscroll && k >= 0 && k + 1 < (i32) columns) {
					// (the second tile halfway to the next column's scroll, the short way round)
					u32 next = lineVsram(vsram, (u32) (k + 1) << 1 | !a) & 0x3ff;
					i32 apart = (i32) ((next - vscroll + 0x200) & 0x3ff) - 0x200;
					ly = y + ((vscroll + (u32) (apart / 2)) & 0x3ff);
					tileY = ly >> (3 + interlace) & vmask;
					mapAddress = ((planeAddress + ((tileY * (1u + hmask) + (u32) tileX) & 0xfff)) - 1) & 0x7fff;
				}
				u16 data = vram[(mapAddress + (u32) n) & 0x7fff];
				u32 mapped = (BITS(data, 0, 10) << (4 + interlace)) & 0x7fff;
				u32 pixelY = ly & (7 + interlace * 8);
				if (BIT(data, 12)) {
					pixelY ^= 7 + interlace * 8;
				}
				u32 pattern = (generator | ((mapped + (pixelY << 1)) & 0x7fff)) & 0x7fff;  // (even: its row's two words together)
				u32 words;
				memcpy(&words, &vram[pattern], sizeof(words));
				u32 row = words << 16 | words >> 16;
				rows[n] = BIT(data, 11) ? hflip(row) : row;
				extra[n] = (BIT(data, 15) << 2 | BITS(data, 13, 14)) * 0x11111111u;
			}
			unpackRow(&pixels[(k + 1) * 16 + (i32) fine], (u64) rows[0] << 32 | rows[1], (u64) extra[0] << 32 | extra[1]);
		}
		return;
	}
	struct MdU128 colors = {0, 0}, extras = {0, 0};
	u8 windowed[2] = {0, 0};
	for (i32 k = -1; k < (i32) columns; ++k) {
		u32 vscroll = fullVscroll;
		if (l->vscrollMode) {
			vscroll = k < 0 ? (l->h40 ? lineVsram(vsram, 38) & lineVsram(vsram, 39) : 0) & 0x3ff : lineVsram(vsram, (u32) k << 1 | !a) & 0x3ff;
		}
		u32 attrAddress = planeAddress, attrHmask = hmask, attrVmask = vmask, attrHscroll = hscroll, attrVscroll = vscroll;
		if (a) {
			if (k < 0) {
				windowed[0] = windowed[1] = 0;
			} else {
				windowed[0] = windowed[1];
				windowed[1] = (((i32) k << 4 < l->windowHoffset) ^ l->windowHdirection) || (((i32) l->vcounter < l->windowVoffset) ^ l->windowVdirection);
				if (windowed[1]) {
					attrAddress = windowAddress, attrHmask = windowHmask, attrVmask = 31, attrHscroll = 0, attrVscroll = 0;
				}
			}
		}
		i32 x = k * 16 - (i32) (attrHscroll & ~15u);
		u32 ly = y + attrVscroll;
		i32 tileX = x >> 3 & (i32) attrHmask;
		u32 tileY = ly >> (3 + interlace) & attrVmask;
		u32 mapAddress = (attrAddress + ((tileY * (1u + attrHmask) + (u32) tileX) & 0xfff)) & 0x7fff;
		for (int n = 0; n < 2; ++n) {
			if (n && l->tileVscroll && k >= 0 && k + 1 < (i32) columns && !(a && windowed[1])) {
				// (as above: the second tile halfway to the next column's scroll)
				u32 next = lineVsram(vsram, (u32) (k + 1) << 1 | !a) & 0x3ff;
				i32 apart = (i32) ((next - vscroll + 0x200) & 0x3ff) - 0x200;
				ly = y + ((vscroll + (u32) (apart / 2)) & 0x3ff);
				tileY = ly >> (3 + interlace) & attrVmask;
				mapAddress = (attrAddress + ((tileY * (1u + attrHmask) + (u32) tileX + 1) & 0xfff)) & 0x7fff;
			}
			u16 data = lineVram(l, vram, mapAddress);
			mapAddress = (mapAddress + 1) & 0x7fff;
			u32 mapped = (BITS(data, 0, 10) << (4 + interlace)) & 0x7fff;
			u32 pixelY = ly & (7 + interlace * 8);
			if (BIT(data, 12)) {
				pixelY ^= 7 + interlace * 8;
			}
			u32 pattern = (mapped + (pixelY << 1)) & 0x7fff;
			u32 extra = BIT(data, 15) << 2 | BITS(data, 13, 14);
			shiftIn(&extras, extra * 0x11111111u);
			u32 row = (u32) lineVram(l, vram, generator | pattern) << 16 | lineVram(l, vram, generator | ((pattern + 1) & 0x7fff));
			shiftIn(&colors, BIT(data, 11) ? hflip(row) : row);
		}
		if (k < 0) {
			continue;
		}
		u32 const fine = attrHscroll & 15;
		u8* out = &pixels[(k + 1) * 16];
		if (l->hidden & (!a ? MD_HIDE_B : windowed[1] ? MD_HIDE_WINDOW : MD_HIDE_A)) {
			memset(out, 0, 16);
			continue;
		}
		if (!(windowed[0] && !windowed[1] && (hscroll & 15))) {
			u64 c = fine ? colors.lo >> fine * 4 | colors.hi << (64 - fine * 4) : colors.lo;
			u64 e = fine ? extras.lo >> fine * 4 | extras.hi << (64 - fine * 4) : extras.lo;
			unpackRow(out, c, e);
			continue;
		}
		for (i32 index = 15; index >= 0; --index) {
			// The left edge of a window with a fine scroll repeats the next column (a bug of the hardware).
			u32 shift = ((u32) index + fine) * 4;
			if (15 - (u32) index < (hscroll & 15)) {
				shift += 64;
			}
			shift &= 0xff;
			u32 color = shiftOut(&colors, shift);
			u32 extra = shiftOut(&extras, shift);
			if (color) {
				color |= (extra & 3) << 4;
			}
			*out++ = (u8) (color | (extra & 4) << 5);
		}
	}
}

// The CRAM's colours by their two bytes, for looking sixteen up at a time (AArch64): made once a line.
struct CramLookup {
#if defined(VDP_NEON) && defined(__aarch64__)
	uint8x16x4_t low, high;
#else
	u8 unused;
#endif
};

static inline void cramLookup(struct CramLookup* t, const u16* cram) {
#if defined(VDP_NEON) && defined(__aarch64__)
	uint8x16x2_t c0 = vld2q_u8((const u8*) cram), c1 = vld2q_u8((const u8*) cram + 32);
	uint8x16x2_t c2 = vld2q_u8((const u8*) cram + 64), c3 = vld2q_u8((const u8*) cram + 96);
	t->low = (uint8x16x4_t) {{c0.val[0], c1.val[0], c2.val[0], c3.val[0]}};
	t->high = (uint8x16x4_t) {{c0.val[1], c1.val[1], c2.val[1], c3.val[1]}};
#else
	(void) cram;
	t->unused = 0;
#endif
}

// Sixteen pixels as dacColumn draws them (no shadow and highlight), from the layers' and sprites' pixels.
static inline void composeColumn(u32* out, const u8* a8, const u8* b8, const u8* s8, u8 background, const u16* cram, const struct CramLookup* t, bool wide, bool single) {
	(void) t;
	u8 index[16], backdrop[16];
#if defined(VDP_SSE2) || defined(VDP_NEON)
	V a = LOAD(a8), b = LOAD(b8), s = LOAD(s8);
	V aSolid = SOLID(a), bSolid = SOLID(b), sSolid = SOLID(s);
	V aAbove = AND(aSolid, HIGH(a)), bAbove = AND(bSolid, HIGH(b)), sAbove = AND(sSolid, HIGH(s));
	V useA = OR(aAbove, ANDNOT(aSolid, bAbove));
	V useB = ANDNOT(bSolid, useA);
	V useS = OR(sAbove, ANDNOT(ANDNOT(sSolid, bAbove), aAbove));
	V shown = OR(AND(s, useS), ANDNOT(OR(AND(a, useA), AND(b, useB)), useS));
	V none = ANDNOT(ANDNOT(ANDNOT(SET(-1), useS), useA), useB);
	V chosen = OR(ANDNOT(AND(shown, SET(0x3f)), none), AND(SET(background & 0x3f), none));
#if defined(VDP_NEON) && defined(__aarch64__)
	if (single) {
		// Each dot's CRAM colour by its two bytes, looked up sixteen at a time.
		uint8x16_t lo = vqtbl4q_u8(t->low, chosen);
		uint8x16_t hi = vorrq_u8(vqtbl4q_u8(t->high, chosen), vorrq_u8(vandq_u8(none, vdupq_n_u8(1 << 3)), vdupq_n_u8(1 << 1)));
		uint16x8_t first = vreinterpretq_u16_u8(vzip1q_u8(lo, hi)), second = vreinterpretq_u16_u8(vzip2q_u8(lo, hi));
		vst1q_u32(out, vmovl_u16(vget_low_u16(first)));
		vst1q_u32(out + 4, vmovl_high_u16(first));
		vst1q_u32(out + 8, vmovl_u16(vget_low_u16(second)));
		vst1q_u32(out + 12, vmovl_high_u16(second));
		return;
	}
#endif
	STORE(index, chosen);
	STORE(backdrop, AND(none, SET(1)));
#else
	struct MdPixel g = {background, 0, 1};
	for (u32 n = 0; n < 16; ++n) {
		struct MdPixel pa = pixelOf(a8[n]), pb = pixelOf(b8[n]), ps = pixelOf(s8[n]);
		const struct MdPixel* bg = pixelAbove(&pa) || (pixelSolid(&pa) && !pixelAbove(&pb)) ? &pa : pixelSolid(&pb) ? &pb : &g;
		const struct MdPixel* fg = pixelAbove(&ps) || (pixelSolid(&ps) && !pixelAbove(&pb) && !pixelAbove(&pa)) ? &ps : bg;
		index[n] = fg->color & 0x3f;
		backdrop[n] = fg->backdrop;
	}
#endif
	if (single) {
		for (u32 n = 0; n < 16; ++n) {
			out[n] = (u32) backdrop[n] << 11 | 1 << 9 | cram[index[n]];
		}
		return;
	}
	for (u32 n = 0; n < 16; ++n) {
		u32 color = (u32) backdrop[n] << 11 | 1 << 9 | cram[index[n]];
#if defined(VDP_SSE2)
		_mm_storeu_si128((__m128i*) out, _mm_set1_epi32((int) color));
#elif defined(VDP_NEON)
		vst1q_u32(out, vdupq_n_u32(color));
#else
		out[0] = color;
		out[1] = color;
		out[2] = color;
		out[3] = color;
#endif
		if (wide) {
			out += 4;
		} else {
			out[4] = color;
			out += 5;
		}
	}
}

// A pixel with shadow and highlight on, as dacPixel draws it.
static inline u32 shadowPixel(u8 a8, u8 b8, u8 s8, u8 background, const u16* cram) {
	struct MdPixel g = {background, 0, 1};
	struct MdPixel a = pixelOf(a8), b = pixelOf(b8), s = pixelOf(s8);
	const struct MdPixel* bg = pixelAbove(&a) || (pixelSolid(&a) && !pixelAbove(&b)) ? &a : pixelSolid(&b) ? &b : &g;
	const struct MdPixel* fg = pixelAbove(&s) || (pixelSolid(&s) && !pixelAbove(&b) && !pixelAbove(&a)) ? &s : bg;
	struct MdPixel pixel = *fg;
	u32 mode = a.priority || b.priority;  // 0 shadow, 1 normal, 2 highlight
	if (fg == &s) {
		switch (s.color) {
		case 0x0e:
		case 0x1e:
		case 0x2e:
			mode = 1;
			break;
		case 0x3e:
			mode += 1;
			pixel = *bg;
			break;
		case 0x3f:
			mode = 0;
			pixel = *bg;
			break;
		default:
			mode |= s.priority;
			break;
		}
	}
	return (u32) pixel.backdrop << 11 | mode << 9 | cram[pixel.color & 63];
}

// Sixteen pixels as shadowPixel draws them, a dot each.
static inline void composeShadow(u32* out, const u8* a8, const u8* b8, const u8* s8, u8 background, const u16* cram, const struct CramLookup* t) {
	(void) cram, (void) t;
#if defined(VDP_SSE2) || defined(VDP_NEON)
	V a = LOAD(a8), b = LOAD(b8), s = LOAD(s8);
	V aSolid = SOLID(a), bSolid = SOLID(b), sSolid = SOLID(s);
	V aAbove = AND(aSolid, HIGH(a)), bAbove = AND(bSolid, HIGH(b)), sAbove = AND(sSolid, HIGH(s));
	V useA = OR(aAbove, ANDNOT(aSolid, bAbove));
	V useB = ANDNOT(bSolid, useA);
	V useS = OR(sAbove, ANDNOT(ANDNOT(sSolid, bAbove), aAbove));
	V one = SET(1), sColor = AND(s, SET(0x3f));
	// (a sprite's colour 0x0e, 0x1e or 0x2e is drawn normal; 0x3e lifts what is behind it a step, 0x3f shadows it)
	V up = AND(useS, EQUAL(sColor, SET(0x3e))), shadow = AND(useS, EQUAL(sColor, SET(0x3f)));
	V normal = ANDNOT(AND(useS, EQUAL(AND(s, SET(0x0f)), SET(0x0e))), up);
	V sprite = ANDNOT(ANDNOT(useS, up), shadow);  // the sprite's own colour shown
	V mode = AND(OR(HIGH(a), HIGH(b)), one);  // 0 shadow, 1 normal, 2 highlight
	mode = OR(mode, AND(ANDNOT(sprite, normal), AND(HIGH(s), one)));
	mode = OR(ANDNOT(mode, normal), AND(normal, one));
	mode = ANDNOT(ADD(mode, AND(up, one)), shadow);
	V none = ANDNOT(ANDNOT(SET(-1), useA), useB);  // neither layer: the background
	V bg = OR(ANDNOT(OR(AND(a, useA), AND(b, useB)), none), AND(SET(background), none));
	V chosen = AND(OR(AND(sprite, s), ANDNOT(bg, sprite)), SET(0x3f));
	V high = OR(ANDNOT(AND(none, SET(1 << 3)), sprite), ADD(mode, mode));  // (bits 8-15: the backdrop's 11, the mode's 9)
#if defined(VDP_NEON) && defined(__aarch64__)
	uint8x16_t lo = vqtbl4q_u8(t->low, chosen);
	uint8x16_t hi = vorrq_u8(vqtbl4q_u8(t->high, chosen), high);
	uint16x8_t first = vreinterpretq_u16_u8(vzip1q_u8(lo, hi)), second = vreinterpretq_u16_u8(vzip2q_u8(lo, hi));
	vst1q_u32(out, vmovl_u16(vget_low_u16(first)));
	vst1q_u32(out + 4, vmovl_high_u16(first));
	vst1q_u32(out + 8, vmovl_u16(vget_low_u16(second)));
	vst1q_u32(out + 12, vmovl_high_u16(second));
#else
	u8 index[16], extra[16];
	STORE(index, chosen);
	STORE(extra, high);
	for (u32 n = 0; n < 16; ++n) {
		out[n] = (u32) extra[n] << 8 | cram[index[n]];
	}
#endif
#else
	for (u32 n = 0; n < 16; ++n) {
		out[n] = shadowPixel(a8[n], b8[n], s8[n], background, cram);
	}
#endif
}

// A line of the picture (or a CRAM dot), from the VDP's memories or a copy of them.
static void drawLine(const struct MdLine* l, const u16* vram, const u16* vsram, const u16* cram) {
	u32 const dots = l->wide ? 4 : 5;
	if (l->dot) {
		for (u32 n = 0; n < (l->h40 ? 4u : 5u); ++n) {
			l->out[n] = 5 << 9 | (l->color & 0x1ff);
		}
		return;
	}
	u32 const pixels = l->wide ? 320 : 256;
	if (!l->den || l->top) {
		u32 px = l->c2 ? l->c2Pens[l->background & 63] : 5 << 9 | cram[l->background & 63];
		for (u32 n = 0; n < (l->compact ? pixels : pixels * dots); ++n) {
			l->out[n] = px;
		}
		return;
	}
	u8 a[352], b[352];
	drawLayer(l, 0, a, vram, vsram);
	drawLayer(l, 1, b, vram, vsram);
	static const u8 noSprites[320];
	const u8* sprites = l->hidden & MD_HIDE_SPRITES ? noSprites : l->sprites;
	u32* out = l->out;
	if (l->c2) {
		u32 const each = l->compact ? 1 : dots;
		for (u32 x = 0; x < pixels; ++x, out += each) {
			u32 const color = c2Dot(a[16 + x], b[16 + x], sprites[x], l->background, l->shadowHighlight, l->c2Pens);
			for (u32 n = 0; n < each; ++n) {
				out[n] = color;
			}
		}
		return;
	}
	struct CramLookup t;
	cramLookup(&t, cram);
	if (l->compact) {
		if (!l->shadowHighlight) {
			for (u32 x = 0; x < pixels; x += 16) {
				composeColumn(&out[x], &a[16 + x], &b[16 + x], &sprites[x], l->background, cram, &t, l->wide, true);
			}
		} else {
			for (u32 x = 0; x < pixels; x += 16) {
				composeShadow(&out[x], &a[16 + x], &b[16 + x], &sprites[x], l->background, cram, &t);
			}
		}
		return;
	}
	if (!l->shadowHighlight) {
		for (u32 x = 0; x < pixels; x += 16, out += 16 * dots) {
			composeColumn(out, &a[16 + x], &b[16 + x], &sprites[x], l->background, cram, &t, l->wide, false);
		}
		return;
	}
	for (u32 x = 0; x < pixels; x += 16) {
		u32 colors[16];
		composeShadow(colors, &a[16 + x], &b[16 + x], &sprites[x], l->background, cram, &t);
		for (u32 n = 0; n < 16; ++n, out += dots) {
			for (u32 d = 0; d < dots; ++d) {
				out[d] = colors[n];
			}
		}
	}
}

// HD graphics chip: where each pixel of a layer comes from one of the chip's finer tiles, the first of
// its finer samples (its pixel's row and column in the tile made finer), and its flips.
struct HdRef {
	const u8* at;
	u8 hflip, vflip;
};

// The layer's pixels' finer tiles, laid out as drawLayer lays out its pixels (without a window, or the
// VRAM's 8-bit mode). False if none is from one.
static bool hdLayer(const struct MdLine* l, int which, struct HdRef* refs, const u16* vram, const u16* vsram) {
	bool const a = which == 0;
	u32 const columns = l->wide ? 20 : 16;
	u32 const n = mdHdScale, side = 8 * n;
	memset(refs, 0, 352 * sizeof(*refs));
	if (l->hidden & (a ? MD_HIDE_A : MD_HIDE_B)) {
		return false;
	}
	for (u32 k = 0; a && k < columns; ++k) {
		if ((((i32) k << 4 < l->windowHoffset) ^ l->windowHdirection) || (((i32) l->vcounter < l->windowVoffset) ^ l->windowVdirection)) {
			return false;
		}
	}
	u32 const y = l->vcounter;
	u32 const hscroll = l->layers[which].hscroll;
	u32 hmask = 32 * (1u + l->nametableWidth) - 1, vmask = 32 * (1u + l->nametableHeight) - 1;
	if (l->nametableHeight == 2) {
		vmask = (32 * (1 + 3) - 1) & ~(1u << 6);
	}
	if (l->nametableWidth == 2) {
		hmask = 31, vmask = 0;
	}
	u32 const planeAddress = l->layers[which].nametable & 0x7fff;
	u32 const generator = l->layers[which].generator;
	u32 const fullVscroll = l->layers[which].vscroll;
	u32 const fine = hscroll & 15;
	// (the last few tiles looked up, as a line shows the same ones again)
	u32 seenAt[4] = {~0u, ~0u, ~0u, ~0u};
	const u8* seen[4] = {NULL, NULL, NULL, NULL};
	u32 seenNext = 0;
	bool any = false;
	for (i32 k = -1; k < (i32) columns; ++k) {
		u32 vscroll = fullVscroll;
		if (l->vscrollMode) {
			vscroll = k < 0 ? (l->h40 ? lineVsram(vsram, 38) & lineVsram(vsram, 39) : 0) & 0x3ff : lineVsram(vsram, (u32) k << 1 | !a) & 0x3ff;
		}
		i32 x = k * 16 - (i32) (hscroll & ~15u);
		u32 ly = y + vscroll;
		i32 tileX = x >> 3 & (i32) hmask;
		u32 tileY = ly >> 3 & vmask;
		u32 mapAddress = (planeAddress + ((tileY * (1u + hmask) + (u32) tileX) & 0xfff)) & 0x7fff;
		for (u32 t = 0; t < 2; ++t) {
			if (t && l->tileVscroll && k >= 0 && k + 1 < (i32) columns) {
				u32 next = lineVsram(vsram, (u32) (k + 1) << 1 | !a) & 0x3ff;
				i32 apart = (i32) ((next - vscroll + 0x200) & 0x3ff) - 0x200;
				ly = y + ((vscroll + (u32) (apart / 2)) & 0x3ff);
				tileY = ly >> 3 & vmask;
				mapAddress = ((planeAddress + ((tileY * (1u + hmask) + (u32) tileX) & 0xfff)) - 1) & 0x7fff;
			}
			u16 data = vram[(mapAddress + t) & 0x7fff];
			u32 tileAddress = (generator | ((BITS(data, 0, 10) << 4) & 0x7fff)) & 0x7fff;
			const u8* tile = NULL;
			u32 m = 0;
			while (m < 4 && seenAt[m] != tileAddress) {
				m++;
			}
			if (m < 4) {
				tile = seen[m];
			} else {
				tile = mdHdTile(&vram[tileAddress]);
				seenAt[seenNext] = tileAddress, seen[seenNext] = tile;
				seenNext = (seenNext + 1) & 3;
			}
			if (!tile) {
				continue;
			}
			u32 pixelY = ly & 7;
			bool vflip = BIT(data, 12), hflip = BIT(data, 11);
			if (vflip) {
				pixelY ^= 7;
			}
			i32 first = (k + 1) * 16 + (i32) fine + (i32) t * 8;
			for (u32 p = 0; p < 8; ++p) {
				u32 px = hflip ? 7 - p : p;
				struct HdRef* r = &refs[first + (i32) p];
				r->at = &tile[pixelY * n * side + px * n];
				r->hflip = hflip, r->vflip = vflip;
			}
			any = true;
		}
	}
	return any;
}

// The line drawn again mdHdScale times finer where its layers show the chip's finer tiles, each finer
// sample put through the same priorities as its pixel; the row marked as not drawn finer otherwise.
static void hdLine(const struct MdLine* l, const u16* vram, const u16* vsram, const u16* cram) {
	u32 slot, row;
	if (!mdHdRowOf(l->out, &slot, &row)) {
		return;
	}
	mdHdRowSet(slot, row, 0);
	if (!mdHdKept || l->dot || !l->den || l->top || l->interlace || l->vramMode || l->m32x) {
		return;
	}
	static struct HdRef refs[2][352];
	bool hasA = hdLayer(l, 0, refs[0], vram, vsram);
	bool hasB = hdLayer(l, 1, refs[1], vram, vsram);
	if (!hasA && !hasB) {
		return;
	}
	u8 a[352], b[352], fa[352], fb[352];
	drawLayer(l, 0, a, vram, vsram);
	drawLayer(l, 1, b, vram, vsram);
	static const u8 noSprites[320];
	const u8* sprites = l->hidden & MD_HIDE_SPRITES ? noSprites : l->sprites;
	struct CramLookup t;
	cramLookup(&t, cram);
	u32 const n = mdHdScale, side = 8 * n, pixels = l->wide ? 320 : 256, stride = pixels * n;
	u32* to = mdHdRow(slot, row);
	// The pixels showing finer tiles, a list for each layer: where, and their tile pixel's samples and flips.
	u8* layers[2] = {fa, fb};
	static u16 where[2][320];
	static const u8* samples[2][320];
	static u8 flips[2][320];
	u32 count[2] = {0, 0};
	for (u32 k = 0; k < 2; ++k) {
		for (u32 x = 16; x < 16 + pixels; ++x) {
			const struct HdRef* r = &refs[k][x];
			if (r->at) {
				where[k][count[k]] = (u16) x;
				samples[k][count[k]] = r->at;
				flips[k][count[k]++] = (u8) (r->hflip | r->vflip << 1);
			}
		}
	}
	memcpy(fa, a, sizeof(fa));
	memcpy(fb, b, sizeof(fb));
	u32 colors[MD_HD_MOST][320];
	for (u32 j = 0; j < n; ++j) {
		for (u32 i = 0; i < n; ++i) {
			// (a sample's place in its tile pixel's, by the flips: none, h, v, both)
			u32 const offsets[4] = {j * side + i, j * side + n - 1 - i, (n - 1 - j) * side + i, (n - 1 - j) * side + n - 1 - i};
			for (u32 k = 0; k < 2; ++k) {
				u8* layer = layers[k];
				const u8* low = k ? b : a;
				for (u32 e = 0; e < count[k]; ++e) {
					u32 x = where[k][e];
					layer[x] = (u8) ((low[x] & 0xf0) | samples[k][e][offsets[flips[k][e]]]);
				}
			}
			for (u32 x = 0; x < pixels; x += 16) {
				if (l->shadowHighlight) {
					composeShadow(&colors[i][x], &fa[16 + x], &fb[16 + x], &sprites[x], l->background, cram, &t);
				} else {
					composeColumn(&colors[i][x], &fa[16 + x], &fb[16 + x], &sprites[x], l->background, cram, &t, l->wide, true);
				}
			}
		}
		// The row's samples side by side: pixel x's i'th at x * n + i.
		u32* out = &to[j * stride];
		u32 x = 0;
#if defined(VDP_NEON)
		if (n == 2) {
			for (; x < pixels; x += 4) {
				vst2q_u32(&out[x * 2], ((uint32x4x2_t) {{vld1q_u32(&colors[0][x]), vld1q_u32(&colors[1][x])}}));
			}
		} else if (n == 3) {
			for (; x < pixels; x += 4) {
				vst3q_u32(&out[x * 3], ((uint32x4x3_t) {{vld1q_u32(&colors[0][x]), vld1q_u32(&colors[1][x]), vld1q_u32(&colors[2][x])}}));
			}
		} else if (n == 4) {
			for (; x < pixels; x += 4) {
				vst4q_u32(&out[x * 4], ((uint32x4x4_t) {{vld1q_u32(&colors[0][x]), vld1q_u32(&colors[1][x]), vld1q_u32(&colors[2][x]), vld1q_u32(&colors[3][x])}}));
			}
		}
#endif
		for (; x < pixels; ++x) {
			for (u32 i = 0; i < n; ++i) {
				out[x * n + i] = colors[i][x];
			}
		}
	}
	mdHdRowSet(slot, row, pixels);
}

void mdDrawLine(const struct MdLine* l, const u16* vram, const u16* vsram, const u16* cram) {
	drawLine(l, vram, vsram, cram);
	if (mdHdLive) {
		hdLine(l, vram, vsram, cram);
	}
	if (!l->dot && l->m32x) {
		m32xLineDraw(l->out + l->m32xOffset, &l->m32xLine, l->m32xDots);
	}
}

void mdDrawLineLive(const struct MdLine* l) {
	mdDrawLine(l, v.vram.memory, v.vsram.memory, v.cram.memory);
}

// The lines the VDP blanks, by the counter.
static inline bool blankLine(u32 y) {
	return v30() ? y >= 0x0f0 && y < 0x1ff : y >= 0x0e0 && y < 0x1ff;
}

// The sprites for the line: those the line before found, fetched and drew in its slots (spriteScan,
// spriteMappingFetch, spritePatternFetch), into the sprite pixels.
static void fastSprites(bool wide) {
	// (only what was drawn on: the rest is as clearing would leave it)
	for (u32 n = spriteDrawnFirst; n < spriteDrawnEnd; ++n) {
		v.sprite.pixels[n] &= 0x80;
	}
	spriteDrawnFirst = 512, spriteDrawnEnd = 0;
	u32 const before = vcounter() == v.state.topline ? v.state.bottomline : (vcounter() - 1) & 0x1ff;
	if (blankLine(before) || blankLine(vcounter())) {
		return;
	}
	u32 const interlace = v.io.interlaceMode == 3;
	i32 y = 129 + ((i32) (before << 23) >> 23);
	if (interlace) {
		y = y << 1 | v.state.field;
	}
	u32 const frameLimit = wide ? 80 : 64, lineLimit = mdEnhance.allSprites ? frameLimit : wide ? 20 : 16;
	if (spriteOrderStale || spriteOrderInterlace != interlace || spriteOrderLimit != frameLimit) {
		u32 n = 0, link = 0;
		for (u32 examined = 0; examined < frameLimit; ++examined) {
			u32 id = link;
			link = v.sprite.cache[id].link;
			spriteOrder[n].id = (u8) id;
			spriteOrder[n].y = (u16) (v.sprite.cache[id].y & (interlace ? 1023 : 511));
			spriteOrder[n++].height = (u8) ((1 + v.sprite.cache[id].height) << (3 + interlace));
			if (!link || link >= frameLimit) {
				break;
			}
		}
		spriteOrderCount = n, spriteOrderInterlace = interlace, spriteOrderLimit = frameLimit;
		spriteOrderStale = false;
	}
	u8 visible[80];
	u32 count = 0;
	for (u32 n = 0; n < spriteOrderCount && count < lineLimit; ++n) {
		if (y >= spriteOrder[n].y && y < spriteOrder[n].y + spriteOrder[n].height) {
			visible[count++] = spriteOrder[n].id;
		}
	}
	u32 baseAddress = v.sprite.nametableAddress;
	if (h40()) {
		baseAddress &= ~0x1ffu;
	}
	u32 index = 0, slice = 0;
	bool masked = false;
	// (the 8-pixel slices a line has time for, or with every sprite drawn as many as there are)
	for (u32 call = 0; call < (wide ? 40u : 32u) || (mdEnhance.allSprites && index < count); ++call) {
		if (index >= count) {
			v.sprite.maskCheck = 0;
			continue;
		}
		u32 id = visible[index];
		u32 width = v.sprite.cache[id].width, height = (1u + v.sprite.cache[id].height) << (3 + interlace);
		// (one past the console's limits is drawn, but meets no other in the collision flag the game reads)
		bool beyond = index >= (wide ? 20u : 16u) || call >= (wide ? 40u : 32u);
		u16 d2 = vramRead(baseAddress + id * 4 + 2), d3 = vramRead(baseAddress + id * 4 + 3);
		u32 objectX = d3 & 0x1ff;
		if (!masked) {
			if (v.sprite.maskCheck && !objectX) {
				masked = true;
			} else {
				i32 row = y - (v.sprite.cache[id].y & (interlace ? 1023 : 511));
				if (BIT(d2, 12)) {
					row = (i32) (height - 1) - row;
				}
				row &= 31;
				u32 mapped = (BITS(d2, 0, 10) << (4 + interlace)) & 0x7fff;
				mapped = (mapped + ((u32) (row >> (3 + interlace)) << (4 + interlace))) & 0x7fff;
				mapped = (mapped + (((u32) row & (7 + interlace * 8)) << 1)) & 0x7fff;
				u32 x = slice * 8u;
				if (BIT(d2, 11)) {
					x = ((1u + width) << 3) - 1 - x;
				}
				u32 tileAddress = (mapped + (((x >> 3) * (height >> (3 + interlace))) << (4 + interlace))) & 0x7fff;
				u32 data = (u32) vramRead(v.sprite.generatorAddress | tileAddress) << 16 | vramRead(v.sprite.generatorAddress | ((tileAddress + 1) & 0x7fff));
				if (BIT(d2, 11)) {
					data = hflip(data);
				}
				u8 extra = (u8) (BITS(d2, 13, 14) << 4 | BIT(d2, 15) << 7);
				u32 first = (objectX + slice * 8u - 128) & 0x1ff;
				if (first + 8 <= 512 && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__) {
					// The eight at once: each pixel's colour in a byte (the first in the lowest), drawn where
					// no sprite's solid pixel is yet, a collision where both are solid.
					u8* at = &v.sprite.pixels[first];
					u64 const low = 0x0f0f0f0f0f0f0f0full, nibbles = 0x000f000f000f000full, high = 0x1010101010101010ull;
					u64 t = __builtin_bswap32(data);
					t = (t | t << 16) & 0x0000ffff0000ffffull;
					t = (t | t << 8) & 0x00ff00ff00ff00ffull;
					u64 colors = (t >> 4 & nibbles) | (t & nibbles) << 8;
					u64 old;
					memcpy(&old, at, sizeof(old));
					u64 oldSolid = ((old & low) + low) & high, newSolid = (colors + low) & high;
					if ((oldSolid & newSolid) && !beyond) {
						v.sprite.collision = 1;
					}
					u64 keep = (oldSolid >> 4) * 0xff;
					u64 drawn = (old & keep) | ((colors | extra * 0x0101010101010101ull) & ~keep);
					memcpy(at, &drawn, sizeof(drawn));
					spriteDrawnFirst = first < spriteDrawnFirst ? first : spriteDrawnFirst;
					spriteDrawnEnd = first + 8 > spriteDrawnEnd ? first + 8 : spriteDrawnEnd;
				} else {
					for (u32 n = 0; n < 8; ++n) {
						u32 at = (first + n) & 0x1ff;
						u32 color = data >> 28;
						data <<= 4;
						if (v.sprite.pixels[at] & 0xf) {
							if (color && !beyond) {
								v.sprite.collision = 1;
							}
						} else {
							v.sprite.pixels[at] = (u8) (color | extra);
						}
					}
					spriteDrawnFirst = 0, spriteDrawnEnd = 512;
				}
				if (objectX) {
					v.sprite.maskCheck = 1;
				}
			}
		}
		if (++slice >= 1 + width) {
			slice = 0;
			index++;
		}
	}
}

// Balanced and Fast: the line drawn as a compact row (MD_COMPACT): not with side borders shown, nor a 32X
// picture over a 256-wide line (which sits between its dots).
static inline bool lineCompact(bool wide) {
	return mdSparseDots && arq_genMode != MODE_EXACT && (wide || !md.mega32X);
}

static void fastLine(bool wide) {
	if (v.dac.pixels < 0) {
		return;
	}
	if (mdSkipPicture) {
		if (displayEnable() && !v.top) {
			fastSprites(wide);
		}
		v.dac.active += (wide ? 320 : 256) * (wide ? 4 : 5);
		return;
	}
	struct MdLine* l = mdLineNext(true);  // (drawn on the drawing thread, or here without one)
	l->compact = lineCompact(wide);
	// (the 32X's line over it, as its frame buffer is now: on a 256-wide line a little to the right)
	l->m32x = md.mega32X && m32xLineTake(&l->m32xLine, vcounter());
	l->m32xDots = l->compact ? 1 : 4;
	l->m32xOffset = l->compact || wide ? 0 : 13;
	l->out = l->compact ? md.canvas + (size_t) (v.dac.pixels / MD_SCREEN_WIDTH) * MD_SCREEN_WIDTH : &md.canvas[v.dac.active];
	l->dot = 0;
	l->c2 = mdC2;
	if (mdC2) {
		memcpy(l->c2Pens, c2PensNow(), sizeof(l->c2Pens));
	}
	l->wide = wide, l->h40 = h40(), l->top = v.top, l->den = displayEnable();
	l->interlace = v.io.interlaceMode == 3, l->field = v.state.field, l->vcounter = (u16) vcounter();
	l->shadowHighlight = v.io.shadowHighlightEnable, l->background = v.io.backgroundColor, l->vramMode = v.vram.mode;
	l->hscrollMode = v.layers.hscrollMode, l->vscrollMode = v.layers.vscrollMode;
	l->nametableWidth = v.layers.nametableWidth, l->nametableHeight = v.layers.nametableHeight;
	const struct MdLayer* layers[2] = {&v.layerA, &v.layerB};
	for (int n = 0; n < 2; ++n) {
		l->layers[n].hscroll = layers[n]->hscroll, l->layers[n].vscroll = layers[n]->vscroll;
		l->layers[n].nametable = layers[n]->nametableAddress, l->layers[n].generator = layers[n]->generatorAddress;
	}
	l->windowNametable = v.window.nametableAddress;
	l->windowHoffset = v.window.latch.hoffset, l->windowVoffset = v.window.latch.voffset;
	l->windowHdirection = v.window.latch.hdirection, l->windowVdirection = v.window.latch.vdirection;
	l->tileVscroll = mdEnhance.tileVscroll && l->vscrollMode, l->hidden = mdEnhance.hidden;
	if (l->den && !l->top) {
		fastSprites(wide);
		memcpy(l->sprites, v.sprite.pixels, sizeof(l->sprites));
	}
	mdLineSubmit(l);
	v.dac.active += (wide ? 320 : 256) * (wide ? 4 : 5);
}

// One slot: this line is one per source line, since where it stops is named by the line number, counted from
// line()'s first, which is 2328 as in arqGEN 1.2. States keep it (v.pc), so a slot in line() has to stay on its line.
#define SLOT_LINE (__LINE__ - LINE_FIRST + 2328)
#define TICK(refresh) \
	if (plain) { \
		plain--; \
		md.vdpThread.clock += md.vdpThread.scalar * (wide ? 16 : 20); \
		v.state.hcounter++; \
		v.vram.refreshing = (refresh); \
		v.state.rambusy = 1; \
	} else \
	do { \
		if (settled) { \
			slotClocks(wide); \
		} else { \
			tickBegin(wide); \
		} \
		v.pc = SLOT_LINE; \
		if (md.vdpUntil < md.vdpThread.clock) { \
			md.vdpHorizon = quietUntil(); \
			return true; \
		} \
		/* fall through */ \
	case SLOT_LINE: \
		if (settled) { \
			quietEnd(wide, (refresh)); \
		} else { \
			tickEnd(wide, (refresh)); \
		} \
	} while (0)

enum { LINE_FIRST = __LINE__ + 2 };
// A line, or the rest of one. True if it stopped for the 68000 (false: the line ended).
static bool line(void) {
	bool wide = v.latch.displayWidth;
	// Fast draws the line's layers and sprites at once (fastLine), so its slots only time the VDP: SKIP is
	// a fetch it leaves out, FETCH one it leaves out while the display is on (off, it gives its slot to
	// the FIFO).
	// (The form a line starts in is kept to its end, so a change of mode or a state loaded takes effect at
	// the next.)
	if (v.pc == 0) {
		v.fastLine = arq_genMode == MODE_FAST && !v.dac.test.disableLayers && !v.dac.test.forceLayer && !v.sprite.test.disablePhase1 &&
		             !v.sprite.test.disablePhase2 && !v.sprite.test.disablePhase3;
	}
	bool const fast = v.fastLine;
#define SKIP(call) \
	if (!fast) { \
		call; \
	}
#define FETCH(call) \
	if (!fast || !displayEnable()) { \
		call; \
	}
	switch (v.pc) {
	case 0:
		plain = 0;
		v.latch.displayWidth = v.io.displayWidth;
		v.latch.clockSelect = v.io.clockSelect || (mdC2 && c2Hz60);
		v.state.edclkPos = 0;
		wide = v.latch.displayWidth;

		v.dac.pixels = linePixels();
		if (v.dac.pixels >= 0) {
			u32 row = (u32) v.dac.pixels / MD_SCREEN_WIDTH;
			md.drawnFirst = row < md.drawnFirst ? row : md.drawnFirst;
			md.drawnLast = row > md.drawnLast ? row : md.drawnLast;
		}
		v.dac.active = v.dac.pixels < 0 ? -1 : v.dac.pixels + 13 * (wide ? 4 : 5);
		v.state.hcounter = 0;
		SKIP(spriteBegin());

		// The columns: sixteen pixels each, of eight slots.
		v.top = vcounter() == v.state.topline;
		fillBorder(13, 0x00b, 0x00d);
		if (fast) {
			fastLine(wide);
		}
		for (v.block = 0; v.block < (wide ? 20 : 16); v.block++) {
			SKIP(vscrollFetchColumn(v.block));
			SKIP(layerAttributesFetch(&v.layerA));
			SKIP(layerAttributesFetch(&v.layerB));
			SKIP(windowAttributesFetch(v.block));
			TICK(false);
			FETCH(layerMappingFetch(&v.layerA, v.block));
			if ((v.block & 3) == 3) {
				TICK(true);
			} else {
				TICK(false);
				slot();
			}
			v.den = displayEnable();
			TICK(false);
			FETCH(layerPatternFetch(&v.layerA, (u32) v.block * 2 + 2));
			TICK(false);
			FETCH(layerPatternFetch(&v.layerA, (u32) v.block * 2 + 3));
			TICK(false);
			FETCH(layerMappingFetch(&v.layerB, v.block));
			TICK(false);
			FETCH(spriteMappingFetch());
			TICK(false);
			FETCH(layerPatternFetch(&v.layerB, (u32) v.block * 2 + 2));
			TICK(false);
			FETCH(layerPatternFetch(&v.layerB, (u32) v.block * 2 + 3));
			if (!fast) {
				columnPixels(wide, v.block);
			}
		}
		fillBorder(14, 0x118, 0x15a);
		if (md.mega32X && v.dac.pixels >= 0 && !fast) {
			// The 32X's picture goes over the line; on a 256-wide line it sits a little to the right. (Fast's
			// line has it: fastLine.)
			m32xScanline(&md.canvas[v.dac.pixels + (wide ? 13 * 4 : 13 * 5 + 13)], vcounter(), 4);
		}

		TICK(false);
		slot();
		TICK(false);
		slot();
		vscrollFetch();
		SKIP(spriteEnd());
		for (v.cycle = 0; v.cycle < 4; v.cycle++) {
			TICK(false);
			FETCH(spritePatternFetch());
		}
		if (!wide) {
			for (v.cycle = 0; v.cycle < 13; v.cycle++) {
				TICK(false);
				FETCH(spritePatternFetch());
				FETCH(spriteScan());
			}
			// (Nemesis's notes have this free slot four slots earlier.)
			TICK(false);
			slot();
			windowBegin();
			for (v.cycle = 0; v.cycle < 9; v.cycle++) {
				TICK(false);
				FETCH(spritePatternFetch());
				FETCH(spriteScan());
			}
			TICK(false);
			slot();
			SKIP(layerBegin(&v.layerA));
			SKIP(layerBegin(&v.layerB));
		} else {
			for (v.cycle = 0; v.cycle < 19; v.cycle++) {
				TICK(false);
				FETCH(spritePatternFetch());
				FETCH(spriteScan());
			}
			TICK(false);
			slot();
			for (v.cycle = 0; v.cycle < 11; v.cycle++) {
				TICK(false);
				FETCH(spritePatternFetch());
				FETCH(spriteScan());
			}
			SKIP(layerBegin(&v.layerA));
			SKIP(layerBegin(&v.layerB));
			windowBegin();
		}
		TICK(false);
		hscrollFetch();
		for (v.cycle = 0; v.cycle < 4; v.cycle++) {
			TICK(false);
			FETCH(spritePatternFetch());
			FETCH(spriteScan());
		}
		SKIP(vscrollFetchColumn(-1));
		SKIP(layerAttributesFetch(&v.layerA));
		SKIP(layerAttributesFetch(&v.layerB));
		SKIP(windowAttributesFetch(-1));
		TICK(false);
		FETCH(layerMappingFetch(&v.layerA, -1));
		if (!displayEnable()) {
			TICK(true);
		} else {
			TICK(false);
			FETCH(spritePatternFetch());
			FETCH(spriteScan());
		}
		TICK(false);
		FETCH(layerPatternFetch(&v.layerA, 0));
		FETCH(spriteScan());
		TICK(false);
		FETCH(layerPatternFetch(&v.layerA, 1));
		FETCH(spriteScan());
		TICK(false);
		FETCH(layerMappingFetch(&v.layerB, -1));
		TICK(false);
		FETCH(spritePatternFetch());
		FETCH(spriteScan());
		TICK(false);
		FETCH(layerPatternFetch(&v.layerB, 0));
		FETCH(spriteScan());
		TICK(false);
		FETCH(layerPatternFetch(&v.layerB, 1));
		FETCH(spriteScan());

		if (vcounter() == v.state.bottomline) {
			v.latch.interlace = v.io.interlaceMode & 1;
			v.latch.overscan = v.io.overscan;
			frame();
			v.state.field ^= 1;
			updateScreenParams();
		}
	}
	v.pc = 0;
	return false;
#undef SKIP
#undef FETCH
}


// Balanced and Fast: the line engine. The VDP steps a line at a time, at its three events: the line's
// edge (hcounter 0: the vertical interrupt and the Z80's, and the line drawn at once), the counter's
// tick (the horizontal interrupt's count) and the line's end. The ports reach its memories at once, a
// DMA runs whole as it starts (the 68000 held for as long as the transfer would take), and what the
// 68000 reads of the counters and the blanking is worked out from where it is in the line. v.pc is 1
// between the edge and the tick, 2 after the tick; the VDP's clock is only ever at an event, so the
// line's start is known from it.
static inline bool lineEngine(void) {
	return arq_genMode != MODE_EXACT;
}

static inline u32 lineClocks(bool wide) {
	return wide && !v.latch.clockSelect ? 210 * 16 : 3420;
}

static inline u32 tickClocks(bool wide) {
	return wide ? 0xa5 * 16 : 0x85 * 20;
}

static inline u64 lineStart(void) {
	return md.vdpThread.clock - (v.pc == 2 ? (u64) tickClocks(v.latch.displayWidth) * md.vdpThread.scalar : 0);
}

// The counter and the blanking where the 68000 (or the Z80) is now, from the line's events.
static void linePlace(void) {
	if (!lineEngine() || (v.pc != 1 && v.pc != 2)) {
		return;
	}
	bool wide = v.latch.displayWidth;
	u64 now = md.active == MD_ACTIVE_APU ? md.apuThread.clock : md.cpuThread.clock;
	u64 start = lineStart(), into = now > start ? (now - start) / md.vdpThread.scalar : 0;
	u32 steps = wide ? 210 : 171, slot = (u32) (into * steps / lineClocks(wide));
	slot = slot < steps ? slot : steps - 1;
	u32 before = wide ? 0xb7 : 0x95;
	u32 h = slot < before ? slot : (wide ? 0xe4 : 0xe9) + slot - before;
	v.state.hcounter = h & 0xff;
	v.state.hblank = wide ? h >= 0xb3 || h < 0x05 : h >= 0x93 || h < 0x05;
}

// Until when the status just read reads the same: the horizontal blanking's next edge in the line (the VDP's next
// event, which may change the rest, is the caller's to look at). 0: not known, with a transfer or the FIFO still
// going or flags in it that the read cleared.
u64 mdVdpStatusUntil(u16 status) {
	u64 now = md.cpuThread.clock;
	if (!lineEngine() || (v.pc != 1 && v.pc != 2) || (status & 0x60) || v.command.pending || now < lineDmaBusy || now < lineFifo[3]) {
		return 0;
	}
	bool wide = v.latch.displayWidth;
	u64 start = lineStart();
	u32 steps = wide ? 210 : 171, clocks = lineClocks(wide), into = now > start ? (u32) ((now - start) / md.vdpThread.scalar) : 0;
	u32 slot = into * steps / clocks, edge = slot < 5 ? 5 : slot < (wide ? 0xb3u : 0x93u) ? (wide ? 0xb3 : 0x93) : steps;
	return start + (u64) (edge * clocks / steps) * md.vdpThread.scalar;
}

static void linePoll(void) {
	u8 held = v.irq.delay;
	v.irq.delay = 0;
	irqPoll();
	v.irq.delay = held;
}

// A register write by the 68000 that lets a waiting interrupt through reaches it too late for the instruction's
// end: it runs one more before it takes that one (an earlier one it takes at once). A game that turns on two may
// count on the order they then come in, or on the instruction after. The line engine keeps which in v.irq.delay, which
// Exact counts slots with: 1 the line's, 2 the frame's.
static void lineEnablePoll(void) {
	u32 before = md.cpu.state.interruptPending;
	v.irq.delay = 0;
	irqPoll();
	if (md.active == MD_ACTIVE_CPU) {
		u32 raised = md.cpu.state.interruptPending & ~before, mask = md.cpu.m68k.r.i;
		v.irq.delay = (u8) ((raised >> MD_IRQ_HBLANK & 1 && mask < (mdPico ? 5 : 4)) | (raised >> MD_IRQ_VBLANK & 1 && mask < 6) << 1);
	}
}

// The interrupts held for the instruction the 68000 is about to run (bits as mdCpuRaise's), once.
u32 mdVdpIrqHeld(void) {
	if (!lineEngine() || !v.irq.delay) {
		return 0;
	}
	u32 held = (u32) (v.irq.delay & 1) << MD_IRQ_HBLANK | (u32) (v.irq.delay >> 1 & 1) << MD_IRQ_VBLANK;
	v.irq.delay = 0;
	return held;
}

// A word through the data port, written at once (as the FIFO would write it). It is kept in the FIFO's
// slots though nothing waits in them: a read of CRAM, VSRAM or a byte of
// VRAM has the bits they don't give it from the next slot's word (prefetchRun), as does a fill of CRAM or
// VSRAM.
static void lineWrite(unsigned target, u32 address, u16 data) {
	struct MdVdpSlot* slots = v.fifo.slots;
	slots[0].data = slots[1].data, slots[1].data = slots[2].data, slots[2].data = slots[3].data;
	slots[3].data = data;
	if (target == 1 && v.vram.mode == 0) {
		vramWriteByte(address ^ 1, (u8) data);
		vramWriteByte(address, (u8) (data >> 8));
	} else if (target == 1) {
		vramWriteByte(address | 1, (u8) data);
	} else if (target == 3) {
		cramWrite(address >> 1, data);
	} else if (target == 5) {
		vsramWrite(address >> 1, data);
	}
}

// The free slots in a line for a DMA (a byte of VRAM each): GPGX's rates, with the display on and off.
static u32 lineDmaRate(void) {
	bool wide = v.latch.displayWidth, blank = v.state.vblank || !v.io.displayEnable;
	return wide ? (blank ? 205 : 18) : (blank ? 167 : 16);
}

// The master clocks a transfer takes from where the 68000 is now, for this many free slots: each line it
// runs through gives its own, far more of them once the picture is blank. (Priced whole at the rate of
// the line it started on, one that began in the picture and ran on into the vertical blanking held the
// 68000 for twice as long as it should: a Mega CD game's opening film sends a frame that way, and its sub
// 68000, running on meanwhile, got ahead of what the disc had read.)
static u64 lineDmaClocks(u32 slots) {
	bool wide = v.latch.displayWidth;
	u32 perLine = lineClocks(wide);
	if (!v.io.displayEnable) {
		return (u64) slots * perLine / (wide ? 205 : 167);
	}
	u64 now = md.active == MD_ACTIVE_APU ? md.apuThread.clock : md.cpuThread.clock;
	u64 start = lineStart(), into = now > start ? (now - start) / md.vdpThread.scalar : 0;
	u32 left = into < perLine ? perLine - (u32) into : 0;
	// The frame's lines counted from the picture's first: the counter's last ones come before it.
	u32 lines = pal() ? 313 : 262, shown = v30() ? 240 : 224;
	u32 line = (vcounter() < 0x180 ? vcounter() : vcounter() + lines - 0x200) % lines;
	u64 clocks = 0;
	while (true) {
		bool blank = line >= shown && line != lines - 1;
		u32 rate = wide ? (blank ? 205 : 18) : (blank ? 167 : 16);
		u32 here = (u32) ((u64) rate * left / perLine);
		if (slots <= here) {
			return clocks + (u64) slots * perLine / rate;
		}
		slots -= here;
		clocks += left;
		left = perLine;
		line = (line + 1) % lines;
	}
}

// A write through the data port takes its place in the FIFO, which empties a byte of VRAM (or a word of
// CRAM or VSRAM) a free slot: the 68000 waits for room while all four places are taken.
static void lineFifoWrite(unsigned target) {
	if (md.active != MD_ACTIVE_CPU) {
		return;
	}
	u64 now = md.cpuThread.clock;
	if (lineFifo[0] > now) {
		mdCpuWait((u32) ((lineFifo[0] - now) / md.vdpThread.scalar / mdCpuDivider()) + 1);
		now = md.cpuThread.clock;
	}
	u64 last = lineFifo[3] > now ? lineFifo[3] : now;
	u64 cost = (u64) ((target & 0xf) == 1 ? 2 : 1) * lineClocks(v.latch.displayWidth) / lineDmaRate() * md.vdpThread.scalar;
	lineFifo[0] = lineFifo[1], lineFifo[1] = lineFifo[2], lineFifo[2] = lineFifo[3];
	lineFifo[3] = last + cost;
}

// A DMA, done as it starts (a fill once its data is written).
static void lineDma(void) {
	if (!v.command.pending) {
		return;
	}
	if (v.dma.mode <= 1) {
		u32 words = 0;
		while (v.command.pending) {
			u32 address = (v.dma.mode & 1) << 23 | v.dma.source << 1;
			u16 data = mdBusAccessRead(1, 1, address & 0xffffff, 0);
			lineWrite(v.command.target, v.command.address, data);
			dmaNext();
			++words;
			if (--v.dma.length == 0) {
				v.command.pending = 0;
				v.dma.wait = 1;
			}
		}
		v.dma.active = 0;
		md.bus.acquired &= ~(u32) MD_BUS_VDPDMA;
		// A word to VRAM takes two of the line's free slots (a byte each); to CRAM or VSRAM, one.
		u32 slots = words * ((v.command.target & 0xf) == 1 ? 2 : 1);
		u32 clocks = (u32) (lineDmaClocks(slots) / mdCpuDivider());
		if (md.active == MD_ACTIVE_CPU && clocks) {
			mdCpuWait(clocks);
		}
	} else if (v.dma.mode == 3 || v.dma.read) {
		// Done at once, but busy (the status's bit 1) for as long as it would take: a byte a free slot,
		// a copy's every other one.
		u32 bytes = 0;
		bool copy = v.dma.mode == 3;
		while (v.command.pending) {
			copy ? dmaCopy() : dmaFill();
			bytes += copy ? !v.dma.read : 1;
		}
		u64 now = md.active == MD_ACTIVE_APU ? md.apuThread.clock : md.cpuThread.clock;
		lineDmaBusy = now + lineDmaClocks(bytes * (copy ? 2 : 1)) * md.vdpThread.scalar;
	}
	v.dma.active = 0;
	md.bus.acquired &= ~(u32) MD_BUS_VDPDMA;
}

// What Exact left when the Mode changed: the FIFO's writes, without the delays only its slots count down, and
// the rest of a DMA (its word already read is read again).
static void lineTakeOver(void) {
	v.dma.preload = 0;
	while (!fifoEmpty()) {
		for (unsigned n = 0; n < 4; ++n) {
			v.fifo.slots[n].latency = 0;
		}
		fifoRun();
	}
	if (v.command.pending && !v.dma.wait) {
		v.dma.read = v.dma.mode == 2 || (v.dma.mode == 3 && v.dma.read);
		lineDma();
	}
}

// Up to md.vdpUntil, by events.
static void lineRun(void) {
	while (true) {
		bool wide = v.latch.displayWidth;
		u64 scalar = md.vdpThread.scalar;
		if (v.pc != 1 && v.pc != 2) {
			if (!fifoEmpty() || v.dma.active || (v.command.pending && !v.dma.wait)) {
				lineTakeOver();
			}
			v.latch.displayWidth = v.io.displayWidth;
			v.latch.clockSelect = v.io.clockSelect || (mdC2 && c2Hz60);
			v.state.edclkPos = 0;
			wide = v.latch.displayWidth;
			v.dac.pixels = linePixels();
			if (v.dac.pixels >= 0) {
				u32 row = (u32) v.dac.pixels / MD_SCREEN_WIDTH;
				md.drawnFirst = row < md.drawnFirst ? row : md.drawnFirst;
				md.drawnLast = row > md.drawnLast ? row : md.drawnLast;
			}
			v.dac.active = v.dac.pixels < 0 ? -1 : v.dac.pixels + 13 * (wide ? 4 : 5);
			v.state.hcounter = 0;
			v.latch.displayEnable = v.io.displayEnable;
			vedge();
			hblankSet(0);
			v.top = vcounter() == v.state.topline;
			if (!lineCompact(wide)) {
				fillBorder(13, 0x00b, 0x00d);
				fillBorder(14, 0x118, 0x15a);  // (first: the row is made as the line is drawn)
				fastLine(wide);  // (with the 32X's line)
			} else if (v.dac.pixels >= 0) {
				u32* row = md.canvas + (size_t) (v.dac.pixels / MD_SCREEN_WIDTH) * MD_SCREEN_WIDTH;
				row[MD_SCREEN_WIDTH - 1] = MD_COMPACT + (wide ? 320 : 256);  // (first: the row is made as the line is drawn)
				fastLine(wide);
			}
			linePoll();
			v.pc = 1;
		}
		u64 start = lineStart();
		if (v.pc == 1) {
			u64 at = start + scalar * tickClocks(wide);
			if (md.vdpUntil < at) {
				md.vdpHorizon = at;
				return;
			}
			md.vdpThread.clock = at;
			// The scroll values and the window for the next line, latched in their slots around the tick.
			vscrollFetch();
			v.state.hcounter = wide ? 0xa5 : 0x85;
			vtick();
			hblankSet(1);
			windowBegin();
			if (displayEnable()) {
				hscrollFetch();
			}
			linePoll();
			v.pc = 2;
		}
		u64 end = start + scalar * lineClocks(wide);
		if (md.vdpUntil < end) {
			md.vdpHorizon = end;
			return;
		}
		md.vdpThread.clock = end;
		v.pc = 0;
		if (vcounter() == v.state.bottomline) {
			v.latch.interlace = v.io.interlaceMode & 1;
			v.latch.overscan = v.io.overscan;
			frame();
			v.state.field ^= 1;
			updateScreenParams();
		}
	}
}

void mdVdpRun(void) {
	u8 active = md.active;
	md.active = MD_ACTIVE_VDP;
	if (lineEngine()) {
		lineRun();
	} else {
		while (!line()) {
		}
	}
	md.active = active;
}

// Whether the VDP may raise an interrupt at its next event or soon after it: a line interrupt due at the next
// line, or the frame's (from the line before it on: it comes a little after the blanking's flag).
bool mdVdpIrqNear(void) {
	if (v.irq.vblank.enable || mdC2) {
		if (v.state.vblank ? v.irq.vblank.transitioned || v.irq.delay : vcounter() == (v30() ? 0x0ef : 0x0df)) {
			return true;
		}
	}
	return v.irq.hblank.enable && !v.state.vblank && (v.irq.hblank.counter == 0 || v.irq.delay);
}

// The VDP brought to where ares would have it, before anything else looks at it or changes it, and kept
// in step until it is quiet again.
void mdVdpSync(void) {
	if (md.active == MD_ACTIVE_VDP) {
		return;
	}
	if (md.vdpThread.clock < md.vdpDue) {
		md.vdpUntil = md.vdpDue;
		mdVdpRun();
	}
	if (lineEngine()) {
		linePlace();
		return;
	}
	md.vdpHorizon = 0;
	mdCatchNow();
	settled = false;
}

// The ports.

void mdVdpReadDataBegin(void) {
	mdVdpSync();
	v.command.latch = 0;
	v.command.ready = 0;
}

bool mdVdpPrefetchFull(void) {
	mdVdpSync();
	if (lineEngine()) {
		// (Balanced and Fast: fetched at once, for the Z80 as for the 68000: mdVdpRead)
		while (!slotFull(&v.prefetch.slot)) {
			prefetchRun();
		}
	}
	return slotFull(&v.prefetch.slot);
}

u16 mdVdpReadDataEnd(void) {
	mdVdpSync();
	v.command.address = (v.command.address + v.command.increment) & 0x1ffff;
	v.command.ready = 0;
	prefetchRead(v.command.target);
	return v.prefetch.slot.data;
}

void mdVdpWriteDataBegin(void) {
	mdVdpSync();
	v.command.latch = 0;
	v.command.ready = 1;
}

bool mdVdpFifoFull(void) {
	mdVdpSync();
	return fifoFull();
}

void mdVdpWriteDataEnd(u16 data) {
	mdVdpSync();
	if (lineEngine()) {
		// (Balanced and Fast: written at once, for the Z80 as for the 68000: mdVdpWrite)
		lineWrite(v.command.target, v.command.address, data);
		v.command.address = (v.command.address + v.command.increment) & 0x1ffff;
		if (v.command.pending && v.dma.mode == 2) {
			v.dma.data = v.command.target == 1 ? data : v.fifo.slots[0].data;
			v.dma.read = 1;
			v.dma.wait = 0;
			lineDma();
		}
		return;
	}
	fifoWrite(v.command.target, v.command.address, data);
	v.command.address = (v.command.address + v.command.increment) & 0x1ffff;
}

static u16 readControlPort(void) {
	v.command.latch = 0;
	u16 result = 0;
	result |= (u16) (pal() << 0);
	result |= (u16) ((v.command.pending || (arq_genMode != MODE_EXACT && md.cpuThread.clock < lineDmaBusy)) << 1);
	result |= (u16) (v.state.hblank << 2);
	result |= (u16) ((v.state.vblank || !displayEnable()) << 3);
	result |= (u16) (((v.io.interlaceMode & 1) && v.state.field) << 4);
	result |= (u16) (v.sprite.collision << 5);
	result |= (u16) (v.sprite.overflow << 6);
	result |= (u16) (v.irq.vblank.pending << 7);
	if (arq_genMode != MODE_EXACT) {
		result |= (u16) ((md.cpuThread.clock < lineFifo[0]) << 8);
		result |= (u16) ((md.cpuThread.clock >= lineFifo[3]) << 9);
	} else {
		result |= (u16) (fifoFull() << 8);
		result |= (u16) (fifoEmpty() << 9);
	}
	result |= md.cpu.m68k.r.irc & 0xfc00;  // open bus
	v.sprite.collision = 0;
	v.sprite.overflow = 0;
	return result;
}

static u16 readCounters(void) {
	if (v.io.counterLatch) {
		return v.state.counterLatchValue;
	}
	return liveCounters();
}

static u16 liveCounters(void) {
	u32 count = v.state.vcounter;
	if (v.io.interlaceMode & 1) {
		if (v.io.interlaceMode & 2) {
			count = count << 1 & 0x1ff;
		}
		count = (count & ~1u) | (count >> 8 & 1);
	}
	return (u16) (count << 8 | hcounter());
}

static void writeControlPort(u16 data) {
	// The second half of a command.
	if (v.command.latch) {
		v.command.latch = 0;
		v.command.address = (v.command.address & 0x3fff) | BITS(data, 0, 2) << 14;
		v.command.target = (u8) ((v.command.target & 3) | BITS(data, 4, 5) << 2);
		v.command.ready = BIT(data, 6) | (v.command.target & 1);
		v.command.pending |= BIT(data, 7) & v.dma.enable;
		prefetchRead(v.command.target);
		if (v.command.pending && v.dma.mode != 2) {
			// (This preload is tuned on the direct colour DMA demos.)
			if (v.dma.mode < 2) {
				v.dma.preload = 7;
			}
			v.dma.read = 0;
			v.dma.wait = 0;
		}
		dmaSynchronize();
		return;
	}

	v.command.target = (u8) ((v.command.target & 12) | BITS(data, 14, 15));
	v.command.ready = 1;

	// The first half of a command.
	if (BITS(data, 14, 15) != 2) {
		v.command.address = (v.command.address & ~0x3fffu) | BITS(data, 0, 13);
		v.command.latch = 1;
		return;
	}

	// A register (d13 is ignored).
	u32 reg = BITS(data, 8, 12);
	if (!v.io.videoMode5 && reg > 0xa) {
		return;
	}
	switch (reg) {
	case 0x00:
		v.io.displayOverlayEnable = BIT(data, 0);
		if (!v.io.counterLatch && BIT(data, 1)) {
			v.state.counterLatchValue = readCounters();
		}
		v.io.counterLatch = BIT(data, 1);
		v.io.videoMode4 = BIT(data, 2);
		v.irq.hblank.enable = BIT(data, 4);
		v.irq.delay = h40() ? 3 : 2;
		v.io.leftColumnBlank = BIT(data, 5);
		return;
	case 0x01:
		v.io.videoMode5 = BIT(data, 2);
		if (v.io.overscan ^ BIT(data, 3)) {
			v.io.overscan = BIT(data, 3);
			vblankcheck();
		}
		v.dma.enable = BIT(data, 4);
		v.irq.vblank.enable = BIT(data, 5);
		v.irq.delay = h40() ? 3 : 2;
		v.io.displayEnable = BIT(data, 6);
		v.vram.mode = BIT(data, 7);
		return;
	case 0x02:
		v.layerA.nametableAddress = (u16) ((v.layerA.nametableAddress & 0x0fff) | BITS(data, 3, 6) << 12);
		return;
	case 0x03:
		v.window.nametableAddress = (u16) ((v.window.nametableAddress & 0x03ff) | BITS(data, 1, 6) << 10);
		return;
	case 0x04:
		v.layerB.nametableAddress = (u16) ((v.layerB.nametableAddress & 0x0fff) | BITS(data, 0, 3) << 12);
		return;
	case 0x05:
		v.sprite.nametableAddress = (u16) ((v.sprite.nametableAddress & 0x00ff) | BITS(data, 0, 7) << 8);
		return;
	case 0x06:
		v.sprite.generatorAddress = (u16) ((v.sprite.generatorAddress & 0x7fff) | BIT(data, 5) << 15);
		return;
	case 0x07:
		v.io.backgroundColor = BITS(data, 0, 5);
		return;
	case 0x0a:
		v.irq.hblank.frequency = BITS(data, 0, 7);
		return;
	case 0x0b:
		v.layers.hscrollMode = BITS(data, 0, 1);
		v.layers.vscrollMode = BIT(data, 2);
		v.irq.external.enable = BIT(data, 3);
		return;
	case 0x0c:
		v.io.displayWidth = BIT(data, 0);
		v.io.interlaceMode = BITS(data, 1, 2);
		v.io.shadowHighlightEnable = BIT(data, 3);
		v.io.externalColorEnable = BIT(data, 4);
		v.io.hsync = BIT(data, 5);
		v.io.vsync = BIT(data, 6);
		v.io.clockSelect = BIT(data, 7);
		return;
	case 0x0d:
		v.layers.hscrollAddress = (u16) (BITS(data, 0, 6) << 9 & 0x7fff);
		return;
	case 0x0e:
		// Bit 0 moves plane A into the extended VRAM; bit 4 plane B, if bit 0 is set too.
		v.layerA.generatorAddress = (u16) ((v.layerA.generatorAddress & 0x7fff) | BIT(data, 0) << 15);
		v.layerB.generatorAddress = (u16) ((v.layerB.generatorAddress & 0x7fff) | (BIT(data, 4) && BIT(data, 0)) << 15);
		return;
	case 0x0f:
		v.command.increment = BITS(data, 0, 7);
		return;
	case 0x10:
		v.layers.nametableWidth = BITS(data, 0, 1);
		v.layers.nametableHeight = BITS(data, 4, 5);
		return;
	case 0x11:
		v.window.io.hoffset = (u16) (BITS(data, 0, 4) << 4);
		v.window.io.hdirection = BIT(data, 7);
		return;
	case 0x12:
		v.window.io.voffset = (u16) (BITS(data, 0, 4) << 3);
		v.window.io.vdirection = BIT(data, 7);
		return;
	case 0x13:
		v.dma.length = (u16) ((v.dma.length & 0xff00) | BITS(data, 0, 7));
		return;
	case 0x14:
		v.dma.length = (u16) ((v.dma.length & 0x00ff) | BITS(data, 0, 7) << 8);
		return;
	case 0x15:
		v.dma.source = (v.dma.source & ~0xffu) | BITS(data, 0, 7);
		return;
	case 0x16:
		v.dma.source = (v.dma.source & ~0xff00u) | BITS(data, 0, 7) << 8;
		return;
	case 0x17:
		v.dma.source = (v.dma.source & 0xffff) | BITS(data, 0, 5) << 16;
		v.dma.mode = BITS(data, 6, 7);
		return;
	}
}

// The address is already down to $c00000-c0001f.
u16 mdVdpRead(unsigned upper, unsigned lower, u32 address, u16 data) {
	mdVdpSync();
	(void) upper, (void) lower;
	switch (address & 0x1c) {
	case 0x00:
		mdVdpReadDataBegin();
		if (lineEngine()) {
			while (!slotFull(&v.prefetch.slot)) {
				prefetchRun();
			}
		}
		while (!mdVdpPrefetchFull()) {
			mdCpuWait(1);
		}
		return mdVdpReadDataEnd();
	case 0x04:
		return readControlPort();
	case 0x08:
	case 0x0c:
		return readCounters();
	}
	// Reading the PSG should lock the machine up; the test ports read nothing.
	return data;
}

void mdVdpWrite(unsigned upper, unsigned lower, u32 address, u16 data) {
	mdVdpSync();
	(void) upper;
	switch (address & 0x1c) {
	case 0x00:
		mdVdpWriteDataBegin();
		if (lineEngine()) {
			lineFifoWrite(v.command.target);
			lineWrite(v.command.target, v.command.address, data);
			v.command.address = (v.command.address + v.command.increment) & 0x1ffff;
			if (v.command.pending && v.dma.mode == 2) {
				v.dma.data = v.command.target == 1 ? data : v.fifo.slots[0].data;
				v.dma.read = 1;
				v.dma.wait = 0;
				lineDma();
			}
			return;
		}
		if (mdVdpFifoFull()) {
			md.bus.acquired |= MD_BUS_VDPFIFO;
			while (mdVdpFifoFull()) {
				mdCpuWait(1);
			}
			md.bus.acquired &= ~(u32) MD_BUS_VDPFIFO;
		}
		mdVdpWriteDataEnd(data);
		return;
	case 0x04:
		writeControlPort(data);
		if (lineEngine()) {
			if (v.command.pending && v.dma.mode != 2) {
				v.dma.wait = 0;
				lineDma();
			}
			lineEnablePoll();
		}
		return;
	case 0x10:
	case 0x14:
		// A byte written to an even address doesn't reach the PSG.
		if (lower) {
			u64 due = arq_genMode != MODE_EXACT ? md.apuThread.clock : mdSoundDue;
			if (arq_genMode != MODE_EXACT && md.active == MD_ACTIVE_APU && md.psgThread.clock < due) {
				mdPsgRunTo(due);  // Balanced and Fast: the PSG is behind the Z80 that writes to it
			}
			if (mdRenderPsg()) {
				mdRenderPsgWrite((u8) data);
			} else {
				sn76489Write(&v.psg.chip, (u8) data);
			}
		}
		return;
	case 0x18:
		v.test.address = BITS(data, 0, 3);
		return;
	case 0x1c:
		if (v.test.address == 0) {
			v.dac.test.disableLayers = BIT(data, 6);
			v.dac.test.forceLayer = BITS(data, 7, 8);
			if (v.psg.test.volumeOverride != BIT(data, 9) && mdRenderFm()) {
				mdRenderFence();  // (the PSG back from the sound thread, which makes it without the override)
			}
			v.psg.test.volumeOverride = BIT(data, 9);
			v.psg.test.volumeChannel = BITS(data, 10, 11);
			v.sprite.test.disablePhase1 = BIT(data, 12);
			v.sprite.test.disablePhase2 = BIT(data, 13);
			v.sprite.test.disablePhase3 = BIT(data, 14);
		}
		return;
	}
}

// The PSG.

void (*mdPsgRepeat)(double sample, u32 count);

// Steps of a PSG (v.psg.chip, or the sound thread's copy), each one's sample given: those in which nothing
// it gives changes at once.
void mdPsgSteps(struct Sn76489* chip, u32 steps, bool override) {
	while (steps) {
		u8 channels[4];
		u32 quiet = override ? 0 : sn76489Quiet(chip);
		if (quiet && steps > 1) {
			// As many of them as come before the last, each the same sample, at once.
			u32 run = steps - 1 < quiet ? steps - 1 : quiet;
			for (int n = 0; n < 3; ++n) {
				channels[n] = chip->tone[n].output ? chip->tone[n].volume : 15;
			}
			channels[3] = chip->noise.output ? chip->noise.volume : 15;
			sn76489Skip(chip, run);
			double output = 0.0;
			for (int n = 0; n < 4; ++n) {
				output += sn76489Level(chip, v.psg.volume, channels, n);
			}
			if (md.psgSample && mdPsgRepeat) {
				mdPsgRepeat(output / 4.0 * 0.625, run);
			} else if (md.psgSample) {
				for (u32 n = 0; n < run; ++n) {
					md.psgSample(output / 4.0 * 0.625);
				}
			}
			steps -= run;
		}
		sn76489Clock(chip, channels);
		if (override) {
			channels[0] = channels[1] = channels[2] = channels[3] = channels[v.psg.test.volumeChannel];
		}
		double output = 0.0;
		output += sn76489Level(chip, v.psg.volume, channels, 0);
		output += sn76489Level(chip, v.psg.volume, channels, 1);
		output += sn76489Level(chip, v.psg.volume, channels, 2);
		output += sn76489Level(chip, v.psg.volume, channels, 3);
		if (md.psgSample) {
			md.psgSample(output / 4.0 * 0.625);
		}
		steps--;
	}
}

// The PSG up to a clock: its steps until one ends past it (at least one). In Fast with a sound thread, made
// there.
void mdPsgRunTo(u64 until) {
	u64 step = md.psgThread.scalar * 16;
	u32 steps = until < md.psgThread.clock ? 1 : (u32) ((until - md.psgThread.clock) / step) + 1;
	md.psgThread.clock += step * steps;
	if (mdRenderPsg()) {
		mdRenderPsgRun(steps);
	} else {
		mdPsgSteps(&v.psg.chip, steps, v.psg.test.volumeOverride);
	}
}

void mdVdpUnsettle(void) {
	settled = false;
	plain = 0;
	spriteOrderStale = true;
	spriteDrawnFirst = 0, spriteDrawnEnd = 512;
}

void mdVdpPower(bool reset) {
	settled = false;
	plain = 0;
	threadFrequency(&md.vdpThread, md.frequency);
	v.pc = 0;

	if (!reset) {
		memset(v.vram.memory, 0, sizeof(v.vram.memory));
		memset(v.vsram.memory, 0, sizeof(v.vsram.memory));
		memset(v.cram.memory, 0, sizeof(v.cram.memory));
		mdRenderSync();
	}
	v.vram.mode = 0;
	v.vram.refreshing = 0;
	v.cram.bus.active = 0;
	v.cram.bus.data = 0;
	memset(&v.command, 0, sizeof(v.command));
	memset(&v.io, 0, sizeof(v.io));
	memset(&v.test, 0, sizeof(v.test));
	memset(&v.latch, 0, sizeof(v.latch));
	memset(&v.state, 0, sizeof(v.state));

	mdRenderFence();  // (the PSG back from the sound thread)
	sn76489Power(&v.psg.chip);
	threadFrequency(&md.psgThread, md.frequency / 15.0);
	memset(&v.psg.test, 0, sizeof(v.psg.test));
	for (int level = 0; level < 15; ++level) {
		v.psg.volume[level] = pow(2, level * -2.0 / 6.0);
	}
	v.psg.volume[15] = 0;

	memset(&v.irq, 0, sizeof(v.irq));
	memset(&v.prefetch, 0, sizeof(v.prefetch));
	v.prefetch.slot.upper = 1;
	v.prefetch.slot.lower = 1;
	memset(&v.fifo, 0, sizeof(v.fifo));

	// (ares leaves the preload as it was.)
	v.dma.active = 0;
	v.dma.mode = 0;
	v.dma.source = 0;
	v.dma.length = 0;
	v.dma.data = 0;
	v.dma.wait = 1;
	v.dma.read = 0;
	v.dma.enable = 0;

	memset(&v.layers, 0, sizeof(v.layers));
	memset(&v.window, 0, sizeof(v.window));
	memset(&v.layerA, 0, sizeof(v.layerA));
	memset(&v.layerB, 0, sizeof(v.layerB));
	memset(&v.sprite, 0, sizeof(v.sprite));
	spriteOrderStale = true;
	memset(&v.dac.test, 0, sizeof(v.dac.test));
	v.dac.pixels = -1;
	v.dac.active = -1;
}

static bool refreshSlot(u32 slot, bool wide, u32 steps) {
	return (slot < (wide ? 160u : 128u) && (slot & 31) == 25) || (slot == steps - 7 && !displayEnable());
}

// Whether at (in the threads' time) is on a refresh slot. The line engine has no slots: at is placed in
// its line as linePlace does, and the slots are line()'s refresh slots.
bool mdVdpRefreshing(u64 at) {
	mdVdpSync();
	if (!lineEngine() || (v.pc != 1 && v.pc != 2)) {
		return v.vram.refreshing;
	}
	bool wide = v.latch.displayWidth;
	u64 len = (u64) lineClocks(wide) * md.vdpThread.scalar, start = lineStart();
	u64 into = at >= start ? (at - start) % len : len - 1 - (start - at - 1) % len;
	u32 steps = wide ? 210 : 171, slot = (u32) (into / md.vdpThread.scalar * steps / lineClocks(wide));
	return refreshSlot(slot, wide, steps);
}

// The threads' time up to which mdVdpRefreshing() answers as at at, the VDP left where it is (at when
// that can't be told, UINT64_MAX when the answer stays).
u64 mdVdpRefreshUntil(u64 at) {
	if (!lineEngine()) {
		return at;
	}
	if (v.pc != 1 && v.pc != 2) {
		return UINT64_MAX;
	}
	bool wide = v.latch.displayWidth;
	u32 clocks = lineClocks(wide), steps = wide ? 210 : 171;
	u64 scalar = md.vdpThread.scalar, len = (u64) clocks * scalar, start = lineStart();
	u64 into = at >= start ? (at - start) % len : len - 1 - (start - at - 1) % len;
	u32 slot = (u32) (into / scalar * steps / clocks);
	bool now = refreshSlot(slot, wide, steps);
	for (u32 s = slot + 1; s <= slot + steps; s++) {
		if (refreshSlot(s % steps, wide, steps) != now) {
			u64 begin = (u64) (s / steps) * len + ((u64) (s % steps) * clocks + steps - 1) / steps * scalar;
			return at + (begin - into);
		}
	}
	return UINT64_MAX;
}

// A state's, brought into range: a damaged one's counters could miss the values that end a line or a frame, and
// the frame never end, and the places in the picture and in the tables could lie outside them.
void mdVdpLoaded(void) {
	// Its registers and flags, to the bits a write to them leaves. (A picture of neither height, for one,
	// would never come to its last line.)
	v.io.overscan &= 1, v.io.displayEnable &= 1, v.io.displayWidth &= 1, v.io.clockSelect &= 1, v.io.interlaceMode &= 3;
	v.io.backgroundColor &= 63, v.io.shadowHighlightEnable &= 1, v.io.externalColorEnable &= 1, v.io.leftColumnBlank &= 1;
	v.latch.displayWidth &= 1, v.latch.clockSelect &= 1, v.latch.displayEnable &= 1;
	v.state.hblank &= 1, v.state.vblank &= 1;
	v.vram.mode &= 1, v.layers.hscrollMode &= 3, v.layers.vscrollMode &= 1, v.layers.nametableWidth &= 3, v.layers.nametableHeight &= 3;
	v.layerA.generatorAddress &= 0x8000, v.layerB.generatorAddress &= 0x8000, v.sprite.generatorAddress &= 0x8000;
	v.dma.mode &= 3, v.command.target &= 15, v.command.address &= 0x1ffff;
	// The FIFO fills from its first slot: one waiting behind an empty one would never be reached, and the
	// FIFO full for ever.
	v.prefetch.slot.upper &= 1, v.prefetch.slot.lower &= 1, v.prefetch.slot.target &= 15;
	for (unsigned n = 0; n < 4; ++n) {
		struct MdVdpSlot* slot = &v.fifo.slots[n];
		// (its lower half goes first, so one with only that left would be gone without the others moving up)
		slot->upper = slot->upper || slot->lower, slot->lower = slot->lower != 0, slot->target &= 15;
		if (n && slotEmpty(slot - 1)) {
			slot->upper = slot->lower = 0;
		}
	}
	for (unsigned n = 0; n < 80; ++n) {
		v.sprite.cache[n].link &= 0x7f, v.sprite.cache[n].width &= 3, v.sprite.cache[n].height &= 3;
	}
	for (unsigned n = 0; n < 21; ++n) {
		v.sprite.mappings[n].width &= 3, v.sprite.mappings[n].height &= 3, v.sprite.mappings[n].palette &= 3, v.sprite.mappings[n].priority &= 1;
	}
	v.sprite.mappings[20].valid = 0;  // (one past the most a line has: where its patterns end)
	for (unsigned n = 0; n < 20; ++n) {
		v.sprite.visible[n] = v.sprite.visible[n] < 80 ? v.sprite.visible[n] : 0;
	}
	v.sprite.visibleLink = v.sprite.visibleLink < 80 ? v.sprite.visibleLink : 0;
	v.state.vcounter &= 0x1ff;
	if (v.state.topline > 0x1ff || v.state.bottomline > 0x1ff) {
		updateScreenParams();
	}
	v.state.field &= 1, v.state.edclkPos %= 17;
	v.latch.interlace &= 1, v.latch.overscan &= 1;
	v.psg.test.volumeChannel &= 3;
	v.sprite.visibleCount = v.sprite.visibleCount > 20 ? 20 : v.sprite.visibleCount;
	v.sprite.mappingCount = v.sprite.mappingCount > 20 ? 20 : v.sprite.mappingCount;
	v.sprite.patternIndex = v.sprite.patternIndex > 20 ? 20 : v.sprite.patternIndex;
	v.block = v.block < 0 || v.block > 20 ? 20 : v.block;
	v.cycle = v.cycle < 0 || v.cycle > 32 ? 32 : v.cycle;
	// The line's place: one of the two a row starts at, and as far on as its columns drawn (all, in Fast).
	i32 const pixels = v.dac.pixels, dot = v.latch.displayWidth ? 4 : 5, columns = v.latch.displayWidth ? 20 : 16;
	bool fits = pixels == -1 || (pixels >= 0 && pixels < (i32) (md.rows * MD_SCREEN_WIDTH) && pixels % MD_SCREEN_WIDTH <= 53);
	if (fits && pixels >= 0 && v.pc) {
		i32 const drawn = v.dac.active - pixels - 13 * dot;
		fits = drawn >= 0 && drawn % (16 * dot) == 0 && drawn <= columns * 16 * dot && (v.fastLine || v.pc <= 2 || drawn <= (v.block + 1) * 16 * dot);
	}
	if (!fits) {
		v.dac.pixels = v.dac.active = -1;
	}
}
