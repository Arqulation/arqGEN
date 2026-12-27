/* Copyright (c) 2026 Magnominus
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */
#include "md.h"

#include <pthread.h>
#include <sched.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

// Fast's lines drawn on a thread of their own, as arqSNES's renderer is: fed in order through a ring of
// the writes to the VDP's memories and the lines (and CRAM dots) to draw, each line drawn with the
// memories as they were when it started. Without the thread, a line is drawn at once from the VDP's own.
// Its FM and PSG sound made on another (the chips' writes and the samples to make, through a ring of its
// own), or on the drawing thread where the device has fewer than three cores. Balanced draws its lines
// itself but makes its sound on that thread of its own too (on two cores or more).

enum { RING = 1 << 16, POOL = 1024 };
enum { SPIN_MOST = 30000, SPIN_LEAST = 4000 };
enum { SOUND_BATCH = 256 };  // the FM samples given to the sound thread at a time
enum { LINE_BATCH = 64 };    // and the lines to the drawing thread, a power of two
enum { CMD_VRAM, CMD_VSRAM, CMD_CRAM, CMD_LINE, CMD_FM_RUN, CMD_FM_WRITE, CMD_FM_POWER, CMD_JOB, CMD_PSG_RUN, CMD_PSG_WRITE };

// A thread fed through a ring of commands, which it does in order.
struct Worker {
	u64 ring[RING];
	// The thread's and the main thread's counters on cache lines of their own.
	_Alignas(64) u32 head;  // written by the main thread
	_Alignas(64) u32 tail;  // by the worker
	_Alignas(64) u32 headLocal, tailSeen;
	pthread_t thread;
	pthread_mutex_t lock;
	pthread_cond_t wake;
	bool running, sleeping, stopping;
	u32 spin, slept;  // (the worker's own: how long it waits awake, in ns, and its sleeps without a wait since)
};

static struct Worker draw = { .lock = PTHREAD_MUTEX_INITIALIZER, .wake = PTHREAD_COND_INITIALIZER };
static struct Worker sound = { .lock = PTHREAD_MUTEX_INITIALIZER, .wake = PTHREAD_COND_INITIALIZER };
static struct Worker* fmWorker = &draw;  // the one the FM commands go to (sound, or draw)

static u16 vram[32768], vsram[40], cram[64];
static struct MdLine pool[POOL], scratch;
static _Alignas(64) u32 linesGiven;
static _Alignas(64) u32 linesDone;

// The worker's YM2612 (a copy of md.opn2.chip from the first FM command after a fence), and the samples the
// main thread has run its timers for but not yet given.
static struct Ym2612 fm;
static bool fmLive;
static u32 fmOwed, fmUnseen;
// And its PSG (a copy of md.vdp.psg.chip from the first PSG command after a fence).
static struct Sn76489 psg;
static bool psgLive;

// A job given to the drawing thread (mdRenderJob): run after the lines given before it.
static void (*jobRun)(void*);
static void* jobArg;

static bool wanted = true;
bool mdRenderThreaded;
bool mdSoundThreaded;
void (*mdLineDrawn)(const struct MdLine* l);

static void command(u64 c) {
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
	} else if (kind == CMD_PSG_RUN) {
		mdPsgSteps(&psg, (u32) c, false);
	} else if (kind == CMD_PSG_WRITE) {
		sn76489Write(&psg, (u8) c);
	} else if (kind == CMD_JOB) {
		jobRun(jobArg);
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
		const struct MdLine* l = &pool[(u32) c & (POOL - 1)];
		mdDrawLine(l, vram, vsram, cram);
		if (mdLineDrawn) {
			mdLineDrawn(l);
		}
		__atomic_store_n(&linesDone, linesDone + 1, __ATOMIC_RELEASE);
	}
}

static inline void cpuRelax(void) {
#if defined(__aarch64__) || (defined(__arm__) && __ARM_ARCH >= 7)
	__asm__ volatile("yield");
#elif defined(__x86_64__) || defined(__i386__)
	__builtin_ia32_pause();
#endif
}

