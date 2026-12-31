/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Licensed under the GNU General Public License, version 2 or (at your option) any later version: see LICENSE. */

// genrun system game frames: runs a game with no frontend and says what came out, in the form
// tools/ref/aresrun.cpp says it for ares. system: ms or gg.
// env: FRAMELOG (a line per frame: its number and the picture's hash), AUDIOOUT (prefix: each sound
// chip's samples as 16-bit, in <prefix>.<chip>), INPUT=1 (buttons pressed on a schedule), RAWOUT and
// RAWFRAME (one frame's canvas), REGION (NTSC-U, NTSC-J or PAL instead of the game's first choice),
// PPMOUT (the last frame as a picture), NOHASH=1 (no hashes made, for timing), PAD (what is in the
// controller ports: see below), BIOSROM (a Master System's or Game Gear's BIOS), SAVEIN and SAVEOUT
// (see saveIn), TAPE and TYPE (the SC-3000's: see sg1000), MODE (exact, balanced or fast), LOCK=1 with
// LOCKLOG, LOCKROWS and WRITELOG (see lockFrame), THREADS=0 (Fast's lines drawn without a thread)
#include "../src/md/c2.h"
#include "../src/md/m32x.h"
#include "../src/md/mcd.h"
#include "../src/md/md.h"
#include "../src/ms/ms.h"
#include "../src/sg/sg.h"

#include <dirent.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static uint64_t audioHash = 14695981039346656037ull;
static FILE* psgOut;
static FILE* opllOut;
static uint64_t psgSamples, opllSamples;
static bool stereo;

static bool noHash;

// SAVEIN=file: a save file copied into the game's save memory once it is loaded. SAVEOUT=file: the save
// memory written out after the last frame. (For a Mega CD, its backup RAM.)
static void saveIn(u8* memory, size_t size) {
	FILE* f = getenv("SAVEIN") && memory ? fopen(getenv("SAVEIN"), "rb") : NULL;
	if (f) {
		size_t got = fread(memory, 1, size, f);
		(void) got;
		fclose(f);
	}
}

// STATELOAD=file: a save state loaded before the first frame, which is counted as STATEFRAME + 1.
// STATESAVE=file: a state saved after frame STATEFRAME (or STATESAVEAT). AUDIOFROM=n: the sound from
// after frame n on.
static uint64_t stateFrame(void) {
	return getenv("STATEFRAME") ? strtoull(getenv("STATEFRAME"), NULL, 10) : 0;
}

static bool stateLoad(bool (*load)(const u8*, size_t)) {
	FILE* f = fopen(getenv("STATELOAD"), "rb");
	size_t size = 0;
	if (f && !fseek(f, 0, SEEK_END)) {
		size = (size_t) ftell(f);
		rewind(f);
	}
	u8* state = malloc(size + 1);
	size_t got = f ? fread(state, 1, size, f) : 0;
	if (f) {
		fclose(f);
	}
	bool loaded = load(state, got);
	free(state);
	if (!loaded) {
		fprintf(stderr, "can't load the state\n");
	}
	return loaded;
}

static void stateSave(uint64_t frame, size_t (*size)(void), void (*save)(u8*)) {
	if (!getenv("STATESAVE") || frame != (getenv("STATESAVEAT") ? strtoull(getenv("STATESAVEAT"), NULL, 10) : stateFrame())) {
		return;
	}
	size_t bytes = size();
	u8* state = malloc(bytes);
	save(state);
	FILE* f = fopen(getenv("STATESAVE"), "wb");
	if (f) {
		fwrite(state, 1, bytes, f);
		fclose(f);
	}
	free(state);
}

static void saveOut(const u8* memory, size_t size) {
	FILE* f = getenv("SAVEOUT") && memory ? fopen(getenv("SAVEOUT"), "wb") : NULL;
	if (f) {
		fwrite(memory, 1, size, f);
		fclose(f);
	}
}

static uint64_t fnv(uint64_t hash, const void* data, size_t size) {
	if (noHash) {
		return hash;
	}
	const unsigned char* bytes = data;
	while (size--) {
		hash ^= *bytes++;
		hash *= 1099511628211ull;
	}
	return hash;
}

static bool muted;  // AUDIOFROM: no sound written before that frame

// LOCK=1: each frame run in Exact, then again in MODE from the same state, and what came out compared
// (the picture, each sound chip's samples, the work RAM); the run goes on from Exact's. LOCKLOG=file: a
// line for each frame that differs. LOCKROWS=frame: that frame's differences in detail, on stderr, and
// with WRITELOG=file each side's sound chip writes in it. LOCKBASE=1: both runs in MODE (a check of its
// save states).
static int lockSide = -1;  // the run the samples are kept for: 0 Exact's, 1 the other's (-1: not locking)
static int lockChip;       // the chip a sample is from
struct LockSound {
	int16_t* data;
	size_t count, capacity;
};
static struct LockSound lockSound[2][8];

static void sample(FILE* out, double value) {
	int16_t s = (int16_t) lrint(fmax(-32768.0, fmin(32767.0, value * 32768.0)));
	if (lockSide >= 0) {
		struct LockSound* l = &lockSound[lockSide][lockChip];
		if (l->count == l->capacity) {
			l->capacity = l->capacity ? l->capacity * 2 : 4096;
			l->data = realloc(l->data, l->capacity * sizeof(int16_t));
		}
		l->data[l->count++] = s;
		if (lockSide == 1) {
			return;
		}
	}
	audioHash = fnv(audioHash, &s, sizeof(s));
	if (out && !muted) {
		fwrite(&s, sizeof(s), 1, out);
	}
}

static void psgSample(double left, double right) {
	lockChip = 0;
	sample(psgOut, left);
	if (stereo) {
		sample(psgOut, right);
	}
	++psgSamples;
}

static void opllSample(double value) {
	lockChip = 1;
	sample(opllOut, value);
	++opllSamples;
}

static FILE* opnOut;
static uint64_t opnSamples;

static void mdPsgSample(double value) {
	lockChip = 0;
	sample(psgOut, value);
	++psgSamples;
}

static void mdOpn2Sample(double left, double right) {
	lockChip = 1;
	sample(opnOut, left);
	sample(opnOut, right);
	++opnSamples;
}

// A system's side of the lockstep.
struct Lock {
	size_t (*size)(void);
	void (*save)(u8* state);
	bool (*load)(const u8* state, size_t size);
	void (*run)(void);
	u32* (*picture)(void);
	size_t pixels;
	const void* ram;
	size_t ramSize;
};
static int lockMode = MODE_EXACT;  // MODE: balanced, fast or exact
static FILE* writeLog;  // WRITELOG=file with LOCKROWS=frame: each side's sound chip writes in that frame

