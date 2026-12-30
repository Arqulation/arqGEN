// statefuzz: save states checked as they load, for a run under the sanitizers:
//
//   statefuzz SYSTEM DIR MODE [ARG]
//
// SYSTEM is md, x32 (with the 32X's boot ROMs in DIR), ms, sg or se (System E, on a blank board ROM: DIR
// unused); DIR holds the game as game.bin. MODE:
//   save FILE   300 frames run, then a state written to FILE
//   load FILE   10 frames run, FILE loaded (it has to load), 120 more run
//   round       300 frames run, a state saved, loaded and saved again: the same bytes; 120 more run
//   craft NAME  300 frames run, a state saved and spoilt as NAME says, then loaded and run on. It passes
//               if the load refused it (where it may) or put it right (read back after), and nothing the
//               sanitizers watch went wrong.
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "md/m32x.h"
#include "md/md.h"
#include "ms/ms.h"
#include "sg/sg.h"

static void noMono(double sample) {
	(void) sample;
}
static void noStereo(double left, double right) {
	(void) left, (void) right;
}
static void noRepeat(double left, double right, u32 count) {
	(void) left, (void) right, (void) count;
}

static u8 rom[8 << 20];
static size_t romSize;
static const char* machine;

static bool readFile(const char* dir, const char* name, u8* to, size_t size, size_t* got) {
	char path[4096];
	snprintf(path, sizeof(path), "%s/%s", dir, name);
	FILE* f = fopen(path, "rb");
	if (!f) {
		fprintf(stderr, "can't open %s\n", path);
		return false;
	}
	size_t n = fread(to, 1, size, f);
	fclose(f);
	if (got) {
		*got = n;
	}
	return got || n == size;
}

static bool is(const char* name) {
	return !strcmp(machine, name);
}
// The Master System's state functions: a Master System, or System E's two.
static bool msLike(void) {
	return is("ms") || is("se");
}

static void frames(int count) {
	for (int n = 0; n < count; ++n) {
		if (is("ms")) {
			msRunFrame();
		} else if (is("se")) {
			systemERunFrame();
		} else if (is("sg")) {
			sgRunFrame();
		} else {
			mdRunFrame();
		}
	}
}

static size_t stateSize(void) {
	return msLike() ? msStateSize() : is("sg") ? sgStateSize() : mdStateSize();
}
static void stateSave(u8* state) {
	if (msLike()) {
		msStateSave(state);
	} else if (is("sg")) {
		sgStateSave(state);
	} else {
		mdStateSave(state);
	}
}
static bool stateLoad(const u8* state, size_t size) {
	return msLike() ? msStateLoad(state, size) : is("sg") ? sgStateLoad(state, size) : mdStateLoad(state, size);
}

static bool load(const char* dir) {
	if (is("se")) {
		// A board ROM of zeros (the Z80 runs NOPs): enough to save, spoil and load its state.
		static u8 blank[0x30000];
		msConsoles[0].psgSample = noStereo, msConsoles[0].psgRepeat = NULL;
		msConsoles[1].psgSample = NULL, msConsoles[1].psgRepeat = NULL;
		return systemELoad(blank, sizeof(blank), NULL, 0, 0, 0xff, 0xff);
	}
	if (!readFile(dir, "game.bin", rom, sizeof(rom), &romSize)) {
		return false;
	}
	if (is("ms")) {
		ms.psgSample = noStereo, ms.psgRepeat = noRepeat, ms.opllSample = noMono;
		struct MsGame game;
		msIdentify(rom, romSize, false, true, &game);
		return msLoad(MS_MASTER_SYSTEM_I, msRegion(game.regions), rom, romSize, &game, NULL, 0);
	}
	if (is("sg")) {
		sg.psgSample = noMono;
		return sgLoad(rom, romSize, SG_NTSC);
	}
	md.psgSample = noMono, md.opn2Sample = noStereo, md.megasdSample = noStereo;
	mdSetPads(MD_PAD_CONTROL, MD_PAD_CONTROL);
	if (is("x32")) {
		static u8 vectors[256], master[2048], slave[1024];
		if (!readFile(dir, "32X_G_BIOS.BIN", vectors, sizeof(vectors), NULL) || !readFile(dir, "32X_M_BIOS.BIN", master, sizeof(master), NULL) ||
		    !readFile(dir, "32X_S_BIOS.BIN", slave, sizeof(slave), NULL)) {
			return false;
		}
		m32x.pwmSample = noStereo;
		return mdLoad32x(rom, romSize, "game.32x", vectors, master, slave, -1);
	}
	return mdLoad(rom, romSize, "game.md", -1);
}