static void* workerThread(void* arg) {
	struct Worker* w = arg;
	for (;;) {
		u32 tail = w->tail;
		while (tail != __atomic_load_n(&w->head, __ATOMIC_ACQUIRE)) {
			command(w->ring[tail & (RING - 1)]);
			tail++;
			__atomic_store_n(&w->tail, tail, __ATOMIC_RELEASE);
		}
		// A short spin first, then sleep: on a fast device 30 us spans the gap to the next batch most of
		// the time, so the main thread rarely pays for a wake. On a slow one the gap is longer, and the
		// spin only uses the core up: after one in vain the next is half as long, down to none, but for
		// one now and then to see whether the gaps are short again.
		if (tail == __atomic_load_n(&w->head, __ATOMIC_ACQUIRE) && (w->spin >= SPIN_LEAST || ++w->slept >= 64)) {
			struct timespec t0, t;
			bool const probe = w->spin < SPIN_LEAST;
			long const most = probe ? SPIN_MOST : w->spin;
			w->slept = 0;
			w->spin = SPIN_MOST;
			clock_gettime(CLOCK_MONOTONIC, &t0);
			while (tail == __atomic_load_n(&w->head, __ATOMIC_ACQUIRE)) {
				for (int i = 0; i < 32; i++) {
					cpuRelax();
				}
				clock_gettime(CLOCK_MONOTONIC, &t);
				if ((t.tv_sec - t0.tv_sec) * 1000000000L + (t.tv_nsec - t0.tv_nsec) >= most) {
					w->spin = probe ? 0 : (u32) most / 2;
					break;
				}
			}
		}
		// Sleeping is set before the ring is looked at again, and publish looks at it after adding to the
		// ring, both in one order: one of the two sees the other.
		pthread_mutex_lock(&w->lock);
		__atomic_store_n(&w->sleeping, true, __ATOMIC_SEQ_CST);
		while (tail == __atomic_load_n(&w->head, __ATOMIC_SEQ_CST) && !w->stopping) {
			pthread_cond_wait(&w->wake, &w->lock);
		}
		__atomic_store_n(&w->sleeping, false, __ATOMIC_SEQ_CST);
		bool stop = w->stopping && tail == __atomic_load_n(&w->head, __ATOMIC_SEQ_CST);
		pthread_mutex_unlock(&w->lock);
		if (stop) {
			return NULL;
		}
	}
}

static void wakeIfSleeping(struct Worker* w) {
	if (__atomic_load_n(&w->sleeping, __ATOMIC_SEQ_CST)) {
		pthread_mutex_lock(&w->lock);
		pthread_cond_broadcast(&w->wake);
		pthread_mutex_unlock(&w->lock);
	}
}

static void publish(struct Worker* w) {
	__atomic_store_n(&w->head, w->headLocal, __ATOMIC_SEQ_CST);
	wakeIfSleeping(w);
}

static void push(struct Worker* w, u64 c) {
	if (w->headLocal - w->tailSeen >= RING) {
		w->tailSeen = __atomic_load_n(&w->tail, __ATOMIC_ACQUIRE);
		if (w->headLocal - w->tailSeen >= RING) {
			publish(w);
		}
		while (w->headLocal - w->tailSeen >= RING) {
			sched_yield();
			wakeIfSleeping(w);
			w->tailSeen = __atomic_load_n(&w->tail, __ATOMIC_ACQUIRE);
		}
	}
	w->ring[w->headLocal++ & (RING - 1)] = c;
}