static void logWrite(int chip, u8 address, u8 data) {
	fprintf(writeLog, "%d chip %d %02x %02x ym %llu psg %llu cpu %llu apu %llu by %d\n", lockSide, chip, address, data,
	        (unsigned long long) (md.opn2Thread.clock / md.opn2Thread.scalar), (unsigned long long) (md.psgThread.clock / md.psgThread.scalar),
	        (unsigned long long) (md.cpuThread.clock / md.cpuThread.scalar), (unsigned long long) (md.apuThread.clock / md.apuThread.scalar), md.active);
}
static FILE* lockLog;
static uint64_t lockFrames, lockPictures, lockSounds, lockRams;

static void lockFrame(uint64_t frame, const struct Lock* l) {
	size_t const size = l->size();
	u8* const before = malloc(size);
	l->save(before);
	for (int side = 0; side < 2; ++side) {
		for (int chip = 0; chip < 8; ++chip) {
			lockSound[side][chip].count = 0;
		}
	}
	arq_genMode = getenv("LOCKBASE") ? (u8) lockMode : MODE_EXACT;  // LOCKBASE=1: both runs in MODE (a state round trip each frame)
	lockSide = 0;
	bool const logging = getenv("WRITELOG") && getenv("LOCKROWS") && frame == strtoull(getenv("LOCKROWS"), NULL, 10);
	if (logging) {
		writeLog = fopen(getenv("WRITELOG"), "w");
		soundWrite = logWrite;
	}
	l->run();
	u32* const picture = malloc(l->pixels * sizeof(u32));
	memcpy(picture, l->picture(), l->pixels * sizeof(u32));
	u8* const ram = malloc(l->ramSize);
	memcpy(ram, l->ram, l->ramSize);
	size_t const afterSize = l->size();
	u8* const after = malloc(afterSize);
	l->save(after);
	l->load(before, size);
	arq_genMode = (u8) lockMode;
	lockSide = 1;
	l->run();
	if (logging) {
		soundWrite = NULL;
		fclose(writeLog);
	}
	size_t pixels = 0, samples = 0, bytes = 0, chipSamples[8] = {0};
	const u32* const other = l->picture();
	for (size_t n = 0; n < l->pixels; ++n) {
		pixels += picture[n] != other[n];
	}
	if (getenv("LOCKROWS") && frame == strtoull(getenv("LOCKROWS"), NULL, 10)) {
		// LOCKROWS=frame: that frame's differing rows, with the first and last differing dot of each
		for (size_t row = 0; row < l->pixels / MD_SCREEN_WIDTH; ++row) {
			int first = -1, last = -1;
			for (int x = 0; x < MD_SCREEN_WIDTH; ++x) {
				if (picture[row * MD_SCREEN_WIDTH + x] != other[row * MD_SCREEN_WIDTH + x]) {
					first = first < 0 ? x : first;
					last = x;
				}
			}
			if (first >= 0) {
				fprintf(stderr, "row %zu dots %d-%d", row, first, last);
				for (int x = first, shown = 0; x <= last && shown < 6; x += 4) {
					if (picture[row * MD_SCREEN_WIDTH + x] != other[row * MD_SCREEN_WIDTH + x]) {
						fprintf(stderr, " [%d: %x %x]", x, picture[row * MD_SCREEN_WIDTH + x], other[row * MD_SCREEN_WIDTH + x]);
						shown++;
					}
				}
				fprintf(stderr, "\n");
			}
		}
	}
	for (int chip = 0; chip < 8; ++chip) {
		const struct LockSound* a = &lockSound[0][chip];
		const struct LockSound* b = &lockSound[1][chip];
		size_t const common = a->count < b->count ? a->count : b->count;
		if (getenv("LOCKROWS") && frame == strtoull(getenv("LOCKROWS"), NULL, 10) && (a->count || b->count)) {
			fprintf(stderr, "chip %d samples %zu %zu", chip, a->count, b->count);
			for (size_t n = 0; n < common; ++n) {
				if (a->data[n] != b->data[n]) {
					fprintf(stderr, " [%zu: %d %d]", n, a->data[n], b->data[n]);
				}
			}
			fprintf(stderr, "\n");
		}
		chipSamples[chip] += (a->count > b->count ? a->count - b->count : b->count - a->count);
		for (size_t n = 0; n < common; ++n) {
			chipSamples[chip] += a->data[n] != b->data[n];
		}
		samples += chipSamples[chip];
	}
	for (size_t n = 0; n < l->ramSize; ++n) {
		bytes += ram[n] != ((const u8*) l->ram)[n];
		if (ram[n] != ((const u8*) l->ram)[n] && getenv("LOCKROWS") && frame == strtoull(getenv("LOCKROWS"), NULL, 10)) {
			fprintf(stderr, "ram %04zx exact %02x other %02x\n", n, ram[n], ((const u8*) l->ram)[n]);
		}
	}
	l->load(after, afterSize);
	memcpy(l->picture(), picture, l->pixels * sizeof(u32));
	arq_genMode = MODE_EXACT;
	lockSide = -1;
	lockFrames++;
	lockPictures += pixels != 0;
	lockSounds += samples != 0;
	lockRams += bytes != 0;
	if (lockLog && (pixels || samples || bytes)) {
		fprintf(lockLog, "%llu picture %zu sound %zu ram %zu chips", (unsigned long long) frame, pixels, samples, bytes);
		for (int chip = 0; chip < 8; ++chip) {
			fprintf(lockLog, " %zu", chipSamples[chip]);
		}
		fprintf(lockLog, "\n");
	}
	free(before), free(after), free(picture), free(ram);
}

static void lockReport(void) {
	if (lockFrames) {
		printf(" lock: picture %llu sound %llu ram %llu of %llu", (unsigned long long) lockPictures, (unsigned long long) lockSounds,
		       (unsigned long long) lockRams, (unsigned long long) lockFrames);
	}
}

static size_t mdLockSize(void) {
	return mdStateSize();
}

static u32* mdLockPicture(void) {
	return md.shown;
}

static const char* const regionNames[] = { "NTSC-J", "NTSC-U", "PAL" };
static const char* const boardNames[] = { "", "Sega", "Codemasters", "Korea", "Zemina", "Zemina_Nemesis", "Janggun", "Hicom", "pak4", "Hap2000", "K188in1" };

