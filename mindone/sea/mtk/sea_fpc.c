// SPDX-License-Identifier: GPL-2.0
/*
 * FPC fingerprint sensor of the Redmi Note 12S.
 *
 * The sensor is read by a trusted application, which drives the SPI controller
 * itself. The kernel only switches the sensor and the controller's clocks on,
 * resets the sensor and passes on its interrupt. The sysfs files are the ones
 * the vendor's fingerprint.fpc.default.so opens; after drivers/input/fingerprint/
 * fpc/mtk_spi.c of the 4.19 kernel (Copyright (c) 2018 Fingerprint Cards AB).
 */
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/gpio/consumer.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <linux/pinctrl/consumer.h>
#include <linux/regulator/consumer.h>
#include <linux/spi/spi.h>

#define FPC_REG_HWID	252
#define TTW_HOLD_MS	1000

struct sea_fpc {
	struct spi_device *spi;
	struct pinctrl *pinctrl;
	struct pinctrl_state *rst_low, *rst_high;
	struct gpio_desc *irq_gpio;
	struct clk *clk;
	struct wakeup_source *ws;
	struct mutex lock;
	bool clk_on;
	bool wakeup;
};

static void sea_fpc_reset(struct sea_fpc *fpc)
{
	pinctrl_select_state(fpc->pinctrl, fpc->rst_high);
	usleep_range(100, 200);
	pinctrl_select_state(fpc->pinctrl, fpc->rst_low);
	usleep_range(5000, 5100);
	pinctrl_select_state(fpc->pinctrl, fpc->rst_high);
	usleep_range(5000, 5100);
}

static int sea_fpc_clk(struct sea_fpc *fpc, bool on)
{
	int ret = 0;

	mutex_lock(&fpc->lock);
	if (on && !fpc->clk_on)
		ret = clk_prepare_enable(fpc->clk);
	else if (!on && fpc->clk_on)
		clk_disable_unprepare(fpc->clk);
	if (!ret)
		fpc->clk_on = on;
	mutex_unlock(&fpc->lock);
	return ret;
}

static ssize_t hw_reset_store(struct device *dev, struct device_attribute *attr,
			      const char *buf, size_t count)
{
	if (!sysfs_streq(buf, "reset"))
		return -EINVAL;
	sea_fpc_reset(dev_get_drvdata(dev));
	return count;
}
static DEVICE_ATTR_WO(hw_reset);

static ssize_t wakeup_enable_store(struct device *dev, struct device_attribute *attr,
				   const char *buf, size_t count)
{
	struct sea_fpc *fpc = dev_get_drvdata(dev);

	if (!strncmp(buf, "enable", 6))
		WRITE_ONCE(fpc->wakeup, true);
	else if (!strncmp(buf, "disable", 7))
		WRITE_ONCE(fpc->wakeup, false);
	else
		return -EINVAL;
	return count;
}
static DEVICE_ATTR_WO(wakeup_enable);

static ssize_t clk_enable_store(struct device *dev, struct device_attribute *attr,
				const char *buf, size_t count)
{
	int ret = sea_fpc_clk(dev_get_drvdata(dev), *buf == '1');

	return ret ? ret : count;
}
static DEVICE_ATTR_WO(clk_enable);

static ssize_t irq_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct sea_fpc *fpc = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", gpiod_get_value_cansleep(fpc->irq_gpio));
}

/* the library writes here to acknowledge; the stock driver ignores it as well */
static ssize_t irq_store(struct device *dev, struct device_attribute *attr,
			 const char *buf, size_t count)
{
	return count;
}
static DEVICE_ATTR_RW(irq);

static struct attribute *sea_fpc_attrs[] = {
	&dev_attr_hw_reset.attr,
	&dev_attr_wakeup_enable.attr,
	&dev_attr_clk_enable.attr,
	&dev_attr_irq.attr,
	NULL
};
static const struct attribute_group sea_fpc_group = { .attrs = sea_fpc_attrs };

/* a hint that a finger is down, for a CPU boost that is not there yet */
static ssize_t performance_store(struct device *dev, struct device_attribute *attr,
				 const char *buf, size_t count)
{
	return count;
}
static DEVICE_ATTR_WO(performance);

static struct attribute *sea_fpc_perf_attrs[] = { &dev_attr_performance.attr, NULL };
static const struct attribute_group sea_fpc_perf_group = {
	.name = "authen_fd",
	.attrs = sea_fpc_perf_attrs,
};

static const struct attribute_group *sea_fpc_groups[] = {
	&sea_fpc_group, &sea_fpc_perf_group, NULL
};

static irqreturn_t sea_fpc_irq(int irq, void *data)
{
	struct sea_fpc *fpc = data;

	if (READ_ONCE(fpc->wakeup))
		__pm_wakeup_event(fpc->ws, TTW_HOLD_MS);
	sysfs_notify(&fpc->spi->dev.kobj, NULL, "irq");
	return IRQ_HANDLED;
}

static int sea_fpc_hwid(struct sea_fpc *fpc)
{
	u8 tx = FPC_REG_HWID, rx[2] = {};
	int ret;

	ret = spi_write_then_read(fpc->spi, &tx, 1, rx, sizeof(rx));
	if (ret)
		return ret;
	return rx[0] << 8 | rx[1];
}

static void sea_fpc_ws_unregister(void *ws)
{
	wakeup_source_unregister(ws);
}

