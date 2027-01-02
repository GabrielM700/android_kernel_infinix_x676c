// SPDX-License-Identifier: GPL-2.0
/*
 * Battery status and charging of the Redmi Note 12S.
 *
 * MediaTek's fuel gauge and charging algorithm are not ported. The boot loader
 * leaves the BQ25890 at 448 mA, less than the running phone takes. This driver
 * sets the currents for the kind of supply the charger detected, up to 2 A at 5 V,
 * and lowers or stops them where the vendor does, by the battery's temperature. 9 V (18 W) come
 * from USB PD, agreed on by the Type-C driver, or from the request the BQ25890 can
 * make over D+ and D-. For more than that see sea_charge_pump.c. The BQ25890 also
 * feeds a device plugged into the phone.
 * The percentage starts from the one the vendor's kernel left in the PMIC and
 * follows the PMIC's charge counter. The battery voltage and the vendor's voltage
 * table for this battery are the fallback and the sanity check.
 */
#include <linux/bitfield.h>
#include <linux/delay.h>
#include <linux/gpio.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/iio/consumer.h>
#include <linux/interrupt.h>
#include <linux/mfd/mt6358/core.h>
#include <linux/mfd/mt6397/core.h>
#include <linux/module.h>
#include <linux/notifier.h>
#include <linux/of.h>
#include <linux/of_gpio.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeirq.h>
#include <linux/power_supply.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/regulator/driver.h>
#include <linux/regulator/machine.h>
#include <linux/thermal.h>
#include <linux/workqueue.h>

#include "sea_battery.h"
#include "sea_gauge.h"

/* MT6366 fuel gauge ADC */
#define FGADC_CON1		0xd0a
#define FG_LATCHED		BIT(15)
#define FG_CLEAR		BIT(3)
#define FG_LATCH		BIT(0)
#define FGADC_CUR_CON0		0xd8a
/* uA per step with the 5 mOhm sense resistor (vendor: 381.47 uA at 10 mOhm) */
#define FG_CURRENT_NA		762940
/* charge counter: 20 bits and a sign, kept across reboots by the PMIC */
#define FGADC_CAR_CON0		0xd14
#define FGADC_CAR_CON1		0xd16
/* nAh per step with the same resistor (vendor: 108.507 uAh at 10 mOhm) */
#define FG_CHARGE_NAH		217014

/*
 * The vendor's kernel keeps the percentage it shows in spare bits of a PMIC
 * clock register: bit 7 valid, bits 6:0 percent. Sharing it means both kernels
 * agree on the charge after a reboot.
 */
#define RTC_AL_MTH_ADDR		0x5aa
#define RTC_WRTGR_ADDR		0x5c2
#define RTC_SOC_MASK		GENMASK(14, 8)
#define RTC_SOC_VALID		BIT(15)

/* thermistor divider; the pull-up value was fitted to the stock kernel's log */
#define NTC_REF_MV		2800
#define NTC_PULL_UP_OHM		49870

/* compares the battery's voltage all the time, every 15 ms; 12 bits for 5400 mV */
#define AUXADC_LBAT0		0x120e
#define AUXADC_LBAT1		0x1210
#define AUXADC_LBAT2		0x1212
#define AUXADC_LBAT3		0x1214
#define AUXADC_LBAT4		0x1216
#define LBAT_ON			GENMASK(13, 12)
#define LBAT_VOLT		GENMASK(11, 0)
#define LBAT_MV(mv)		((mv) * 4096 / 5400)

#define POLL_MS			5000
/* after a supply was plugged in: look often, and give USB PD the first word */
#define PLUG_POLL_MS		500
#define PLUG_WATCH_MS		15000
/* long enough to tell what was plugged in, and for a computer to find the phone */
#define EVENT_AWAKE_MS		5000
#define PD_WAIT_MS		3000

#define BQ_REG_INPUT		0x00
#define BQ_INPUT_HIZ		BIT(7)
#define BQ_INPUT_MASK		GENMASK(5, 0)	/* 100 mA + 50 mA steps */
#define BQ_REG_DPDM		0x01
#define BQ_DPDM_12V		BIT(1)
#define BQ_REG_DETECT		0x02
#define BQ_DETECT_ADC		BIT(6)		/* measures once a second */
#define BQ_DETECT_HV		GENMASK(3, 2)	/* asks the supply for a higher voltage */
#define BQ_DETECT_QC		BIT(3)		/* 9 V, without the 12 V above */
#define BQ_DETECT_NOW		BIT(1)
#define BQ_REG_CONTROL		0x03
#define BQ_OTG_EN		BIT(5)
#define BQ_CHARGE_EN		BIT(4)
#define BQ_REG_CHARGE		0x04
#define BQ_CHARGE_MASK		GENMASK(6, 0)	/* 64 mA steps */
#define BQ_REG_VOLTAGE		0x06
#define BQ_VOLTAGE_MASK		GENMASK(7, 2)	/* 3840 mV + 16 mV steps */
#define BQ_REG_TIMER		0x07
#define BQ_TIMER_MASK		GENMASK(3, 1)
#define BQ_TIMER_20H		GENMASK(3, 1)
#define BQ_REG_STATUS		0x0b
#define BQ_REG_FAULT		0x0c
#define BQ_REG_VINDPM		0x0d		/* 2.6 V + 100 mV steps */
#define BQ_VINDPM_SET		BIT(7)
#define BQ_REG_VBUS		0x11		/* 2.6 V + 100 mV steps */
#define BQ_VBUS_MASK		GENMASK(6, 0)
#define BQ_REG_INTO		0x12		/* charge current, 50 mA steps */
#define BQ_REG_LIMITS		0x13		/* bit 7: held at VINDPM, 6: at the input current */
#define BQ_REG_PART		0x14
#define BQ_VBUS_STAT		GENMASK(7, 5)
#define BQ_CHRG_STAT		GENMASK(4, 3)
#define BQ_PG_STAT		BIT(2)

struct sea_battery {
	struct device *dev;
	struct regmap *regmap;
	struct iio_channel *vbat, *tbat;
	struct power_supply *psy, *usb;
	struct delayed_work work;
	struct gauge gauge;
	int volt_uv, curr_ua, temp, capacity;
	unsigned long told;	/* jiffies, the gauge's line in the log */
	/* see sea_battery_weak_register(); all under weak_lock */
	int rest;		/* mV without load, averaged */
	int dips;		/* how low the comparator has seen it: 0, 1 or 2 */
	int weak_guess;
	int weak;
	int step, bad_temp, supply;
	int vbus;		/* mV */
	bool asked;		/* this supply was asked for 9 V over D+ and D- */
	bool redetected;	/* and looked at again with D+ and D- on the charger */
	bool full;
	bool direct;		/* sea_charge_pump.c charges */
	int direct_mv, direct_ma;	/* what the supply can give it */
	bool genuine;		/* says the ROM's service about this supply */
	unsigned long measured;	/* jiffies */
	s64 drawn;		/* uAh out of the battery */
	int last_car;
	/* no sleep while charging, nor right after something happened on the port */
	struct wakeup_source *event;
	bool awake;
	ktime_t looked;		/* boot time, which goes on during sleep */
	unsigned long reported;	/* jiffies */
	unsigned long plugged, lost, asked_at;	/* jiffies */
	int drops;
	int typec_mv, typec_ma;	/* what the Type-C port agreed on or was told */
	bool pd;
	struct power_supply *ac;
	struct notifier_block typec_nb;
	struct thermal_zone_device *zone;
};

