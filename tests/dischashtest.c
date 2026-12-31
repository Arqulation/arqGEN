/* Copyright (c) 2026 Magnominus
 * SPDX-License-Identifier: GPL-2.0-or-later */

// The achievements' hash of each game given, as the app finds it (app/hooks.c with the core): the same disc in
// every file type and archive should give one. A .7z is taken away once it's loaded, so its hash can only come
// from what the core has unpacked already. (Give it a copy: it's put back afterwards.)
//   dischashtest SYSTEM_FOLDER [name=value...] GAME...

#include "app-hooks.h"
#include "libretro.h"
#include "rc_hash.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

static const char* folder;
static char given[8][2][64];
static int givenCount;

static void logged(enum retro_log_level level, const char* format, ...) {
	(void) level;
	(void) format;
}

static bool environment(unsigned command, void* data) {
	switch (command) {
	case RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY:
	case RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY:
		*(const char**) data = folder;
		return true;
	case RETRO_ENVIRONMENT_SET_PIXEL_FORMAT:
		return true;
	case RETRO_ENVIRONMENT_GET_LOG_INTERFACE:
		((struct retro_log_callback*) data)->log = logged;
		return true;
	case RETRO_ENVIRONMENT_SET_MESSAGE:
		printf("  %s\n", ((const struct retro_message*) data)->msg);
		return true;
	case RETRO_ENVIRONMENT_GET_VARIABLE: {
		struct retro_variable* const variable = data;
		for (int n = 0; n < givenCount; ++n) {
			if (!strcmp(given[n][0], variable->key)) {
				variable->value = given[n][1];
				return true;
			}
		}
		variable->value = NULL;
		return false;
	}
	}
	return false;
}

static void video(const void* data, unsigned width, unsigned height, size_t pitch) {
	(void) data, (void) width, (void) height, (void) pitch;
}

static void sample(int16_t left, int16_t right) {
	(void) left, (void) right;
}

static size_t samples(const int16_t* data, size_t frames) {
	(void) data;
	return frames;
}

static void poll(void) {}

static int16_t input(unsigned port, unsigned device, unsigned index, unsigned id) {
	(void) port, (void) device, (void) index, (void) id;
	return 0;
}

int main(int argc, char** argv) {
	int failed = 0;
	folder = argc > 1 ? argv[1] : ".";
	retro_set_environment(environment);
	retro_set_video_refresh(video);
	retro_set_audio_sample(sample);
	retro_set_audio_sample_batch(samples);
	retro_set_input_poll(poll);
	retro_set_input_state(input);
	retro_init();
	for (int n = 2; n < argc; ++n) {
		const char* const value = strchr(argv[n], '=');
		if (value && givenCount < 8) {
			snprintf(given[givenCount][0], sizeof(given[0][0]), "%.*s", (int) (value - argv[n]), argv[n]);
			snprintf(given[givenCount++][1], sizeof(given[0][1]), "%s", value + 1);
			continue;
		}
		struct retro_game_info const info = {.path = argv[n]};
		char hash[33] = "", away[4096];
		if (!retro_load_game(&info)) {
			printf("%s: doesn't load\n", argv[n]);
			failed = 1;
			continue;
		}
		size_t const length = strlen(argv[n]);
		bool const seven = length > 3 && !strcmp(argv[n] + length - 3, ".7z");
		snprintf(away, sizeof(away), "%s.away", argv[n]);
		bool const moved = seven && !rename(argv[n], away);
		uint32_t const console = appHooks.cheevosConsole(NULL, 0);
		rc_hash_init_custom_cdreader(appHooks.cheevosCdreader);
		if (!console || !rc_hash_generate_from_file(hash, console, argv[n])) {
			failed = 1;
		}
		if (moved && rename(away, argv[n])) {
			failed = 1;
		}
		printf("%s: console %u, hash %s\n", argv[n], (unsigned) console, hash[0] ? hash : "none");
		retro_unload_game();
	}
	retro_deinit();
	return failed;
}
