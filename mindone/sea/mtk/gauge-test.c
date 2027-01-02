// SPDX-License-Identifier: GPL-2.0
/*
 * sea_gauge.h with a made-up battery, on a computer:
 *   cc -O2 -o gauge-test gauge-test.c && ./gauge-test curves.txt
 * curves.txt: one line per temperature, "temp n mah ocv res mah ocv res ...", out of the
 * phone's device tree (battery0_profile_t0 to t4).
 */
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef long long s64;
typedef unsigned int u32;
#define max(a, b) ({ __typeof__(a) _a = (a); __typeof__(b) _b = (b); _a > _b ? _a : _b; })
#define min(a, b) ({ __typeof__(a) _a = (a); __typeof__(b) _b = (b); _a < _b ? _a : _b; })
#define clamp(v, l, h) min(max(v, l), h)
#define abs(x) ({ __typeof__(x) _x = (x); _x < 0 ? -_x : _x; })
static s64 div_s64(s64 a, int b) { return a / b; }
static s64 div64_s64(s64 a, s64 b) { return a / b; }
#include "sea_gauge.h"

static struct gauge_curve curves[GAUGE_TEMPS];
static int ncurves;

static void read_curves(const char *name)
{
	FILE *f = fopen(name, "r");
	int i;

	while (ncurves < GAUGE_TEMPS &&
	       fscanf(f, "%d %d", &curves[ncurves].temp, &curves[ncurves].n) == 2) {
		for (i = 0; i < curves[ncurves].n; i++)
			if (fscanf(f, "%u %u %u", &curves[ncurves].mah[i],
				   &curves[ncurves].ocv[i], &curves[ncurves].res[i]) != 3)
				exit(1);
		ncurves++;
	}
	fclose(f);
}

static double rnd(void) { return rand() / (RAND_MAX + 1.0); }

struct cell {
	double cap;		/* of the new one */
	double res;		/* times the new one */
	double out;		/* mAh taken out of it */
	double slow;		/* V over the slow part */
	double gain;		/* of the counter */
	double car;		/* uAh */
	struct gauge tab;
};

/* the resting voltage and the resistance of the real cell, 0.1 mV and 0.1 mOhm */
static void cell_at(struct cell *c, double *ocv, double *res)
{
	const struct gauge_curve *k = &c->tab.now;
	double mah = c->out * 10 / c->cap;
	int i;

	for (i = 1; i < k->n - 1 && mah > k->mah[i]; i++)
		;
	double t = (mah - k->mah[i - 1]) / (k->mah[i] - (double)k->mah[i - 1]);
	*ocv = k->ocv[i - 1] + t * ((double)k->ocv[i] - k->ocv[i - 1]);
	*res = k->res[i - 1] + t * ((double)k->res[i] - k->res[i - 1]);
}

static double cell_mv(struct cell *c, double ma)
{
	double ocv, res;

	cell_at(c, &ocv, &res);
	return ocv / 10 + ma * (res * c->res * 0.75 + GAUGE_BOARD_RES) / 10000 + c->slow * 1000;
}

static void cell_step(struct cell *c, double ma, double s)
{
	double ocv, res, want;

	cell_at(c, &ocv, &res);
	want = ma * res * c->res * 0.45 / 1e7;
	c->slow += (want - c->slow) * (1 - exp(-s / 90));
	c->out -= ma * s / 3600;
	c->car += ma * s / 3.6 * c->gain;
}

static double worst_end, worst_mid, sum[2];
static long over[2], num[2];
static int early, runs, rises;

static void drain(unsigned int seed, bool verbose)
{
	struct cell c = { 0 };
	struct gauge g = { 0 };
	double load = 300, ocv, res, full;
	int temp, stored, n, shown, last, ua;
	s64 ms = 0;

	srand(seed);
	temp = 150 + rnd() * 300;
	c.cap = 0.78 + rnd() * 0.24;
	c.res = 0.9 + rnd() * 0.8;
	c.gain = 0.97 + rnd() * 0.06;
	memcpy(c.tab.curve, curves, sizeof(curves));
	c.tab.curves = ncurves;
	gauge_temp(&c.tab, temp);
	memcpy(g.curve, curves, sizeof(curves));
	g.curves = ncurves;
	gauge_temp(&g, temp);
	full = gauge_full(&g) / 10.0 * c.cap;
	c.out = full * rnd() * 0.7;
	stored = 100 - 100 * c.out / full + (rnd() - 0.5) * 50;
	stored = clamp(stored, 1, 100);
	gauge_start(&g, stored, cell_mv(&c, -900), -900000, (int)c.car, false, 0);
	last = g.shown;
	if (verbose)
		printf("seed %u: cell %.0f %%, resistance x%.2f, %d degrees, really %.0f, stored %d, begins with %d\n",
		       seed, c.cap * 100, c.res, temp / 10, 100 - 100 * c.out / full, stored, last);
	for (n = 0; n < 2000000; n++) {
		double s = 5;

		if (rnd() < 0.01)
			load = rnd() < 0.3 ? 1000 + rnd() * 1500 : 150 + rnd() * 700;
		if (rnd() < 0.003) {		/* asleep */
			s = 60 + rnd() * 3000;
			load = 15 + rnd() * 30;
		}
		ua = -load * 1000;
		cell_step(&c, -load, s);
		ms += s * 1000;
		if (s > 5)
			load = 400;
		ua = -load * 1000 * (0.85 + rnd() * 0.3);	/* not read at the same moment */
		shown = gauge_update(&g, cell_mv(&c, -load) + rnd() * 6 - 3, ua, (int)c.car, false,
				     false, ms);
		if (shown > last)
			rises++;
		last = shown;
		double real = 100 - 100 * c.out / full;

		if (ms > 1800000 && real > 0) {
			worst_mid = max(worst_mid, fabs(real - shown));
			sum[real < 15] += fabs(real - shown);
			over[real < 15] += fabs(real - shown) > 7;
			num[real < 15]++;
		}
		if (verbose && n % 2000 == 0)
			printf("  %5.1f h: really %5.1f, shown %3d, count and voltage %6.2f +- %5.2f, voltage %6.2f +- %5.2f, %4.0f mV\n",
			       ms / 3.6e6, real, shown, g.soc / 1e7, g.err / 1e7, g.volt_soc / 100.0,
			       g.volt_err / 100.0, cell_mv(&c, -load));
		if (shown == 0) {
			early += real > 6;
			break;
		}
		/* 1.5 A more for a moment, and the PMIC gives up at 2.9 V */
		if (cell_mv(&c, -load) - 1500 * 0.11 * c.res < 2900) {
			worst_end = max(worst_end, (double)shown);
			if (shown > 2 || verbose)
				printf("seed %u: off at %d %% (really %.1f, cell %.0f %%, resistance x%.2f)\n",
				       seed, shown, real, c.cap * 100, c.res);
			break;
		}
	}
	(void)ocv; (void)res;
	runs++;
}