/*
 * Charge current and voltage by battery temperature. The vendor allows 0.98 A below
 * 5 degrees, 2.43 A below 10, 3.8 A below 15, 5.8 A at 4.45 V below 48 and 2.43 A at
 * 4.1 V below 58, where it stops. These stay below all of that.
 */
static const struct charge_step {
	int below;	/* 0.1 degree */
	int ma, mv;
} charge_steps[] = {
	{ 0, 0, 0 },
	{ 50, 512, 4432 },
	{ 100, 1536, 4432 },
	{ 450, 2944, 4432 },
	{ 480, 2368, 4432 },
	{ 560, 2048, 4096 },
	{ INT_MAX, 0, 0 },
};
/* the first one for a warm battery; back to a milder step only 2 degrees further */
#define STEP_NORMAL		3
#define STEP_WARM		4
#define CHARGE_HYSTERESIS	20
/* the end of charge at this voltage is a full battery, below it is not */
#define FULL_MV			4432
#define OVERVOLTAGE_UV		4480000

static const char * const supply_names[] = {
	"none", "USB port", "charging port", "wall charger",
	"9 V wall charger", "unknown", "other charger", "OTG", "USB PD",
};
/* input current for each of them, mA; the charger backs off if 5 V sags to 4.5 V */
static const int supply_ma[] = { 0, 500, 1500, 2000, 2000, 1000, 2000, 0, 2000 };
#define SUPPLY_USB	1
#define SUPPLY_WALL	3
#define SUPPLY_9V	4
#define SUPPLY_UNKNOWN	5
#define SUPPLY_OTHER	6
#define SUPPLY_OTG	7
#define SUPPLY_PD	8

/* the Type-C port of the upstream driver, i2c9 address 0x4e */
#define TYPEC_CHIP	"9-004e"
#define TYPEC_SUPPLY	"tcpm-source-psy-" TYPEC_CHIP
/* the input voltage below which the charger takes less, for 5 and 9 V supplies */
#define SAG_5V		4500
#define SAG_9V		8300

/* one of each in the phone; the charger may probe later or not at all */
static struct i2c_client *charger;
static DEFINE_MUTEX(charger_lock);
static struct sea_battery *battery;	/* under charger_lock */
static struct gpio_desc *line_switch[2];
static bool otg_on;

static const struct { int temp, ohm; } ntc[] = {
	{ -200, 483954 }, { -150, 360850 }, { -100, 271697 }, { -50, 206463 },
	{ 0, 158214 }, { 50, 122259 }, { 100, 95227 }, { 150, 74730 },
	{ 200, 59065 }, { 250, 47000 }, { 300, 37643 }, { 350, 30334 },
	{ 400, 24591 }, { 450, 20048 }, { 500, 16433 }, { 550, 13539 },
	{ 600, 11210 },
};

static int interpolate(int x, int x0, int x1, int y0, int y1)
{
	return x0 == x1 ? y0 : y0 + (y1 - y0) * (x - x0) / (x1 - x0);
}

/* 0.1 degree Celsius */
static int ntc_temp(int mv)
{
	int ohm, i;

	if (mv <= 0 || mv >= NTC_REF_MV)
		return INT_MIN;
	ohm = div_s64((s64)NTC_PULL_UP_OHM * mv, NTC_REF_MV - mv);
	for (i = 1; i < ARRAY_SIZE(ntc); i++)
		if (ohm <= ntc[i - 1].ohm && ohm >= ntc[i].ohm)
			return interpolate(ohm, ntc[i - 1].ohm, ntc[i].ohm,
					   ntc[i - 1].temp, ntc[i].temp);
	return INT_MIN;
}

static int read_current(struct sea_battery *b, int *ua)
{
	unsigned int val;
	int ret;

	regmap_write(b->regmap, FGADC_CON1, FG_LATCH);
	ret = regmap_read_poll_timeout(b->regmap, FGADC_CON1, val,
				       val & FG_LATCHED, 100, 20000);
	if (!ret)
		ret = regmap_read(b->regmap, FGADC_CUR_CON0, &val);
	if (!ret)
		*ua = div_s64((s64)(s16)val * FG_CURRENT_NA, 1000);
	regmap_update_bits(b->regmap, FGADC_CON1, FG_CLEAR | FG_LATCH, FG_CLEAR);
	regmap_read_poll_timeout(b->regmap, FGADC_CON1, val,
				 !(val & FG_LATCHED), 100, 20000);
	regmap_update_bits(b->regmap, FGADC_CON1, FG_CLEAR, 0);
	return ret;
}

/* charge that went in since the counter was cleared, uAh */
static int read_charge(struct sea_battery *b, int *uah)
{
	unsigned int lo, hi, val;
	int ret;

	regmap_write(b->regmap, FGADC_CON1, FG_LATCH);
	ret = regmap_read_poll_timeout(b->regmap, FGADC_CON1, val,
				       val & FG_LATCHED, 100, 20000);
	if (!ret)
		ret = regmap_read(b->regmap, FGADC_CAR_CON0, &lo);
	if (!ret)
		ret = regmap_read(b->regmap, FGADC_CAR_CON1, &hi);
	if (!ret)
		*uah = div_s64((s64)sign_extend32((hi << 5 | lo >> 11), 20) *
			       FG_CHARGE_NAH, 1000);
	regmap_update_bits(b->regmap, FGADC_CON1, FG_CLEAR | FG_LATCH, FG_CLEAR);
	regmap_read_poll_timeout(b->regmap, FGADC_CON1, val,
				 !(val & FG_LATCHED), 100, 20000);
	regmap_update_bits(b->regmap, FGADC_CON1, FG_CLEAR, 0);
	return ret;
}

/* -1 if the vendor's kernel never set it up */
static int stored_soc(struct sea_battery *b)
{
	unsigned int val;

	if (regmap_read(b->regmap, RTC_AL_MTH_ADDR, &val) || !(val & RTC_SOC_VALID))
		return -1;
	return FIELD_GET(RTC_SOC_MASK, val);
}

static void store_soc(struct sea_battery *b, int percent)
{
	int old = stored_soc(b);

	if (old < 0 || old == percent)
		return;
	regmap_update_bits(b->regmap, RTC_AL_MTH_ADDR, RTC_SOC_MASK,
			   FIELD_PREP(RTC_SOC_MASK, percent));
	regmap_write(b->regmap, RTC_WRTGR_ADDR, 1);
}

static int charger_read(u8 reg)
{
	int ret = -ENODEV;

	mutex_lock(&charger_lock);
	if (charger)
		ret = i2c_smbus_read_byte_data(charger, reg);
	mutex_unlock(&charger_lock);
	return ret;
}

static int charger_update(u8 reg, u8 mask, u8 val)
{
	int ret = -ENODEV;

	mutex_lock(&charger_lock);
	if (charger) {
		ret = i2c_smbus_read_byte_data(charger, reg);
		if (ret >= 0 && (ret & mask) != val)
			ret = i2c_smbus_write_byte_data(charger, reg, (ret & ~mask) | val);
	}
	mutex_unlock(&charger_lock);
	return ret < 0 ? ret : 0;
}

/*
 * D+ and D- go through a switch on the board, to the USB controller (0) or to the
 * charger (1). The charger tells supplies apart by the voltages on the lines and
 * asks for 9 V the same way; without them every wall charger is an "unknown" one.
 * So they rest on the charger while nothing is plugged in, and the USB controller
 * gets them for a computer. The vendor's kernel does the same.
 */
