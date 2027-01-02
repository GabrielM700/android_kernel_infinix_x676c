// SPDX-License-Identifier: GPL-2.0
/*
 * FocalTech FT3418 touch controller of the Redmi Note 12S: touch points and
 * double tap to wake (no firmware update). The power-up order, the data layout
 * and the gesture registers come from Xiaomi's 4.19 release.
 *
 * Double tap to wake is on by default, as in the 6.6 driver. It is switched with
 * /proc/tp_gesture (0 or 1), or by the input event Xiaomi's power HAL sends.
 */
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/input.h>
#include <linux/input/mt.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/pinctrl/consumer.h>
#include <linux/pm_wakeup.h>
#include <linux/proc_fs.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>

#include "mtk_disp_notify.h"

#define MAX_POINTS	10
#define POINT_LEN	6
#define REG_POINTS	0x02
#define REG_CHIP_ID	0xa3
#define REG_CHIP_ID2	0x9f
#define REG_POWER	0xa5
#define POWER_SLEEP	3
#define REG_GESTURE_EN	0xd0
#define REG_GESTURE_ID	0xd3
#define GESTURE_DOUBLE_TAP	0x24

/* values of EV_SYN/SYN_CONFIG written to the input device */
#define WAKEUP_OFF	4
#define WAKEUP_ON	5

struct sea_touch {
	struct i2c_client *client;
	struct input_dev *input;
	struct gpio_desc *reset;
	struct notifier_block disp_nb;
	struct work_struct work;
	struct mutex lock;		/* the chip's mode */
	int irq;
	bool screen_off;		/* what the display last told us */
	bool dt2w;			/* what the user wants */
	bool gesture;			/* the chip is looking for gestures */
	bool asleep;
};

static struct sea_touch *sea_touch;

static int sea_touch_read(struct i2c_client *client, u8 reg, u8 *buf, int len)
{
	struct i2c_msg msg[] = {
		{ .addr = client->addr, .len = 1, .buf = &reg },
		{ .addr = client->addr, .flags = I2C_M_RD, .len = len, .buf = buf },
	};
	int ret = i2c_transfer(client->adapter, msg, ARRAY_SIZE(msg));

	return ret == ARRAY_SIZE(msg) ? 0 : ret < 0 ? ret : -EIO;
}

static int sea_touch_write(struct i2c_client *client, u8 reg, u8 val)
{
	u8 buf[] = { reg, val };
	int ret = i2c_master_send(client, buf, sizeof(buf));

	return ret == sizeof(buf) ? 0 : ret < 0 ? ret : -EIO;
}

/* The vendor DTBO hangs the bus pin setup on the I2C controller, by this name. */
static void sea_touch_bus_pins(struct i2c_client *client)
{
	struct device *dev = client->adapter->dev.parent;
	struct pinctrl *p = pinctrl_get(dev);
	struct pinctrl_state *st;
	int ret = PTR_ERR_OR_ZERO(p);

	if (!ret) {
		st = pinctrl_lookup_state(p, "ts_i2c_mode");
		ret = IS_ERR(st) ? PTR_ERR(st) : pinctrl_select_state(p, st);
		pinctrl_put(p);
	}
	dev_info(&client->dev, "bus pins: %d\n", ret);
}

static void sea_touch_release(struct sea_touch *ts)
{
	int i;

	for (i = 0; i < MAX_POINTS; i++) {
		input_mt_slot(ts->input, i);
		input_mt_report_slot_inactive(ts->input);
	}
	input_mt_sync_frame(ts->input);
	input_sync(ts->input);
}

static int sea_touch_gesture(struct sea_touch *ts, bool on)
{
	static const u8 which[] = { 0xd1, 0xd2, 0xd5, 0xd6, 0xd7, 0xd8 };
	u8 state;
	int i, try;

	for (try = 0; try < 5; try++) {
		for (i = 0; on && i < ARRAY_SIZE(which); i++)
			sea_touch_write(ts->client, which[i], 0xff);
		sea_touch_write(ts->client, REG_GESTURE_EN, on);
		usleep_range(1000, 2000);
		if (!sea_touch_read(ts->client, REG_GESTURE_EN, &state, 1) && state == on)
			return 0;
	}
	dev_err(&ts->client->dev, "gesture mode %d failed\n", on);
	return -EIO;
}

