/* Copyright (c) 2026 Magnominus
 * SPDX-License-Identifier: GPL-2.0-or-later */

// What arqGEN adds to the shared app (app-hooks.h has what each hook is for).

#include "app-hooks.h"
#include "rc_consoles.h"
#include "rc_hash.h"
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

// A Mega CD disc is read for its hash by Arqulators' reader (every format the core opens), and one in an archive
// from the archive the core has open.
static void* openTrack(const char* path, uint32_t track) {
	const char* const disc = gameDisc();
	return appDiscReader.open_track(disc ? disc : path, track);
}

static struct rc_hash_cdreader cdreader;

// The core reads its games' files itself, so the console is told by the file's extension, in an archive too (a
// .bin taken for a Mega Drive cartridge).
static uint32_t cheevosConsole(const uint8_t* data, size_t size) {
	(void) data;
	(void) size;
	static const struct {
		const char* extension;
		uint32_t console;
	} consoles[] = {
		{ "md", RC_CONSOLE_MEGA_DRIVE },    { "gen", RC_CONSOLE_MEGA_DRIVE },  { "smd", RC_CONSOLE_MEGA_DRIVE },
		{ "bin", RC_CONSOLE_MEGA_DRIVE },   { "32x", RC_CONSOLE_SEGA_32X },     { "cue", RC_CONSOLE_SEGA_CD },
		{ "ccd", RC_CONSOLE_SEGA_CD },      { "mds", RC_CONSOLE_SEGA_CD },      { "ecm", RC_CONSOLE_SEGA_CD },
		{ "chd", RC_CONSOLE_SEGA_CD },      { "iso", RC_CONSOLE_SEGA_CD },      { "m3u", RC_CONSOLE_SEGA_CD },
		{ "sms", RC_CONSOLE_MASTER_SYSTEM }, { "gg", RC_CONSOLE_GAME_GEAR },    { "sg", RC_CONSOLE_SG1000 },
		{ "sc", RC_CONSOLE_SG1000 },        { "col", RC_CONSOLE_COLECOVISION },
	};
	bool archived;
	const char* const dot = strrchr(gameKind(&archived), '.');
	rc_hash_init_custom_filereader(archived ? &unpackedReader : NULL);
	cdreader = appDiscReader;
	cdreader.open_track = openTrack;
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

const struct AppHooks appHooks = {
	.cheevosConsole = cheevosConsole,
	.cheevosCdreader = &cdreader,
};