static void lines_to_charger(bool on)
{
	static int now = -1;	/* as the boot loader left it */

	if (!line_switch[0] || !line_switch[1] || now == on)
		return;
	now = on;
	gpiod_direction_output_raw(line_switch[0], on);
	gpiod_direction_output_raw(line_switch[1], on);
	pr_info("sea-battery: D+ and D- to the %s\n", on ? "charger" : "USB controller");
}

static int detect_again(struct sea_battery *b)
{
	int i, st;

	lines_to_charger(true);
	msleep(50);
	charger_update(BQ_REG_DETECT, BQ_DETECT_HV | BQ_DETECT_NOW, BQ_DETECT_NOW);
	for (i = 0; i < 30 && (charger_read(BQ_REG_DETECT) & BQ_DETECT_NOW); i++)
		msleep(100);
	st = charger_read(BQ_REG_STATUS);
	i = st >= 0 && (st & BQ_PG_STAT) ? FIELD_GET(BQ_VBUS_STAT, st) : 0;
	dev_info(b->dev, "unknown supply looked at again: %s\n", supply_names[i]);
	return i;
}

/* what the Type-C port knows of the supply; nothing without its driver */
static void read_typec(struct sea_battery *b)
{
	struct power_supply *psy = power_supply_get_by_name(TYPEC_SUPPLY);
	union power_supply_propval v;

	b->typec_mv = 0;
	b->typec_ma = 0;
	b->pd = false;
	if (!psy)
		return;
	if (!power_supply_get_property(psy, POWER_SUPPLY_PROP_ONLINE, &v) && v.intval) {
		if (!power_supply_get_property(psy, POWER_SUPPLY_PROP_VOLTAGE_NOW, &v))
			b->typec_mv = v.intval / 1000;
		if (!power_supply_get_property(psy, POWER_SUPPLY_PROP_CURRENT_NOW, &v))
			b->typec_ma = v.intval / 1000;
		if (!power_supply_get_property(psy, POWER_SUPPLY_PROP_USB_TYPE, &v))
			b->pd = v.intval == POWER_SUPPLY_USB_TYPE_PD ||
				v.intval == POWER_SUPPLY_USB_TYPE_PD_PPS;
	}
	power_supply_put(psy);
}

/* called every POLL_MS, so what the charger forgets on a new supply comes back */
static void charge_control(struct sea_battery *b)
{
	int st = charger_read(BQ_REG_STATUS), in = charger_read(BQ_REG_INPUT);
	int step, supply, limit, ret, ma, hv = 0;
	const struct charge_step *c;

	if (st < 0 || in < 0)
		return;
	if (READ_ONCE(otg_on)) {
		if (b->supply != SUPPLY_OTG)
			dev_info(b->dev, "feeding a device, status %02x fault %02x\n", st,
				 charger_read(BQ_REG_FAULT));
		b->supply = SUPPLY_OTG;
		b->vbus = 0;
		return;
	}
	supply = st & BQ_PG_STAT ? FIELD_GET(BQ_VBUS_STAT, st) : 0;
	if (supply == SUPPLY_OTG)
		supply = 0;
	if (READ_ONCE(b->direct)) {
		/* 100 mA, and nothing into the battery */
		charger_update(BQ_REG_CONTROL, BQ_CHARGE_EN, 0);
		charger_update(BQ_REG_INPUT, BQ_INPUT_HIZ | BQ_INPUT_MASK, 0);
		ret = charger_read(BQ_REG_VBUS);
		if (ret > 0)
			b->vbus = 2600 + 100 * (int)FIELD_GET(BQ_VBUS_MASK, ret);
		b->full = false;
		/* so that everything is set anew when this is over */
		b->supply = supply ? SUPPLY_PD : 0;
		return;
	}
	if (!supply && b->supply > 0)
		b->lost = jiffies;
	if (!supply)
		b->genuine = false;
	if (supply && b->supply <= 0) {
		b->plugged = jiffies;
		/*
		 * One that was gone for a moment is not a new one. A supply that
		 * switched itself off after the request for 9 V must not be asked
		 * again when it is back, or that goes on for ever.
		 */
		if (time_after(jiffies, b->lost + 5 * HZ)) {
			b->asked = false;
			b->redetected = false;
			b->drops = 0;
		} else if (b->asked && time_after(b->lost, b->asked_at + 30 * HZ) && !b->drops) {
			/* 9 V had worked for a while, so rather the plug than the supply */
			b->asked = false;
			b->drops++;
		} else if (b->asked) {
			dev_info(b->dev, "back %u ms after it went, %u ms after the request for 9 V; stays at 5 V\n",
				 jiffies_to_msecs(jiffies - b->lost),
				 jiffies_to_msecs(jiffies - b->asked_at));
		}
	}
	/* still busy asking for 9 V: leave it alone */
	ret = charger_read(BQ_REG_DETECT);
	if (b->asked && ret > 0 && (ret & BQ_DETECT_NOW) &&
	    time_before(jiffies, b->asked_at + 5 * HZ))
		return;
	read_typec(b);
	if (supply == SUPPLY_UNKNOWN && !b->redetected && !b->pd) {
		b->redetected = true;
		supply = detect_again(b);
		in = charger_read(BQ_REG_INPUT);
		if (in < 0)
			return;
	}
	lines_to_charger(!supply || supply == SUPPLY_WALL || supply == SUPPLY_9V ||
			 supply == SUPPLY_OTHER);
	if (supply && b->pd && b->typec_mv > 5500)
		supply = SUPPLY_PD;

	for (step = 0; b->temp >= charge_steps[step].below; step++)
		;
	/* back to the step for a milder temperature only when clearly there */
	if (b->step > step && b->step >= STEP_WARM &&
	    b->temp >= charge_steps[b->step - 1].below - CHARGE_HYSTERESIS)
		step = b->step;
	if (b->step < step && b->step < STEP_NORMAL &&
	    b->temp < charge_steps[b->step].below + CHARGE_HYSTERESIS)
		step = b->step;
	/* no thermometer or too high a voltage: no charging */
	if (b->bad_temp >= 3 || b->volt_uv > OVERVOLTAGE_UV)
		step = 0;
	c = &charge_steps[step];
	ma = c->ma;

	ret = charger_read(BQ_REG_VBUS);
	b->vbus = supply && ret > 0 ? 2600 + 100 * (int)FIELD_GET(BQ_VBUS_MASK, ret) : 0;

	/* a supply that said how much it has, "other charger", may have less */
	limit = supply_ma[supply];
	if (supply == SUPPLY_OTHER)
		limit = min(limit, 100 + 50 * (int)FIELD_GET(BQ_INPUT_MASK, in));
	if (supply == SUPPLY_PD)
		limit = min(limit, b->typec_ma);
	/*
	 * A Type-C supply announces 1.5 or 3 A at 5 V. So do many cables with an old
	 * plug at the other end, whatever is there. For a computer that makes it 900 mA,
	 * the least a USB 3 port has; one that sags or switches off feeds nothing.
	 */
	else if (supply && supply != SUPPLY_9V && b->typec_ma >= 1500)
		limit = max(limit, supply == SUPPLY_USB ? 900 : min(b->typec_ma, 2000));

	/*
	 * Ask a wall charger for 9 V once, unless USB PD already settled it. The
	 * charger repeats its detection, talks to the supply over D+ and D- and then
	 * reports a 9 V one, or a plain one again. Not when hot or nearly full, where
	 * 5 V do as well.
	 */
	if (supply == SUPPLY_9V || (supply == SUPPLY_WALL && b->asked))
		hv = BQ_DETECT_QC;
	if (supply == SUPPLY_WALL && !b->asked && !b->pd &&
	    time_after(jiffies, b->plugged + msecs_to_jiffies(PD_WAIT_MS)) &&
	    (step == STEP_NORMAL || step == STEP_WARM) && b->capacity < 90) {
		charger_update(BQ_REG_DPDM, BQ_DPDM_12V, 0);
		hv = BQ_DETECT_QC | BQ_DETECT_NOW;
		b->asked = true;
		b->asked_at = jiffies;
		dev_info(b->dev, "asking the supply for 9 V\n");
	}
	charger_update(BQ_REG_VINDPM, 0xff, BQ_VINDPM_SET |
		       ((b->vbus > 8000 ? SAG_9V : SAG_5V) - 2600) / 100);
	ret = charger_update(BQ_REG_DETECT, BQ_DETECT_HV | BQ_DETECT_NOW | BQ_DETECT_ADC,
			     hv | (supply ? BQ_DETECT_ADC : 0));
	if (!ret)
		ret = charger_update(BQ_REG_TIMER, BQ_TIMER_MASK, BQ_TIMER_20H);
	if (!ret && c->ma) {
		ret = charger_update(BQ_REG_VOLTAGE, BQ_VOLTAGE_MASK,
				     FIELD_PREP(BQ_VOLTAGE_MASK, (c->mv - 3840) / 16));
		if (!ret)
			ret = charger_update(BQ_REG_CHARGE, BQ_CHARGE_MASK, ma / 64);
	}
	if (!ret && limit)
		ret = charger_update(BQ_REG_INPUT, BQ_INPUT_HIZ | BQ_INPUT_MASK,
				     (limit - 100) / 50);
	/* last, and off if anything above failed */
	if (charger_update(BQ_REG_CONTROL, BQ_CHARGE_EN,
			   !ret && c->ma ? BQ_CHARGE_EN : 0) || ret)
		dev_err_ratelimited(b->dev, "charger does not answer: %d\n", ret);
	if (step != b->step || supply != b->supply) {
		char line[21 * 3 + 1] = "";
		int reg;

		for (reg = 0; reg <= BQ_REG_PART; reg++)
			sprintf(line + reg * 3, " %02x", charger_read(reg) & 0xff);
		dev_info(b->dev, "supply %s %d mV, input %d mA, charge up to %d mA %d mV, temp %d, %d mV\n",
			 supply_names[supply], b->vbus, limit, ma, c->mv, b->temp, b->volt_uv / 1000);
		dev_info(b->dev, "charger:%s, Type-C %d mV %d mA%s\n", line, b->typec_mv,
			 b->typec_ma, b->pd ? " PD" : "");
	}
	b->step = step;
	b->supply = supply;
	b->full = c->mv >= FULL_MV && FIELD_GET(BQ_CHRG_STAT, st) == 3;

	/* how it goes: often at first, then once a minute */
	if (supply && time_after(jiffies, b->reported +
				 (time_before(jiffies, b->plugged + 60 * HZ) ? 5 : 60) * HZ)) {
		b->reported = jiffies;
		dev_info(b->dev, "%s: %d mV, input up to %d mA, into the battery %d of %d mA, total %d mA, %d mV, temp %d, status %02x fault %02x limits %02x\n",
			 supply_names[supply], b->vbus, limit,
			 50 * (charger_read(BQ_REG_INTO) & 0x7f), ma, b->curr_ua / 1000,
			 b->volt_uv / 1000, b->temp, st, charger_read(BQ_REG_FAULT) & 0xff,
			 charger_read(BQ_REG_LIMITS) & 0xff);
	}
}