/* follow the screen and the user's choice; the chip needs 200 ms after a reset */
static void sea_touch_work(struct work_struct *work)
{
	struct sea_touch *ts = container_of(work, struct sea_touch, work);
	bool off, dt2w;

	mutex_lock(&ts->lock);
	off = READ_ONCE(ts->screen_off);
	dt2w = off && READ_ONCE(ts->dt2w);

	if (ts->asleep && (!off || dt2w)) {
		gpiod_set_value_cansleep(ts->reset, 0);
		usleep_range(1000, 2000);
		gpiod_set_value_cansleep(ts->reset, 1);
		msleep(200);
		ts->asleep = false;
		enable_irq(ts->irq);
	}
	if (dt2w != ts->gesture) {
		/* the handler must know before the chip starts */
		if (dt2w) {
			ts->gesture = true;
			if (sea_touch_gesture(ts, true))
				ts->gesture = false;
			else
				enable_irq_wake(ts->irq);
		} else {
			disable_irq_wake(ts->irq);
			sea_touch_gesture(ts, false);
			ts->gesture = false;
		}
		sea_touch_release(ts);
	}
	if (off && !ts->gesture && !ts->asleep) {
		disable_irq(ts->irq);
		sea_touch_write(ts->client, REG_POWER, POWER_SLEEP);
		sea_touch_release(ts);
		ts->asleep = true;
	}
	mutex_unlock(&ts->lock);
	/* the screen may have changed its mind meanwhile */
	if (off != READ_ONCE(ts->screen_off))
		schedule_work(&ts->work);
}

static int sea_touch_disp(struct notifier_block *nb, unsigned long event, void *data)
{
	struct sea_touch *ts = container_of(nb, struct sea_touch, disp_nb);
	int blank = *(int *)data;

	if (event == MTK_DISP_EARLY_EVENT_BLANK && blank == MTK_DISP_BLANK_UNBLANK)
		WRITE_ONCE(ts->screen_off, false);
	else if (event == MTK_DISP_EVENT_BLANK && blank == MTK_DISP_BLANK_POWERDOWN)
		WRITE_ONCE(ts->screen_off, true);
	else
		return NOTIFY_OK;
	schedule_work(&ts->work);
	return NOTIFY_OK;
}

static void sea_touch_set_dt2w(struct sea_touch *ts, bool on)
{
	WRITE_ONCE(ts->dt2w, on);
	schedule_work(&ts->work);
}

static int sea_touch_event(struct input_dev *input, unsigned int type, unsigned int code, int value)
{
	if (type == EV_SYN && code == SYN_CONFIG &&
	    (value == WAKEUP_OFF || value == WAKEUP_ON))
		sea_touch_set_dt2w(input_get_drvdata(input), value == WAKEUP_ON);
	return 0;
}

static ssize_t sea_gesture_read(struct file *file, char __user *buf, size_t len, loff_t *pos)
{
	return simple_read_from_buffer(buf, len, pos, sea_touch->dt2w ? "1\n" : "0\n", 2);
}

static ssize_t sea_gesture_write(struct file *file, const char __user *buf, size_t len,
				 loff_t *pos)
{
	bool on;
	int ret = kstrtobool_from_user(buf, len, &on);

	if (ret)
		return ret;
	sea_touch_set_dt2w(sea_touch, on);
	return len;
}

static const struct proc_ops sea_gesture_ops = {
	.proc_read = sea_gesture_read,
	.proc_write = sea_gesture_write,
	.proc_lseek = default_llseek,
};

static irqreturn_t sea_touch_irq(int irq, void *data)
{
	struct sea_touch *ts = data;
	u8 buf[1 + MAX_POINTS * POINT_LEN], *p;
	int i;

	if (READ_ONCE(ts->gesture)) {
		/*
		 * In a pocket the chip speaks up hundreds of times a day. Stay awake for
		 * the time it takes to ask why, and longer only for a double tap.
		 */
		pm_wakeup_event(&ts->client->dev, 100);
		if (!sea_touch_read(ts->client, REG_GESTURE_ID, buf, 1) &&
		    buf[0] == GESTURE_DOUBLE_TAP) {
			pm_wakeup_event(&ts->client->dev, 1000);
			dev_info(&ts->client->dev, "double tap\n");
			input_report_key(ts->input, KEY_WAKEUP, 1);
			input_sync(ts->input);
			input_report_key(ts->input, KEY_WAKEUP, 0);
			input_sync(ts->input);
		}
		return IRQ_HANDLED;
	}
	if (sea_touch_read(ts->client, REG_POINTS, buf, sizeof(buf)))
		return IRQ_HANDLED;
	if ((buf[0] & 0x0f) > MAX_POINTS)
		return IRQ_HANDLED;

	for (i = 0; i < MAX_POINTS; i++) {
		p = buf + 1 + i * POINT_LEN;
		if (p[2] >> 4 >= MAX_POINTS)
			break;
		input_mt_slot(ts->input, p[2] >> 4);
		/* 0 down, 1 up, 2 contact */
		if (!input_mt_report_slot_state(ts->input, MT_TOOL_FINGER,
						(p[0] >> 6) != 1 && (buf[0] & 0x0f)))
			continue;
		input_report_abs(ts->input, ABS_MT_POSITION_X, (p[0] & 0x0f) << 8 | p[1]);
		input_report_abs(ts->input, ABS_MT_POSITION_Y, (p[2] & 0x0f) << 8 | p[3]);
		input_report_abs(ts->input, ABS_MT_TOUCH_MAJOR, p[5] >> 4 ?: 9);
	}
	input_mt_sync_frame(ts->input);
	input_sync(ts->input);
	return IRQ_HANDLED;
}