// PCLOG and PCTRACE, as tools/ref/aresrun.cpp has them.
static FILE* pcLog;
static FILE* pcTrace;
static uint64_t pcCount, pcHash = 14695981039346656037ull;
static bool pcTracing;

static void mdTrace(u32 pc, u32 extra) {
	pcCount++;
	pcHash = (pcHash ^ pc) * 1099511628211ull;
	pcHash = (pcHash ^ extra) * 1099511628211ull;
	if (pcTracing && pcTrace) {
		fprintf(pcTrace, "%d %06x %08x %llu\n", lockSide, pc, extra, (unsigned long long) (md.cpuThread.clock / md.cpuThread.scalar));
	}
}

static FILE* pcmOut;
static FILE* cddaOut;
static uint64_t pcmSamples, cddaSamples;

static FILE* mdPlusOut;
static uint64_t mdPlusSamples;

static void mdPlusSample(double left, double right) {
	lockChip = 4;
	sample(mdPlusOut, left);
	sample(mdPlusOut, right);
	++mdPlusSamples;
}

static void mcdPcmSample(double left, double right) {
	lockChip = 2;
	sample(pcmOut, left);
	sample(pcmOut, right);
	++pcmSamples;
}

static void mcdCddSampleOut(double left, double right) {
	lockChip = 3;
	sample(cddaOut, left);
	sample(cddaOut, right);
	++cddaSamples;
}

// cd: path is a disc, or a cartridge with DISC naming the disc that goes with it; BIOSDIR has
// bios_CD_U.bin, bios_CD_J.bin and bios_CD_E.bin.
// SUBLOG and SUBTRACE/SUBFRAME: the same for the Mega CD's own processor.
static FILE* subLog;
static FILE* subTrace;
static uint64_t subCount, subHash = 14695981039346656037ull;

static void subTraceCall(u32 pc, u32 extra) {
	subCount++;
	subHash = (subHash ^ pc) * 1099511628211ull;
	subHash = (subHash ^ extra) * 1099511628211ull;
	if (pcTracing && subTrace) {
		fprintf(subTrace, "%06x %08x\n", pc, extra);
	}
}

// 32x: BIOSDIR has 32X_G_BIOS.BIN, 32X_M_BIOS.BIN and 32X_S_BIOS.BIN.
static FILE* pwmOut;
static uint64_t pwmSamples;

static void m32xPwmSample(double left, double right) {
	lockChip = 5;
	sample(pwmOut, left);
	sample(pwmOut, right);
	++pwmSamples;
}

static bool readFile(const char* directory, const char* name, u8* data, size_t size) {
	char path[4096];
	snprintf(path, sizeof(path), "%s/%s", directory, name);
	FILE* file = fopen(path, "rb");
	bool const read = file && fread(data, 1, size, file) == size;
	if (file) {
		fclose(file);
	}
	if (!read) {
		fprintf(stderr, "can't read %s\n", path);
	}
	return read;
}

static FILE* speechOut;

static void c2SpeechSample(double value) {
	lockChip = 2;
	sample(speechOut, value);
}

