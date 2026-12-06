/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
#include "md.h"

#include <pthread.h>
#include <sched.h>
#include <string.h>

// Fast's lines drawn on a thread of their own, as arqSNES's renderer is: fed in order through a ring of
// the writes to the VDP's memories and the lines (and CRAM dots) to draw, each line drawn with the
// memories as they were when it started. Without the thread, a line is drawn at once from the VDP's own.

enum { RING = 1 << 16, POOL = 1024 };
enum { CMD_VRAM, CMD_VSRAM, CMD_CRAM, CMD_LINE, CMD_FM_RUN, CMD_FM_WRITE, CMD_FM_POWER };

static u16 vram[32768], vsram[40], cram[64];
static u64 ring[RING];
static struct MdLine pool[POOL], scratch;
// The thread's and the main thread's counters on cache lines of their own.
static _Alignas(64) u32 ringHead;  // written by the main thread
static _Alignas(64) u32 ringTail;  // by the render thread
static _Alignas(64) u32 headLocal, tailSeen, linesGiven;
static _Alignas(64) u32 linesDone;

// The thread's YM2612 (a copy of md.opn2.chip from the first FM command after a fence), and the samples the
// main thread has run its timers for but not yet given.
static struct Ym2612 fm;
static bool fmLive;
static u32 fmOwed;

static pthread_t thread;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t wake = PTHREAD_COND_INITIALIZER;
static bool wanted = true, sleeping, stopping;
bool mdRenderThreaded;

static void* renderThread(void* unused) {
	(void) unused;
	for (;;) {
		u32 tail = ringTail;
		while (tail != __atomic_load_n(&ringHead, __ATOMIC_ACQUIRE)) {
			u64 c = ring[tail & (RING - 1)];
			u32 kind = (u32) (c >> 56);
			if (kind == CMD_VRAM) {
				vram[(c >> 16) & 0x7fff] = (u16) c;
			} else if (kind == CMD_VSRAM) {
				vsram[((c >> 16) & 63) % 40] = (u16) c;
			} else if (kind == CMD_CRAM) {
				cram[(c >> 16) & 63] = (u16) c;
			} else if (kind == CMD_FM_RUN) {
				for (u32 n = (u32) c; n; n--) {
					i16 out[2];
					ym2612Clock(&fm, out);
					if (md.opn2Sample) {
						md.opn2Sample(out[0] / 32768.0, out[1] / 32768.0);
					}
				}
			} else if (kind == CMD_FM_POWER) {
				ym2612Power(&fm);
			} else if (kind == CMD_FM_WRITE) {
				u8 data = (u8) c;
				switch (c >> 8 & 3) {
				case 0:
					ym2612WriteAddress(&fm, data);
					break;
				case 2:
					ym2612WriteAddress(&fm, (u16) (1 << 8 | data));
					break;
				default:
					ym2612WriteData(&fm, data);
					break;
				}
			} else {
				mdDrawLine(&pool[(u32) c & (POOL - 1)], vram, vsram, cram);
				__atomic_store_n(&linesDone, linesDone + 1, __ATOMIC_RELEASE);
			}
			tail++;
			__atomic_store_n(&ringTail, tail, __ATOMIC_RELEASE);
		}
		for (int spin = 0; spin < 20 && tail == __atomic_load_n(&ringHead, __ATOMIC_ACQUIRE); spin++) {
			sched_yield();
		}
		// Sleeping is set before the ring is looked at again, and publish looks at it after adding to the
		// ring, both in one order: one of the two sees the other.
		pthread_mutex_lock(&lock);
		__atomic_store_n(&sleeping, true, __ATOMIC_SEQ_CST);
		while (tail == __atomic_load_n(&ringHead, __ATOMIC_SEQ_CST) && !stopping) {
			pthread_cond_wait(&wake, &lock);
		}
		__atomic_store_n(&sleeping, false, __ATOMIC_SEQ_CST);
		bool stop = stopping && tail == __atomic_load_n(&ringHead, __ATOMIC_SEQ_CST);
		pthread_mutex_unlock(&lock);
		if (stop) {
			return NULL;
		}
	}
}

static void wakeIfSleeping(void) {
	if (__atomic_load_n(&sleeping, __ATOMIC_SEQ_CST)) {
		pthread_mutex_lock(&lock);
		pthread_cond_broadcast(&wake);
		pthread_mutex_unlock(&lock);
	}
}

static void publish(void) {
	__atomic_store_n(&ringHead, headLocal, __ATOMIC_SEQ_CST);
	wakeIfSleeping();
}

