// SPDX-License-Identifier: GPL-2.0
/*
 * Fast charging of the Redmi Note 12S past the 18 W of its BQ25890.
 *
 * A BQ25970 (or the like of it, SC8551) halves the supply's voltage and doubles the
 * current, straight into the battery. It does not regulate: the current is what the
 * difference between half the supply's voltage and the battery's drives through a few
 * milliohms. So the supply has to follow the battery in steps of 20 mV, which USB PD
 * calls PPS, and this driver has to watch all the time.
 *
 * Xiaomi's own chargers offer PPS only after an exchange that proves both sides to be
 * Xiaomi's. The ROM has a service for that, batterysecret; it wants the files below
 * /sys/class/Charging_Adapter/pd_adapter, and they carry its messages to the charger.
 *
 * What stops the pump, each on its own:
 *  - the chip: battery and supply over-voltage and over-current, and a watchdog that
 *    ends it when nobody has talked to the chip for 5 s;
 *  - the supply, which is told the highest current it may give;
 *  - a second look every half second: a supply that stops answering can hold this
 *    driver up for seconds, with the pump on and nobody watching;
 *  - this driver: temperature, voltage and current by two independent meters, any fault
 *    of the chip, a reading that is old or fails, sleep, and the plug.
 * Then the BQ25890 goes on with 9 V. The limits are below those of Xiaomi's kernel
 * (6 A up to 48 degrees, 4.46 V).
 */
#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/ctype.h>
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeup.h>
#include <linux/power_supply.h>
#include <linux/unaligned.h>
#include <linux/usb/pd.h>
#include <linux/usb/tcpm.h>
#include <linux/workqueue.h>

#include "sea_battery.h"

#define TYPEC_SUPPLY	"tcpm-source-psy-9-004e"

/* ---- the chip ---- */
#define CP_BAT_OVP	0x00	/* 25 mV steps */
#define CP_BAT_OVP_ALM	0x01
#define CP_BAT_OCP	0x02	/* 2 A + 100 mA steps */
#define CP_BAT_OCP_ALM	0x03
#define CP_BAT_UCP_ALM	0x04
#define CP_OFF		BIT(7)	/* in each of these: do not watch that */
#define CP_AC_OVP	0x05
#define CP_BUS_OVP	0x06	/* 5.95 V + 50 mV steps */
#define CP_BUS_OVP_ALM	0x07	/* 6 V + 50 mV steps */
#define CP_BUS_OCP	0x08	/* 1 A + 250 mA steps */
#define CP_BUS_OCP_ALM	0x09	/* 50 mA steps */
#define CP_CONV		0x0a
#define CONV_VBUS_LOW	BIT(5)
#define CONV_VBUS_HIGH	BIT(4)
#define CONV_SWITCHING	BIT(2)
#define CP_CONTROL	0x0b
#define CONTROL_WDT_OFF	BIT(2)
#define CONTROL_WDT	GENMASK(1, 0)
#define CONTROL_WDT_5S	2
#define CP_ENABLE	0x0c
#define ENABLE_CHARGE	BIT(7)
#define ENABLE_NO_THERM	GENMASK(2, 0)	/* no thermistors at the chip */
#define CP_ALARM	0x0d
#define ALARM_BUS	(BIT(5) | BIT(4))
#define CP_FAULT	0x10
#define FAULT_ANY	GENMASK(7, 4)	/* over: battery V and I, supply V and I */
#define CP_FAULT_FLAG	0x11		/* the same since the last look */
#define CP_ID		0x13
#define CP_ADC		0x14
#define ADC_ON		BIT(7)
#define ADC_NO_IBUS	BIT(0)
#define CP_ADC_OFF	0x15
#define ADC_OFF_UNUSED	(BIT(5) | BIT(2) | BIT(1))	/* VOUT and the thermistors */
#define CP_IBUS		0x16	/* 16 bits each, high byte first */
#define CP_VBUS		0x18
#define CP_VBAT		0x1e
#define CP_IBAT		0x20
#define CP_TDIE		0x26
#define CP_SETUP	0x2b
#define SETUP_START	GENMASK(7, 5)	/* time to get going */
#define SETUP_REGULATE	BIT(4)
#define SETUP_UCP_500MA	BIT(2)
#define SETUP_5MOHM	BIT(1)
#define CP_REGULATE	0x2c
#define REGULATING	(BIT(3) | BIT(2))
#define CP_DEGLITCH	0x2e
#define DEGLITCH_UCP	BIT(3)
#define SC_ADC_TUNE	0x34

#define ID_BQ25970	0x10
#define ID_BQ25968	0x16
#define ID_SC8551	0x00
#define ID_SC8551A	0x51