static int megaDrive(const char* path, uint64_t count, bool cd, bool m32, bool arcade) {
	static u8 rom[64 << 20];
	static u8 bios[1 << 20];
	size_t size = 0;
	bool const cart = !cd || (getenv("DISC") && getenv("DISC")[0]);
	if (cart) {
		FILE* file = fopen(path, "rb");
		if (!file) {
			fprintf(stderr, "can't open %s\n", path);
			return 1;
		}
		size = fread(rom, 1, sizeof(rom), file);
		fclose(file);
	}
	int region = -1;
	if (getenv("REGION")) {
		for (int n = 0; n < 3; ++n) {
			region = !strcmp(getenv("REGION"), regionNames[n]) ? n : region;
		}
	}
	md.psgSample = mdPsgSample;
	md.opn2Sample = mdOpn2Sample;
	// SVPROM=file: the SVP chip's own ROM.
	if (getenv("SVPROM")) {
		FILE* svp = fopen(getenv("SVPROM"), "rb");
		static u8 bytes[2048];
		if (svp && fread(bytes, 1, sizeof(bytes), svp) == sizeof(bytes)) {
			mdSetSvpRom(bytes);
		}
		if (svp) {
			fclose(svp);
		}
	}
	// TMSS=1: a console with the TMSS, which starts in the boot ROM (TMSSROM).
	mdSetTmss(getenv("TMSS") != NULL);
	// TMSSROM=file: the boot ROM of later consoles (ares gives a Mega CD one).
	if (getenv("TMSSROM")) {
		FILE* tmss = fopen(getenv("TMSSROM"), "rb");
		static u8 bytes[2048];
		if (tmss && fread(bytes, 1, sizeof(bytes), tmss) == sizeof(bytes)) {
			mdSetTmssRom(bytes);
		}
		if (tmss) {
			fclose(tmss);
		}
	}
	// PAD=6: six-button pads. PAD=mouse: a Mega Mouse in the first port.
	bool const six = getenv("PAD") && !strcmp(getenv("PAD"), "6");
	bool const mouse = getenv("PAD") && !strcmp(getenv("PAD"), "mouse");
	mdSetPads(mouse ? MD_PAD_MOUSE : six ? MD_PAD_FIGHTING : MD_PAD_CONTROL, six ? MD_PAD_FIGHTING : MD_PAD_CONTROL);
	pcLog = getenv("PCLOG") ? fopen(getenv("PCLOG"), "w") : NULL;
	pcTrace = getenv("PCTRACE") ? fopen(getenv("PCTRACE"), "w") : NULL;
	if (pcLog || pcTrace) {
		md.trace = mdTrace;
	}
	subLog = getenv("SUBLOG") ? fopen(getenv("SUBLOG"), "w") : NULL;
	subTrace = getenv("SUBTRACE") ? fopen(getenv("SUBTRACE"), "w") : NULL;
	if (subLog || subTrace) {
		mcd.trace = subTraceCall;
	}
	const char* name = strrchr(path, '/') ? strrchr(path, '/') + 1 : path;
	if (m32) {
		static u8 vectors[256], master[2048], slave[1024];
		const char* directory = getenv("BIOSDIR") ? getenv("BIOSDIR") : ".";
		if (!readFile(directory, "32X_G_BIOS.BIN", vectors, sizeof(vectors)) || !readFile(directory, "32X_M_BIOS.BIN", master, sizeof(master))
		    || !readFile(directory, "32X_S_BIOS.BIN", slave, sizeof(slave))) {
			return 1;
		}
		m32x.pwmSample = m32xPwmSample;
		if (getenv("AUDIOOUT")) {
			char out[4096];
			snprintf(out, sizeof(out), "%s.PWM", getenv("AUDIOOUT"));
			pwmOut = fopen(out, "wb");
		}
		if (!mdLoad32x(rom, size, name, vectors, master, slave, region)) {
			fprintf(stderr, "can't load the game\n");
			return 1;
		}
	} else if (cd) {
		const char* discPath = cart ? getenv("DISC") : path;
		struct CompactDisc* disc = compactDiscOpen(discPath);
		if (!disc) {
			fprintf(stderr, "can't open the disc\n");
			return 1;
		}
		// The region first (as ares picks the BIOS by it), then the BIOS for it.
		mcd.pcmSample = mcdPcmSample;
		mcd.cddSample = mcdCddSampleOut;
		static u8 none[2];
		if (cart) {
			mdLoadCartCd(rom, size, name, none, 0, disc, region);
		} else {
			mdLoadCd(none, 0, disc, region);
		}
		region = md.region;
		char biosPath[4096];
		snprintf(biosPath, sizeof(biosPath), "%s/bios_CD_%c.bin", getenv("BIOSDIR") ? getenv("BIOSDIR") : ".", "JUE"[region]);
		FILE* file = fopen(biosPath, "rb");
		if (!file) {
			fprintf(stderr, "can't open %s\n", biosPath);
			return 1;
		}
		size_t const biosSize = fread(bios, 1, sizeof(bios), file);
		fclose(file);
		disc = compactDiscOpen(discPath);
		if (cart) {
			mdLoadCartCd(rom, size, name, bios, biosSize, disc, region);
		} else {
			mdLoadCd(bios, biosSize, disc, region);
		}
	} else if (getenv("MDPLUS")) {
		// MDPLUS=cue: an MD+ game's tracks.
		struct CompactDisc* disc = compactDiscOpen(getenv("MDPLUS"));
		md.megasdSample = mdPlusSample;
		if (!disc || !mdLoadCartMdPlus(rom, size, name, disc, region)) {
			fprintf(stderr, "can't load the game or its tracks\n");
			return 1;
		}
		if (getenv("AUDIOOUT")) {
			char out[4096];
			snprintf(out, sizeof(out), "%s.MD+", getenv("AUDIOOUT"));
			mdPlusOut = fopen(out, "wb");
		}
	} else if (arcade) {
		// a System C or C2 set's zip
		const struct C2Set* set = c2Identify(path);
		char problem[256] = "no set the board has";
		if (!set || !c2Load(path, set, problem, sizeof(problem))) {
			fprintf(stderr, "%s\n", problem);
			return 1;
		}
		printf("set=%s ", set->name);
		mdC2Sample = c2SpeechSample;
		c2Hz60 = getenv("HZ60");  // (a console's line length, as MAME has it)
		ym2612Chip = YM2612_YM3438;
		if (getenv("AUDIOOUT")) {
			char out[4096];
			snprintf(out, sizeof(out), "%s.SPEECH", getenv("AUDIOOUT"));
			speechOut = fopen(out, "wb");
		}
	} else if (!mdLoad(rom, size, name, region)) {
		fprintf(stderr, "can't load the game\n");
		return 1;
	}
	printf("board=%s region=%s\n", md.cart.board == MD_BOARD_REALTEC ? "REALTEC" : "", regionNames[md.region]);
	FILE* timeLog = getenv("TIMELOG") ? fopen(getenv("TIMELOG"), "w") : NULL;  // each frame's microseconds
	FILE* framesOut = getenv("FRAMESOUT") ? fopen(getenv("FRAMESOUT"), "wb") : NULL;  // every frame's dots, as XRGB8888
	FILE* frameLog = getenv("FRAMELOG") ? fopen(getenv("FRAMELOG"), "w") : NULL;
	if (getenv("AUDIOOUT")) {
		char out[4096];
		snprintf(out, sizeof(out), "%s.PSG", getenv("AUDIOOUT"));
		psgOut = fopen(out, "wb");
		snprintf(out, sizeof(out), "%s.YM2612", getenv("AUDIOOUT"));
		opnOut = fopen(out, "wb");
		if (cd) {
			snprintf(out, sizeof(out), "%s.PCM", getenv("AUDIOOUT"));
			pcmOut = fopen(out, "wb");
			snprintf(out, sizeof(out), "%s.CD-DA", getenv("AUDIOOUT"));
			cddaOut = fopen(out, "wb");
		}
	}
	bool const pressing = getenv("INPUT") != NULL;
	size_t const pixels = (size_t) MD_SCREEN_WIDTH * md.rows;
	uint64_t videoHash = 0;
	size_t saveSize;
	u8* save = md.megaCD ? mdBackupRam(&saveSize) : mdSaveMemory(&saveSize);
	saveIn(save, saveSize);
	uint64_t const audioFrom = getenv("AUDIOFROM") ? strtoull(getenv("AUDIOFROM"), NULL, 10) : 0;
	uint64_t const start = getenv("STATELOAD") ? stateFrame() : 0;
	if (getenv("STATELOAD") && !stateLoad(mdStateLoad)) {
		return 1;
	}
	for (uint64_t frame = start; frame < count; ++frame) {
		muted = frame < audioFrom;
		// Start, A, Right, B and C, and Down in turn, every four seconds.
		unsigned const phase = (unsigned) (frame % 240);
		md.pads[0] = md.pads[1] = 0;
		if (arcade && pressing) {
			// a coin, Start, then the buttons and the stick in turn
			c2Inputs.service = (u8) ~((phase >= 20 && phase < 26 ? 1 : 0) | (phase >= 60 && phase < 66 ? 0x10 : 0));
			c2Inputs.player[0] = (u8) ~((phase >= 100 && phase < 106 ? 1 : 0) | (phase >= 120 && phase < 126 ? 2 : 0) | (phase >= 150 && phase < 170 ? 0x40 : 0) |
			                            (phase >= 175 && phase < 181 ? 1 : 0) | (phase >= 185 && phase < 205 ? 0x80 : 0) | (phase >= 210 && phase < 230 ? 0x10 : 0));
		}
		if (pressing) {
			md.pads[0] = (phase >= 60 && phase < 66 ? MD_START : 0) | (phase >= 120 && phase < 126 ? MD_A : 0) | (phase >= 150 && phase < 170 ? MD_RIGHT : 0) |
			             (phase >= 180 && phase < 186 ? MD_B | MD_C : 0) | (phase >= 200 && phase < 220 ? MD_DOWN : 0) |
			             (phase >= 100 && phase < 106 ? MD_X | MD_Z : 0) | (phase >= 225 && phase < 231 ? MD_Y | MD_MODE : 0);
			if (md.ports[0].device == MD_PAD_MOUSE) {
				// The mouse: Start, then a press of each button, moving right, down, left and up in turn.
				md.pads[0] = (phase >= 60 && phase < 66 ? MD_MOUSE_START : 0) | (phase >= 120 && phase < 126 ? MD_MOUSE_LEFT : 0) |
				             (phase >= 180 && phase < 186 ? MD_MOUSE_RIGHT : 0) | (phase >= 100 && phase < 106 ? MD_MOUSE_MIDDLE : 0);
				md.mouseX[0] = phase >= 130 && phase < 160 ? 6 : phase >= 190 && phase < 220 ? -6 : 0;
				md.mouseY[0] = phase >= 160 && phase < 190 ? 4 : phase >= 220 && phase < 240 ? -9 : 0;
			}
		}
		pcTracing = (pcTrace || subTrace) && getenv("PCFRAME") && frame + 1 == strtoull(getenv("PCFRAME"), NULL, 10);
		if (getenv("LOCK")) {
			struct Lock const l = {mdLockSize, mdStateSave, mdStateLoad, mdRunFrame, mdLockPicture, pixels, md.cpu.ram, sizeof(md.cpu.ram)};
			lockFrame(frame + 1, &l);
		} else {
			struct timespec from, to;
			clock_gettime(CLOCK_MONOTONIC, &from);
			mdRunFrame();
			clock_gettime(CLOCK_MONOTONIC, &to);
			if (timeLog) {
				fprintf(timeLog, "%lld\n", (long long) (to.tv_sec - from.tv_sec) * 1000000 + (to.tv_nsec - from.tv_nsec) / 1000);
			}
		}
		if (pcLog) {
			fprintf(pcLog, "%llu %llu %016llx\n", (unsigned long long) (frame + 1), (unsigned long long) pcCount, (unsigned long long) pcHash);
		}
		pcCount = 0, pcHash = 14695981039346656037ull;
		if (subLog) {
			fprintf(subLog, "%llu %llu %016llx\n", (unsigned long long) (frame + 1), (unsigned long long) subCount, (unsigned long long) subHash);
		}
		subCount = 0, subHash = 14695981039346656037ull;
		videoHash = fnv(14695981039346656037ull, md.shown, pixels * sizeof(u32));
		if (frameLog) {
			fprintf(frameLog, "%llu %016llx\n", (unsigned long long) (frame + 1), (unsigned long long) videoHash);
		}
		if (framesOut) {
			// (a C2's 320 by 224 dots, five bits a color, for comparing with MAME's)
			static u8 dots[224][320][4];
			for (u32 y = 0; y < 224; ++y) {
				for (u32 x = 0; x < 320; ++x) {
					u32 const c = mdColor(md.shown[(y + 11) * MD_SCREEN_WIDTH + 105 + x * 4 + 1]);
					dots[y][x][0] = c & 0xf8, dots[y][x][1] = c >> 8 & 0xf8, dots[y][x][2] = c >> 16 & 0xf8;
				}
			}
			fwrite(dots, 1, sizeof(dots), framesOut);
		}
		stateSave(frame + 1, mdStateSize, mdStateSave);
		if (getenv("RAWOUT") && frame + 1 == strtoull(getenv("RAWFRAME"), NULL, 10)) {
			FILE* out = fopen(getenv("RAWOUT"), "wb");
			if (out) {
				fwrite(md.shown, sizeof(u32), pixels, out);
				fclose(out);
			}
		}
	}
	if (getenv("PPMOUT")) {
		FILE* out = fopen(getenv("PPMOUT"), "wb");
		if (out) {
			// Every fifth dot and every other row: about the size of the screen.
			fprintf(out, "P6 %d %d 255\n", MD_SCREEN_WIDTH / 5, (int) md.rows / 2);
			for (u32 y = 0; y < md.rows / 2; ++y) {
				for (u32 x = 0; x < MD_SCREEN_WIDTH / 5; ++x) {
					u32 const c = mdColor(md.shown[y * 2 * MD_SCREEN_WIDTH + x * 5]);
					u8 const rgb[3] = { (u8) (c >> 16), (u8) (c >> 8), (u8) c };
					fwrite(rgb, 1, 3, out);
				}
			}
			fclose(out);
		}
	}
	saveOut(save, saveSize);
	printf("frames=%llu video=%016llx audio=%016llx PSG=%llu YM2612=%llu", (unsigned long long) count, (unsigned long long) videoHash,
	       (unsigned long long) audioHash, (unsigned long long) psgSamples, (unsigned long long) opnSamples);
	if (cd) {
		printf(" PCM=%llu CD-DA=%llu", (unsigned long long) pcmSamples, (unsigned long long) cddaSamples);
	}
	if (m32) {
		printf(" PWM=%llu", (unsigned long long) pwmSamples);
	}
	if (mdPlusSamples) {
		printf(" MD+=%llu", (unsigned long long) mdPlusSamples);
	}
	lockReport();
	printf("\n");
	return 0;
}

