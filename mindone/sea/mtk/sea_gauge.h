/* SPDX-License-Identifier: GPL-2.0 */
/*
 * How full the battery is: the charge that the PMIC counted, held to what the voltage says.
 *
 * Counting alone keeps the error it started with, and it used to start with whatever number
 * had been stored last. The voltage alone says little around the middle, where 10 mV are
 * three points, and nothing wrong near the end, where the curve falls off. So each of them
 * carries how far off it may be, in points, and the better one wins: the count between, the
 * voltage below ten percent and after every rest.
 *
 * Nothing in here touches the phone, so that it can be tried with a made-up battery:
 * see gauge-test.c.
 */
#ifndef _SEA_GAUGE_H
#define _SEA_GAUGE_H

#define GAUGE_POINTS	100
#define GAUGE_TEMPS	5
#define GAUGE_ONE	1000000000LL	/* 100 %, so a point is 10^7 */
#define GAUGE_POINT	(GAUGE_ONE / 100)

/* The sense resistor, the connector and the board, on top of the cell; 0.1 mOhm */
#define GAUGE_BOARD_RES	175
/*
 * Empty is a resting voltage of 3.45 V; 0.1 mV. There is one more percent below it, but
 * there the phone goes off by itself as soon as it has something to do.
 */
#define GAUGE_EMPTY	34500

struct gauge_curve {
	int temp;		/* 0.1 degree */
	int n;
	u32 mah[GAUGE_POINTS];	/* taken out, 0.1 mAh, rising */
	u32 ocv[GAUGE_POINTS];	/* 0.1 mV, falling */
	u32 res[GAUGE_POINTS];	/* 0.1 mOhm */
};

struct gauge {
	struct gauge_curve curve[GAUGE_TEMPS];	/* warmest first, as the vendor has them */
	int curves;
	struct gauge_curve now;			/* at the battery's temperature */

	s64 soc;	/* of GAUGE_ONE */
	s64 err;	/* how far off that may be */
	int car;	/* the counter, uAh */
	bool running;

	int shown;	/* percent */
	s64 shown_ms;	/* when that last changed */
	s64 last_ms;
	int low;	/* readings in a row with a voltage too low to go on */

	/* for the log */
	int ocv, volt_soc, volt_err;	/* 0.1 mV, 0.01 % */
};

static inline int gauge_lerp(int x, int x0, int x1, int y0, int y1)
{
	return x0 == x1 ? y0 : y0 + (int)div_s64((s64)(y1 - y0) * (x - x0), x1 - x0);
}

/* the charge taken out at a resting voltage */
static inline int gauge_mah(const struct gauge_curve *c, int ocv)
{
	int i;

	if (ocv >= (int)c->ocv[0])
		return c->mah[0];
	for (i = 1; i < c->n; i++)
		if (ocv >= (int)c->ocv[i])
			return gauge_lerp(ocv, c->ocv[i - 1], c->ocv[i], c->mah[i - 1],
					  c->mah[i]);
	return c->mah[c->n - 1];
}

static inline int gauge_full(const struct gauge *g)
{
	return max(gauge_mah(&g->now, GAUGE_EMPTY), 1);
}

/* the other way round: resistance where that much was taken out */
static inline int gauge_res(const struct gauge_curve *c, int mah)
{
	int i;

	for (i = 1; i < c->n - 1 && mah > (int)c->mah[i]; i++)
		;
	return clamp(gauge_lerp(mah, c->mah[i - 1], c->mah[i], c->res[i - 1], c->res[i]),
		     100, 30000);
}

/* between the curves of the two nearest temperatures */
static inline void gauge_temp(struct gauge *g, int temp)
{
	const struct gauge_curve *a, *b;
	int i, t;

	if (g->now.n && abs(g->now.temp - temp) < 10)
		return;
	for (i = 1; i < g->curves - 1 && temp < g->curve[i].temp; i++)
		;
	if (g->curves < 2) {
		g->now = g->curve[0];
		g->now.temp = temp;
		return;
	}
	a = &g->curve[i - 1];
	b = &g->curve[i];
	t = clamp(temp, b->temp, a->temp);
	g->now.n = min(a->n, b->n);
	g->now.temp = temp;
	for (i = 0; i < g->now.n; i++) {
		g->now.mah[i] = gauge_lerp(t, a->temp, b->temp, a->mah[i], b->mah[i]);
		g->now.ocv[i] = gauge_lerp(t, a->temp, b->temp, a->ocv[i], b->ocv[i]);
		g->now.res[i] = gauge_lerp(t, a->temp, b->temp, a->res[i], b->res[i]);
	}
}

static inline s64 gauge_soc(const struct gauge *g, int ocv)
{
	int full = gauge_full(g);

	return GAUGE_ONE - div_s64(GAUGE_ONE * min(gauge_mah(&g->now, ocv), full), full);
}

