// SPDX-License-Identifier: GPL-2.0
/*
 * Awinic AW8622 vibrator of the Redmi Note 12S.
 *
 * The chip follows the duty cycle of a PWM signal: 50 % is rest. The PWM block
 * replays a bit pattern from memory, here one period of a sine wave at the
 * motor's resonance (208 Hz). Same sysfs files as the stock driver, but without
 * its waveform files: "index" is accepted and only sets a default duration.
 */
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/fixp-arith.h>
#include <linux/gpio/consumer.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/pinctrl/consumer.h>
#include <linux/platform_device.h>
#include <linux/workqueue.h>
#include <mt-plat/mtk_pwm_hal_pub.h>
#include <mt-plat/mtk_pwm.h>
#include <mt-plat/mtk_pwm_hal.h>

#define PWM_CLOCK	26000000
#define BIT_CLOCKS	4	/* PWM clocks per pattern bit */
#define SAMPLE_BITS	256
#define SAMPLE_WORDS	(SAMPLE_BITS / 32)
#define SAMPLE_RATE	(PWM_CLOCK / BIT_CLOCKS / SAMPLE_BITS)
#define SWING		90	/* of 128: duty from 15 % to 85 % */
#define SETTLE_MS	10	/* the chip needs this long to start */
#define MAX_MS		10000

struct sea_haptic {
	struct device *dev;
	struct gpio_desc *enable;
	struct mutex lock;
	struct delayed_work off;
	u32 pwm, rest_freq, *wave;
	dma_addr_t wave_dma;
	int words, duration;
	bool on;
};

static void haptic_wave(struct sea_haptic *h, int samples)
{
	int s, w, b, ones;

	for (s = 0; s < samples; s++) {
		ones = SAMPLE_BITS / 2 +
		       (int)(((s64)fixp_sin32(s * 360 / samples) * SWING) >> 31);
		for (w = 0; w < SAMPLE_WORDS; w++) {
			b = clamp(ones - w * 32, 0, 32);
			h->wave[s * SAMPLE_WORDS + w] = b ? GENMASK(b - 1, 0) : 0;
		}
	}
}

static int haptic_rest(struct sea_haptic *h)
{
	struct pwm_spec_config c = {
		.pwm_no = h->pwm,
		.mode = PWM_MODE_OLD,
		.clk_div = CLK_DIV1,
		.clk_src = PWM_CLK_OLD_MODE_BLOCK,
	};

	mt_pwm_disable(h->pwm, 0);
	mt_pwm_clk_sel_hal(h->pwm, CLK_26M);
	c.PWM_MODE_OLD_REGS.DATA_WIDTH = PWM_CLOCK / h->rest_freq;
	c.PWM_MODE_OLD_REGS.THRESH = PWM_CLOCK / h->rest_freq / 2;
	return pwm_set_spec_config(&c);
}

static void haptic_off(struct sea_haptic *h)
{
	if (!h->on)
		return;
	/* rest first, so that the motor is not cut off in mid swing */
	haptic_rest(h);
	usleep_range(3000, 4000);
	gpiod_set_value_cansleep(h->enable, 0);
	mt_pwm_disable(h->pwm, 0);
	h->on = false;
}

static int haptic_on(struct sea_haptic *h)
{
	struct pwm_spec_config c = {
		.pwm_no = h->pwm,
		.mode = PWM_MODE_MEMORY,
		.clk_div = CLK_DIV1,
		.clk_src = PWM_CLK_NEW_MODE_BLOCK,
	};
	int ret;

	c.PWM_MODE_MEMORY_REGS.IDLE_VALUE = IDLE_FALSE;
	c.PWM_MODE_MEMORY_REGS.GUARD_VALUE = GUARD_FALSE;
	c.PWM_MODE_MEMORY_REGS.STOP_BITPOS_VALUE = 31;
	c.PWM_MODE_MEMORY_REGS.HDURATION = BIT_CLOCKS - 1;
	c.PWM_MODE_MEMORY_REGS.LDURATION = BIT_CLOCKS - 1;
	c.PWM_MODE_MEMORY_REGS.BUF0_BASE_ADDR = h->wave_dma;
	c.PWM_MODE_MEMORY_REGS.BUF0_SIZE = h->words - 1;
	c.PWM_MODE_MEMORY_REGS.WAVE_NUM = 0;	/* until stopped */

	if (h->on)
		return 0;
	ret = pwm_set_spec_config(&c);
	if (ret) {
		dev_err(h->dev, "pwm: %d\n", ret);
		mt_pwm_disable(h->pwm, 0);
		return -EIO;
	}
	gpiod_set_value_cansleep(h->enable, 1);
	h->on = true;
	return 0;
}

static void haptic_off_work(struct work_struct *work)
{
	struct sea_haptic *h = container_of(to_delayed_work(work),
					    struct sea_haptic, off);

	mutex_lock(&h->lock);
	haptic_off(h);
	mutex_unlock(&h->lock);
}

static ssize_t activate_show(struct device *dev, struct device_attribute *attr,
			     char *buf)
{
	struct sea_haptic *h = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", h->on);
}