static void sgPsgSample(double value) {
	lockChip = 0;
	sample(psgOut, value);
	++psgSamples;
}

// The keys the SC-3000's schedule types: each held for four frames from its start (Shift for six).
static bool keyHeld(const char* name, unsigned phase) {
	static const struct {
		unsigned start;
		const char* name;
	} typed[] = {
		{30, "P"}, {40, "R"}, {50, "I"}, {60, "N"}, {70, "T"}, {80, "SPC"}, {90, "1"}, {100, "CR"},
		{130, "UA"}, {140, "DA"}, {160, "LA"}, {170, "RA"}, {192, "2"}, {210, "ED"}, {220, "FNC"}, {230, "CR"},
	};
	if (!*name) {
		return false;
	}
	if (getenv("TYPE") && !strcmp(getenv("TYPE"), "inp")) {
		// TYPE=inp: PRINT INP(221) and Return, which shows port B, the tape's line in its top bit
		static const char* const keys[] = {"P", "R", "I", "N", "T", "SPC", "I", "N", "P", "8", "2", "2", "1", "9", "CR"};
		for (unsigned n = 0; n < 15; ++n) {
			bool shifted = n == 9 || n == 13;
			if (phase >= 20 + n * 12 && phase < (shifted ? 26 : 24) + n * 12 && (!strcmp(keys[n], name) || (shifted && !strcmp(name, "SHF")))) {
				return true;
			}
		}
		return false;
	}
	if (getenv("TYPE") && !strcmp(getenv("TYPE"), "load")) {
		// TYPE=load: LOAD and Return, for a tape
		static const char* const load[] = {"L", "O", "A", "D", "CR"};
		for (unsigned n = 0; n < 5; ++n) {
			if (!strcmp(load[n], name) && phase >= 30 + n * 10 && phase < 34 + n * 10) {
				return true;
			}
		}
		return false;
	}
	if (!strcmp(name, "SHF")) {
		return phase >= 190 && phase < 196;
	}
	for (size_t n = 0; n < sizeof(typed) / sizeof(typed[0]); ++n) {
		if (!strcmp(typed[n].name, name) && phase >= typed[n].start && phase < typed[n].start + 4) {
			return true;
		}
	}
	return false;
}