/* ---- limits ---- */
static const struct {
	int below;	/* 0.1 degree */
	int ma;		/* into the battery */
} current_limit[] = {
	{ 390, 5000 }, { 420, 4400 }, { 440, 3600 }, { 455, 3000 },
};
#define COLDEST		150	/* 0.1 degree */
#define COOL_AGAIN	430	/* after it was too warm */
#define HOTTEST_CHIP	100	/* degrees */
#define VBAT_START_MIN	3500	/* mV */
#define VBAT_START_MAX	4330	/* while the BQ25890 still charges */
#define VBAT_MAX	4400
#define PERCENT_MAX	85
#define IBUS_MAX	2500	/* mA */
#define IBAT_DONE	2500	/* less than that near the end: the BQ25890 does as well */
#define PPS_MIN_MV	9500	/* what the supply must be able to give */
#define PPS_MIN_MA	2000
#define STEP_MV		20
#define TICK_MS		200
#define SETTLE_MS	1000
#define TRIES		3	/* per supply */
#define VERIFY_MS	15000	/* the ROM's service comes first */
#define REST_MS		60000	/* between them */
#define BLIND_MS	1500	/* the pump may run without a look at it */
#define GUARD_MS	500

/* names of the service's commands */
enum { VDM_DISCONNECT, VDM_VERSION, VDM_VOLTAGE, VDM_TEMP, VDM_SEED, VDM_AUTH,
	VDM_VERIFIED, VDM_COMPENSATION, VDM_CONNECT, VDM_NAK };
#define MI_SVID		0x2717
#define MI_REQUEST	1	/* direction, in the second byte of the header */

enum state { IDLE, FIT_VOLTAGE, SWITCH_ON, TUNE };

struct pump {
	struct i2c_client *client;
	struct device *dev;	/* pd_adapter */
	bool sc8551;
	struct delayed_work work;
	struct delayed_work guard;	/* in case that one hangs */
	unsigned long beat;		/* jiffies, its last sign of life */
	struct notifier_block nb;
	struct power_supply *typec;
	struct tcpm_port *port;

	enum state state;
	int count;		/* ticks in this state */
	int tries;
	unsigned long rest_until, reported;
	unsigned long lost_at;	/* the supply went away while the pump ran */
	int lost;		/* tries with it, 0: it did not */
	bool rest, warm, there;
	int near_end, deaf;
	unsigned long plugged;
	u32 pdo[7];
	int pdos;
	u16 svid;
	u32 product;
	int pps_mv, pps_ma;	/* the most it offers */
	int want_mv, want_ma;
	int vbus, ibus, vbat, ibat, tdie, conv, fault;

	/* the ROM's service */
	spinlock_t lock;	/* the answer below */
	int answer;
	u32 data[7];
	int verifying, verified;
	unsigned long ask_caps;	/* jiffies, 0: no need */
	int asked;
};

static int get(struct pump *p, u8 reg)
{
	return i2c_smbus_read_byte_data(p->client, reg);
}

static int update(struct pump *p, u8 reg, u8 mask, u8 val)
{
	int old = get(p, reg);

	if (old < 0)
		return old;
	val |= old & ~mask;
	return val == old ? 0 : i2c_smbus_write_byte_data(p->client, reg, val);
}

static int measure(struct pump *p, u8 reg, int *val)
{
	int ret = i2c_smbus_read_word_swapped(p->client, reg);

	if (ret < 0)
		return ret;
	ret = (s16)ret;
	if (p->sc8551) {
		switch (reg) {
		case CP_IBUS:
			ret = ret * 25 / 16;
			break;
		case CP_VBUS:
			ret = ret * 15 / 4;
			break;
		case CP_VBAT:
			ret = ret * 503 / 400;
			break;
		case CP_IBAT:
			ret = ret * 25 / 8;
			break;
		}
	}
	*val = reg == CP_TDIE ? ret / 2 : ret;
	return 0;
}

static int look(struct pump *p)
{
	int ret = measure(p, CP_VBUS, &p->vbus);

	ret = ret ?: measure(p, CP_IBUS, &p->ibus);
	ret = ret ?: measure(p, CP_VBAT, &p->vbat);
	ret = ret ?: measure(p, CP_IBAT, &p->ibat);
	ret = ret ?: measure(p, CP_TDIE, &p->tdie);
	if (ret)
		return ret;
	p->conv = get(p, CP_CONV);
	p->fault = get(p, CP_FAULT);
	return p->conv < 0 ? p->conv : p->fault < 0 ? p->fault : 0;
}

static int pump_enable(struct pump *p, bool on)
{
	return update(p, CP_ENABLE, ENABLE_CHARGE, on ? ENABLE_CHARGE : 0);
}

/*
 * Read back, as everything depends on it. What switches the pump off by itself has to be
 * as wanted: the limits for voltage and current on both sides and the watchdog. The rest
 * is reported only. The SC8551A, id 51, has no alarms, which come before a fault: their
 * registers stay 00. The loop below looks five times a second and holds the same limits.
 */