/* what the voltage says, and by how much it may be wrong */
static inline void gauge_volt(struct gauge *g, int mv, int ua, bool charging, s64 *soc, s64 *err)
{
	int i, ocv = mv * 10, drop = 0, band;
	s64 hi, lo;

	/* the resistance depends on the charge that is looked for */
	for (i = 0; i < 3; i++) {
		drop = (int)div_s64((s64)ua * (gauge_res(&g->now, gauge_mah(&g->now, ocv)) +
					       GAUGE_BOARD_RES), 1000000);
		ocv = mv * 10 - drop;
	}
	g->ocv = ocv;
	/*
	 * 8 mV for the reading and the curve, a quarter of the drop for an older battery and
	 * for the current that was not the same when the voltage was read. Under charge the
	 * cell stays above its resting voltage for a while.
	 */
	band = 80 + abs(drop) / 4 + (charging ? 150 + abs(drop) : 0);
	*soc = gauge_soc(g, ocv);
	hi = gauge_soc(g, ocv + band);
	lo = gauge_soc(g, ocv - band);
	*err = max(max(hi - *soc, *soc - lo), GAUGE_POINT / 2);
	g->volt_soc = (int)div_s64(*soc, GAUGE_POINT / 100);
	g->volt_err = (int)div_s64(*err, GAUGE_POINT / 100);
}

/*
 * Two guesses become one, weighted by the squares of their errors. @part of @whole says how
 * much of the second one is news: what the voltage says now it also said five seconds ago.
 */
static inline void gauge_join(struct gauge *g, s64 soc, s64 err, int part, int whole)
{
	/* in 1/1000 of a point, so that the squares fit */
	s64 a = div_s64(g->err, GAUGE_POINT / 1000) + 1, b = div_s64(err, GAUGE_POINT / 1000) + 1;
	s64 w, sum;

	a = min(a, 100000LL);
	b = min(b, 100000LL);
	w = a * a * part;
	sum = w + b * b * whole;
	g->soc += div64_s64((soc - g->soc) * div64_s64(w * 1000, sum), 1000);
	/* the same mistake over and over does not become a better reading */
	if (g->err > err)
		g->err = max(div64_s64(g->err * (1000 - div64_s64(w * 500, sum)), 1000), err);
}

/* @stored: percent kept over the restart, 0 if there is none */
static inline void gauge_start(struct gauge *g, int stored, int mv, int ua, int car,
			       bool charging, s64 now_ms)
{
	s64 soc, err;

	gauge_volt(g, mv, ua, charging, &soc, &err);
	g->soc = soc;
	g->err = err;
	/* it is from before the phone went off, or from another kernel's gauge */
	if (stored > 0 && stored <= 100)
		gauge_join(g, stored * GAUGE_POINT, 9 * GAUGE_POINT, 1, 1);
	g->soc = clamp(g->soc, 0LL, GAUGE_ONE);
	g->car = car;
	g->shown = clamp((int)div_s64(g->soc + GAUGE_POINT / 2, GAUGE_POINT), 1, 100);
	/*
	 * Nobody wants to see 100 turn into 98 by a restart. Where the two all but agree the old
	 * number stays, and the new one is reached step by step. Not near empty.
	 */
	if (stored <= 100 && g->shown > 10 && abs(stored - g->shown) <= 3)
		g->shown = stored;
	g->shown_ms = now_ms;
	g->last_ms = now_ms;
	g->running = true;
}

/*
 * Call it every few seconds and after every sleep. @charging: a supply feeds the phone.
 * @full: the charger has ended the charge at the full voltage.
 */
static inline int gauge_update(struct gauge *g, int mv, int ua, int car, bool charging,
			       bool full, s64 now_ms)
{
	int want, age, fast;
	s64 soc, err, delta;

	age = (int)clamp(now_ms - g->last_ms, 0LL, 300000LL);
	g->last_ms = now_ms;

	/* uAh of 0.1 mAh. The PMIC forgets its count when the battery is taken out. */
	delta = div_s64((s64)(car - g->car) * (GAUGE_ONE / 100), gauge_full(g));
	g->car = car;
	if (abs(delta) < 60 * GAUGE_POINT) {
		g->soc += delta;
		/* a tenth of what was counted may be wrong, it is not the battery it was */
		g->err += abs(delta) / 10;
	} else {
		g->err = 50 * GAUGE_POINT;
	}

	gauge_volt(g, mv, ua, charging, &soc, &err);
	if (full) {
		g->soc = GAUGE_ONE;
		g->err = GAUGE_POINT;
	} else {
		gauge_join(g, soc, err, age, 300000);
	}
	g->soc = clamp(g->soc, 0LL, GAUGE_ONE);
	g->err = min(g->err, 50 * GAUGE_POINT);

	/* under load below this the phone is about to go off, whatever the numbers say */
	if (mv < 3250 && !charging)
		g->low++;
	else
		g->low = 0;

	/*
	 * What Android sees goes one by one, down while the battery empties and up while it
	 * fills, and the wrong way round waits until the other has caught up.
	 */
	want = (int)div_s64(g->soc + GAUGE_POINT / 2, GAUGE_POINT);
	if (g->low >= 3)
		want = 0;
	if (want == g->shown || (want > g->shown && !charging) ||
	    (want < g->shown && charging && ua > 0))
		return g->shown;
	fast = abs(want - g->shown) > 5 || want < 3 ? 10000 : 20000;
	if (now_ms - g->shown_ms < fast)
		return g->shown;
	g->shown += want > g->shown ? 1 : -1;
	/* after a long sleep there is nobody who saw the numbers between */
	if (age >= 120000)
		g->shown = want;
	/* an estimate must not be what switches the phone off */
	if (g->shown <= 0 && g->low < 3 && g->ocv > GAUGE_EMPTY + 300)
		g->shown = 1;
	g->shown = clamp(g->shown, 0, 100);
	g->shown_ms = now_ms;
	return g->shown;
}

#endif