static int sg1000(const char* path, uint64_t count) {
	FILE* file = fopen(path, "rb");
	if (!file) {
		fprintf(stderr, "can't open %s\n", path);
		return 1;
	}
	static u8 rom[4 << 20];
	size_t const size = fread(rom, 1, sizeof(rom), file);
	fclose(file);
	sg.psgSample = sgPsgSample;
	// TAPE=file: a .bit or .wav tape in the SC-3000's deck, playing from the start.
	if (getenv("TAPE")) {
		FILE* f = fopen(getenv("TAPE"), "rb");
		static u8 tape[64 << 20];
		size_t got = f ? fread(tape, 1, sizeof(tape), f) : 0;
		if (f) {
			fclose(f);
		}
		size_t length = strlen(getenv("TAPE"));
		if (!sgSetTape(tape, got, length > 4 && !strcmp(getenv("TAPE") + length - 4, ".wav"))) {
			fprintf(stderr, "can't read the tape\n");
			return 1;
		}
	}
	if (!sgLoad(rom, size, getenv("REGION") && !strcmp(getenv("REGION"), "PAL") ? SG_PAL : SG_NTSC)) {
		fprintf(stderr, "can't load the game\n");
		return 1;
	}
	sgTapePlay(true);
	static const char* const boards[] = { "Linear", "Taiwan-A", "Taiwan-B" };
	static const char* const colecoBoards[] = {"coleco", "megacart", "xin1", "activision", "flash"};
	printf("board=%s region=%s\n", sg.model == SG_COLECO ? colecoBoards[coleco.board] : boards[sg.cart.board], sg.region == SG_PAL ? "PAL" : "NTSC");
	FILE* frameLog = getenv("FRAMELOG") ? fopen(getenv("FRAMELOG"), "w") : NULL;
	if (getenv("AUDIOOUT")) {
		char out[4096];
		snprintf(out, sizeof(out), "%s.PSG", getenv("AUDIOOUT"));
		psgOut = fopen(out, "wb");
	}
	bool const pressing = getenv("INPUT") != NULL;
	size_t const pixels = (size_t) SG_SCREEN_WIDTH * SG_SCREEN_HEIGHT;
	uint64_t videoHash = 0;
	uint64_t const audioFrom = getenv("AUDIOFROM") ? strtoull(getenv("AUDIOFROM"), NULL, 10) : 0;
	uint64_t const start = getenv("STATELOAD") ? stateFrame() : 0;
	if (getenv("STATELOAD") && !stateLoad(sgStateLoad)) {
		return 1;
	}
	for (uint64_t frame = start; frame < count; ++frame) {
		muted = frame < audioFrom;
		// 1, Right, 2 and Down in turn, every four seconds.
		unsigned const phase = (unsigned) (frame % 240);
		sg.pads[0] = sg.pads[1] = 0;
		if (pressing) {
			sg.pads[0] = (u8) ((phase >= 120 && phase < 126 ? SG_1 : 0) | (phase >= 150 && phase < 170 ? SG_RIGHT : 0) |
			                   (phase >= 180 && phase < 186 ? SG_2 : 0) | (phase >= 200 && phase < 220 ? SG_DOWN : 0));
		}
		// The ColecoVision's keypad: 1, which starts most games, thirteen seconds after power on, and later the
		// other digits in turn. (NOWAIT=1: without the console's wait states, as ares has it; BIOS: its ROM.)
		colecoKeys[0] = (u16) (pressing && frame >= 780 && phase >= 60 && phase < 70 ? 1u << 1 : pressing && frame >= 1200 && phase >= 90 && phase < 96 ? 1u << frame / 240 % 10 : 0);
		// Its other controllers (PAD: wheel, roller, super, or the one the game was made for): turned right (and
		// down) for a second and then back; with the wheel the pedal down, and the keypad on the second port.
		if (sg.model == SG_COLECO) {
			const char* const pad = getenv("PAD");
			int const device = !pad ? colecoGameDevice() : !strcmp(pad, "wheel") ? COLECO_WHEEL : !strcmp(pad, "roller") ? COLECO_ROLLER : !strcmp(pad, "super") ? COLECO_SUPER_ACTION : COLECO_HAND;
			colecoDevice[0] = (u8) device;
			colecoDevice[1] = (u8) (device == COLECO_WHEEL ? COLECO_HAND : device);
			colecoSpin[0] = colecoSpin[1] = (i16) (!pressing || frame < 900 || phase < 90 ? 0 : phase < 150 ? 150 : phase < 210 ? -150 : 0);
			int x, y;  // (SPIN=x,y: turned at this speed all the time from frame 900)
			if (getenv("SPIN") && sscanf(getenv("SPIN"), "%d,%d", &x, &y) == 2) {
				colecoSpin[0] = (i16) (frame < 900 ? 0 : x), colecoSpin[1] = (i16) (frame < 900 ? 0 : y);
			}
			if (device == COLECO_WHEEL) {
				colecoKeys[1] = colecoKeys[0], colecoKeys[0] = 0;
				sg.pads[0] = pressing && frame >= 900 ? SG_1 : 0;
			}
		}
		// The SC-3000's keyboard: a few keys typed in turn, and one with Shift.
		memset(sg.keys, 0, sizeof(sg.keys));
		for (unsigned row = 0; pressing && row < 7; ++row) {
			for (unsigned column = 0; column < 12; ++column) {
				if (keyHeld(sgKeyName(row, column), phase)) {
					sg.keys[row] |= (u16) (1u << column);
				}
			}
		}
		sgRunFrame();
		videoHash = fnv(14695981039346656037ull, sg.picture, pixels * sizeof(u32));
		if (frameLog) {
			fprintf(frameLog, "%llu %016llx\n", (unsigned long long) (frame + 1), (unsigned long long) videoHash);
		}
		stateSave(frame + 1, sgStateSize, sgStateSave);
		if (getenv("RAWOUT") && frame + 1 == strtoull(getenv("RAWFRAME"), NULL, 10)) {
			FILE* out = fopen(getenv("RAWOUT"), "wb");
			if (out) {
				fwrite(sg.picture, sizeof(u32), pixels, out);
				fclose(out);
			}
		}
	}
	if (getenv("PPMOUT")) {
		FILE* out = fopen(getenv("PPMOUT"), "wb");
		if (out) {
			fprintf(out, "P6 %d %d 255\n", SG_SCREEN_WIDTH, SG_SCREEN_HEIGHT);
			for (size_t n = 0; n < pixels; ++n) {
				u32 const c = sgColor(sg.picture[n]);
				u8 const rgb[3] = { (u8) (c >> 16), (u8) (c >> 8), (u8) c };
				fwrite(rgb, 1, 3, out);
			}
			fclose(out);
		}
	}
	printf("frames=%llu video=%016llx audio=%016llx PSG=%llu\n", (unsigned long long) count, (unsigned long long) videoHash,
	       (unsigned long long) audioHash, (unsigned long long) psgSamples);
	return 0;
}