static int pump_setup(struct pump *p)
{
	int ovp_base = p->sc8551 ? 3500 : 3475, i, ret;
	char line[3 * (CP_ID + 1) + 1];
	const struct { u8 reg, mask, val, must; } set[] = {
		{ CP_ENABLE, ENABLE_CHARGE | ENABLE_NO_THERM, ENABLE_NO_THERM, ENABLE_CHARGE },
		{ CP_BAT_OVP, CP_OFF | 0x3f, (4500 - ovp_base) / 25, 0xff },
		{ CP_BAT_OVP_ALM, CP_OFF, CP_OFF },
		{ CP_BAT_OCP, CP_OFF | 0x7f, (6500 - 2000) / 100, 0xff },
		{ CP_BAT_OCP_ALM, CP_OFF | 0x7f, (6000 - 2000) / 100 },
		{ CP_BAT_UCP_ALM, CP_OFF, CP_OFF },
		/* 13 or 14 V, and 5 ms and 400 mV for the drop across the input switch */
		{ CP_AC_OVP, 0x1f, 0x18 | (p->sc8551 ? 2 : 3) },
		{ CP_BUS_OVP, 0x7f, (10500 - 5950) / 50, 0xff },
		{ CP_BUS_OVP_ALM, CP_OFF | 0x7f, (10000 - 6000) / 50 },
		{ CP_BUS_OCP, CP_OFF | 0x0f, (3250 - 1000) / 250, 0xff },
		{ CP_BUS_OCP_ALM, CP_OFF | 0x7f, 3000 / 50 },
		{ CP_CONTROL, CONTROL_WDT_OFF | CONTROL_WDT, CONTROL_WDT_5S, 0xff },
		{ CP_ADC_OFF, 0xff, ADC_OFF_UNUSED },
		{ CP_SETUP, SETUP_START | SETUP_REGULATE | SETUP_UCP_500MA | SETUP_5MOHM,
		  FIELD_PREP(SETUP_START, 7) | (p->sc8551 ? 0 : SETUP_REGULATE) | SETUP_5MOHM,
		  SETUP_5MOHM },
		/* starts to throttle 200 mA and 50 mV below the limits above */
		{ CP_REGULATE, 0xf0, 0 },
		{ CP_DEGLITCH, DEGLITCH_UCP, DEGLITCH_UCP },
		{ CP_ADC, ADC_ON | ADC_NO_IBUS, ADC_ON, ADC_ON },
	};

	for (i = 0; i < ARRAY_SIZE(set); i++) {
		ret = update(p, set[i].reg, set[i].mask, set[i].val);
		if (!ret)
			ret = get(p, set[i].reg);
		if (ret < 0)
			return ret;
		ret = (ret ^ set[i].val) & set[i].mask;
		if (!ret)
			continue;
		dev_info(&p->client->dev, "register %02x: %02x wanted, bits %02x are not%s\n",
			 set[i].reg, set[i].val, ret, ret & set[i].must ? ", no pump" : "");
		if (ret & set[i].must)
			return -EIO;
	}
	for (i = 0; i <= CP_ID; i++)
		sprintf(line + 3 * i, " %02x", get(p, i) & 0xff);
	dev_info(&p->client->dev, "set up:%s, 2b %02x 2c %02x 2e %02x\n", line,
		 get(p, CP_SETUP) & 0xff, get(p, CP_REGULATE) & 0xff, get(p, CP_DEGLITCH) & 0xff);
	if (p->sc8551)
		update(p, SC_ADC_TUNE, BIT(0), BIT(0));
	get(p, CP_FAULT_FLAG);		/* reading clears it */
	return 0;
}

/* ---- the supply ---- */

static int supply_set(struct pump *p, enum power_supply_property prop, int val)
{
	union power_supply_propval v = { .intval = val };

	return power_supply_set_property(p->typec, prop, &v);
}

static int supply_get(struct pump *p, enum power_supply_property prop)
{
	union power_supply_propval v = {};

	return power_supply_get_property(p->typec, prop, &v) ? -1 : v.intval;
}

/* one request, for a voltage the supply can give and the pump may see */
static int supply_ask(struct pump *p, int mv)
{
	int ret;

	mv = clamp(mv, 2 * VBAT_START_MIN, min(p->pps_mv - 200, 2 * VBAT_MAX + 600));
	mv -= mv % STEP_MV;
	WRITE_ONCE(p->beat, jiffies);
	ret = supply_set(p, POWER_SUPPLY_PROP_VOLTAGE_NOW, mv * 1000);
	if (!ret)
		p->want_mv = mv;
	return ret;
}

static void look_at_offers(struct pump *p)
{
	int i, old = p->pps_mv;

	p->pdos = tcpm_vendor_source_caps(p->port, p->pdo, ARRAY_SIZE(p->pdo), &p->svid,
					  &p->product);
	p->pps_mv = 0;
	p->pps_ma = 0;
	for (i = 1; i < p->pdos; i++) {
		u32 pdo = p->pdo[i];

		if (pdo_type(pdo) != PDO_TYPE_APDO || pdo_apdo_type(pdo) != APDO_TYPE_PPS ||
		    pdo_pps_apdo_max_voltage(pdo) < PPS_MIN_MV ||
		    pdo_pps_apdo_max_current(pdo) < PPS_MIN_MA)
			continue;
		p->pps_mv = min_t(int, pdo_pps_apdo_max_voltage(pdo), 11000);
		p->pps_ma = pdo_pps_apdo_max_current(pdo);
	}
	if (p->pps_mv != old)
		dev_info(p->dev, "supply %04x offers %d ways, adjustable up to %d mV %d mA\n",
			 p->svid, p->pdos, p->pps_mv, p->pps_ma);
}

