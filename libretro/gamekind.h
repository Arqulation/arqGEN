/* Copyright (c) 2026 Magnominus
 * SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef GAMEKIND_H
#define GAMEKIND_H

#include <stdbool.h>

// For the app: the loaded game's file, whose extension tells its system. For a cartridge in an archive that is
// the file in it (*archived), and for a disc in one its image. "" with no game loaded, and for an arcade board's set.
const char* gameKind(bool* archived);
// The loaded disc (a game's first) by the path discOpen reads it at from the archive the core has open, wherever
// that was unpacked to. NULL for one that isn't in an archive.
const char* gameDisc(void);

// Whether it plays on the 32X, which a game called .md or .bin can do too.
bool gameIs32x(void);

#endif