static bool charger_online(struct sea_battery *b)
{
	int st = charger_read(BQ_REG_STATUS);

	if (st < 0 || READ_ONCE(otg_on))
		return false;
	if ((st & BQ_PG_STAT) && (st & BQ_VBUS_STAT))
		return true;
	/* while it asks for 9 V the charger shows no supply; Android need not see that */
	return b->asked && b->supply > 0 && time_before(jiffies, b->asked_at + 5 * HZ);
}

static int charge_status(struct sea_battery *b)
{
	int st = charger_read(BQ_REG_STATUS);

	if (st < 0)
		return b->curr_ua > 0 ? POWER_SUPPLY_STATUS_CHARGING :
					POWER_SUPPLY_STATUS_DISCHARGING;
	if (!charger_online(b))
		return POWER_SUPPLY_STATUS_DISCHARGING;
	if (b->full)
		return POWER_SUPPLY_STATUS_FULL;
	/*
	 * Not whether the battery gains: a computer's port gives less than the phone
	 * takes with the screen on, and Android would call it plugged in and out.
	 */
	return b->step > 0 && charge_steps[b->step].ma ? POWER_SUPPLY_STATUS_CHARGING :
							 POWER_SUPPLY_STATUS_NOT_CHARGING;
}

static DEFINE_MUTEX(weak_lock);
static BLOCKING_NOTIFIER_HEAD(weak_chain);
static int weak_now;

int sea_battery_weak_register(struct notifier_block *nb)
{
	int ret;

	guard(mutex)(&weak_lock);
	ret = blocking_notifier_chain_register(&weak_chain, nb);
	if (!ret)
		nb->notifier_call(nb, weak_now, NULL);
	return ret;
}
EXPORT_SYMBOL_GPL(sea_battery_weak_register);

void sea_battery_weak_unregister(struct notifier_block *nb)
{
	guard(mutex)(&weak_lock);
	blocking_notifier_chain_unregister(&weak_chain, nb);
}
EXPORT_SYMBOL_GPL(sea_battery_weak_unregister);

/* the next voltage that the comparator shall report: the vendor's first two */
static void weak_arm(struct sea_battery *b, bool on)
{
	static const int below[] = { 3250, 3100 };

	regmap_write(b->regmap, AUXADC_LBAT4, 0);
	if (on && b->dips < ARRAY_SIZE(below)) {
		udelay(200);
		regmap_write(b->regmap, AUXADC_LBAT4, LBAT_ON | LBAT_MV(below[b->dips]));
	}
}

static void weak_tell(struct sea_battery *b, int mv)
{
	static const char * const what[] = {
		"strong", "no overclocking", "weak", "very weak",
	};
	int level = max(b->weak_guess, b->dips ? b->dips + 1 : 0);

	if (level == b->weak)
		return;
	dev_info(b->dev, "battery: %s (%d mV now, %d mV at rest, %d.%d degrees, %d dips)\n",
		 what[level], mv, b->rest, b->temp / 10, abs(b->temp % 10), b->dips);
	b->weak = level;
	weak_now = level;
	blocking_notifier_call_chain(&weak_chain, level, NULL);
}

static irqreturn_t weak_irq(int irq, void *data)
{
	struct sea_battery *b = data;

	guard(mutex)(&weak_lock);
	if (b->dips < 2)
		b->dips++;
	weak_tell(b, b->dips == 1 ? 3250 : 3100);
	weak_arm(b, true);
	return IRQ_HANDLED;
}

/*
 * The comparator sees a dip when it is there. So that there is none, this asks what would be
 * left under the most that the phone takes: 3.5 A, and 5.5 A overclocked.
 */