/* ---- the control loop ---- */

static int battery_limit(int temp)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(current_limit); i++)
		if (temp < current_limit[i].below)
			return current_limit[i].ma;
	return 0;
}

static void report(struct pump *p, const struct sea_battery_state *b, const char *what)
{
	dev_info(p->dev, "%s: asked %d mV %d mA, supply %d mV %d mA, battery %d mV %d mA, gauge %d mV %d mA, temp %d, chip %d, status %02x fault %02x\n",
		 what, p->want_mv, p->want_ma, p->vbus, p->ibus, p->vbat, p->ibat,
		 b->mv, b->ma, b->temp, p->tdie, p->conv, p->fault);
}

/* back to the BQ25890 and a fixed 9 V */
static void stop(struct pump *p, const char *why, bool failed)
{
	int flags;

	if (p->state == IDLE)
		return;
	if (pump_enable(p, false) && pump_enable(p, false))
		dev_err(p->dev, "chip does not answer, its watchdog has to end it\n");
	flags = get(p, CP_FAULT_FLAG);
	p->state = IDLE;
	p->count = 0;
	if (failed)
		p->tries++;
	p->rest = true;
	p->rest_until = jiffies + msecs_to_jiffies(REST_MS);
	tcpm_vendor_5v_only(p->port, false);
	if (supply_get(p, POWER_SUPPLY_PROP_ONLINE) == 2) {
		supply_set(p, POWER_SUPPLY_PROP_ONLINE, 1);
	} else if (supply_get(p, POWER_SUPPLY_PROP_ONLINE) == 1) {
		/* it fell back to 5 V by itself; with its offers comes a request for 9 V */
		p->ask_caps = jiffies + HZ;
		p->asked = 0;
	}
	sea_battery_direct(false, 0, 0);
	pm_relax(&p->client->dev);
	dev_info(p->dev, "pump off: %s, faults seen %02x, attempt %d\n", why, flags & 0xff,
		 p->tries);
}

static void pump_guard(struct work_struct *work)
{
	struct pump *p = container_of(to_delayed_work(work), struct pump, guard);

	if (READ_ONCE(p->state) == IDLE)
		return;
	if (time_after(jiffies, READ_ONCE(p->beat) + msecs_to_jiffies(BLIND_MS)) &&
	    get(p, CP_ENABLE) & ENABLE_CHARGE) {
		dev_warn(p->dev, "nobody looked for %d ms, pump off\n", BLIND_MS);
		pump_enable(p, false);
	}
	queue_delayed_work(system_highpri_wq, &p->guard, msecs_to_jiffies(GUARD_MS));
}

static bool may_start(struct pump *p, const struct sea_battery_state *b)
{
	if (!p->pps_mv || p->verifying || p->tries >= TRIES)
		return false;
	if (!p->verified && p->svid == MI_SVID &&
	    time_before(jiffies, p->plugged + msecs_to_jiffies(VERIFY_MS)))
		return false;
	if (p->rest && time_before(jiffies, p->rest_until))
		return false;
	p->rest = false;
	if (p->warm && b->temp > COOL_AGAIN)
		return false;
	p->warm = false;
	return b->temp >= COLDEST && battery_limit(b->temp) &&
	       b->mv >= VBAT_START_MIN && b->mv <= VBAT_START_MAX && b->percent < PERCENT_MAX;
}

static void start(struct pump *p, struct sea_battery_state *b)
{
	int ret = pump_setup(p), try;

	if (ret) {
		dev_err(p->dev, "chip not set up: %d\n", ret);
		p->tries = TRIES;
		return;
	}
	pm_stay_awake(&p->client->dev);
	p->state = FIT_VOLTAGE;		/* from here on, stop() cleans up */
	WRITE_ONCE(p->beat, jiffies);
	queue_delayed_work(system_highpri_wq, &p->guard, msecs_to_jiffies(GUARD_MS));
	p->count = 0;
	p->near_end = 0;
	p->deaf = 0;
	p->want_ma = min3(battery_limit(b->temp) / 2 + 100, IBUS_MAX, p->pps_ma);
	ret = sea_battery_direct(true, p->pps_mv, p->pps_ma);
	/* its voltage without the charge current of the BQ25890 */
	msleep(1200);
	if (!ret)
		ret = sea_battery_get(b);
	tcpm_vendor_5v_only(p->port, true);
	for (try = 0; !ret && try < 3; try++) {
		ret = supply_set(p, POWER_SUPPLY_PROP_ONLINE, 2);
		if (!ret || try == 2)
			break;
		dev_info(p->dev, "adjustable supply asked for: %d\n", ret);
		msleep(300);
		ret = 0;
	}
	if (!ret)
		ret = supply_set(p, POWER_SUPPLY_PROP_CURRENT_NOW, p->want_ma * 1000);
	/* just above twice the battery; the chip says when it is enough */
	if (!ret)
		ret = supply_ask(p, b->mv * 207 / 100);
	if (ret) {
		dev_err(p->dev, "supply does not follow: %d\n", ret);
		stop(p, "no adjustable supply", true);
		return;
	}
	dev_info(p->dev, "adjustable supply on, %d mV %d mA for a battery at %d mV\n",
		 p->want_mv, p->want_ma, b->mv);
}

