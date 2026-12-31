/* Copyright (c) 2026 Magnominus
 * SPDX-License-Identifier: GPL-2.0-or-later */

// What arqGEN adds to the shared app (app-hooks.h has what each hook is for).

#include "app-hooks.h"
#include "rc_consoles.h"
#include "rc_hash.h"
#include "disc.h"
#include "gamekind.h"
#include "unpack.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

// A cartridge in an archive as RetroAchievements hashes it: its own file, unpacked, in place of the archive's.
struct Unpacked {
	uint8_t* data;
	size_t size, at;
};

static void* openUnpacked(const char* path) {
	bool archived;
	const char* const dot = strrchr(gameKind(&archived), '.');
	struct Unpacked* const u = archived && dot ? malloc(sizeof(*u)) : NULL;
	if (!u) {
		return NULL;
	}
	// (the first file of its kind, as the core took it)
	const char* const extensions[] = {dot + 1, NULL};
	char name[1024];
	*u = (struct Unpacked) {0};
	u->data = unpackFile(path, extensions, name, sizeof(name), &u->size);
	if (!u->data) {
		free(u);
		return NULL;
	}
	return u;
}

static void seekUnpacked(void* handle, int64_t offset, int origin) {
	struct Unpacked* const u = handle;
	int64_t const at = offset + (origin == SEEK_CUR ? (int64_t) u->at : origin == SEEK_END ? (int64_t) u->size : 0);
	u->at = at < 0 ? 0 : (uint64_t) at > u->size ? u->size : (size_t) at;
}

static int64_t tellUnpacked(void* handle) {
	return (int64_t) ((struct Unpacked*) handle)->at;
}

static size_t readUnpacked(void* handle, void* buffer, size_t bytes) {
	struct Unpacked* const u = handle;
	size_t const n = bytes < u->size - u->at ? bytes : u->size - u->at;
	memcpy(buffer, u->data + u->at, n);
	u->at += n;
	return n;
}

static void closeUnpacked(void* handle) {
	free(((struct Unpacked*) handle)->data);
	free(handle);
}

static struct rc_hash_filereader unpackedReader = {openUnpacked, seekUnpacked, tellUnpacked, readUnpacked, closeUnpacked};

// The core reads its games' files itself, so the console is told by the file's extension, in an archive too (a
// .bin taken for a Mega Drive cartridge; a disc in an archive has no achievements).
static uint32_t cheevosConsole(const uint8_t* data, size_t size) {
	(void) data;
	(void) size;
	static const struct {
		const char* extension;
		uint32_t console;
	} consoles[] = {
		{ "md", RC_CONSOLE_MEGA_DRIVE },    { "gen", RC_CONSOLE_MEGA_DRIVE },  { "smd", RC_CONSOLE_MEGA_DRIVE },
		{ "bin", RC_CONSOLE_MEGA_DRIVE },   { "32x", RC_CONSOLE_SEGA_32X },     { "cue", RC_CONSOLE_SEGA_CD },
		{ "chd", RC_CONSOLE_SEGA_CD },      { "iso", RC_CONSOLE_SEGA_CD },      { "m3u", RC_CONSOLE_SEGA_CD },
		{ "sms", RC_CONSOLE_MASTER_SYSTEM }, { "gg", RC_CONSOLE_GAME_GEAR },    { "sg", RC_CONSOLE_SG1000 },
		{ "sc", RC_CONSOLE_SG1000 },        { "col", RC_CONSOLE_COLECOVISION },
	};
	bool archived;
	const char* const dot = strrchr(gameKind(&archived), '.');
	rc_hash_init_custom_filereader(archived ? &unpackedReader : NULL);
	if (gameIs32x()) {
		return RC_CONSOLE_SEGA_32X;  // (whatever it's called)
	}
	for (size_t i = 0; dot && i < sizeof(consoles) / sizeof(consoles[0]); ++i) {
		if (!strcasecmp(dot + 1, consoles[i].extension)) {
			return consoles[i].console;
		}
	}
	return RC_CONSOLE_UNKNOWN;
}

// A Mega CD disc read for its achievements' hash as the core reads it (every format it opens): a
// track by number, or the first data one, the last or the largest, and its sectors' data.
struct Track {
	struct Disc* disc;
	uint32_t start;
};

static void* openTrack(const char* path, uint32_t track) {
	struct Disc* disc = discOpen(path);
	if (!disc) return NULL;
	struct Toc toc;
	discToc(disc, &toc);
	int chosen = 0;
	uint32_t largest = 0;
	for (int t = toc.first_track; t <= toc.last_track; t++) {
		if (!toc.tracks[t].valid) continue;
		uint32_t end = t < toc.last_track ? toc.tracks[t + 1].lba : toc.tracks[100].lba, length = end - toc.tracks[t].lba;
		bool data = toc.tracks[t].control & 4;
		if ((track == RC_HASH_CDTRACK_FIRST_DATA && data && !chosen) || track == (uint32_t) t || track == RC_HASH_CDTRACK_LAST ||
		    (track == RC_HASH_CDTRACK_LARGEST && length > largest)) {
			chosen = t;
			largest = length;
		}
	}
	if (!chosen) {
		discClose(disc);
		return NULL;
	}
	struct Track* handle = malloc(sizeof *handle);
	if (!handle) {
		discClose(disc);
		return NULL;
	}
	handle->disc = disc;
	handle->start = toc.tracks[chosen].lba;
	return handle;
}

static size_t readSector(void* handle, uint32_t sector, void* buffer, size_t bytes) {
	struct Track* t = handle;
	uint8_t raw[2352 + 96];
	size_t done = 0;
	while (done < bytes) {
		discReadRaw(t->disc, (int32_t) sector++, raw);
		// The user data: after the header, and a mode 2 sector's subheader
		size_t at = raw[15] == 2 ? 24 : 16, n = bytes - done < 2048 ? bytes - done : 2048;
		memcpy((uint8_t*) buffer + done, raw + at, n);
		done += n;
	}
	return done;
}

static void closeTrack(void* handle) {
	struct Track* t = handle;
	discClose(t->disc);
	free(t);
}

static uint32_t firstSector(void* handle) {
	return ((struct Track*) handle)->start;
}

static struct rc_hash_cdreader cdreader = { openTrack, readSector, closeTrack, firstSector, NULL };

const struct AppHooks appHooks = {
	.cheevosConsole = cheevosConsole,
	.cheevosCdreader = &cdreader,
};