static void weak_update(struct sea_battery *b, int mv)
{
	struct gauge *g = &b->gauge;
	int res, normal, high, level, slack;

	guard(mutex)(&weak_lock);
	b->rest = b->rest ? (b->rest * 7 + g->ocv / 10) / 8 : g->ocv / 10;
	res = gauge_res(&g->now, gauge_mah(&g->now, b->rest * 10)) + GAUGE_BOARD_RES;
	normal = b->rest - 3500 * res / 10000;
	high = b->rest - 5500 * res / 10000;
	slack = b->weak_guess ? 50 : 0;
	if (normal < 3050 + (b->weak_guess >= SEA_BATTERY_VERY_WEAK ? slack : 0))
		level = SEA_BATTERY_VERY_WEAK;
	else if (normal < 3200 + (b->weak_guess >= SEA_BATTERY_WEAK ? slack : 0))
		level = SEA_BATTERY_WEAK;
	else if (high < 3200 + slack || b->capacity < (b->weak_guess ? 18 : 15))
		level = SEA_BATTERY_NO_OC;
	else
		level = SEA_BATTERY_STRONG;
	b->weak_guess = level;
	/* the dips are forgotten one by one, if the voltage has recovered at this reading */
	if (b->dips && mv > (b->dips == 2 ? 3250 : 3400)) {
		b->dips--;
		weak_arm(b, true);
	}
	weak_tell(b, mv);
}

static void weak_start(struct sea_battery *b, struct mt6397_chip *chip)
{
	int irq = chip->irq_domain ? irq_create_mapping(chip->irq_domain, MT6358_IRQ_BAT_L) : 0;
	int ret;

	regmap_write(b->regmap, AUXADC_LBAT3, 0);
	regmap_write(b->regmap, AUXADC_LBAT4, 0);
	regmap_write(b->regmap, AUXADC_LBAT0, 10);	/* once below is enough */
	regmap_write(b->regmap, AUXADC_LBAT1, 15);	/* ms */
	regmap_update_bits(b->regmap, AUXADC_LBAT2, GENMASK(3, 0), 0);
	ret = irq ? devm_request_threaded_irq(b->dev, irq, NULL, weak_irq, IRQF_ONESHOT,
					      "battery-low", b) : -ENXIO;
	if (ret) {
		dev_warn(b->dev, "nobody watches for voltage dips: %d\n", ret);
		return;
	}
	guard(mutex)(&weak_lock);
	weak_arm(b, true);
}

static void sea_battery_update(struct sea_battery *b)
{
	struct gauge *g = &b->gauge;
	int mv, temp, car, old;
	s64 now;

	if (iio_read_channel_processed(b->vbat, &mv) < 0 || mv < 2500 || mv > 4800) {
		dev_warn_ratelimited(b->dev, "bad battery voltage %d mV\n", mv);
		b->bad_temp++;
		return;
	}
	read_current(b, &b->curr_ua);
	b->volt_uv = mv * 1000;
	b->measured = jiffies;
	b->looked = ktime_get_boottime();

	if (iio_read_channel_processed(b->tbat, &temp) < 0)
		temp = 0;
	temp = ntc_temp(temp);
	/* Android powers off on an absurd temperature; do not feed it one */
	if (temp == INT_MIN) {
		dev_warn_ratelimited(b->dev, "no valid battery temperature\n");
		b->bad_temp++;
	} else {
		b->temp = temp;
		b->bad_temp = 0;
	}

	gauge_temp(g, b->temp);
	now = ktime_to_ms(ktime_get_boottime());
	if (read_charge(b, &car)) {
		dev_warn_ratelimited(b->dev, "the charge counter does not answer\n");
		return;
	}
	if (!g->running) {
		old = stored_soc(b);
		gauge_start(g, old, mv, b->curr_ua, car, charger_online(b), now);
		b->last_car = car;
		dev_info(b->dev,
			 "stored %d%%, by voltage %d.%02d +- %d.%02d%%, counter %d uAh: begins with %d%%\n",
			 old, g->volt_soc / 100, g->volt_soc % 100, g->volt_err / 100,
			 g->volt_err % 100, car, g->shown);
	}
	/* the counter goes on while the phone sleeps */
	if (car < b->last_car)
		b->drawn += b->last_car - car;
	b->last_car = car;
	old = b->capacity;
	b->capacity = gauge_update(g, mv, b->curr_ua, car, charger_online(b),
				   charge_status(b) == POWER_SUPPLY_STATUS_FULL, now);
	weak_update(b, mv);
	if (old != b->capacity || time_after(jiffies, b->told + 300 * HZ)) {
		b->told = jiffies;
		dev_info(b->dev,
			 "%d%%: count and voltage %d +- %d, voltage alone %d +- %d (1/100), %d mV %d mA, rest %d mV, %d uAh, temp %d\n",
			 b->capacity, (int)div_s64(g->soc, GAUGE_POINT / 100),
			 (int)div_s64(g->err, GAUGE_POINT / 100), g->volt_soc, g->volt_err, mv,
			 b->curr_ua / 1000, g->ocv / 10, car, b->temp);
	}
}

/*
 * The temperature of the battery decides how much goes into it, and nobody looks while
 * the phone sleeps. So it does not while something goes in; the 6.6 kernel wakes up every
 * ten seconds then. When the battery is full, the charger's interrupt ends the sleep.
 */
static void stay_awake(struct sea_battery *b, bool on)
{
	if (on == b->awake)
		return;
	b->awake = on;
	if (on)
		pm_stay_awake(b->dev);
	else
		pm_relax(b->dev);
}

static void sea_battery_work(struct work_struct *work)
{
	struct sea_battery *b = container_of(to_delayed_work(work),
					     struct sea_battery, work);
	int old = b->capacity;
	static int old_status = -1;
	int status, supply = b->supply;

	sea_battery_update(b);
	charge_control(b);
	store_soc(b, b->capacity);
	status = charge_status(b);
	if (old != b->capacity || status != old_status || supply != b->supply) {
		old_status = status;
		power_supply_changed(b->psy);
		power_supply_changed(b->usb);
		power_supply_changed(b->ac);
	}
	stay_awake(b, b->supply > 0 && b->supply != SUPPLY_OTG &&
		      status != POWER_SUPPLY_STATUS_FULL);
	status = b->supply > 0 && b->supply != SUPPLY_OTG &&
		 time_before(jiffies, b->plugged + msecs_to_jiffies(PLUG_WATCH_MS));
	/* an event that came in meanwhile has already queued it for now */
	schedule_delayed_work(&b->work, msecs_to_jiffies(status || READ_ONCE(b->direct) ?
							 PLUG_POLL_MS : POLL_MS));
}