static const char *trouble(struct pump *p, const struct sea_battery_state *b, int limit)
{
	int on = supply_get(p, POWER_SUPPLY_PROP_ONLINE);

	if (on <= 0)
		return "unplugged";
	if (on != 2)
		return "supply no longer adjustable";
	if (p->fault & FAULT_ANY)
		return "fault of the chip";
	if (b->age > 3000)
		return "old readings";
	if (!limit || b->temp < COLDEST)
		return "temperature";
	if (p->tdie > HOTTEST_CHIP)
		return "chip too hot";
	if (abs(p->vbat - b->mv) > 250)
		return "two meters, two voltages";
	if (p->vbat > VBAT_MAX + 40 || b->mv > VBAT_MAX + 80)
		return "battery voltage";
	if (p->ibat > limit + 1000 || b->ma > limit + 1000 || 2 * p->ibus > limit + 1200)
		return "current";
	return NULL;
}

static void tune(struct pump *p, int limit)
{
	int step = 1, ibus = min3(limit / 2, IBUS_MAX, p->pps_ma), ret;

	if (p->vbat > VBAT_MAX || p->ibat > limit || p->ibus > ibus + 50 ||
	    (get(p, CP_ALARM) & ALARM_BUS))
		step = -1;
	else if (p->vbat > VBAT_MAX - 10 || p->ibat > limit - 100 || p->ibus > ibus - 50)
		step = 0;
	if (get(p, CP_REGULATE) & REGULATING)
		step = -3;
	/* the supply holds the current back already, or does not come up to the voltage */
	if (step > 0 && p->want_mv > p->vbus + 400)
		step = 0;

	if (p->want_ma != min3(limit / 2 + 100, IBUS_MAX, p->pps_ma)) {
		p->want_ma = min3(limit / 2 + 100, IBUS_MAX, p->pps_ma);
		supply_set(p, POWER_SUPPLY_PROP_CURRENT_NOW, p->want_ma * 1000);
	}
	/* a supply that hears nothing for 10 s goes back to 5 V */
	if (!step && p->count % 15)
		return;
	ret = supply_ask(p, p->want_mv + step * STEP_MV);
	/*
	 * Busy with something else now and then, but not for 3 s. A request that got lost
	 * changes nothing at the supply, which waits 10 s for the next; three in a row are
	 * more than bad luck.
	 */
	p->deaf = !ret ? 0 : p->deaf + (ret == -EAGAIN || ret == -EBUSY ? 1 : 5);
	if (ret == -ENODEV || p->deaf >= 15)
		stop(p, "supply does not answer", true);
}

/* called with the port locked: note it and leave */
static void answer_from_supply(void *data, const u32 *vdo, int cnt)
{
	struct pump *p = data;

	spin_lock(&p->lock);
	p->answer = vdo[0] & 0xff;
	memset(p->data, 0, sizeof(p->data));
	memcpy(p->data, vdo, min_t(int, cnt, ARRAY_SIZE(p->data)) * sizeof(*vdo));
	spin_unlock(&p->lock);
	pr_info("sea-charge-pump: answer %d of the supply, %d words\n", vdo[0] & 0xff, cnt);
}

