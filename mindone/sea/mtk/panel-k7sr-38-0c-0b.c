// SPDX-License-Identifier: GPL-2.0-only
/*
 * Redmi Note 12S AMOLED panel "k7sr 38 0c 0b", 1080x2400, 60/90 Hz,
 * DSI video mode with DSC.
 *
 * Command sequences, timings and DSC parameters come from Xiaomi's sea-t-oss
 * driver (Copyright (c) 2015 MediaTek Inc.), adapted to the panel extension
 * interface of the 6.18 mediatek-drm driver.
 */
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/of_graph.h>
#include <linux/workqueue.h>

#include <drm/drm_mipi_dsi.h>
#include <drm/drm_modes.h>
#include <drm/drm_panel.h>

#include <uapi/drm/mediatek_drm.h>

#include "mtk_panel_ext.h"
#include "mtk_drm_graphics_base.h"

/* mtk_drm_drv.h */
int mtkfb_set_backlight_level(unsigned int level, unsigned int panel_ext_param,
			      unsigned int cfg_flag);
void mtk_drm_on_next_picture(void (*fn)(void));

#define HACT	1080
#define HFP	184
#define HSA	80
#define HBP	130
#define VACT	2400
#define VSA	2
#define VBP	10
#define VFP_60	1236
#define VFP_90	20
#define PCLK	322629

struct sea_panel {
	struct drm_panel panel;
	struct mipi_dsi_device *dsi;
	struct gpio_desc *reset;
	struct gpio_desc *vddi;
	struct gpio_desc *vci;
	unsigned int mode;	/* 0: 60 Hz, 1: 90 Hz */
	bool prepared;
	int error;
};

static inline struct sea_panel *to_sea(struct drm_panel *panel)
{
	return container_of(panel, struct sea_panel, panel);
}

static void sea_write(struct sea_panel *ctx, const u8 *d, size_t len)
{
	ssize_t ret;

	if (ctx->error < 0)
		return;
	ret = mipi_dsi_dcs_write_buffer(ctx->dsi, d, len);
	if (ret < 0) {
		dev_err(&ctx->dsi->dev, "error %zd writing %02x\n", ret, d[0]);
		ctx->error = ret;
	}
}

#define W(ctx, seq...)						\
	do {							\
		static const u8 d[] = { seq };			\
		sea_write(ctx, d, ARRAY_SIZE(d));		\
	} while (0)