int main(int argc, char** argv) {
	if (argc != 4) {
		fprintf(stderr, "usage: genrun ms|gg|md|mcd|32x|c2|sg|sc|col game frames\n");
		return 2;
	}
	noHash = getenv("NOHASH");
	if (getenv("MODE")) {
		lockMode = !strcmp(getenv("MODE"), "fast") ? MODE_FAST : !strcmp(getenv("MODE"), "balanced") ? MODE_BALANCED : MODE_EXACT;
		arq_genMode = getenv("LOCK") ? MODE_EXACT : (u8) lockMode;
	}
	lockLog = getenv("LOCKLOG") ? fopen(getenv("LOCKLOG"), "w") : NULL;
	mdRenderThreads(!getenv("THREADS") || strcmp(getenv("THREADS"), "0"));
	m32xCpu = !getenv("JIT") ? M32X_RECOMPILER : !strcmp(getenv("JIT"), "0") ? M32X_BLOCKS : !strcmp(getenv("JIT"), "steps") ? M32X_STEPS : M32X_RECOMPILER;
	if (!strcmp(argv[1], "sg") || !strcmp(argv[1], "sc") || !strcmp(argv[1], "col")) {
		if (argv[1][1] == 'o') {
			static uint8_t bios[8192];
			FILE* f = fopen(getenv("BIOS") ? getenv("BIOS") : "colecovision.rom", "rb");
			size_t const got = f ? fread(bios, 1, sizeof(bios), f) : 0;
			if (f) {
				fclose(f);
			}
			sgSetColecoBios(bios, got);
			// ADAM=directory: the game a tape or a disk for the Adam, whose chips are the files there.
			DIR* chips = getenv("ADAM") ? opendir(getenv("ADAM")) : NULL;
			for (struct dirent* e; chips && (e = readdir(chips));) {
				char name[4096];
				static u8 chip[0x8000];
				snprintf(name, sizeof(name), "%s/%s", getenv("ADAM"), e->d_name);
				FILE* c = fopen(name, "rb");
				if (c) {
					adamRom(chip, fread(chip, 1, sizeof(chip), c));
					fclose(c);
				}
			}
			sgSetAdam(chips);
			colecoWaits = !getenv("NOWAIT");
		}
		sgSetModel(!strcmp(argv[1], "sc") ? SG_SC3000 : argv[1][1] == 'o' ? SG_COLECO : SG_SG1000);
		return sg1000(argv[2], strtoull(argv[3], NULL, 10));
	}
	if (!strcmp(argv[1], "md") || !strcmp(argv[1], "c2") || !strcmp(argv[1], "mcd") || !strcmp(argv[1], "32x")) {
		return megaDrive(argv[2], strtoull(argv[3], NULL, 10), argv[1][1] == 'c', argv[1][0] == '3', argv[1][0] == 'c');
	}
	bool const gg = !strcmp(argv[1], "gg");
	FILE* file = fopen(argv[2], "rb");
	if (!file) {
		fprintf(stderr, "can't open %s\n", argv[2]);
		return 1;
	}
	static u8 rom[64 << 20];
	size_t const size = fread(rom, 1, sizeof(rom), file);
	fclose(file);

	struct MsGame game;
	size_t const length = strlen(argv[2]);
	msIdentify(rom, size, gg, length > 4 && !strcmp(argv[2] + length - 4, ".sms"), &game);
	int region = msRegion(game.regions);
	if (getenv("REGION")) {
		for (int n = 0; n < 3; ++n) {
			region = !strcmp(getenv("REGION"), regionNames[n]) ? n : region;
		}
	}
	char regions[32] = "";
	for (int n = 0; n < 3; ++n) {
		if (game.regions & 1 << n) {
			snprintf(regions + strlen(regions), sizeof(regions) - strlen(regions), "%s%s", regions[0] ? ", " : "", regionNames[n]);
		}
	}
	printf("board=%s region=%s (of %s) ms=%s\n", boardNames[game.board], regionNames[region], regions, gg ? game.msMode ? "true" : "false" : "");

	stereo = gg;
	ms.psgSample = psgSample;
	ms.opllSample = opllSample;
	// PAD: what is in the first port (paddle, sportspad, phaser, mdpad, md6 or mouse); a pad otherwise.
	static const char* const devices[] = {[MS_DEVICE_PADDLE] = "paddle", [MS_DEVICE_SPORTS_PAD] = "sportspad", [MS_DEVICE_LIGHT_PHASER] = "phaser",
	                                      [MS_DEVICE_MD_CONTROL_PAD] = "mdpad", [MS_DEVICE_MD_FIGHTING_PAD] = "md6", [MS_DEVICE_MOUSE] = "mouse"};
	int device = MS_DEVICE_GAMEPAD;
	for (int n = 0; n < (int) (sizeof(devices) / sizeof(devices[0])); ++n) {
		if (devices[n] && getenv("PAD") && !strcmp(getenv("PAD"), devices[n])) {
			device = n;
		}
	}
	msSetDevices(device, MS_DEVICE_GAMEPAD);
	// BIOSROM=file: the console's BIOS.
	if (getenv("BIOSROM")) {
		FILE* f = fopen(getenv("BIOSROM"), "rb");
		static u8 bios[1 << 20];
		size_t got = f ? fread(bios, 1, sizeof(bios), f) : 0;
		if (f) {
			fclose(f);
		}
		msSetBios(bios, got);
	}
	if (!msLoad(gg ? MS_GAME_GEAR : MS_MASTER_SYSTEM_I, region, rom, size, &game, NULL, 0)) {
		fprintf(stderr, "can't load the game\n");
		return 1;
	}
	FILE* frameLog = getenv("FRAMELOG") ? fopen(getenv("FRAMELOG"), "w") : NULL;
	if (getenv("AUDIOOUT")) {
		char path[4096];
		snprintf(path, sizeof(path), "%s.PSG", getenv("AUDIOOUT"));
		psgOut = fopen(path, "wb");
		if (ms.hasOpll) {
			snprintf(path, sizeof(path), "%s.YM2413", getenv("AUDIOOUT"));
			opllOut = fopen(path, "wb");
		}
	}
	bool const pressing = getenv("INPUT") != NULL;
	uint64_t const count = strtoull(argv[3], NULL, 10);
	size_t const pixels = (size_t) MS_SCREEN_WIDTH * (size_t) msScreenHeight();
	uint64_t videoHash = 0;
	size_t saveSize;
	u8* save = msSaveMemory(&saveSize);
	saveIn(save, saveSize);
	uint64_t const audioFrom = getenv("AUDIOFROM") ? strtoull(getenv("AUDIOFROM"), NULL, 10) : 0;
	uint64_t const start = getenv("STATELOAD") ? stateFrame() : 0;
	if (getenv("STATELOAD") && !stateLoad(msStateLoad)) {
		return 1;
	}
	for (uint64_t frame = start; frame < count; ++frame) {
		muted = frame < audioFrom;
		// Start (Pause on a Master System), 1, Right, 2 and Down in turn, every four seconds.
		unsigned const phase = (unsigned) (frame % 240);
		ms.pad[0] = ms.pad[1] = ms.console = 0;
		if (pressing) {
			ms.console = phase >= 60 && phase < 66 ? MS_PAUSE : 0;
			ms.pad[0] = (u8) ((phase >= 120 && phase < 126 ? MS_1 : 0) | (phase >= 150 && phase < 170 ? MS_RIGHT : 0) |
			                  (phase >= 180 && phase < 186 ? MS_2 : 0) | (phase >= 200 && phase < 220 ? MS_DOWN : 0));
			if (device == MS_DEVICE_MD_CONTROL_PAD || device == MS_DEVICE_MD_FIGHTING_PAD) {
				// As on a Mega Drive: Start, A, Right, B and C, Down, and the six-button pad's others.
				ms.pad[0] = (phase >= 60 && phase < 66 ? MS_MD_START : 0) | (phase >= 120 && phase < 126 ? MS_A : 0) | (phase >= 150 && phase < 170 ? MS_RIGHT : 0) |
				            (phase >= 180 && phase < 186 ? MS_1 | MS_C : 0) | (phase >= 200 && phase < 220 ? MS_DOWN : 0) |
				            (phase >= 100 && phase < 106 ? MS_X | MS_Z : 0) | (phase >= 225 && phase < 231 ? MS_Y | MS_MODE : 0);
			}
			if (device == MS_DEVICE_MOUSE) {
				ms.pad[0] = (phase >= 60 && phase < 66 ? MS_MD_START : 0) | (phase >= 120 && phase < 126 ? MS_1 : 0) | (phase >= 180 && phase < 186 ? MS_2 : 0) |
				            (phase >= 100 && phase < 106 ? MS_MIDDLE : 0);
			}
			if (device == MS_DEVICE_PADDLE || device == MS_DEVICE_LIGHT_PHASER) {
				ms.pad[0] = phase >= 120 && phase < 126 ? MS_1 : 0;
			}
			// The axes: a paddle turned from one end to the other and back; the Sports Pad and the mouse moved
			// right, down, left and up in turn.
			ms.axisX[0] = phase < 120 ? -32768 + (i32) phase * 546 : 32767 - (i32) (phase - 120) * 546;
			ms.axisY[0] = 0;
			if (device == MS_DEVICE_SPORTS_PAD || device == MS_DEVICE_MOUSE) {
				ms.axisX[0] = phase >= 130 && phase < 160 ? 6 : phase >= 190 && phase < 220 ? -6 : 0;
				ms.axisY[0] = phase >= 160 && phase < 190 ? 4 : phase >= 220 && phase < 240 ? -9 : 0;
			}
		}
		msRunFrame();
		videoHash = fnv(14695981039346656037ull, ms.picture, pixels * sizeof(u32));
		if (frameLog) {
			fprintf(frameLog, "%llu %016llx\n", (unsigned long long) (frame + 1), (unsigned long long) videoHash);
		}
		stateSave(frame + 1, msStateSize, msStateSave);
		if (getenv("RAWOUT") && frame + 1 == strtoull(getenv("RAWFRAME"), NULL, 10)) {
			FILE* out = fopen(getenv("RAWOUT"), "wb");
			if (out) {
				fwrite(ms.picture, sizeof(u32), pixels, out);
				fclose(out);
			}
		}
	}
	if (getenv("PPMOUT")) {
		FILE* out = fopen(getenv("PPMOUT"), "wb");
		if (out) {
			fprintf(out, "P6 %d %d 255\n", MS_SCREEN_WIDTH, msScreenHeight());
			for (size_t n = 0; n < pixels; ++n) {
				u32 const c = ms.picture[n];
				// Game Gear: 4 bits each of red, green and blue; Master System: 2.
				unsigned const bits = gg ? 4 : 2, most = (1u << bits) - 1;
				u8 const rgb[3] = { (u8) ((c & most) * 255 / most), (u8) ((c >> bits & most) * 255 / most), (u8) ((c >> 2 * bits & most) * 255 / most) };
				fwrite(rgb, 1, 3, out);
			}
			fclose(out);
		}
	}
	saveOut(save, saveSize);
	printf("frames=%llu video=%016llx audio=%016llx PSG=%llu", (unsigned long long) count, (unsigned long long) videoHash, (unsigned long long) audioHash,
	       (unsigned long long) psgSamples);
	if (ms.hasOpll) {
		printf(" YM2413=%llu", (unsigned long long) opllSamples);
	}
	printf("\n");
	return 0;
}