static void pump_work(struct work_struct *work)
{
	struct pump *p = container_of(to_delayed_work(work), struct pump, work);
	struct sea_battery_state b = {};
	const char *why = NULL;
	int next = SETTLE_MS, limit, ret;

	if (!p->typec) {
		p->typec = power_supply_get_by_name(TYPEC_SUPPLY);
		if (!p->typec)
			goto again;
		p->port = power_supply_get_drvdata(p->typec);
		tcpm_vendor_vdm_handler(p->port, MI_SVID, answer_from_supply, p);
	}
	if (supply_get(p, POWER_SUPPLY_PROP_ONLINE) <= 0) {
		if (p->state != IDLE) {
			p->lost = p->tries + 1;
			p->lost_at = jiffies;
		}
		stop(p, "unplugged", false);
		p->tries = 0;
		p->rest = false;
		p->verified = 0;
		p->verifying = 0;
		p->pdos = 0;
		p->pps_mv = 0;
		p->svid = 0;
		p->ask_caps = 0;
		p->answer = VDM_DISCONNECT;
		p->there = false;
		return;		/* until the notifier calls */
	}
	if (!p->there) {
		p->there = true;
		p->plugged = jiffies;
		p->answer = VDM_CONNECT;
		/* back at once: a supply that reset itself, not another plug */
		if (p->lost && time_before(jiffies, p->lost_at + 10 * HZ)) {
			p->tries = p->lost;
			p->rest = true;
			p->rest_until = jiffies + msecs_to_jiffies(REST_MS);
		}
		p->lost = 0;
	}
	if (p->ask_caps && time_after(jiffies, p->ask_caps) && p->state == IDLE) {
		ret = tcpm_vendor_ask_source_caps(p->port);
		p->ask_caps = ret && ++p->asked < 20 ? jiffies + HZ : 0;
		if (!p->ask_caps)
			dev_info(p->dev, "asked the supply again what it offers: %d, tries %d\n",
				 ret, p->asked);
	}
	ret = sea_battery_get(&b);
	limit = ret ? 0 : battery_limit(b.temp);

	if (p->state == IDLE) {
		look_at_offers(p);
		if (!ret && may_start(p, &b)) {
			start(p, &b);
			next = SETTLE_MS;
		}
		goto again;
	}

	next = TICK_MS;
	WRITE_ONCE(p->beat, jiffies);
	if (look(p) && look(p))
		why = "chip does not answer";
	else if (ret)
		why = "no thermometer";
	else
		why = trouble(p, &b, limit);
	if (why) {
		p->warm = !limit;
		report(p, &b, why);
		/* too warm or unplugged is nobody's fault */
		stop(p, why, limit && strcmp(why, "unplugged"));
		next = SETTLE_MS;
		goto again;
	}
	p->count++;
	switch (p->state) {
	case FIT_VOLTAGE:
		if (p->conv & (CONV_VBUS_LOW | CONV_VBUS_HIGH) ||
		    abs(p->vbus - p->want_mv) > 300) {
			if (p->count > 40) {
				report(p, &b, "voltage does not fit");
				stop(p, "voltage does not fit", true);
			} else if (p->conv & CONV_VBUS_LOW) {
				supply_ask(p, p->want_mv + STEP_MV);
			} else if (p->conv & CONV_VBUS_HIGH) {
				supply_ask(p, p->want_mv - STEP_MV);
			}
			break;
		}
		p->state = SWITCH_ON;
		p->count = 0;
		report(p, &b, "switching the pump on");
		if (pump_enable(p, true))
			stop(p, "chip does not answer", true);
		break;
	case SWITCH_ON:
		if ((p->conv & CONV_SWITCHING) && p->ibus > 200) {
			p->state = TUNE;
			p->count = 0;
			p->reported = jiffies;
			report(p, &b, "pump runs");
		} else if (p->count > 50) {
			report(p, &b, "pump does not start");
			stop(p, "it does not start", true);
		} else if (p->count % 5 == 0) {
			/* a little more; it starts from 300 mA */
			supply_ask(p, p->want_mv + STEP_MV);
			if (!(p->conv & CONV_SWITCHING))
				pump_enable(p, true);
		}
		break;
	case TUNE:
		if (!(p->conv & CONV_SWITCHING)) {
			report(p, &b, "pump stopped by itself");
			stop(p, "it stopped by itself", true);
			break;
		}
		if (p->vbat > VBAT_MAX - 50 && p->ibat < IBAT_DONE)
			p->near_end++;
		else
			p->near_end = 0;
		if (p->near_end > 25) {
			report(p, &b, "nearly full");
			stop(p, "nearly full", false);
			p->tries = TRIES;
			break;
		}
		if (time_after(jiffies, p->reported + 10 * HZ)) {
			p->reported = jiffies;
			report(p, &b, "pump runs");
		}
		tune(p, limit);
		break;
	default:
		break;
	}
again:
	queue_delayed_work(system_long_wq, &p->work, msecs_to_jiffies(next));
}

static int supply_event(struct notifier_block *nb, unsigned long event, void *data)
{
	struct pump *p = container_of(nb, struct pump, nb);
	struct power_supply *psy = data;

	/* while the pump runs every request makes one of these */
	if (event == PSY_EVENT_PROP_CHANGED && !strcmp(psy->desc->name, TYPEC_SUPPLY) &&
	    (READ_ONCE(p->state) == IDLE || !delayed_work_pending(&p->work)))
		mod_delayed_work(system_long_wq, &p->work,
				 msecs_to_jiffies(READ_ONCE(p->there) ? 300 : 100));
	return NOTIFY_OK;
}

/* ---- what the ROM's service reads and writes ---- */

static ssize_t request_vdm_cmd_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct pump *p = dev_get_drvdata(dev);
	u32 data[7];
	int cmd;

	spin_lock(&p->lock);
	cmd = p->answer;
	memcpy(data, p->data, sizeof(data));
	spin_unlock(&p->lock);
	switch (cmd) {
	case VDM_VERSION:
		return sysfs_emit(buf, "%d,%x\n", cmd, data[1]);
	case VDM_VOLTAGE:
	case VDM_TEMP:
		return sysfs_emit(buf, "%d,%d\n", cmd, (data[1] & 0xffff) * 10);
	case VDM_AUTH:
		return sysfs_emit(buf, "%d,%08x%08x%08x%08x\n", cmd, data[1], data[2],
				  data[3], data[4]);
	default:
		return sysfs_emit(buf, "%d,Null\n", cmd);
	}
}