static void push(u64 c) {
	if (headLocal - tailSeen >= RING) {
		tailSeen = __atomic_load_n(&ringTail, __ATOMIC_ACQUIRE);
		if (headLocal - tailSeen >= RING) {
			publish();
		}
		while (headLocal - tailSeen >= RING) {
			sched_yield();
			wakeIfSleeping();
			tailSeen = __atomic_load_n(&ringTail, __ATOMIC_ACQUIRE);
		}
	}
	ring[headLocal++ & (RING - 1)] = c;
}

static void start(void) {
	memcpy(vram, md.vdp.vram.memory, sizeof(vram));
	memcpy(vsram, md.vdp.vsram.memory, sizeof(vsram));
	memcpy(cram, md.vdp.cram.memory, sizeof(cram));
	stopping = false;
	mdRenderThreaded = pthread_create(&thread, NULL, renderThread, NULL) == 0;
}

// The line to fill in for the next: one in the pool for the thread (started when first wanted), or one
// drawn at once.
struct MdLine* mdLineNext(bool threaded) {
	if (threaded && wanted && !mdRenderThreaded) {
		start();
	}
	if (!threaded || !mdRenderThreaded) {
		return &scratch;
	}
	while (linesGiven - __atomic_load_n(&linesDone, __ATOMIC_ACQUIRE) >= POOL) {
		publish();
		sched_yield();
	}
	return &pool[linesGiven & (POOL - 1)];
}

void mdLineSubmit(struct MdLine* l) {
	if (l == &scratch) {
		mdDrawLineLive(l);
		return;
	}
	push((u64) CMD_LINE << 56 | (linesGiven++ & (POOL - 1)));
	// (Given sixteen lines at a time, so the thread isn't woken for each; a fence gives the rest.)
	if (!(linesGiven & 15)) {
		publish();
	}
}

void mdRenderVram(u32 address, u16 data) {
	push((u64) CMD_VRAM << 56 | (u64) (address & 0x7fff) << 16 | data);
}

void mdRenderVsram(u32 address, u16 data) {
	push((u64) CMD_VSRAM << 56 | (u64) (address & 63) << 16 | data);
}

void mdRenderCram(u32 address, u16 data) {
	push((u64) CMD_CRAM << 56 | (u64) (address & 63) << 16 | data);
}

static void fmStart(void) {
	if (!fmLive) {
		fm = md.opn2.chip;
		fmLive = true;
	}
}

static void fmGive(void) {
	if (fmOwed) {
		push((u64) CMD_FM_RUN << 56 | fmOwed);
		fmOwed = 0;
	}
}

void mdRenderFmSample(void) {
	fmStart();
	if (++fmOwed == 64) {
		fmGive();
	}
}

void mdRenderFmWrite(u16 address, u8 data) {
	fmStart();
	fmGive();
	push((u64) CMD_FM_WRITE << 56 | (u64) (address & 3) << 8 | data);
}

void mdRenderFmPower(void) {
	fmStart();
	fmGive();
	push((u64) CMD_FM_POWER << 56);
}

// Every line given to the thread drawn, and its FM samples made: the chip's state back in md.opn2.chip
// (whose own timers and volumes stay).
void mdRenderFence(void) {
	if (!mdRenderThreaded) {
		return;
	}
	if (fmLive) {
		fmGive();
	}
	publish();
	while (__atomic_load_n(&ringTail, __ATOMIC_ACQUIRE) != headLocal) {
		wakeIfSleeping();
		sched_yield();
	}
	tailSeen = headLocal;
	if (fmLive) {
		struct Ym2612* y = &md.opn2.chip;
		struct Ym2612 kept = *y;
		*y = fm;
		y->timerA = kept.timerA, y->timerB = kept.timerB;
		memcpy(y->gain, kept.gain, sizeof(y->gain));
		fmLive = false;
	}
}

// The thread's memories made the VDP's again (a state loaded, the console powered on).
void mdRenderSync(void) {
	if (!mdRenderThreaded) {
		return;
	}
	mdRenderFence();
	memcpy(vram, md.vdp.vram.memory, sizeof(vram));
	memcpy(vsram, md.vdp.vsram.memory, sizeof(vsram));
	memcpy(cram, md.vdp.cram.memory, sizeof(cram));
}

void mdRenderStop(void) {
	if (!mdRenderThreaded) {
		return;
	}
	mdRenderFence();
	pthread_mutex_lock(&lock);
	stopping = true;
	pthread_cond_broadcast(&wake);
	pthread_mutex_unlock(&lock);
	pthread_join(thread, NULL);
	mdRenderThreaded = false;
}

// Whether lines may be drawn on a thread.
void mdRenderThreads(bool on) {
	if (!on) {
		mdRenderStop();
	}
	wanted = on;
}