static void sea_fpc_put_clk(void *clk)
{
	clk_put(clk);
}

static void sea_fpc_put_node(void *np)
{
	of_node_put(np);
}

static struct pinctrl_state *sea_fpc_state(struct sea_fpc *fpc, const char *name)
{
	struct pinctrl_state *s = pinctrl_lookup_state(fpc->pinctrl, name);

	if (IS_ERR(s))
		dev_err(&fpc->spi->dev, "no pin state %s\n", name);
	return s;
}

static int sea_fpc_probe(struct spi_device *spi)
{
	struct device *dev = &spi->dev;
	struct device_node *np, *eint, *own;
	struct pinctrl_state *power;
	struct sea_fpc *fpc;
	int ret, irq, id;

	fpc = devm_kzalloc(dev, sizeof(*fpc), GFP_KERNEL);
	if (!fpc)
		return -ENOMEM;
	fpc->spi = spi;
	mutex_init(&fpc->lock);
	spi_set_drvdata(spi, fpc);

	/* reset and power pins are on a node of their own, the interrupt on another */
	np = of_find_compatible_node(NULL, NULL, "mediatek,fingerprint");
	if (!np)
		return -ENODEV;
	ret = devm_add_action_or_reset(dev, sea_fpc_put_node, np);
	if (ret)
		return ret;
	eint = of_find_compatible_node(NULL, NULL, "mediatek,fpsensor_fp_eint");
	if (!eint)
		return -ENODEV;
	ret = devm_add_action_or_reset(dev, sea_fpc_put_node, eint);
	if (ret)
		return ret;

	/* pinctrl goes by the device's node; borrow it for the lookup */
	own = dev->of_node;
	dev->of_node = np;
	fpc->pinctrl = devm_pinctrl_get(dev);
	dev->of_node = own;
	if (IS_ERR(fpc->pinctrl))
		return dev_err_probe(dev, PTR_ERR(fpc->pinctrl), "pins\n");
	fpc->rst_low = sea_fpc_state(fpc, "fpsensor_fpc_rst_low");
	fpc->rst_high = sea_fpc_state(fpc, "fpsensor_fpc_rst_high");
	if (IS_ERR(fpc->rst_low) || IS_ERR(fpc->rst_high))
		return -EINVAL;
	power = pinctrl_lookup_state(fpc->pinctrl, "fpsensor_fpc_power_high");

	fpc->clk = of_clk_get_by_name(spi->controller->dev.of_node, "spi-clk");
	if (IS_ERR(fpc->clk))
		return dev_err_probe(dev, PTR_ERR(fpc->clk), "clock\n");
	ret = devm_add_action_or_reset(dev, sea_fpc_put_clk, fpc->clk);
	if (ret)
		return ret;
	fpc->irq_gpio = devm_fwnode_gpiod_get(dev, of_fwnode_handle(eint), "int",
					      GPIOD_IN, "fpc-irq");
	if (IS_ERR(fpc->irq_gpio))
		return dev_err_probe(dev, PTR_ERR(fpc->irq_gpio), "interrupt pin\n");

	if (!IS_ERR(power))
		pinctrl_select_state(fpc->pinctrl, power);
	usleep_range(1000, 1100);
	spi->mode = SPI_MODE_0;
	spi->bits_per_word = 8;
	spi->max_speed_hz = 1000000;
	ret = spi_setup(spi);
	if (ret)
		return ret;
	sea_fpc_reset(fpc);
	id = sea_fpc_hwid(fpc);
	if (id < 0 || (id & 0xf000) != 0x1000) {
		/* the phone is also built with a Goodix sensor */
		dev_err(dev, "no FPC sensor, id %#x\n", id);
		return -ENODEV;
	}

	fpc->ws = wakeup_source_register(dev, "fpc_ttw_wl");
	ret = devm_add_action_or_reset(dev, sea_fpc_ws_unregister, fpc->ws);
	if (ret)
		return ret;
	irq = gpiod_to_irq(fpc->irq_gpio);
	if (irq < 0)
		return irq;
	ret = devm_request_threaded_irq(dev, irq, NULL, sea_fpc_irq,
					IRQF_TRIGGER_RISING | IRQF_ONESHOT, "sea-fpc", fpc);
	if (ret)
		return dev_err_probe(dev, ret, "irq %d\n", irq);
	device_init_wakeup(dev, true);
	enable_irq_wake(irq);
	sea_fpc_reset(fpc);
	dev_info(dev, "sensor %#x, irq %d, pin %d\n", id, irq,
		 gpiod_get_value_cansleep(fpc->irq_gpio));
	return 0;
}

static void sea_fpc_remove(struct spi_device *spi)
{
	sea_fpc_clk(spi_get_drvdata(spi), false);
}

static const struct of_device_id sea_fpc_of_match[] = {
	{ .compatible = "fpc,fpc_spi" },
	{ }
};
MODULE_DEVICE_TABLE(of, sea_fpc_of_match);

static struct spi_driver sea_fpc_driver = {
	.driver = {
		.name = "fpc_spi",
		.of_match_table = sea_fpc_of_match,
		.dev_groups = sea_fpc_groups,
	},
	.probe = sea_fpc_probe,
	.remove = sea_fpc_remove,
};
module_spi_driver(sea_fpc_driver);

MODULE_DESCRIPTION("FPC fingerprint sensor of the Redmi Note 12S");
MODULE_LICENSE("GPL");