// Everything given to the worker done.
static void drain(struct Worker* w) {
	if (!w->running) {
		return;
	}
	// (Asleep, all it was given done: the rest, not given yet, is done here, sooner than it would wake. Its
	// lock is held, so it sees both counters moved when it does.)
	if (w->head != w->headLocal && __atomic_load_n(&w->sleeping, __ATOMIC_SEQ_CST)) {
		pthread_mutex_lock(&w->lock);
		if (w->sleeping && __atomic_load_n(&w->tail, __ATOMIC_ACQUIRE) == w->head) {
			for (u32 n = w->head; n != w->headLocal; ++n) {
				command(w->ring[n & (RING - 1)]);
			}
			__atomic_store_n(&w->tail, w->headLocal, __ATOMIC_RELEASE);
			__atomic_store_n(&w->head, w->headLocal, __ATOMIC_SEQ_CST);
			w->tailSeen = w->headLocal;
		}
		pthread_mutex_unlock(&w->lock);
	}
	if (w->tailSeen == w->headLocal) {
		return;
	}
	publish(w);
	while (__atomic_load_n(&w->tail, __ATOMIC_ACQUIRE) != w->headLocal) {
		wakeIfSleeping(w);
		sched_yield();
	}
	w->tailSeen = w->headLocal;
}

static bool workerStart(struct Worker* w) {
	w->stopping = false;
	w->head = w->tail = w->headLocal = w->tailSeen = 0;
	w->spin = SPIN_MOST, w->slept = 0;
	w->running = pthread_create(&w->thread, NULL, workerThread, w) == 0;
	return w->running;
}

static void workerStop(struct Worker* w) {
	if (!w->running) {
		return;
	}
	drain(w);
	pthread_mutex_lock(&w->lock);
	w->stopping = true;
	pthread_cond_broadcast(&w->wake);
	pthread_mutex_unlock(&w->lock);
	pthread_join(w->thread, NULL);
	w->running = false;
}

static void start(void) {
	memcpy(vram, md.vdp.vram.memory, sizeof(vram));
	memcpy(vsram, md.vdp.vsram.memory, sizeof(vsram));
	memcpy(cram, md.vdp.cram.memory, sizeof(cram));
	mdRenderThreaded = workerStart(&draw);
	if (!mdRenderThreaded) {
		return;
	}
	// (A sound thread Balanced started stays the one: the FM may be live on it.)
	fmWorker = sound.running || (sysconf(_SC_NPROCESSORS_ONLN) >= 3 && workerStart(&sound)) ? &sound : &draw;
	mdSoundThreaded = true;
}

// Balanced: the FM and the PSG made on a thread of their own, the lines still drawn here.
void mdRenderSoundStart(void) {
	if (mdSoundThreaded || !wanted || sysconf(_SC_NPROCESSORS_ONLN) < 2) {
		return;
	}
	if (workerStart(&sound)) {
		fmWorker = &sound;
		mdSoundThreaded = true;
	}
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
		publish(&draw);
		sched_yield();
	}
	return &pool[linesGiven & (POOL - 1)];
}

static void fmGive(void);

void mdLineSubmit(struct MdLine* l) {
	// The picture's last line: the threads are given all there is, and have the lower border's time for it.
	bool const last = !l->dot && l->vcounter == 223;
	if (last && sound.running && fmLive) {
		fmGive();
		fmUnseen = 0;
		publish(&sound);
	}
	if (l == &scratch) {
		mdDrawLineLive(l);
		if (mdLineDrawn) {
			mdLineDrawn(l);
		}
		return;
	}
	push(&draw, (u64) CMD_LINE << 56 | (linesGiven++ & (POOL - 1)));
	// (Given many lines at a time, so the thread isn't woken for each; a fence gives the rest.)
	if (last || !(linesGiven & (LINE_BATCH - 1))) {
		publish(&draw);
	}
}

void mdRenderVram(u32 address, u16 data) {
	push(&draw, (u64) CMD_VRAM << 56 | (u64) (address & 0x7fff) << 16 | data);
}

void mdRenderVsram(u32 address, u16 data) {
	push(&draw, (u64) CMD_VSRAM << 56 | (u64) (address & 63) << 16 | data);
}