static void sea_init_sequence(struct sea_panel *ctx)
{
	gpiod_set_value_cansleep(ctx->reset, 0);
	msleep(20);
	gpiod_set_value_cansleep(ctx->reset, 1);
	msleep(20);

	W(ctx, 0x11);			/* sleep out */
	msleep(80);
	W(ctx, 0x35, 0x00);		/* TE on */
	/* 11 bit dimming */
	W(ctx, 0xF0, 0x5A, 0x5A);
	W(ctx, 0xB2, 0x01, 0x31);
	W(ctx, 0xF0, 0xA5, 0xA5);
	/* VINT */
	W(ctx, 0xF0, 0x5A, 0x5A);
	W(ctx, 0xFC, 0x5A, 0x5A);
	W(ctx, 0xB0, 0x00, 0x11, 0xFE);
	W(ctx, 0xFE, 0x00);
	W(ctx, 0xF0, 0xA5, 0xA5);
	W(ctx, 0xFC, 0xA5, 0xA5);
	/* DSC */
	W(ctx, 0x9D, 0x01);
	W(ctx, 0x9E, 0x11, 0x00, 0x00, 0x89, 0x30, 0x80, 0x09, 0x60, 0x04,
	  0x38, 0x00, 0x28, 0x02, 0x1C, 0x02, 0x1C, 0x02, 0x00, 0x02,
	  0x0E, 0x00, 0x20, 0x03, 0xDD, 0x00, 0x07, 0x00, 0x0C, 0x02,
	  0x77, 0x02, 0x8B, 0x18, 0x00, 0x10, 0xF0, 0x03, 0x0C, 0x20,
	  0x00, 0x06, 0x0B, 0x0B, 0x33, 0x0E, 0x1C, 0x2A, 0x38, 0x46,
	  0x54, 0x62, 0x69, 0x70, 0x77, 0x79, 0x7B, 0x7D, 0x7E, 0x01,
	  0x02, 0x01, 0x00, 0x09, 0x40, 0x09, 0xBE, 0x19, 0xFC, 0x19,
	  0xFA, 0x19, 0xF8, 0x1A, 0x38, 0x1A, 0x78, 0x1A, 0xB6, 0x2A,
	  0xF6, 0x2B, 0x34, 0x2B, 0x74, 0x3B, 0x74, 0x6B, 0xF4, 0x00);
	/* the rate the display controller is going to drive the panel at */
	W(ctx, 0xF0, 0x5A, 0x5A);
	if (ctx->mode)
		W(ctx, 0x60, 0x01);	/* 90 Hz */
	else
		W(ctx, 0x60, 0x21);	/* 60 Hz */
	W(ctx, 0xF7, 0x0B);
	W(ctx, 0xF0, 0xA5, 0xA5);

	W(ctx, 0xF0, 0x5A, 0x5A);
	W(ctx, 0xFC, 0x5A, 0x5A);
	W(ctx, 0xE1, 0x8B);
	W(ctx, 0xED, 0x00, 0x01);
	W(ctx, 0xB0, 0x00, 0x06, 0xF4);
	W(ctx, 0xF4, 0x1F);
	W(ctx, 0xF0, 0xA5, 0xA5);
	W(ctx, 0xFC, 0xA5, 0xA5);
	/* dimming */
	W(ctx, 0xF0, 0x5A, 0x5A);
	W(ctx, 0xB0, 0x00, 0x0D, 0xB2);
	W(ctx, 0xB2, 0x30);
	W(ctx, 0xB0, 0x00, 0x0C, 0xB2);
	W(ctx, 0xB2, 0x30);
	W(ctx, 0xF0, 0xA5, 0xA5);
	W(ctx, 0x53, 0x20);		/* no dimming yet, see sea_set_backlight() */
	W(ctx, 0xF7, 0x0B);
	W(ctx, 0xF0, 0x5A, 0x5A);
	W(ctx, 0xCD, 0x29, 0x00, 0x08);
	W(ctx, 0xF0, 0xA5, 0xA5);
	msleep(30);
	/* oscillator fuse update */
	W(ctx, 0xF0, 0x5A, 0x5A);
	W(ctx, 0xFC, 0x5A, 0x5A);
	W(ctx, 0xFE, 0xB0);
	W(ctx, 0xFE, 0x30);
	W(ctx, 0xF7, 0x0B);
	W(ctx, 0xFC, 0xA5, 0xA5);
	W(ctx, 0xF0, 0xA5, 0xA5);
	msleep(100);
	/* the picture comes with the first brightness, see sea_prepare() */
}

/* the picture is off and comes with the next brightness; one panel per phone */
static bool sea_blank;
/* the last brightness that was asked for */
static unsigned int sea_level;
/* when the first brightness came after the panel was switched on, in jiffies */
static unsigned long sea_lit;
/* the panel goes to a new brightness in steps */
static bool sea_dimming;
/* Android's first picture after the panel was switched on reached it */
static bool sea_picture;
/* when the panel was ready */
static ktime_t sea_ready;
/* in sea_light_work(), which asks for the brightness that was asked for last */
static struct task_struct *sea_again;

/*
 * Until Android's first picture comes, the panel gets what the display controller sends
 * without one, and decompresses that to a dark green. After the power key Android sends the
 * brightness when the picture is there. After a fingerprint it sends the brightness right
 * away, so the green was seen. So the panel lights up when both came.
 */
static void sea_light_work(struct work_struct *work)
{
	sea_picture = true;
	if (!sea_blank || !sea_level)
		return;
	WRITE_ONCE(sea_again, current);
	mtkfb_set_backlight_level(sea_level, 0, BIT(SET_BACKLIGHT_LEVEL));
	WRITE_ONCE(sea_again, NULL);
}
static DECLARE_DELAYED_WORK(sea_light, sea_light_work);

static void sea_picture_came(void)
{
	mod_delayed_work(system_highpri_wq, &sea_light, 0);
}

/*
 * The panel wakes up with a brightness of zero and Android sends one. The program that
 * shows the battery of a phone that is off does not: its picture was there after the
 * power key, but black.
 */
static bool sea_charging_only(void)
{
	struct device_node *np = of_find_node_by_path("/chosen");
	u32 tag[4] = {};	/* size, tag, mode, type */
	const char *args = NULL;
	const void *p;
	int len = 0;
	bool said;

	p = np ? of_get_property(np, "atag,boot", &len) : NULL;
	if (p && len >= sizeof(tag))
		memcpy(tag, p, sizeof(tag));	/* little endian */
	said = np && !of_property_read_string(np, "bootargs", &args) &&
	       strstr(args, "androidboot.mode=charger");
	of_node_put(np);
	/* off and charging, also when nearly empty */
	return said || tag[2] == 8 || tag[2] == 9;
}

