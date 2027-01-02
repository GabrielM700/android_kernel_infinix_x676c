// SPDX-License-Identifier: GPL-2.0
/*
 * sea_frame_core.h against a model of the phone: two A76 and six A55 with their clocks and
 * voltages, schedutil, PELT, EAS' choice of a cluster, a 90 Hz screen, a game of two threads.
 *
 *	cc -O2 -o frame-sim frame-sim.c -lm && ./frame-sim
 *
 * It tells one way of setting floors from another. It does not tell what a game does on the phone.
 */
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint64_t u64;
typedef uint32_t u32;
#define div64_u64(a, b) ((a) / (b))
#include "sea_frame_core.h"

#define US 1000ull
#define MS 1000000ull
#define DT (50 * US)
#define VSYNC 11111111ull

static const int mhz[2][16] = {
	{ 300, 500, 774, 975, 1075, 1175, 1275, 1375, 1500, 1618, 1666, 1733, 1800, 1866, 1933, 2000 },
	{ 500, 774, 835, 1002, 1085, 1169, 1308, 1419, 1530, 1670, 1733, 1796, 1860, 1923, 1986, 2060 },
};
static const int mv[2][16] = {
	{ 600, 600, 675, 725, 750, 775, 800, 825, 856, 875, 900, 925, 950, 981, 1006, 1031 },
	{ 600, 675, 693, 743, 775, 800, 843, 875, 912, 956, 981, 1012, 1037, 1062, 1093, 1118 },
};
static const double top[2] = { 427, 1024 }, power[2] = { 110, 420 };	/* uW per MHz and V^2 */

struct thread { double util, est, left, mem; int cl; bool runs; u32 floor; double ran, done; u64 woke; };
struct game {
	const char *name;
	double main, draw, gpu;		/* ms at the fastest clock */
	double noise, spike, mem;	/* share, chance, share that the clock does not help */
	bool piped;			/* both threads work at once, one frame apart */
	int every;			/* screen pictures per frame it aims for */
	int pause;			/* draws 1 s, rests 1 s */
};
enum { NONE, OLD, NEW, FASTEST, NR_WAYS };
static const char *ways[] = { "nada", "antigo", "novo", "sempre no maximo" };

static double rnd(void) { return rand() / (RAND_MAX + 1.0); }
static double cap(int c, int i) { return top[c] * mhz[c][i] / mhz[c][15]; }

/* the one before: a look every 16 frames, a step up for each late one */
struct old { u64 goal, since, shortest, longest; int frames, late, even, quiet, hold; u32 level; bool lowered; double ran; };
static void old_frame(struct old *o, u64 now, u64 took, double ran, struct thread *t)
{
	if (took > 200 * MS) { o->since = now; o->frames = o->late = 0; o->longest = 0; o->shortest = ~0ull; o->ran = ran; return; }
	o->frames++; if (took < o->shortest) o->shortest = took; if (took > o->longest) o->longest = took;
	if (o->goal && took > o->goal * 3 / 2) o->late++;
	if (o->frames < 16) return;
	u64 avg = (now - o->since) / 16; int busy = (ran - o->ran) * 100 / (now - o->since);
	if (!o->goal || avg < o->goal) { o->goal = avg; o->even = 0; }
	else if (busy < 60 && o->longest - o->shortest < avg / 4) { if (++o->even >= 4) o->goal = avg; }
	else { o->even = 0; o->goal += (avg - o->goal) / 64; }
	if (o->late && busy >= 60) { if (o->lowered) o->hold = fmin(o->hold * 2, 128); o->lowered = false; o->quiet = 0; o->level += 96 * (o->late > 4 ? 4 : o->late); }
	else if (++o->quiet >= (o->hold > 8 ? o->hold : 8)) { if (o->hold < 8) o->hold = 8; o->quiet = o->hold / 2; o->lowered = o->level; u32 d = busy < 30 ? 96 : 48; o->level -= o->level < d ? o->level : d; }
	if (o->level > 800) o->level = 800;
	t[0].floor = t[1].floor = o->level; o->since = now; o->frames = o->late = 0; o->longest = 0; o->shortest = ~0ull; o->ran = ran;
}

