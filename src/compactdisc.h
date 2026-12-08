/* Copyright (c) 2004-2025 ares team, Near et al
 * Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 * Ported from ares (ISC); see LICENSES/ISC-ares.txt. */
#ifndef ARQ_GEN_COMPACTDISC_H
#define ARQ_GEN_COMPACTDISC_H

#include "common.h"

struct Disc;

// A compact disc as ares has one (nall/cd, nall/vfs/cdrom): 2352 bytes of data and 96 of subchannel for
// every sector from the start of the lead-in to the end of the lead-out, and the session read back
// from the lead-in's subchannel as a drive would read it. Sectors are numbered from the first of the
// first track (so the lead-in and the first pregap are below zero).

enum { DISC_INVALID_LBA = 100 * 60 * 75, DISC_LEAD_IN_SECTORS = 7500, DISC_LEAD_OUT_SECTORS = 6750, DISC_TRACK1_PREGAP = 150 };

struct DiscIndex {
	i32 lba, end;  // first and last sector
};

struct DiscTrack {
	u8 control;  // 4 bits
	struct DiscIndex indices[100];
	u8 firstIndex, lastIndex;
};

struct DiscSession {
	struct DiscIndex leadIn;
	struct DiscTrack tracks[100];  // 01-99
	struct DiscIndex leadOut;
	u8 firstTrack, lastTrack;
};

struct CompactDisc {
	struct DiscSession session;
	u32 sectors;      // in the whole image, from the lead-in
	u8* subchannel;   // 96 bytes for each
	struct Disc* image;  // Arqulators' reader, which the sectors come from
	// Channels R-W (CD+G's), put into a sector's subchannel as it's first read: the image's own (a .ccd's
	// .sub, a .chd's or .mds's recorded subchannel), or made from a .cdg beside the image
	bool recorded;
	u8* rwDone;       // a bit for each sector
	u8* cdg;          // 24-byte packs, from the first track's start
	size_t cdgPacks;
	// The last sector discRead gave (an audio track's is read again for each of its 588 samples)
	bool cached;
	i32 cachedLba;
	u8 cachedData[2352];
};

// A disc image Arqulators reads (a .chd, a .cue with the files it names, an .iso, an .m3u, a .zip or
// .7z holding one...). NULL if it can't be opened.
struct CompactDisc* compactDiscOpen(const char* path);
void compactDiscClose(struct CompactDisc* disc);
// A sector's 2352 bytes: zeros in the lead-in; gaps and the lead-out as the disc has them.
void discRead(struct CompactDisc* disc, i32 lba, u8 data[2352]);
// A track's loop point from the cue sheet ("REM LOOP n", n sectors into the track, -1 if none; "REM
// NOLOOP"). False if there is no such track.
bool discLoop(struct CompactDisc* disc, unsigned track, i32* loop, bool* noLoop);
// A sector's subchannel: twelve bytes for each of the channels P to W.
const u8* discSubchannel(struct CompactDisc* disc, i32 lba);

static inline bool discIndexValid(const struct DiscIndex* index) {
	return index->lba != DISC_INVALID_LBA;
}

static inline bool discTrackValid(const struct DiscTrack* track) {
	return discIndexValid(&track->indices[1]);
}

static inline bool discTrackIsAudio(const struct DiscTrack* track) {
	return (track->control & 12) == 0 || (track->control & 12) == 8;
}

static inline bool discTrackIsData(const struct DiscTrack* track) {
	return (track->control & 12) == 4;
}

bool discInLeadIn(const struct DiscSession* session, i32 lba);
bool discInLeadOut(const struct DiscSession* session, i32 lba);
// The track a sector is in, or 0.
unsigned discInTrack(const struct DiscSession* session, i32 lba);
// Minutes, seconds and frames of a sector, counted as ares's MSF::fromLBA and fromABA do.
void discMsfFromLba(i32 lba, u8 msf[3]);
void discMsfFromAba(i32 aba, u8 msf[3]);
// The sector of a time (DISC_INVALID_LBA if it isn't one).
i32 discLbaFromMsf(unsigned minute, unsigned second, unsigned frame);

#endif
