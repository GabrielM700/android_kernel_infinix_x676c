// SPDX-License-Identifier: GPL-2.0
/*
 * FocalTech FT3418 touch controller of the Redmi Note 12S, touch points only
 * (no gestures, no firmware update, always on). The power-up order and the data
 * layout come from Xiaomi's 4.19 release.
 */
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/input.h>
#include <linux/input/mt.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/pinctrl/consumer.h>

#define MAX_POINTS	10
#define POINT_LEN	6
#define REG_POINTS	0x02
#define REG_CHIP_ID	0xa3
#define REG_CHIP_ID2	0x9f

struct sea_touch {
	struct i2c_client *client;
	struct input_dev *input;
};

static int sea_touch_read(struct i2c_client *client, u8 reg, u8 *buf, int len)
{
	struct i2c_msg msg[] = {
		{ .addr = client->addr, .len = 1, .buf = &reg },
		{ .addr = client->addr, .flags = I2C_M_RD, .len = len, .buf = buf },
	};
	int ret = i2c_transfer(client->adapter, msg, ARRAY_SIZE(msg));

	return ret == ARRAY_SIZE(msg) ? 0 : ret < 0 ? ret : -EIO;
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

static irqreturn_t sea_touch_irq(int irq, void *data)
{
	struct sea_touch *ts = data;
	u8 buf[1 + MAX_POINTS * POINT_LEN], *p;
	int i;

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

	reset = devm_gpiod_get(dev, "focaltech,reset", GPIOD_OUT_LOW);
	avdd = devm_gpiod_get(dev, "focaltech,avdd", GPIOD_ASIS);
	irq = devm_gpiod_get(dev, "focaltech,irq", GPIOD_IN);
	if (IS_ERR(reset) || IS_ERR(avdd) || IS_ERR(irq))
		return dev_err_probe(dev, IS_ERR(reset) ? PTR_ERR(reset) :
				     IS_ERR(avdd) ? PTR_ERR(avdd) : PTR_ERR(irq),
				     "gpios\n");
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
	return devm_request_threaded_irq(dev, ret, NULL, sea_touch_irq,
					 IRQF_TRIGGER_FALLING | IRQF_ONESHOT,
					 "fts_ts", ts);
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
	},
	.probe = sea_touch_probe,
};
module_i2c_driver(sea_touch_driver);

MODULE_DESCRIPTION("FT3418 touch points for the Redmi Note 12S");
MODULE_LICENSE("GPL");