static int sea_unprepare(struct drm_panel *panel)
{
	struct sea_panel *ctx = to_sea(panel);

	if (!ctx->prepared)
		return 0;
	mtk_drm_on_next_picture(NULL);
	cancel_delayed_work(&sea_light);
	W(ctx, 0x28);
	msleep(20);
	W(ctx, 0x10);
	msleep(150);
	gpiod_set_value_cansleep(ctx->reset, 0);
	msleep(20);
	gpiod_set_value_cansleep(ctx->vci, 0);
	ctx->error = 0;
	ctx->prepared = false;
	return 0;
}

static int sea_prepare(struct drm_panel *panel)
{
	struct sea_panel *ctx = to_sea(panel);
	/* a panel that is set up again while the screen is in use keeps its brightness */
	unsigned int level = sea_charging_only() ? 512 : sea_level;

	if (ctx->prepared)
		return 0;
	gpiod_set_value_cansleep(ctx->vddi, 1);
	gpiod_set_value_cansleep(ctx->vci, 1);
	msleep(20);
	ctx->prepared = true;
	sea_lit = 0;
	sea_dimming = false;
	sea_init_sequence(ctx);
	/*
	 * The panel is at a brightness of zero now, which is not black: until Android's
	 * first brightness came, some frames later, the picture was there in a faint dark
	 * green. So leave the picture off until then.
	 */
	sea_blank = !level;
	sea_picture = false;
	sea_ready = ktime_get();
	if (sea_blank)
		mtk_drm_on_next_picture(sea_picture_came);
	if (level) {
		const u8 cmd[] = { 0x51, level >> 8, level & 0xff };

		sea_write(ctx, cmd, ARRAY_SIZE(cmd));
		W(ctx, 0x29);			/* display on */
	}
	if (ctx->error < 0)
		sea_unprepare(panel);
	return ctx->error;
}

#define SEA_MODE(vfp)	{						\
	.clock = PCLK,							\
	.hdisplay = HACT,						\
	.hsync_start = HACT + HFP,					\
	.hsync_end = HACT + HFP + HSA,					\
	.htotal = HACT + HFP + HSA + HBP,				\
	.vdisplay = VACT,						\
	.vsync_start = VACT + (vfp),					\
	.vsync_end = VACT + (vfp) + VSA,				\
	.vtotal = VACT + (vfp) + VSA + VBP,				\
}

static const struct drm_display_mode sea_modes[] = {
	SEA_MODE(VFP_60),
	SEA_MODE(VFP_90),
};

static int sea_get_modes(struct drm_panel *panel, struct drm_connector *connector)
{
	struct drm_display_mode *mode;
	int i;

	for (i = 0; i < ARRAY_SIZE(sea_modes); i++) {
		mode = drm_mode_duplicate(connector->dev, &sea_modes[i]);
		if (!mode)
			return -ENOMEM;
		drm_mode_set_name(mode);
		mode->type = DRM_MODE_TYPE_DRIVER;
		if (!i)
			mode->type |= DRM_MODE_TYPE_PREFERRED;
		drm_mode_probed_add(connector, mode);
	}
	connector->display_info.width_mm = 67;
	connector->display_info.height_mm = 149;
	return i;
}

static const struct drm_panel_funcs sea_panel_funcs = {
	.prepare = sea_prepare,
	.unprepare = sea_unprepare,
	.get_modes = sea_get_modes,
};

