/* SPDX-License-Identifier: GPL-2.0 */
/*
 * What sea_frame.c decides, without anything of the kernel in it, so that frame-sim.c can run it
 * against a model of the phone.
 *
 * Work is counted in ns on the fastest core at its fastest clock, a floor in the units of uclamp:
 * 1024 is that core at that clock. work / time is therefore a floor.
 *
 * For every frame, like MediaTek's FPSGO:
 *  - how much work each thread of the app had to do for it is known when it ends, and with what
 *    the frames before had that says what the next one needs to be done in time. That is its
 *    floor, set before the frame starts and not after it came late;
 *  - a frame that turns out to be more work than that, or is late, gets all there is until it is
 *    done, FPSGO calls that rescue;
 *  - what it takes on top of that (threads that wait for each other, work that does not get
 *    faster with the clock) is learnt from frames that come late all the same.
 */
#ifndef SEA_FRAME_CORE_H
#define SEA_FRAME_CORE_H

#define SF_THREADS	5
#define SF_WINDOW	16		/* frames between two looks at what the app aims for */
#define SF_ONE		1024u
#define SF_GAIN		1280u		/* 1.25: done with a fifth of the time to spare */
#define SF_GAIN_MAX	4096u
#define SF_STEP		8		/* up by this part for a late one */
#define SF_HOLD		30		/* frames in time before the gain goes down ... */
#define SF_HOLD_MAX	720		/* ... and after going down brought late frames back */
#define SF_BUSY		60		/* percent of the time, all its threads together */
#define SF_LEAST	24u		/* a floor below this is none */
#define SF_RETRY	40		/* windows at less than the screen */

struct sf_thread {
	u64 done;			/* in this frame so far */
	u64 before[2];			/* in the last two */
	u64 mean, spread;		/* of all of them */
	u32 plan, floor;		/* what it needs by that, and what it has now */
};

struct sf_frame {
	struct sf_thread t[SF_THREADS];
	u64 goal;			/* ns between two frames when all is well */
	u64 window, shortest, longest;	/* of the frames since the last look */
	u64 last;			/* how long the one before took */
	u32 frames, even, slow;
	u32 gain, hold, in_time, odd;
	bool lowered, gpu;
	u32 busy, late_all, rescued;	/* for whoever asks */
	u32 seen;
};

static inline u64 sf_div(u64 a, u64 b)
{
	return b ? div64_u64(a, b) : 0;
}

static inline u32 sf_cap(u64 v, u32 max)
{
	return v > max ? max : (u32)v;
}

/* it is there for the first time, or another one than before */
static inline void sf_thread_new(struct sf_thread *t)
{
	memset(t, 0, sizeof(*t));
}

static inline u64 sf_median(u64 a, u64 b, u64 c)
{
	return a > b ? (b > c ? b : a > c ? c : a) : (a > c ? a : b > c ? c : b);
}

static inline u64 sf_expected(const struct sf_thread *t)
{
	return t->mean + t->spread;
}

/*
 * How far apart the frames ought to be, from the window that ends here. As fast as the screen,
 * until an app shows that it wants less: slower for a while, but evenly and with time to spare.
 * Now and then see whether that is still so. What does not work at full speed either is not worth
 * aiming for.
 */
static inline void sf_goal(struct sf_frame *f, u64 screen, bool limit)
{
	u64 average = sf_div(f->window, f->frames);

	if (average < screen)
		average = screen;
	if (average < f->goal) {
		f->goal = average;
		f->even = 0;
	} else if (f->busy < SF_BUSY && f->longest - f->shortest < average / 4) {
		if (++f->even >= 3 && average > f->goal + f->goal / 8) {
			f->goal = average;
			f->gain = SF_GAIN;
			f->hold = SF_HOLD;
			f->in_time = 0;
			f->lowered = false;
		}
	} else {
		f->even = 0;
		if (limit || f->gain == SF_GAIN_MAX)
			f->goal += (average - f->goal) / 8;
	}
	if (f->goal > screen + screen / 4 && ++f->slow >= SF_RETRY) {
		f->goal = screen;
		f->even = f->slow = 0;
	}
}

/*
 * A frame ended, took ns after the one before; t[].done says what it took. busy: for how much of
 * that time its threads ran, in percent and together. screen: ns between two pictures. gpu: that one is as fast as it goes and has
 * no time left, so the processor is not what these frames wait for.
 */