static void run(const struct game *g, int way, double *jank, double *low, double *mw)
{
	struct thread t[2] = { 0 }; struct sf_frame f = { 0 }; struct old o = { .shortest = ~0ull };
	int fr[2] = { 0, 0 }, shown = 0, missed = 0, queued = 0, phase = 0; u64 last = 0, freq_at[2] = { 0 }, next = VSYNC;
	double energy = 0, decay = pow(0.5, (double)DT / (32 * MS)), gpu_left = 0, ms[20000], scale = 1; int nms = 0, n = 0, waits = 0, checked = 0;
	bool main_busy = false, draw_busy = false, want = false, rest = false; int main_out = 0; u64 shown_at = 0; int gpu_q = 0;
	bool gpu_bound = g->gpu > 11.2 * g->every;
	srand(7); t[0].mem = t[1].mem = g->mem;
	for (u64 now = 0; now < 40000 * MS; now += DT) {
		/* clocks: schedutil, at most every ms */
		double need[2] = { 0, 0 };
		for (int i = 0; i < 2; i++) if (t[i].runs) { double u = fmax(t[i].util, t[i].est) * 1.25; if (u < t[i].floor) u = t[i].floor; if (u > need[t[i].cl]) need[t[i].cl] = u; }
		for (int c = 0; c < 2; c++) if (now - freq_at[c] >= MS && need[c] > 0) { int i = 0; while (i < 15 && cap(c, i) < need[c]) i++; if (i != fr[c]) { fr[c] = i; freq_at[c] = now; } }
		/* work */
		for (int i = 0; i < 2; i++) {
			struct thread *x = &t[i]; double k = cap(x->cl, fr[x->cl]);
			if (x->runs) {
				double speed = 1 / ((1 - x->mem) * 1024 / k + x->mem);
				x->left -= DT * speed; x->ran += DT; x->done += DT * k / 1024; f.t[i].done += DT * k / 1024;
				energy += power[x->cl] * mhz[x->cl][fr[x->cl]] * (mv[x->cl][fr[x->cl]] / 1000.0) * (mv[x->cl][fr[x->cl]] / 1000.0) * DT / 1e9 / 1000;
				/* too much for the small ones: a tick moves it */
				if (x->cl == 0 && now - x->woke >= 4 * MS && (fmax(x->util, x->est) * 1.25 > top[0] || x->floor > top[0])) x->cl = 1;
			}
			x->util = x->util * decay + (x->runs ? k * (1 - decay) : 0);
			if (x->runs && x->left <= 0) { x->runs = false; x->est = x->util > x->est ? x->util : x->est + (x->util - x->est) / 4; }
		}
		if (gpu_q && (gpu_left -= DT) <= 0) { gpu_q--; shown_at++; queued++; gpu_left = gpu_q ? g->gpu * MS * scale : 0; }
		/* the game */
		if (main_busy && !t[0].runs) { main_busy = false; main_out++; }
		if (draw_busy && !t[1].runs) {
			draw_busy = false;
			if (!gpu_q++) gpu_left = g->gpu * MS * scale;
			u64 took = now - last; last = now; n++;
			double ran = t[0].ran + t[1].ran; static double ran0; if (n == 1) ran0 = 0;
			if (way == OLD) old_frame(&o, now, took, ran, t);
			if (way == NEW) {
				if (took < 200 * MS && n > 1) sf_frame_end(&f, took, VSYNC, (ran - ran0) * 100 / took, gpu_bound, 1024);
				else { sf_pause(&f); for (int i = 0; i < 2; i++) f.t[i].done = 0; }
				for (int i = 0; i < 2; i++) t[i].floor = f.t[i].floor;
			}
			ran0 = ran; checked = 0;
		}
		if (way == NEW && n > 1 && now - last < 200 * MS && sf_next_check(&f, checked) && now - last > sf_next_check(&f, checked) &&
		    sf_frame_check(&f, checked++, 1024))
			for (int i = 0; i < 2; i++) t[i].floor = f.t[i].floor;
		if (way == FASTEST) t[0].floor = t[1].floor = 1024;
		#define START(i, w) do { struct thread *x = &t[i]; double u = fmax(x->util, x->est); x->left = (w) * MS * scale * (1 + g->noise * (rnd() * 2 - 1)); x->runs = true; x->woke = now; x->cl = u * 1.25 > top[0] || x->floor > top[0]; } while (0)
		if (main_out && !draw_busy && gpu_q + queued < 3) { main_out--; draw_busy = true; START(1, g->draw); }
		/* the screen */
		if (now >= next) {
			next += VSYNC; phase++;
			if (way == NEW && rest && now - last > 300 * MS && now - last < 320 * MS) { sf_pause(&f); for (int i = 0; i < 2; i++) t[i].floor = f.t[i].floor; }
			bool was = rest; rest = g->pause && (now / (1000 * MS)) % 2;
			if (!rest && !was && now > 3000 * MS) waits++;
			if (queued && phase % g->every == 0) { queued--; shown++; if (now > 3000 * MS && !was) { ms[nms++] = waits; } waits = 0; }
			else if (!rest && !was && now > 3000 * MS && waits >= g->every) missed++;
			if (rest) waits = 0;
			want = phase % g->every == 0;
			if (!main_busy && !rest && want && main_out < (g->piped ? 1 : 1) && (g->piped || !draw_busy)) {
				scale = rnd() < g->spike ? 1.8 : 1; main_busy = true; START(0, g->main);
			}
		}
	}
	if (way == NEW && getenv("V")) printf("    alvo %.1f ms ganho %u resgates %u de %u, atrasos %u, ocupado %u, pisos %u %u\n", f.goal / 1e6, f.gain, f.rescued, f.seen, f.late_all, f.busy, t[0].floor, t[1].floor);
	double sum = 0; for (int i = 0; i < nms; i++) sum += ms[i];
	/* the slowest hundredth of the frames */
	for (int i = 0; i < nms; i++) for (int j = i + 1; j < nms && i < nms / 100 + 1; j++) if (ms[j] > ms[i]) { double x = ms[i]; ms[i] = ms[j]; ms[j] = x; }
	double worst = 0; int k = nms / 100 + 1; for (int i = 0; i < k; i++) worst += ms[i];
	*jank = 90.0 / g->every - nms / (37.0 * (g->pause ? 0.5 : 1)); *low = 90.0 / (worst / k); *mw = energy / 40;
	(void)sum; (void)missed; (void)shown; (void)shown_at;
}

