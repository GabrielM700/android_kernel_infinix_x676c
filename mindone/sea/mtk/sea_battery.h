/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _SEA_BATTERY_H
#define _SEA_BATTERY_H

struct sea_battery_state {
	int temp;		/* 0.1 degree Celsius */
	int mv;
	int ma;			/* into the battery */
	int percent;
	unsigned int age;	/* ms since that was measured */
};

/* 0, or an error if the thermometer or the gauge does not answer */
int sea_battery_get(struct sea_battery_state *st);

/*
 * While @on, something else charges the battery from the same supply: the BQ25890 takes
 * next to nothing and leaves the battery alone, and the state above is fresh. Android is
 * told that the supply gives up to @mv and @ma.
 */
int sea_battery_direct(bool on, int mv, int ma);

/*
 * How much may be asked of the battery. One that is nearly empty, cold or old gives way when
 * the processors take several amperes at once, and the PMIC then switches the phone off
 * without a word. The notifier gets one of these as its event, and the present one when it
 * registers. It may sleep.
 */
enum sea_battery_weak {
	SEA_BATTERY_STRONG,
	SEA_BATTERY_NO_OC,	/* nothing above what the chip's maker signed off */
	SEA_BATTERY_WEAK,
	SEA_BATTERY_VERY_WEAK,
};

struct notifier_block;
int sea_battery_weak_register(struct notifier_block *nb);
void sea_battery_weak_unregister(struct notifier_block *nb);

/* the ROM's service has checked the supply */
void sea_battery_genuine(bool yes);

#endif