int sea_battery_get(struct sea_battery_state *st)
{
	struct sea_battery *b;
	int ret = 0;

	mutex_lock(&charger_lock);
	b = battery;
	if (!b || !charger) {
		ret = -ENODEV;
	} else if (b->bad_temp) {
		ret = -EIO;
	} else {
		st->temp = b->temp;
		st->mv = b->volt_uv / 1000;
		st->ma = b->curr_ua / 1000;
		st->percent = b->capacity;
		st->age = jiffies_to_msecs(jiffies - b->measured);
	}
	mutex_unlock(&charger_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(sea_battery_get);

int sea_battery_direct(bool on, int mv, int ma)
{
	struct sea_battery *b;

	mutex_lock(&charger_lock);
	b = battery;
	if (b) {
		b->direct_mv = mv;
		b->direct_ma = ma;
		WRITE_ONCE(b->direct, on);
	}
	mutex_unlock(&charger_lock);
	if (!b)
		return -ENODEV;
	mod_delayed_work(system_wq, &b->work, 0);
	flush_delayed_work(&b->work);
	power_supply_changed(b->ac);
	return 0;
}
EXPORT_SYMBOL_GPL(sea_battery_direct);

void sea_battery_genuine(bool yes)
{
	mutex_lock(&charger_lock);
	if (battery)
		battery->genuine = yes;
	mutex_unlock(&charger_lock);
}
EXPORT_SYMBOL_GPL(sea_battery_genuine);

/* the charger's interrupt: something was plugged in, pulled out or recognised */
static irqreturn_t charger_event(int irq, void *data)
{
	mutex_lock(&charger_lock);
	if (battery) {
		__pm_wakeup_event(battery->event, EVENT_AWAKE_MS);
		mod_delayed_work(system_wq, &battery->work, msecs_to_jiffies(50));
	}
	mutex_unlock(&charger_lock);
	return IRQ_HANDLED;
}

static int typec_event(struct notifier_block *nb, unsigned long event, void *data)
{
	struct sea_battery *b = container_of(nb, struct sea_battery, typec_nb);
	struct power_supply *psy = data;

	if (event == PSY_EVENT_PROP_CHANGED && !strcmp(psy->desc->name, TYPEC_SUPPLY)) {
		__pm_wakeup_event(b->event, EVENT_AWAKE_MS);
		mod_delayed_work(system_wq, &b->work, 0);
	}
	return NOTIFY_OK;
}

static enum power_supply_property battery_props[] = {
	POWER_SUPPLY_PROP_STATUS, POWER_SUPPLY_PROP_HEALTH,
	POWER_SUPPLY_PROP_PRESENT, POWER_SUPPLY_PROP_TECHNOLOGY,
	POWER_SUPPLY_PROP_CAPACITY, POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_VOLTAGE_OCV, POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_TEMP, POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN,
	POWER_SUPPLY_PROP_CHARGE_FULL, POWER_SUPPLY_PROP_CHARGE_COUNTER,
	POWER_SUPPLY_PROP_CYCLE_COUNT,
};

/*
 * The vendor's gauge program counts the cycles and keeps them in a file, which whoever
 * can read it puts here. This driver adds what has been drawn since it was loaded.
 */
static int cycles = -1;
module_param(cycles, int, 0644);
MODULE_PARM_DESC(cycles, "charge cycles of the battery so far, -1: not known");

static int battery_get(struct power_supply *psy, enum power_supply_property prop,
		       union power_supply_propval *val)
{
	struct sea_battery *b = power_supply_get_drvdata(psy);
	int full = gauge_full(&b->gauge) * 100;	/* uAh */

	switch (prop) {
	case POWER_SUPPLY_PROP_STATUS:
		val->intval = charge_status(b);
		break;
	case POWER_SUPPLY_PROP_HEALTH:
		val->intval = POWER_SUPPLY_HEALTH_GOOD;
		break;
	case POWER_SUPPLY_PROP_PRESENT:
		val->intval = 1;
		break;
	case POWER_SUPPLY_PROP_TECHNOLOGY:
		val->intval = POWER_SUPPLY_TECHNOLOGY_LIPO;
		break;
	case POWER_SUPPLY_PROP_CAPACITY:
		val->intval = b->capacity;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		val->intval = b->volt_uv;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_OCV:
		val->intval = b->gauge.ocv * 100;
		break;
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		val->intval = b->curr_ua;
		break;
	case POWER_SUPPLY_PROP_TEMP:
		val->intval = b->temp;
		break;
	case POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN:
	case POWER_SUPPLY_PROP_CHARGE_FULL:
		val->intval = full;
		break;
	case POWER_SUPPLY_PROP_CHARGE_COUNTER:
		val->intval = full / 100 * b->capacity;
		break;
	case POWER_SUPPLY_PROP_CYCLE_COUNT:
		if (cycles < 0)
			return -ENODATA;
		val->intval = cycles + (full > 0 ? (int)div_s64(b->drawn, full) : 0);
		break;
	default:
		return -EINVAL;
	}
	return 0;
}

static const struct power_supply_desc battery_desc = {
	.name = "battery",
	.type = POWER_SUPPLY_TYPE_BATTERY,
	.properties = battery_props,
	.num_properties = ARRAY_SIZE(battery_props),
	.get_property = battery_get,
};

static enum power_supply_property supply_props[] = {
	POWER_SUPPLY_PROP_ONLINE, POWER_SUPPLY_PROP_CURRENT_MAX,
	POWER_SUPPLY_PROP_VOLTAGE_MAX, POWER_SUPPLY_PROP_VOLTAGE_NOW,
};

/* a computer's port, as opposed to something that only charges */
static bool is_port(struct sea_battery *b)
{
	return b->supply < SUPPLY_WALL;
}

static int supply_get(struct power_supply *psy, enum power_supply_property prop,
		      union power_supply_propval *val)
{
	struct sea_battery *b = power_supply_get_drvdata(psy);
	bool on = charger_online(b) && is_port(b) == (psy->desc->type == POWER_SUPPLY_TYPE_USB);

	switch (prop) {
	case POWER_SUPPLY_PROP_ONLINE:
		val->intval = on;
		break;
	case POWER_SUPPLY_PROP_CURRENT_MAX:
		val->intval = !on || b->supply <= 0 ? 0 :
			      1000 * (b->direct ? b->direct_ma : supply_ma[b->supply]);
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_MAX:
		val->intval = !on ? 0 : b->direct ? b->direct_mv * 1000 :
			      b->supply == SUPPLY_9V || b->supply == SUPPLY_PD ?
			      9000000 : 5000000;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		val->intval = on ? b->vbus * 1000 : 0;
		break;
	default:
		return -EINVAL;
	}
	return 0;
}

/* names Xiaomi's services look for */
static ssize_t real_type_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	static const char * const type[] = {
		"Unknown", "USB", "USB_CDP", "USB_DCP", "USB_HVDCP", "USB_FLOAT", "USB_FLOAT", "Unknown",
		"USB_PD",
	};
	struct sea_battery *b = power_supply_get_drvdata(dev_get_drvdata(dev));

	return sysfs_emit(buf, "%s\n", type[max(b->supply, 0)]);
}
static DEVICE_ATTR_RO(real_type);

static ssize_t quick_charge_type_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct sea_battery *b = power_supply_get_drvdata(dev_get_drvdata(dev));

	return sysfs_emit(buf, "%d\n", b->supply == SUPPLY_9V || b->supply == SUPPLY_PD);
}
static DEVICE_ATTR_RO(quick_charge_type);

static ssize_t pd_authentication_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct sea_battery *b = power_supply_get_drvdata(dev_get_drvdata(dev));

	return sysfs_emit(buf, "%d\n", b->genuine && b->supply == SUPPLY_PD);
}

/* the service writes it after its check, and does the check again while it reads 0 */
static ssize_t pd_authentication_store(struct device *dev, struct device_attribute *attr,
				       const char *buf, size_t len)
{
	struct sea_battery *b = power_supply_get_drvdata(dev_get_drvdata(dev));

	return kstrtobool(buf, &b->genuine) ?: len;
}
static DEVICE_ATTR_RW(pd_authentication);

static struct attribute *usb_attrs[] = {
	&dev_attr_real_type.attr, &dev_attr_quick_charge_type.attr,
	&dev_attr_pd_authentication.attr, NULL
};
ATTRIBUTE_GROUPS(usb);