/* "command,hex bytes" */
static ssize_t request_vdm_cmd_store(struct device *dev, struct device_attribute *attr,
				     const char *buf, size_t len)
{
	struct pump *p = dev_get_drvdata(dev);
	const char *hex = strchr(buf, ',');
	u8 raw[16] = {};
	u32 vdo[4] = {};
	int cmd, n = 0, i, ret;

	if (sscanf(buf, "%d", &cmd) != 1 || !p->port)
		return -EINVAL;
	for (i = 0; hex && i < 2 * ARRAY_SIZE(raw) && isxdigit(hex[1 + i]); i++)
		raw[i / 2] = raw[i / 2] << 4 | hex_to_bin(hex[1 + i]);
	switch (cmd) {
	case VDM_VERSION:
	case VDM_VOLTAGE:
	case VDM_TEMP:
		break;
	case VDM_VERIFIED:
	case VDM_COMPENSATION:
		vdo[0] = get_unaligned_le32(raw);
		n = 1;
		break;
	case VDM_SEED:
	case VDM_AUTH:
		for (n = 0; n < 4; n++)
			vdo[n] = get_unaligned_be32(raw + 4 * n);
		break;
	default:
		return len;
	}
	i = p->svid ?: MI_SVID;
	ret = tcpm_vendor_vdm_send(p->port, i << 16 | MI_REQUEST << 8 | cmd, vdo, n);
	dev_info(dev, "command %d to the supply: %d\n", cmd, ret);
	return ret ?: len;
}
static DEVICE_ATTR_RW(request_vdm_cmd);

static ssize_t adapter_svid_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct pump *p = dev_get_drvdata(dev);

	if (p->port && !p->svid)
		look_at_offers(p);
	return sysfs_emit(buf, "%04x\n", p->svid);
}
static DEVICE_ATTR_RO(adapter_svid);

static ssize_t adapter_id_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct pump *p = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%08x\n", p->svid ? p->product : 0);
}
static DEVICE_ATTR_RO(adapter_id);

static ssize_t pdo2_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct pump *p = dev_get_drvdata(dev);

	if (p->port && p->state == IDLE)
		look_at_offers(p);
	return sysfs_emit(buf, "%08x\n", p->pdos > 1 ? p->pdo[1] : 0);
}
static DEVICE_ATTR_RO(pdo2);

/* as the stock kernel calls these states */
static ssize_t current_state_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct pump *p = dev_get_drvdata(dev);
	u32 pdo[7];
	u16 svid;
	u32 product;

	if (!p->port || !p->there)
		return sysfs_emit(buf, "UNKNOWN\n");
	return sysfs_emit(buf, "%s\n",
			  tcpm_vendor_source_caps(p->port, pdo, 7, &svid, &product) ?
			  "SNK_Ready" : "SNK_TRANSITION_SINK");
}
static DEVICE_ATTR_RO(current_state);

static ssize_t current_pr_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct pump *p = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%s\n", p->there ? "sink" : "none");
}
static DEVICE_ATTR_RO(current_pr);

static ssize_t verify_process_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct pump *p = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", p->verifying);
}

static ssize_t verify_process_store(struct device *dev, struct device_attribute *attr,
				    const char *buf, size_t len)
{
	struct pump *p = dev_get_drvdata(dev);
	bool on;

	if (kstrtobool(buf, &on))
		return -EINVAL;
	p->verifying = on && p->there;
	dev_info(dev, "check of the supply %s\n", on ? "begins" : "is over");
	return len;
}
static DEVICE_ATTR_RW(verify_process);

static ssize_t usbpd_verifed_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct pump *p = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", p->verified);
}

static ssize_t usbpd_verifed_store(struct device *dev, struct device_attribute *attr,
				   const char *buf, size_t len)
{
	struct pump *p = dev_get_drvdata(dev);
	bool ok;

	if (kstrtobool(buf, &ok))
		return -EINVAL;
	p->verified = ok && p->there;
	dev_info(dev, "the ROM's service says the supply is %sXiaomi's\n", ok ? "" : "not ");
	sea_battery_genuine(p->verified);
	if (p->verified) {
		p->ask_caps = jiffies + HZ / 2;
		p->asked = 0;
		mod_delayed_work(system_long_wq, &p->work, HZ);
	}
	return len;
}
static DEVICE_ATTR_RW(usbpd_verifed);

static struct attribute *adapter_attrs[] = {
	&dev_attr_request_vdm_cmd.attr, &dev_attr_adapter_svid.attr, &dev_attr_adapter_id.attr,
	&dev_attr_pdo2.attr, &dev_attr_current_state.attr, &dev_attr_current_pr.attr,
	&dev_attr_verify_process.attr, &dev_attr_usbpd_verifed.attr, NULL
};
ATTRIBUTE_GROUPS(adapter);