void mdRenderCram(u32 address, u16 data) {
	push(&draw, (u64) CMD_CRAM << 56 | (u64) (address & 63) << 16 | data);
}

static void fmStart(void) {
	if (!fmLive) {
		fm = md.opn2.chip;
		fmLive = true;
	}
}

static void fmGive(void) {
	if (fmOwed) {
		push(fmWorker, (u64) CMD_FM_RUN << 56 | fmOwed);
		fmUnseen += fmOwed;
		fmOwed = 0;
		// (A thread of its own is given them a batch at a time, not woken at each write to the chip.)
		if (fmWorker == &sound && fmUnseen >= SOUND_BATCH) {
			fmUnseen = 0;
			publish(&sound);
		}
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
	push(fmWorker, (u64) CMD_FM_WRITE << 56 | (u64) (address & 3) << 8 | data);
}

void mdRenderFmPower(void) {
	fmStart();
	fmGive();
	push(fmWorker, (u64) CMD_FM_POWER << 56);
}

static void psgStart(void) {
	if (!psgLive) {
		psg = md.vdp.psg.chip;
		psgLive = true;
	}
}

void mdRenderPsgRun(u32 steps) {
	psgStart();
	push(fmWorker, (u64) CMD_PSG_RUN << 56 | steps);
}

void mdRenderPsgWrite(u8 data) {
	psgStart();
	push(fmWorker, (u64) CMD_PSG_WRITE << 56 | data);
}

// Every line given to the thread drawn, and its FM samples made: the chip's state back in md.opn2.chip
// (whose own timers and volumes stay).
void mdRenderFence(void) {
	if (!mdRenderThreaded && !mdSoundThreaded) {
		return;
	}
	if (fmLive) {
		fmGive();
	}
	if (!__atomic_load_n(&sound.sleeping, __ATOMIC_SEQ_CST)) {
		publish(&sound);  // (awake: it gets on with it meanwhile)
	}
	drain(&draw);
	drain(&sound);
	if (fmLive) {
		struct Ym2612* y = &md.opn2.chip;
		struct Ym2612 kept = *y;
		*y = fm;
		y->timerA = kept.timerA, y->timerB = kept.timerB;
		memcpy(y->gain, kept.gain, sizeof(y->gain));
		fmLive = false;
	}
	if (psgLive) {
		struct Sn76489* p = &md.vdp.psg.chip;
		u8 gain[4];
		memcpy(gain, p->gain, sizeof(gain));
		*p = psg;
		memcpy(p->gain, gain, sizeof(gain));
		psgLive = false;
	}
}

// A job run on the drawing thread, after every line given to it: false (and not run) with no thread.
bool mdRenderJob(void (*run)(void*), void* arg) {
	if (!mdRenderThreaded) {
		return false;
	}
	jobRun = run, jobArg = arg;
	push(&draw, (u64) CMD_JOB << 56);
	publish(&draw);
	return true;
}

// The job given done.
void mdRenderJobDone(void) {
	drain(&draw);
}

// The thread's memories made the VDP's again (a state loaded, the console powered on).
void mdRenderSync(void) {
	if (!mdRenderThreaded && !mdSoundThreaded) {
		return;
	}
	mdRenderFence();
	memcpy(vram, md.vdp.vram.memory, sizeof(vram));
	memcpy(vsram, md.vdp.vsram.memory, sizeof(vsram));
	memcpy(cram, md.vdp.cram.memory, sizeof(cram));
}

void mdRenderStop(void) {
	if (!mdRenderThreaded && !mdSoundThreaded) {
		return;
	}
	mdRenderFence();
	workerStop(&sound);
	workerStop(&draw);
	fmWorker = &draw;
	mdRenderThreaded = mdSoundThreaded = false;
}

// Whether lines may be drawn on a thread.
void mdRenderThreads(bool on) {
	if (!on) {
		mdRenderStop();
	}
	wanted = on;
}