static double worst_charge;
static int worst_jump, jumps, restarts, not_full;

/* the phone goes off and on again with the charger in, as from charging while off to Android */
static int restart(struct gauge *g, struct cell *c, double ma, s64 ms)
{
	int old = g->shown, jump;

	g->running = false;
	cell_step(c, 0, 20);
	gauge_start(g, old, cell_mv(c, ma) + rnd() * 6 - 3, ma * 1000, (int)c->car, true, ms);
	jump = abs(g->shown - old);
	worst_jump = max(worst_jump, jump);
	jumps += jump > 2;
	restarts++;
	return g->shown;
}

static void charge(unsigned int seed)
{
	struct cell c = { 0 };
	struct gauge g = { 0 };
	int temp, shown, last, n, falls = 0;
	double full, ma, real = 0;
	s64 ms = 0;
	bool done = false;

	srand(seed);
	temp = 200 + rnd() * 220;
	c.cap = 0.78 + rnd() * 0.24;
	c.res = 0.9 + rnd() * 0.8;
	c.gain = 0.97 + rnd() * 0.06;
	memcpy(c.tab.curve, curves, sizeof(curves));
	c.tab.curves = ncurves;
	gauge_temp(&c.tab, temp);
	memcpy(g.curve, curves, sizeof(curves));
	g.curves = ncurves;
	gauge_temp(&g, temp);
	full = gauge_full(&g) / 10.0 * c.cap;
	c.out = full * (0.9 + rnd() * 0.1);
	gauge_start(&g, 1 + rnd() * 20, cell_mv(&c, 500), 500000, 0, true, 0);
	last = g.shown;
	ma = 2000;
	for (n = 0; n < 100000 && !done; n++) {
		cell_step(&c, ma, 5);
		ms += 5000;
		if (cell_mv(&c, ma) > 4432)
			ma *= 0.985;
		done = ma < 250;
		shown = gauge_update(&g, cell_mv(&c, ma) + rnd() * 6 - 3, ma * 1000, (int)c.car,
				     true, done, ms);
		falls += shown < last;
		last = shown;
		if (rnd() < 0.003)
			last = restart(&g, &c, ma, ms);
		real = 100 - 100 * c.out / full;
		if (ms > 900000)
			worst_charge = max(worst_charge, fabs(real - shown));
	}
	if (falls)
		printf("charge %u: %d steps down\n", seed, falls);
	/* it shows 100 a few minutes after the end, and again after a restart */
	for (n = 0; n < 200; n++) {
		cell_step(&c, 0, 5);
		ms += 5000;
		gauge_update(&g, cell_mv(&c, 0) + rnd() * 6 - 3, 0, (int)c.car, true, true, ms);
	}
	if (g.shown == 100)
		not_full += restart(&g, &c, -300 * (rnd() < 0.5), ms) != 100;
}

int main(int argc, char **argv)
{
	unsigned int i;

	read_curves(argv[1]);
	if (argc > 2) {
		drain(atoi(argv[2]), true);
		return 0;
	}
	for (i = 1; i <= 400; i++)
		drain(i, false);
	for (i = 1; i <= 200; i++)
		charge(i);
	printf("%d batteries: %.0f %% shown at worst when the phone goes off, %d told empty with more than 6 %% left, %.0f points off at worst after half an hour, %d steps up; charging %.0f points off at worst\n",
	       runs, worst_end, early, worst_mid, rises, worst_charge);
	printf("restarts while charging: %d, %d of them moved the number by more than 2, at most by %d; %d of 200 full ones came back below 100 %%\n",
	       restarts, jumps, worst_jump, not_full);
	for (i = 0; i < 2; i++)
		printf("%s: %.1f points off on average, more than 7 in %.1f %% of the time\n",
		       i ? "below 15 %" : "above", sum[i] / num[i], 100.0 * over[i] / num[i]);
	return 0;
}