static const struct class adapter_class = {
	.name = "Charging_Adapter",
	.dev_groups = adapter_groups,
};

/* ---- */

static int pump_probe(struct i2c_client *client)
{
	/* the ROM's policy knows the files below this device */
	struct device_node *np __free(device_node) =
		of_find_compatible_node(NULL, NULL, "mediatek,pd_adapter");
	struct platform_device *parent = np ? of_find_device_by_node(np) : NULL;
	struct pump *p;
	int id, ret;

	id = i2c_smbus_read_byte_data(client, CP_ID);
	dev_info(&client->dev, "charge pump id %02x\n", id);
	if (id != ID_BQ25970 && id != ID_BQ25968 && id != ID_SC8551 && id != ID_SC8551A) {
		ret = id < 0 ? id : -ENODEV;
		goto out;
	}
	ret = -ENOMEM;
	p = devm_kzalloc(&client->dev, sizeof(*p), GFP_KERNEL);
	if (!p)
		goto out;
	p->client = client;
	p->sc8551 = id == ID_SC8551 || id == ID_SC8551A;
	spin_lock_init(&p->lock);
	INIT_DELAYED_WORK(&p->work, pump_work);
	INIT_DELAYED_WORK(&p->guard, pump_guard);
	i2c_set_clientdata(client, p);
	/* off, whatever the last kernel left */
	ret = pump_enable(p, false);
	if (ret)
		goto out;
	device_init_wakeup(&client->dev, true);

	p->dev = device_create(&adapter_class, parent ? &parent->dev : &client->dev, MKDEV(0, 0),
			       p, "pd_adapter");
	if (IS_ERR(p->dev)) {
		ret = PTR_ERR(p->dev);
		goto out;
	}
	p->nb.notifier_call = supply_event;
	ret = power_supply_reg_notifier(&p->nb);
	if (ret) {
		device_unregister(p->dev);
		goto out;
	}
	queue_delayed_work(system_long_wq, &p->work, HZ);
out:
	if (parent)
		put_device(&parent->dev);
	return ret;
}

static void pump_off(struct pump *p, const char *why)
{
	cancel_delayed_work_sync(&p->work);
	cancel_delayed_work_sync(&p->guard);
	stop(p, why, false);
	pump_enable(p, false);
}

static void pump_remove(struct i2c_client *client)
{
	struct pump *p = i2c_get_clientdata(client);

	power_supply_unreg_notifier(&p->nb);
	pump_off(p, "driver goes");
	if (p->port)
		tcpm_vendor_vdm_handler(p->port, 0, NULL, NULL);
	if (p->typec)
		power_supply_put(p->typec);
	device_unregister(p->dev);
	device_init_wakeup(&client->dev, false);
}

static void pump_shutdown(struct i2c_client *client)
{
	struct pump *p = i2c_get_clientdata(client);

	power_supply_unreg_notifier(&p->nb);
	cancel_delayed_work_sync(&p->work);
	cancel_delayed_work_sync(&p->guard);
	pump_enable(p, false);
}

/* without a word to the supply, whose port may sleep already */
static int pump_suspend(struct device *dev)
{
	struct pump *p = dev_get_drvdata(dev);

	cancel_delayed_work_sync(&p->work);
	cancel_delayed_work_sync(&p->guard);
	pump_enable(p, false);
	if (p->state != IDLE) {
		p->state = IDLE;
		p->rest = true;
		p->rest_until = jiffies + msecs_to_jiffies(REST_MS);
		sea_battery_direct(false, 0, 0);
		pm_relax(dev);
	}
	return 0;
}

static int pump_resume(struct device *dev)
{
	struct pump *p = dev_get_drvdata(dev);

	queue_delayed_work(system_long_wq, &p->work, HZ);
	return 0;
}
static DEFINE_SIMPLE_DEV_PM_OPS(pump_pm, pump_suspend, pump_resume);

static const struct of_device_id pump_of_match[] = {
	{ .compatible = "ti,bq2597x-standalone" },
	{ }
};
MODULE_DEVICE_TABLE(of, pump_of_match);

static struct i2c_driver pump_driver = {
	.probe = pump_probe,
	.remove = pump_remove,
	.shutdown = pump_shutdown,
	.driver = {
		.name = "sea-charge-pump",
		.of_match_table = pump_of_match,
		.pm = pm_sleep_ptr(&pump_pm),
	},
};

static int __init pump_init(void)
{
	int ret = class_register(&adapter_class);

	if (ret)
		return ret;
	ret = i2c_add_driver(&pump_driver);
	if (ret)
		class_unregister(&adapter_class);
	return ret;
}
module_init(pump_init);

static void __exit pump_exit(void)
{
	i2c_del_driver(&pump_driver);
	class_unregister(&adapter_class);
}
module_exit(pump_exit);

MODULE_DESCRIPTION("Charge pump and fast charging of the Redmi Note 12S");
MODULE_LICENSE("GPL");