#define SEA_PARAMS(reg60)	{					\
	.pll_clk = 550,							\
	.data_rate = 1100,						\
	.cust_esd_check = 1,						\
	.esd_check_enable = 0,						\
	.lcm_esd_check_table[0] = {					\
		.cmd = 0x0A, .count = 1, .para_list[0] = 0x9F,		\
	},								\
	.lcm_color_mode = MTK_DRM_COLOR_MODE_DISPLAY_P3,		\
	/*								\
	 * dfps_cmd_table carries the gamma of the rate. The vendor's way to	\
	 * send it stops the video, which flashes in lines at low brightness.	\
	 */								\
	.change_fps_in_vfp = 1,						\
	.physical_width_um = 67000,					\
	.physical_height_um = 149000,					\
	.output_mode = MTK_PANEL_DSC_SINGLE_PORT,			\
	.dsc_params = {							\
		.enable = 1,						\
		.ver = 17,						\
		.slice_mode = 1,					\
		.dsc_cfg = 34,						\
		.rct_on = 1,						\
		.bit_per_channel = 8,					\
		.dsc_line_buf_depth = 9,				\
		.bp_enable = 1,						\
		.bit_per_pixel = 128,					\
		.pic_height = VACT,					\
		.pic_width = HACT,					\
		.slice_height = 40,					\
		.slice_width = 540,					\
		.chunk_size = 540,					\
		.xmit_delay = 512,					\
		.dec_delay = 526,					\
		.scale_value = 32,					\
		.increment_interval = 989,				\
		.decrement_interval = 7,				\
		.line_bpg_offset = 12,					\
		.nfl_bpg_offset = 631,					\
		.slice_bpg_offset = 651,				\
		.initial_offset = 6144,					\
		.final_offset = 4336,					\
		.flatness_minqp = 3,					\
		.flatness_maxqp = 12,					\
		.rc_model_size = 8192,					\
		.rc_edge_factor = 6,					\
		.rc_quant_incr_limit0 = 11,				\
		.rc_quant_incr_limit1 = 11,				\
		.rc_tgt_offset_hi = 3,					\
		.rc_tgt_offset_lo = 3,					\
	},								\
	.dyn_fps = {							\
		.switch_en = 1,						\
		.vact_timing_fps = 90,					\
		.dfps_cmd_table[0] = { 0, 3, { 0xF0, 0x5A, 0x5A } },	\
		.dfps_cmd_table[1] = { 0, 2, { 0x60, reg60 } },		\
		.dfps_cmd_table[2] = { 0, 2, { 0xF7, 0x0B } },		\
	},								\
}

static struct mtk_panel_params sea_params[] = {
	SEA_PARAMS(0x21),	/* 60 Hz */
	SEA_PARAMS(0x01),	/* 90 Hz */
};

static int sea_ext_param_set(struct drm_panel *panel,
			     struct drm_connector *connector, unsigned int mode)
{
	struct mtk_panel_ext *ext = find_panel_ext(panel);

	if (mode >= ARRAY_SIZE(sea_params))
		return 1;
	ext->params = &sea_params[mode];
	to_sea(panel)->mode = mode;
	return 0;
}

static int sea_ext_param_get(struct drm_panel *panel,
			     struct drm_connector *connector,
			     struct mtk_panel_params **ext_param,
			     unsigned int mode)
{
	if (mode >= ARRAY_SIZE(sea_params))
		return 1;
	*ext_param = &sea_params[mode];
	return 0;
}

/* the rate is changed by dfps_cmd_table, nothing else to do */
static int sea_mode_switch(struct drm_panel *panel,
			   struct drm_connector *connector, unsigned int cur,
			   unsigned int dst, enum MTK_PANEL_MODE_SWITCH_STAGE stage)
{
	return 0;
}

static int sea_reset(struct drm_panel *panel, int on)
{
	gpiod_set_value_cansleep(to_sea(panel)->reset, on);
	return 0;
}

static int sea_set_backlight(void *dsi, dcs_write_gce cb, void *handle,
			     unsigned int level)
{
	char cmd[] = { 0x51, 0, 0 };
	char off[] = { 0x28 }, on[] = { 0x29 }, dim[] = { 0x53, 0x28 };

	if (!cb)
		return -1;
	/*
	 * Android sets the brightness to zero right before it switches the screen
	 * off. The panel would dim over many frames, and a picture at the lowest
	 * brightness shows as green blotches. Switch the picture off instead.
	 */
	if (READ_ONCE(sea_again) == current) {
		level = sea_level;
		if (!level || !sea_blank)
			return 0;
	}
	sea_level = min(level, 2047U);
	if (!level) {
		cb(dsi, handle, off, 1);
		sea_blank = true;
		return 0;
	}
	/*
	 * For the same reason the first brightness is taken at once: from zero in steps,
	 * the screen came on with a flash of dark green. Dimming is for what follows.
	 */
	if (!sea_lit) {
		sea_lit = jiffies ?: 1;
	} else if (!sea_dimming && time_after(jiffies, sea_lit + msecs_to_jiffies(200))) {
		cb(dsi, handle, dim, ARRAY_SIZE(dim));
		sea_dimming = true;
	}
	level = sea_level;
	cmd[1] = level >> 8;
	cmd[2] = level & 0xff;
	cb(dsi, handle, cmd, ARRAY_SIZE(cmd));
	if (sea_blank && !sea_picture) {
		/* light up anyway if there is none, as the program that asked wants to be seen */
		queue_delayed_work(system_highpri_wq, &sea_light, msecs_to_jiffies(150));
		return 0;
	}
	if (sea_blank) {
		cb(dsi, handle, on, 1);
		pr_info("sea-panel: lit %lld ms after the panel was ready\n",
			ktime_ms_delta(ktime_get(), sea_ready));
	}
	sea_blank = false;
	return 0;
}