// The headers the states start with (md.c, ms.c and sg.c StateHeader).
enum { MD_HEADER = 8 + 4 * 4, MS_HEADER = 8 + 4 * 4, MS_OUTPUT = 8 + 3 * 4, SG_HEADER = 8 + 3 * 4 };
// Where the 32X's bus fields sit in a Mega Drive state with a 32X (m32x.c stateBus).
static size_t busAt(void) {
	return MD_HEADER + sizeof(struct Md) + sizeof(m32x) + sizeof(m32xSdram);
}

static int bad;
#define WANT(cond)                                                     \
	do {                                                               \
		if (!(cond)) {                                                 \
			fprintf(stderr, "statefuzz: not put right: %s\n", #cond); \
			bad = 1;                                                   \
		}                                                              \
	} while (0)

static u8 byteOf(const void* p) {
	u8 b;
	memcpy(&b, p, 1);
	return b;
}

static void spoilZ80(struct Z80* z) {
	z->cf = z->zf = z->iff1 = 7;
	z->im = 9, z->prefix = 9, z->mosfet = 9;
}
static void wantZ80(const struct Z80* z) {
	WANT(z->cf <= 1 && z->zf <= 1 && z->iff1 <= 1 && z->im <= 2 && z->prefix <= 2 && z->mosfet <= 1);
}
static void spoilPsg(struct Sn76489* p) {
	p->tone[0].volume = p->noise.volume = 200;
	p->latch.channel = 200;
	p->noise.rate = 200;
}
static void wantPsg(const struct Sn76489* p) {
	WANT(p->tone[0].volume <= 15 && p->noise.volume <= 15 && p->latch.channel <= 3 && p->noise.rate <= 3);
}

static void spoilOpll(struct Opll* y) {
	y->tremoloClock = y->vibratoClock = 0xffff, y->noise = 0;
	memset(y->slots, 0xc8, sizeof(y->slots));
}
static void wantOpll(const struct Opll* y) {
	const struct OpllSlot* s = &y->slots[3];
	WANT(y->tremoloClock < 210 * 64 && y->vibratoClock < 8192 && y->noise && s->state <= 4 && s->low <= 3 && s->divider <= 13 && s->waveform <= 1 &&
	     s->feedback <= 7 && s->envelope <= 127 && s->phase < 1u << 19);
}

// A field of a machine's struct as it sits in the state, rows of the picture left out (ms.c).
static size_t rowsGone(const struct Ms* m) {
	u32 const rows = m->drawnFirst <= m->drawnLast ? m->drawnLast - m->drawnFirst + 1 : 0;
	return rows;
}

static int craft(const char* name) {
	size_t const size = stateSize();
	u8* state = malloc(size);
	stateSave(state);
	bool refusable = false;  // a state the load may refuse (refused, it passes)
	if (is("md") || is("x32")) {
		struct Md* m = malloc(sizeof(*m));
		memcpy(m, state + MD_HEADER, sizeof(*m));
		if (!strcmp(name, "md-cart")) {
			// Save RAM said to be there and everywhere, through masks that reach anywhere; the SPI EEPROM's
			// board, with its address and page count past its own.
			m->cart.ramMode = 1, m->cart.ramEnable = m->cart.ramWritable = 1;
			m->cart.sramAddr = 0x200000, m->cart.sramSize = 0x200000;
			m->cart.ramMask = m->cart.romMask = ~0u;
			m->cart.ramSize = m->cart.romSize = 0x7fffffff;
			m->cart.board = MD_BOARD_T5740;
			m->cart.spi.address = 0xffff, m->cart.spi.pageCount = 200, m->cart.spi.inBits = m->cart.spi.outBits = 200;
		} else if (!strcmp(name, "md-chips")) {
			spoilZ80(&m->apu.z80);
			spoilZ80(&m->apu.start);
			spoilPsg(&m->vdp.psg.chip);
			struct Ym2612* y = &m->opn2.chip;
			y->lfo.enable = 1, y->lfo.rate = 200;
			y->envelope.divider = 99;
			y->channels[0].vibrato = 200, y->channels[0].tremolo = 200, y->channels[0].algorithm = 200;
			struct Ym2612Operator* op = &y->channels[0].operators[0];
			op->octave.value = op->octave.reload = 200, op->keyScale = 0xff, op->envelope.rateScaling = 200, op->envelope.divider = 99;
			op->envelope.state = 200, op->tremoloEnable = 200;
			memset(&m->cpu.m68k.r.c, 5, 1);
			m->cpu.m68k.r.i = 200;
		} else if (!strcmp(name, "md-apulog")) {
			// The Z80 said to be inside an instruction with far more bus events done than its log of 64
			// replayed values could answer, and the log fuller than it holds.
			m->apu.running = 1, m->apu.stage = 0;
			m->apu.done = 60000, m->apu.at = 0;
			m->apu.logged = 200, m->apu.logAt = 0;
		} else if (!strcmp(name, "md-code") || !strcmp(name, "md-code-run") || !strcmp(name, "md-code-repeat")) {
			// The coded pictures at the state's end (256 KiB: their word count, what they keep, the code):
			// said to run past the reserve; a run past a row's end; a row "over again" with none before.
			u32 words[4] = {~0u, 3, 0, 0};
			if (!strcmp(name, "md-code-run")) {
				words[0] = 2, words[2] = 1494u << 21 | 5, words[3] = 5u << 21 | 5;
			} else if (!strcmp(name, "md-code-repeat")) {
				words[0] = 2, words[2] = 1, words[3] = 1;
			}
			m->drawnFirst = 0, m->drawnLast = 3;  // rows to decode
			memcpy(state + size - 256 * 1024, words, sizeof(words));
			refusable = true;
		} else if (strcmp(name, "x32-bus")) {
			fprintf(stderr, "no such spoiling: %s\n", name);
			return 2;
		}
		memcpy(state + MD_HEADER, m, sizeof(*m));
		free(m);
		if (!strcmp(name, "x32-bus")) {
			// The bus's time far past the master's, and a mode there isn't where a state had its lock.
			i32 const far = 0x7fff0000;
			u32 const mode = 0xff;
			memcpy(state + busAt(), &far, 4);
			memcpy(state + busAt() + 8, &mode, 4);
		}
	} else if (is("se")) {
		if (strcmp(name, "se-vram")) {
			fprintf(stderr, "no such spoiling: %s\n", name);
			return 2;
		}
		// Which bank each VDP has in its video RAM: neither of its two. (The board's fields end the state.)
		struct SystemE* e = malloc(sizeof(*e));
		memcpy(e, state + size - sizeof(*e), sizeof(*e));
		e->vramIn[0] = e->vramIn[1] = 5;
		memcpy(state + size - sizeof(*e), e, sizeof(*e));
		free(e);
	} else if (is("ms")) {
		size_t const before = offsetof(struct Ms, screens), after = before + sizeof(ms.screens);
		struct Ms* m = malloc(sizeof(*m));
		u8* at = state + MS_HEADER;
		memcpy(m, at, before);
		memcpy((u8*) m + after, at + before, sizeof(*m) - after);
		if (!strcmp(name, "ms-rows")) {
			// The rows of the picture said to start far past its end.
			size_t const rows = rowsGone(m);
			if (!rows) {
				fprintf(stderr, "no rows drawn to spoil\n");
				return 2;
			}
			m->drawnFirst = 100000, m->drawnLast = 100000 + (u32) rows - 1;
			refusable = true;
		} else if (!strcmp(name, "ms-output")) {
			u32 const output = 0x7ffffff0u;  // the VDP's place in the picture, far past it
			memcpy(state + MS_OUTPUT, &output, 4);
			refusable = true;
		} else if (!strcmp(name, "ms-cart")) {
			m->cart.romMask = m->cart.ramMask = m->bios.mask = ~0u;
			m->cart.romSize = m->cart.ramSize = 0x7fffffff;
			memset(m->cart.romBank, 0xff, sizeof(m->cart.romBank));
		} else if (!strcmp(name, "ms-chips")) {
			spoilZ80(&m->z80);
			spoilPsg(&m->psg.chip);
			if (m->hasOpll) {
				spoilOpll(&m->opll.chip);
			}
		} else {
			fprintf(stderr, "no such spoiling: %s\n", name);
			return 2;
		}
		memcpy(at, m, before);
		memcpy(at + before, (u8*) m + after, sizeof(*m) - after);
		free(m);
	} else {
		struct Sg* m = malloc(sizeof(*m));
		memcpy(m, state + SG_HEADER, sizeof(*m));
		if (!strcmp(name, "sg-rows")) {
			u32 const rows = m->drawnFirst <= m->drawnLast ? m->drawnLast - m->drawnFirst + 1 : 0;
			if (!rows) {
				fprintf(stderr, "no rows drawn to spoil\n");
				return 2;
			}
			m->drawnFirst = 100000, m->drawnLast = 100000 + rows - 1;
			refusable = true;
		} else if (!strcmp(name, "sg-vdp")) {
			// Partway through a line, drawing far past the picture, sprites zoomed by a shift of 40, and a
			// line past the frame's.
			m->vdp.stage = 1, m->vdp.x = 10;
			m->vdp.dac.output = 0x7fffff00;
			m->vdp.sprite.io.zoom = 40;
			m->vdp.io.vcounter = 60000;
		} else if (!strcmp(name, "sg-cart")) {
			// The cartridge's masks reaching anywhere, its sizes past its own, and another board.
			m->cart.romMask = m->cart.ramMask = ~0u;
			m->cart.romSize = m->cart.ramSize = 0x7fffffff;
			m->cart.ramEnd = 0x1234;
			m->cart.board = SG_BOARD_TAIWAN_B;
		} else if (!strcmp(name, "sg-chips")) {
			spoilZ80(&m->z80);
			spoilPsg(&m->psg.chip);
		} else {
			fprintf(stderr, "no such spoiling: %s\n", name);
			return 2;
		}
		memcpy(state + SG_HEADER, m, sizeof(*m));
		free(m);
	}
	bool const loaded = stateLoad(state, size);
	free(state);
	if (!loaded) {
		printf("%s %s: refused\n", machine, name);
		return refusable ? 0 : 1;
	}
	if (!strncmp(name, "md-code", 7)) {
		printf("%s %s: loaded, and it had to be refused\n", machine, name);
		return 1;
	}
	// What the load left, read back.
	if (!strcmp(name, "md-cart")) {
		WANT(md.cart.ramMask != ~0u && md.cart.romMask != ~0u && md.cart.board != MD_BOARD_T5740 && md.cart.spi.address < 4096 &&
		     md.cart.spi.pageCount <= 32 && md.cart.spi.inBits < 8 && md.cart.spi.outBits < 8);
		// A write and a read where the save RAM was said to be.
		mdCartStandardWrite(1, 1, 0x3ffffe, 0x1234);
		(void) mdCartStandardRead(1, 1, 0x3ffffe, 0);
	} else if (!strcmp(name, "md-chips")) {
		wantZ80(&md.apu.z80);
		wantZ80(&md.apu.start);
		wantPsg(&md.vdp.psg.chip);
		const struct Ym2612* y = &md.opn2.chip;
		const struct Ym2612Operator* op = &y->channels[0].operators[0];
		WANT(y->lfo.rate <= 7 && y->envelope.divider < 3 && y->channels[0].vibrato <= 7 && y->channels[0].tremolo <= 3 &&
		     y->channels[0].algorithm <= 7);
		WANT(op->octave.value <= 7 && op->keyScale <= 0x1f && op->envelope.rateScaling <= 3 && op->envelope.divider <= 11 &&
		     op->envelope.state <= 3 && op->tremoloEnable <= 1);
		WANT(byteOf(&md.cpu.m68k.r.c) <= 1 && md.cpu.m68k.r.i <= 7);
	} else if (!strcmp(name, "md-apulog")) {
		WANT(md.apu.done <= 32 && md.apu.logged <= 32 && md.apu.at <= md.apu.done && md.apu.logAt <= md.apu.logged);
	} else if (!strcmp(name, "se-vram")) {
		WANT(se.vramIn[0] <= 1 && se.vramIn[1] <= 1);
	} else if (!strcmp(name, "sg-cart")) {
		WANT(sg.cart.romMask != ~0u && sg.cart.ramMask != ~0u && sg.cart.board != SG_BOARD_TAIWAN_B && sg.cart.ramEnd != 0x1234);
	} else if (!strcmp(name, "x32-bus")) {
		// Read back from a state saved again.
		u8* again = malloc(stateSize());
		mdStateSave(again);
		i32 time;
		u32 mode;
		memcpy(&time, again + busAt(), 4);
		memcpy(&mode, again + busAt() + 8, 4);
		free(again);
		WANT((mode & 0xff) == (u32) arq_genMode + 1);
		WANT(time < (1 << 23) && time > -(1 << 23));
	} else if (!strcmp(name, "ms-output")) {
		// (the VDP may set its place afresh before it draws: where the load left it, read back)
		u32* const end = ms.canvas + MS_SCREEN_WIDTH * MS_SCREEN_HEIGHT_PAL;
		WANT(!ms.vdp.dac.output || (ms.vdp.dac.output >= ms.canvas && ms.vdp.dac.output < end));
	} else if (!strcmp(name, "ms-cart")) {
		WANT(ms.cart.romMask != ~0u && ms.cart.ramMask != ~0u && ms.bios.mask != ~0u);
	} else if (!strcmp(name, "ms-chips")) {
		wantZ80(&ms.z80);
		wantPsg(&ms.psg.chip);
		if (ms.hasOpll) {
			wantOpll(&ms.opll.chip);
		}
	} else if (!strcmp(name, "sg-vdp")) {
		WANT(sg.vdp.dac.output >= -1 && sg.vdp.dac.output <= 242 * 284 && sg.vdp.sprite.io.zoom <= 1 && sg.vdp.io.vcounter < 262);
	} else if (!strcmp(name, "sg-chips")) {
		wantZ80(&sg.z80);
		wantPsg(&sg.psg.chip);
	}
	frames(30);
	printf("%s %s: loaded, %s\n", machine, name, bad ? "NOT put right" : "put right");
	return bad;
}

static u8* readAll(const char* path, size_t* size) {
	FILE* f = fopen(path, "rb");
	if (!f) {
		return NULL;
	}
	fseek(f, 0, SEEK_END);
	*size = (size_t) ftell(f);
	fseek(f, 0, SEEK_SET);
	u8* data = malloc(*size);
	if (fread(data, 1, *size, f) != *size) {
		free(data);
		data = NULL;
	}
	fclose(f);
	return data;
}

int main(int argc, char** argv) {
	if (argc < 4) {
		fprintf(stderr, "statefuzz SYSTEM DIR MODE [ARG]\n");
		return 2;
	}
	machine = argv[1];
	if (!load(argv[2])) {
		fprintf(stderr, "can't load the game\n");
		return 2;
	}
	const char* mode = argv[3];
	if (!strcmp(mode, "save") && argc > 4) {
		frames(300);
		size_t const size = stateSize();
		u8* state = malloc(size);
		stateSave(state);
		FILE* f = fopen(argv[4], "wb");
		if (!f || fwrite(state, 1, size, f) != size) {
			return 2;
		}
		fclose(f);
		printf("%s: saved %zu bytes\n", machine, size);
		return 0;
	}
	if (!strcmp(mode, "load") && argc > 4) {
		frames(10);
		size_t size;
		u8* state = readAll(argv[4], &size);
		if (!state) {
			return 2;
		}
		if (!stateLoad(state, size)) {
			printf("%s: the older build's state didn't load\n", machine);
			return 1;
		}
		frames(120);
		printf("%s: the older build's state loaded and ran\n", machine);
		return 0;
	}
	if (!strcmp(mode, "round")) {
		frames(300);
		size_t const size = stateSize();
		u8* a = malloc(size);
		stateSave(a);
		if (!stateLoad(a, size)) {
			printf("%s: its own state didn't load\n", machine);
			return 1;
		}
		size_t const again = stateSize();
		u8* b = malloc(again);
		stateSave(b);
		size_t differ = 0, first = 0;
		for (size_t n = 0; n < size && n < again; ++n) {
			if (a[n] != b[n] && !differ++) {
				first = n;
			}
		}
		frames(120);
		if (again != size || differ) {
			printf("%s: saved again, %zu of %zu bytes differ (first at %zu; sizes %zu, %zu)\n", machine, differ, size, first, size, again);
			return 1;
		}
		printf("%s: saved, loaded, saved again: the same %zu bytes\n", machine, size);
		return 0;
	}
	if (!strcmp(mode, "craft") && argc > 4) {
		frames(300);
		return craft(argv[4]);
	}
	fprintf(stderr, "no such mode: %s\n", mode);
	return 2;
}