static int sea_touch_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct gpio_desc *reset, *avdd, *irq;
	struct sea_touch *ts;
	u8 id[2] = {};
	int ret, i;

	ts = devm_kzalloc(dev, sizeof(*ts), GFP_KERNEL);
	if (!ts)
		return -ENOMEM;
	ts->client = client;
	ts->dt2w = true;
	mutex_init(&ts->lock);
	INIT_WORK(&ts->work, sea_touch_work);

	reset = devm_gpiod_get(dev, "focaltech,reset", GPIOD_OUT_LOW);
	avdd = devm_gpiod_get(dev, "focaltech,avdd", GPIOD_ASIS);
	irq = devm_gpiod_get(dev, "focaltech,irq", GPIOD_IN);
	if (IS_ERR(reset) || IS_ERR(avdd) || IS_ERR(irq))
		return dev_err_probe(dev, IS_ERR(reset) ? PTR_ERR(reset) :
				     IS_ERR(avdd) ? PTR_ERR(avdd) : PTR_ERR(irq),
				     "gpios\n");
	ts->reset = reset;
	sea_touch_bus_pins(client);
	/* nothing else is on this bus; a dead chip must not cost 2 s per read */
	client->adapter->timeout = HZ / 5;
	usleep_range(1000, 2000);
	gpiod_direction_output(avdd, 1);
	usleep_range(5000, 6000);
	gpiod_set_value_cansleep(reset, 1);
	msleep(200);

	for (i = 0; i < 4; i++) {
		ret = sea_touch_read(client, REG_CHIP_ID, &id[0], 1) ?:
		      sea_touch_read(client, REG_CHIP_ID2, &id[1], 1);
		if (!ret && id[0])
			break;
		msleep(50);
	}
	dev_info(dev, "chip id %02x%02x, error %d, try %d\n", id[0], id[1], ret, i);
	if (ret)
		return ret;

	ts->input = devm_input_allocate_device(dev);
	if (!ts->input)
		return -ENOMEM;
	ts->input->name = "fts_ts";
	ts->input->id.bustype = BUS_I2C;
	input_set_abs_params(ts->input, ABS_MT_POSITION_X, 0, 1079, 0, 0);
	input_set_abs_params(ts->input, ABS_MT_POSITION_Y, 0, 2399, 0, 0);
	input_set_abs_params(ts->input, ABS_MT_TOUCH_MAJOR, 0, 255, 0, 0);
	input_set_capability(ts->input, EV_KEY, KEY_WAKEUP);
	ts->input->event = sea_touch_event;
	input_set_drvdata(ts->input, ts);
	ret = input_mt_init_slots(ts->input, MAX_POINTS,
				  INPUT_MT_DIRECT | INPUT_MT_DROP_UNUSED);
	if (ret)
		return ret;
	ret = input_register_device(ts->input);
	if (ret)
		return ret;

	ret = gpiod_to_irq(irq);
	if (ret < 0)
		return dev_err_probe(dev, ret, "irq\n");
	ts->irq = ret;
	ret = devm_request_threaded_irq(dev, ts->irq, NULL, sea_touch_irq,
					IRQF_TRIGGER_FALLING | IRQF_ONESHOT, "fts_ts", ts);
	if (ret)
		return ret;

	/* from here on the module stays: the notifier and /proc point at it */
	device_init_wakeup(dev, true);
	sea_touch = ts;
	if (!proc_create("tp_gesture", 0644, NULL, &sea_gesture_ops))
		dev_warn(dev, "no /proc/tp_gesture\n");
	ts->disp_nb.notifier_call = sea_touch_disp;
	ret = mtk_disp_notifier_register("sea-touch", &ts->disp_nb);
	if (ret)
		dev_warn(dev, "no display events (%d), no double tap\n", ret);
	return 0;
}

static const struct of_device_id sea_touch_of_match[] = {
	{ .compatible = "focaltech,fts" },
	{ }
};
MODULE_DEVICE_TABLE(of, sea_touch_of_match);

static struct i2c_driver sea_touch_driver = {
	.driver = {
		.name = "fts_ts",
		.of_match_table = sea_touch_of_match,
		/* slow reset, must not hold up the boot */
		.probe_type = PROBE_PREFER_ASYNCHRONOUS,
		.suppress_bind_attrs = true,
	},
	.probe = sea_touch_probe,
};
builtin_i2c_driver(sea_touch_driver);	/* no exit, see probe */

MODULE_DESCRIPTION("FT3418 touch points and double tap for the Redmi Note 12S");
MODULE_LICENSE("GPL");