static struct mtk_panel_funcs sea_ext_funcs = {
	.set_backlight_cmdq = sea_set_backlight,
	.ext_param_set = sea_ext_param_set,
	.ext_param_get = sea_ext_param_get,
	.mode_switch = sea_mode_switch,
	.reset = sea_reset,
};

/* The bootloader points the DSI port at the panel that is really fitted. */
static bool sea_is_current(struct device *dev)
{
	struct device_node *dsi, *ep, *remote = NULL;

	dsi = of_get_parent(dev->of_node);
	ep = dsi ? of_graph_get_next_endpoint(dsi, NULL) : NULL;
	if (ep)
		remote = of_graph_get_remote_port_parent(ep);
	of_node_put(ep);
	of_node_put(dsi);
	of_node_put(remote);
	return remote == dev->of_node;
}

static int sea_probe(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	struct sea_panel *ctx;
	int ret;

	if (!sea_is_current(dev)) {
		dev_info(dev, "not the fitted panel\n");
		return -ENODEV;
	}
	ctx = devm_drm_panel_alloc(dev, struct sea_panel, panel, &sea_panel_funcs,
				   DRM_MODE_CONNECTOR_DSI);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);
	ctx->dsi = dsi;
	mipi_dsi_set_drvdata(dsi, ctx);
	dsi->lanes = 4;
	dsi->format = MIPI_DSI_FMT_RGB888;
	dsi->mode_flags = MIPI_DSI_MODE_VIDEO | MIPI_DSI_MODE_VIDEO_BURST |
			  MIPI_DSI_MODE_LPM | MIPI_DSI_MODE_NO_EOT_PACKET |
			  MIPI_DSI_CLOCK_NON_CONTINUOUS;

	/* already on: the bootloader is showing its picture */
	ctx->reset = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(ctx->reset))
		return dev_err_probe(dev, PTR_ERR(ctx->reset), "reset gpio\n");
	ctx->vddi = devm_gpiod_get(dev, "vddi", GPIOD_OUT_HIGH);
	if (IS_ERR(ctx->vddi))
		return dev_err_probe(dev, PTR_ERR(ctx->vddi), "vddi gpio\n");
	ctx->vci = devm_gpiod_get(dev, "vci", GPIOD_OUT_HIGH);
	if (IS_ERR(ctx->vci))
		return dev_err_probe(dev, PTR_ERR(ctx->vci), "vci gpio\n");
	ctx->prepared = true;

	drm_panel_add(&ctx->panel);
	ret = mipi_dsi_attach(dsi);
	if (ret < 0) {
		drm_panel_remove(&ctx->panel);
		return ret;
	}
	ret = mtk_panel_ext_create(dev, &sea_params[0], &sea_ext_funcs,
				   &ctx->panel);
	if (ret < 0)
		return ret;
	dev_info(dev, "panel k7sr 38 0c 0b ready\n");
	return 0;
}

static void sea_remove(struct mipi_dsi_device *dsi)
{
	struct sea_panel *ctx = mipi_dsi_get_drvdata(dsi);

	mipi_dsi_detach(dsi);
	drm_panel_remove(&ctx->panel);
}

static const struct of_device_id sea_of_match[] = {
	{ .compatible = "dsi_panel_k7sr_38_0c_0b_video" },
	{}
};
MODULE_DEVICE_TABLE(of, sea_of_match);

static struct mipi_dsi_driver sea_driver = {
	.probe = sea_probe,
	.remove = sea_remove,
	.driver = {
		.name = "panel-k7sr-38-0c-0b",
		.of_match_table = sea_of_match,
	},
};
module_mipi_dsi_driver(sea_driver);

MODULE_DESCRIPTION("Redmi Note 12S k7sr 38 0c 0b AMOLED panel");
MODULE_LICENSE("GPL");