static inline void sf_frame_end(struct sf_frame *f, u64 took, u64 screen, u32 busy, bool gpu,
				u32 max)
{
	u64 period, slowest = 0;
	bool late, surprise = false;
	int i;

	if (!f->gain) {
		f->gain = SF_GAIN;
		f->hold = SF_HOLD;
	}
	if (!f->goal)
		f->goal = screen;
	for (i = 0; i < SF_THREADS; i++) {
		struct sf_thread *t = &f->t[i];
		u64 usual = sf_median(t->done, t->before[0], t->before[1]), off;

		/* more than anybody could know: no reason to give all that follow more */
		if (t->floor && t->done > sf_expected(t) + sf_expected(t) / 2)
			surprise = true;
		if (f->seen < 2)
			usual = t->done;
		t->before[1] = t->before[0];
		t->before[0] = t->done;
		if (!t->mean) {
			t->mean = usual;
			t->spread = usual / 8;
		} else {
			/* one odd frame counts for nothing, two do. More is believed at once, less bit by bit */
			off = usual > t->mean ? usual - t->mean : t->mean - usual;
			if (off > t->spread)
				t->spread += (off - t->spread) / 8;
			else
				t->spread -= (t->spread - off) / 16;
			if (usual > t->mean)
				t->mean += (off + 1) / 2;
			else
				t->mean -= off / 8;
		}
		t->done = 0;
		if (sf_expected(t) > slowest)
			slowest = sf_expected(t);
	}

	f->seen++;
	f->gpu = gpu;
	/* an app that waits for the screen may take turns: one frame late, one in time */
	late = took > f->goal + f->goal / 2 || took + f->last > f->goal * 2 + f->goal / 3;
	f->last = took;
	f->window += took;
	if (!f->frames++ || took < f->shortest)
		f->shortest = took;
	if (f->frames == 1 || took > f->longest)
		f->longest = took;
	f->late_all += late;
	f->busy = f->busy ? (f->busy * 7 + busy) / 8 : busy;

	/* what such a frame holds up comes late too */
	if (surprise)
		f->odd = 3;
	else if (f->odd)
		f->odd--;
	if (late && !gpu && !f->odd) {
		if (f->lowered)
			f->hold = f->hold * 2 > SF_HOLD_MAX ? SF_HOLD_MAX : f->hold * 2;
		f->lowered = false;
		f->in_time = 0;
		f->gain += f->gain / SF_STEP;
		if (f->gain > SF_GAIN_MAX)
			f->gain = SF_GAIN_MAX;
	} else if (!late && ++f->in_time >= f->hold && f->gain > SF_GAIN) {
		f->in_time = f->hold - f->hold / 4;
		f->lowered = true;
		f->gain -= (f->gain - SF_GAIN) / 8 + 1;
	}

	if (f->frames >= SF_WINDOW) {
		sf_goal(f, screen, slowest > f->goal);
		f->window = f->longest = f->shortest = 0;
		f->frames = 0;
	}

	/* with one thread that cannot do it in that time the others need not hurry either */
	period = f->goal > slowest ? f->goal : slowest;
	if (gpu && took > period)
		period = took;
	for (i = 0; i < SF_THREADS; i++) {
		u32 floor = sf_cap(sf_div(sf_expected(&f->t[i]) * f->gain, period), max);

		f->t[i].plan = f->t[i].floor = floor >= SF_LEAST ? floor : 0;
	}
}

/* when to look at a frame that has not ended yet, in ns after the one before; 0: no more */
static inline u64 sf_next_check(const struct sf_frame *f, int nr)
{
	if (!f->goal || f->seen < 4 || f->gpu || nr > 1)
		return 0;
	return nr ? f->goal + f->goal / 8 : f->goal / 2 + f->goal / 4;
}

/*
 * The frame is still not there. A thread that had more to do than expected already gets all there
 * is, and once the frame is late every one that works for it does. Most apps have a picture or
 * two in hand, so this often comes in time. Returns true if a floor went up.
 */
static inline bool sf_frame_check(struct sf_frame *f, int nr, u32 max)
{
	u64 done = 0, all = 0;
	bool more = false;
	int i;

	/* hardly anything done by now: no frame is being made, the picture just stands still */
	for (i = 0; i < SF_THREADS; i++) {
		done += f->t[i].done;
		all += f->t[i].mean;
	}
	if (done < all / 4)
		return false;
	for (i = 0; i < SF_THREADS; i++) {
		struct sf_thread *t = &f->t[i];
		u64 expect = sf_expected(t);

		if (!t->floor || t->floor >= max)
			continue;
		if (!nr && t->done < expect + expect / 4)
			continue;
		t->floor = max;
		more = true;
	}
	f->rescued += more;
	return more;
}

/* nothing was drawn for a while: when it goes on, begin with what was needed before */
static inline void sf_pause(struct sf_frame *f)
{
	int i;

	for (i = 0; i < SF_THREADS; i++)
		f->t[i].floor = f->t[i].plan;
}

#endif