int main(void)
{
	static const struct game games[] = {
		{ "leve, lista rolando com pausas", 1.0, 1.5, 3, .3, .02, .1, false, 1, 1 },
		{ "jogo medio, uma tarefa apos a outra", 2.6, 2.6, 6, .2, .03, .15, false, 1 },
		{ "jogo medio, em paralelo", 4.0, 3.5, 7, .2, .03, .15, true, 1 },
		{ "jogo pesado, em paralelo", 7.0, 5.5, 8, .2, .03, .15, true, 1 },
		{ "pesado demais a 90, em paralelo", 12.0, 7.0, 9, .2, .03, .15, true, 1 },
		{ "30 quadros de proposito", 6.0, 5.0, 9, .2, .03, .15, true, 3 },
		{ "a GPU e que nao da conta", 3.0, 3.0, 16, .2, .03, .15, true, 1 },
	};
	for (unsigned i = 0; i < sizeof(games) / sizeof(*games); i++) {
		printf("%s\n", games[i].name);
		for (int w = 0; w < NR_WAYS; w++) {
			double j, l, m; run(&games[i], w, &j, &l, &m);
			printf("  %-17s %5.1f quadros/s, 1%% piores %5.1f, %4.0f mW\n", ways[w], 90.0 / games[i].every - j, l, m);
		}
	}
	return 0;
}
