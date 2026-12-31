/* Copyright (c) 2026 Magnominus
 * SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef GAMEKIND_H
#define GAMEKIND_H

#include <stdbool.h>

// For the app: the loaded game's file, whose extension tells its system. For a cartridge in an archive that is
// the file in it (*archived). "" with no game loaded, and for a disc in an archive or an arcade board's set.
const char* gameKind(bool* archived);

// Whether it plays on the 32X, which a game called .md or .bin can do too.
bool gameIs32x(void);

#endif