static ssize_t activate_store(struct device *dev, struct device_attribute *attr,
			      const char *buf, size_t count)
{
	struct sea_haptic *h = dev_get_drvdata(dev);
	unsigned int val;
	int ret = kstrtouint(buf, 0, &val);

	if (ret)
		return ret;
	cancel_delayed_work_sync(&h->off);
	mutex_lock(&h->lock);
	if (val) {
		ret = haptic_on(h);
		if (!ret)
			schedule_delayed_work(&h->off,
				msecs_to_jiffies(h->duration + SETTLE_MS));
	} else {
		haptic_off(h);
	}
	mutex_unlock(&h->lock);
	return ret ?: count;
}
static DEVICE_ATTR_RW(activate);

static ssize_t duration_show(struct device *dev, struct device_attribute *attr,
			     char *buf)
{
	struct sea_haptic *h = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", h->duration);
}

static ssize_t duration_store(struct device *dev, struct device_attribute *attr,
			      const char *buf, size_t count)
{
	struct sea_haptic *h = dev_get_drvdata(dev);
	unsigned int val;
	int ret = kstrtouint(buf, 0, &val);

	if (ret)
		return ret;
	if (val)
		h->duration = min(val, MAX_MS);
	return count;
}
static DEVICE_ATTR_RW(duration);

static ssize_t index_show(struct device *dev, struct device_attribute *attr,
			  char *buf)
{
	return sysfs_emit(buf, "0\n");
}

static ssize_t index_store(struct device *dev, struct device_attribute *attr,
			   const char *buf, size_t count)
{
	struct sea_haptic *h = dev_get_drvdata(dev);
	unsigned int val;
	int ret = kstrtouint(buf, 0, &val);

	if (ret)
		return ret;
	/* 1 to 3 are the stock driver's clicks, light to strong */
	if (val >= 1 && val <= 3)
		h->duration = 5 + 5 * val;
	return count;
}
static DEVICE_ATTR_RW(index);

static struct attribute *haptic_attrs[] = {
	&dev_attr_activate.attr,
	&dev_attr_duration.attr,
	&dev_attr_index.attr,
	NULL
};
ATTRIBUTE_GROUPS(haptic);

/* MediaTek's PWM functions do not check that their driver is there */
static bool pwm_ready(void)
{
	struct device_node *np __free(device_node) =
		of_find_compatible_node(NULL, NULL, "mediatek,pwm");
	struct platform_device *pdev = np ? of_find_device_by_node(np) : NULL;
	bool ready = pdev && platform_get_drvdata(pdev);

	if (pdev)
		put_device(&pdev->dev);
	return ready;
}

static int sea_haptic_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct pinctrl *pins;
	struct pinctrl_state *state;
	struct sea_haptic *h;
	u32 freq = 208;
	int ret, samples;

	if (!pwm_ready())
		return dev_err_probe(dev, -EPROBE_DEFER, "no pwm driver\n");
	h = devm_kzalloc(dev, sizeof(*h), GFP_KERNEL);
	if (!h)
		return -ENOMEM;
	h->dev = dev;
	h->duration = 20;
	h->rest_freq = 26000;
	mutex_init(&h->lock);
	INIT_DELAYED_WORK(&h->off, haptic_off_work);
	platform_set_drvdata(pdev, h);

	of_property_read_u32(dev->of_node, "pwm_ch", &h->pwm);
	of_property_read_u32(dev->of_node, "center_freq", &freq);
	of_property_read_u32(dev->of_node, "default_pwm_freq", &h->rest_freq);
	if (freq < 100 || freq > 400 || h->rest_freq < 1000)
		return dev_err_probe(dev, -EINVAL, "bad frequencies\n");
	h->enable = devm_gpiod_get(dev, "hwen", GPIOD_OUT_LOW);
	if (IS_ERR(h->enable))
		return dev_err_probe(dev, PTR_ERR(h->enable), "enable gpio\n");

	pins = devm_pinctrl_get(dev);
	if (IS_ERR(pins))
		return dev_err_probe(dev, PTR_ERR(pins), "pinctrl\n");
	state = pinctrl_lookup_state(pins, "haptic_gpio_aw8622_set");
	ret = IS_ERR(state) ? PTR_ERR(state) : pinctrl_select_state(pins, state);
	if (ret)
		return dev_err_probe(dev, ret, "pins\n");

	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;
	samples = DIV_ROUND_CLOSEST(SAMPLE_RATE, freq);
	h->words = samples * SAMPLE_WORDS;
	h->wave = dmam_alloc_coherent(dev, h->words * sizeof(u32), &h->wave_dma,
				      GFP_KERNEL);
	if (!h->wave)
		return -ENOMEM;
	haptic_wave(h, samples);
	dev_info(dev, "pwm %u, %u Hz, %d words\n", h->pwm, freq, h->words);
	return 0;
}

static void sea_haptic_remove(struct platform_device *pdev)
{
	struct sea_haptic *h = platform_get_drvdata(pdev);

	cancel_delayed_work_sync(&h->off);
	haptic_off(h);
}

static const struct of_device_id sea_haptic_of_match[] = {
	{ .compatible = "awinic,aw8622" },
	{ }
};
MODULE_DEVICE_TABLE(of, sea_haptic_of_match);

static struct platform_driver sea_haptic_driver = {
	.probe = sea_haptic_probe,
	.remove = sea_haptic_remove,
	.driver = {
		.name = "sea-haptic",
		.of_match_table = sea_haptic_of_match,
		.dev_groups = haptic_groups,
	},
};
module_platform_driver(sea_haptic_driver);

MODULE_DESCRIPTION("AW8622 vibrator for the Redmi Note 12S");
MODULE_LICENSE("GPL");