static const struct power_supply_desc usb_desc = {
	.name = "usb",
	.type = POWER_SUPPLY_TYPE_USB,
	.properties = supply_props,
	.num_properties = ARRAY_SIZE(supply_props),
	.get_property = supply_get,
};

static const struct power_supply_desc ac_desc = {
	.name = "ac",
	.type = POWER_SUPPLY_TYPE_MAINS,
	.properties = supply_props,
	.num_properties = ARRAY_SIZE(supply_props),
	.get_property = supply_get,
};

static void sea_unregister(void *psy)
{
	power_supply_unregister(psy);
}

/*
 * Below the device of the "battery" node, where the ROM's SELinux policy expects
 * power supplies. Elsewhere its health service may not read them.
 */
static struct power_supply *sea_register(struct device *dev, const struct power_supply_desc *desc,
					 const struct power_supply_config *cfg)
{
	struct device_node *np = of_find_node_by_path("/battery");
	struct platform_device *pdev = np ? of_find_device_by_node(np) : NULL;
	struct power_supply *psy = power_supply_register(pdev ? &pdev->dev : dev, desc, cfg);
	int ret;

	of_node_put(np);
	if (pdev)
		put_device(&pdev->dev);
	if (IS_ERR(psy))
		return psy;
	ret = devm_add_action_or_reset(dev, sea_unregister, psy);
	return ret ? ERR_PTR(ret) : psy;
}

/* the name the ROM's thermal service knows, next to the zone of the power supply */
static int zone_get_temp(struct thermal_zone_device *tz, int *temp)
{
	struct sea_battery *b = thermal_zone_device_priv(tz);

	*temp = b->temp * 100;
	return 0;
}

static const struct thermal_zone_device_ops zone_ops = {
	.get_temp = zone_get_temp,
};

/* <discharged mAh, voltage, resistance> for battery id 0, one table per temperature */
static int read_curves(struct gauge *g, struct device_node *np)
{
	char name[32];
	int i, k;

	for (k = 0; k < GAUGE_TEMPS; k++) {
		struct gauge_curve *c = &g->curve[g->curves];
		u32 temp;
		int n;

		snprintf(name, sizeof(name), "TEMPERATURE_T%d", k);
		if (of_property_read_u32(np, name, &temp))
			break;
		snprintf(name, sizeof(name), "battery0_profile_t%d", k);
		n = of_property_count_u32_elems(np, name) / 3;
		if (n < 2 || n > GAUGE_POINTS)
			break;
		c->temp = (int)temp * 10;
		if (g->curves && c->temp >= c[-1].temp)
			break;
		for (i = 0; i < n; i++) {
			of_property_read_u32_index(np, name, i * 3, &c->mah[i]);
			of_property_read_u32_index(np, name, i * 3 + 1, &c->ocv[i]);
			of_property_read_u32_index(np, name, i * 3 + 2, &c->res[i]);
			if (i && (c->ocv[i] >= c->ocv[i - 1] || c->mah[i] <= c->mah[i - 1]))
				break;
		}
		c->n = i;
		if (i < 2 || gauge_mah(c, GAUGE_EMPTY) <= (int)c->mah[0])
			break;
		g->curves++;
	}
	return g->curves ? 0 : -EINVAL;
}

static int sea_battery_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct power_supply_config cfg = {};
	struct device_node *np __free(device_node) =
		of_find_compatible_node(NULL, NULL, "mediatek,mt6358-gauge");
	struct platform_device *pmic;
	struct mt6397_chip *chip;
	struct sea_battery *b;
	int ret;

	if (!np || !np->parent)
		return -ENODEV;
	b = devm_kzalloc(dev, sizeof(*b), GFP_KERNEL);
	if (!b)
		return -ENOMEM;
	b->dev = dev;
	/* until the first good reading; Android powers off at 0 % */
	b->temp = 250;
	b->capacity = 50;
	b->step = STEP_NORMAL;
	b->supply = -1;
	b->lost = jiffies - 3 * HZ;
	platform_set_drvdata(pdev, b);

	pmic = of_find_device_by_node(np->parent);
	if (!pmic)
		return -EPROBE_DEFER;
	chip = platform_get_drvdata(pmic);
	b->regmap = chip ? chip->regmap : NULL;
	put_device(&pmic->dev);
	if (!b->regmap)
		return -EPROBE_DEFER;

	b->vbat = devm_fwnode_iio_channel_get_by_name(dev, of_fwnode_handle(np),
						      "pmic_battery_voltage");
	if (IS_ERR(b->vbat))
		return dev_err_probe(dev, PTR_ERR(b->vbat), "voltage channel\n");
	b->tbat = devm_fwnode_iio_channel_get_by_name(dev, of_fwnode_handle(np),
						      "pmic_battery_temp");
	if (IS_ERR(b->tbat))
		return dev_err_probe(dev, PTR_ERR(b->tbat), "temperature channel\n");
	/* feeds the thermistor */
	ret = devm_regulator_get_enable(dev, "vbif28");
	if (ret)
		dev_warn(dev, "vbif28: %d\n", ret);
	ret = read_curves(&b->gauge, np);
	if (ret)
		return dev_err_probe(dev, ret, "battery profile\n");

	sea_battery_update(b);
	dev_info(dev, "%d curves, full %d mAh, %d uV, %d uA, %d%%, temp %d\n", b->gauge.curves,
		 gauge_full(&b->gauge) / 10, b->volt_uv, b->curr_ua, b->capacity, b->temp);

	cfg.drv_data = b;
	cfg.attr_grp = usb_groups;
	b->usb = sea_register(dev, &usb_desc, &cfg);
	if (IS_ERR(b->usb))
		return PTR_ERR(b->usb);
	cfg.attr_grp = NULL;
	b->ac = sea_register(dev, &ac_desc, &cfg);
	if (IS_ERR(b->ac))
		return PTR_ERR(b->ac);
	b->psy = sea_register(dev, &battery_desc, &cfg);
	if (IS_ERR(b->psy))
		return PTR_ERR(b->psy);
	b->zone = thermal_tripless_zone_device_register("mtktsbattery", b, &zone_ops, NULL);
	if (IS_ERR(b->zone))
		dev_warn(dev, "no thermal zone: %ld\n", PTR_ERR(b->zone));
	else
		thermal_zone_device_enable(b->zone);
	b->event = wakeup_source_register(dev, "sea-battery-event");
	if (!b->event)
		return -ENOMEM;
	device_init_wakeup(dev, true);
	b->typec_nb.notifier_call = typec_event;
	INIT_DELAYED_WORK(&b->work, sea_battery_work);
	mutex_lock(&charger_lock);
	battery = b;
	mutex_unlock(&charger_lock);
	power_supply_reg_notifier(&b->typec_nb);
	weak_start(b, chip);
	schedule_delayed_work(&b->work, msecs_to_jiffies(POLL_MS));
	return 0;
}

static void sea_battery_remove(struct platform_device *pdev)
{
	struct sea_battery *b = platform_get_drvdata(pdev);

	power_supply_unreg_notifier(&b->typec_nb);
	mutex_lock(&charger_lock);
	battery = NULL;
	mutex_unlock(&charger_lock);
	cancel_delayed_work_sync(&b->work);
	scoped_guard(mutex, &weak_lock)
		weak_arm(b, false);
	stay_awake(b, false);
	device_init_wakeup(b->dev, false);
	wakeup_source_unregister(b->event);
	if (!IS_ERR(b->zone))
		thermal_zone_device_unregister(b->zone);
}

/* what was measured before a long sleep says little; Android asks as soon as it is up */
static int sea_battery_resume(struct device *dev)
{
	struct sea_battery *b = dev_get_drvdata(dev);

	scoped_guard(mutex, &weak_lock)
		weak_arm(b, true);
	if (ktime_to_ms(ktime_sub(ktime_get_boottime(), b->looked)) > 30000)
		mod_delayed_work(system_wq, &b->work, 0);
	return 0;
}

/* nothing to take back from processors that sleep */
static int sea_battery_suspend(struct device *dev)
{
	guard(mutex)(&weak_lock);
	weak_arm(dev_get_drvdata(dev), false);
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(sea_battery_pm_ops, sea_battery_suspend, sea_battery_resume);

static const struct of_device_id sea_battery_of_match[] = {
	{ .compatible = "mediatek,mt6358_gauge" },
	{ }
};
MODULE_DEVICE_TABLE(of, sea_battery_of_match);

static struct platform_driver sea_battery_driver = {
	.probe = sea_battery_probe,
	.remove = sea_battery_remove,
	.driver = {
		.name = "sea-battery",
		.of_match_table = sea_battery_of_match,
		.pm = pm_sleep_ptr(&sea_battery_pm_ops),
	},
};

/*
 * 5 V for a device on the port, asked for by the Type-C driver. The order is the one
 * of the vendor's kernel: lines to the USB controller, a pause, then the converter.
 * Its current limit, 1.2 A, is the boot loader's.
 */
static int otg_enable(struct regulator_dev *rdev)
{
	int ret = charger_read(BQ_REG_STATUS);

	if (ret < 0)
		return ret;
	/* never against a supply */
	if ((ret & BQ_PG_STAT) && FIELD_GET(BQ_VBUS_STAT, ret) != SUPPLY_OTG)
		return -EBUSY;
	WRITE_ONCE(otg_on, true);
	lines_to_charger(false);
	msleep(30);
	ret = charger_update(BQ_REG_CONTROL, BQ_OTG_EN, BQ_OTG_EN);
	if (ret)
		WRITE_ONCE(otg_on, false);
	charger_event(0, NULL);
	return ret;
}

static int otg_disable(struct regulator_dev *rdev)
{
	int ret = charger_update(BQ_REG_CONTROL, BQ_OTG_EN, 0);

	msleep(30);
	lines_to_charger(true);
	WRITE_ONCE(otg_on, false);
	charger_event(0, NULL);
	return ret;
}

static int otg_is_enabled(struct regulator_dev *rdev)
{
	return READ_ONCE(otg_on);
}

static const struct regulator_ops otg_ops = {
	.enable = otg_enable,
	.disable = otg_disable,
	.is_enabled = otg_is_enabled,
};

static const struct regulator_desc otg_desc = {
	.name = "usb-otg-vbus",
	.type = REGULATOR_VOLTAGE,
	.owner = THIS_MODULE,
	.ops = &otg_ops,
	.fixed_uV = 5000000,
	.n_voltages = 1,
};

/* no node to point at: the charger only exists in the overlay of the boot loader */
static struct regulator_consumer_supply otg_user = REGULATOR_SUPPLY("vbus", TYPEC_CHIP);
static const struct regulator_init_data otg_data = {
	.constraints = { .valid_ops_mask = REGULATOR_CHANGE_STATUS },
	.num_consumer_supplies = 1,
	.consumer_supplies = &otg_user,
};

static void line_switch_free(void *unused)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(line_switch); i++) {
		if (line_switch[i])
			gpio_free(desc_to_gpio(line_switch[i]));
		line_switch[i] = NULL;
	}
}

static int charger_probe(struct i2c_client *client)
{
	static const char * const pin[] = { "ti,CB1", "ti,CB2" };
	struct regulator_config cfg = {
		.dev = &client->dev, .init_data = &otg_data,
	};
	struct regulator_dev *rdev;
	char line[21 * 3 + 1] = "";
	int reg, val;

	val = i2c_smbus_read_byte_data(client, BQ_REG_PART);
	if (val < 0)
		return dev_err_probe(&client->dev, val, "no answer\n");
	/* what the bootloader left behind, for the log */
	for (reg = 0; reg <= BQ_REG_PART; reg++)
		sprintf(line + reg * 3, " %02x",
			i2c_smbus_read_byte_data(client, reg) & 0xff);
	for (reg = 0; reg < ARRAY_SIZE(pin); reg++) {
		val = of_get_named_gpio(client->dev.of_node, pin[reg], 0);
		if (val < 0 || gpio_request(val, pin[reg])) {
			dev_warn(&client->dev, "no %s, 5 V only\n", pin[reg]);
			continue;
		}
		line_switch[reg] = gpio_to_desc(val);
	}
	dev_info(&client->dev, "registers:%s, D+ and D- to %d %d, irq %d\n", line,
		 line_switch[0] ? gpiod_get_raw_value_cansleep(line_switch[0]) : -1,
		 line_switch[1] ? gpiod_get_raw_value_cansleep(line_switch[1]) : -1,
		 client->irq);
	reg = devm_add_action_or_reset(&client->dev, line_switch_free, NULL);
	if (reg)
		return reg;
	/* the boot loader may leave it on; there is no device to feed yet */
	charger = client;
	charger_update(BQ_REG_CONTROL, BQ_OTG_EN, 0);
	rdev = devm_regulator_register(&client->dev, &otg_desc, &cfg);
	if (IS_ERR(rdev))
		dev_warn(&client->dev, "no supply for devices: %ld\n", PTR_ERR(rdev));
	/* the interrupt is refused for a pin the bootloader left as an output */
	val = of_get_named_gpio(client->dev.of_node, "ti,irq-gpio", 0);
	if (val >= 0 && !gpio_request(val, "sea-charger")) {
		gpio_direction_input(val);
		gpio_free(val);
	}
	if (client->irq > 0 &&
	    devm_request_threaded_irq(&client->dev, client->irq, NULL, charger_event,
				      IRQF_TRIGGER_FALLING | IRQF_ONESHOT, "sea-charger", client))
		dev_warn(&client->dev, "no interrupt, supplies are noticed late\n");
	else if (client->irq > 0 && devm_device_init_wakeup(&client->dev) == 0 &&
		 devm_pm_set_wake_irq(&client->dev, client->irq))
		dev_warn(&client->dev, "supplies do not end sleep\n");
	return 0;
}

static void charger_remove(struct i2c_client *client)
{
	mutex_lock(&charger_lock);
	charger = NULL;
	mutex_unlock(&charger_lock);
}

static const struct of_device_id charger_of_match[] = {
	{ .compatible = "ti,bq25890" },
	{ }
};
MODULE_DEVICE_TABLE(of, charger_of_match);

static struct i2c_driver charger_driver = {
	.probe = charger_probe,
	.remove = charger_remove,
	.driver = {
		.name = "sea-charger",
		.of_match_table = charger_of_match,
	},
};

static int __init sea_battery_init(void)
{
	int ret = i2c_add_driver(&charger_driver);

	if (ret)
		return ret;
	ret = platform_driver_register(&sea_battery_driver);
	if (ret)
		i2c_del_driver(&charger_driver);
	return ret;
}
module_init(sea_battery_init);

static void __exit sea_battery_exit(void)
{
	platform_driver_unregister(&sea_battery_driver);
	i2c_del_driver(&charger_driver);
}
module_exit(sea_battery_exit);

MODULE_DESCRIPTION("Battery status and charging for the Redmi Note 12S");
MODULE_LICENSE("GPL");
