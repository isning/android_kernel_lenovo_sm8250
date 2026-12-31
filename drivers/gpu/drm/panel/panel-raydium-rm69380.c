// SPDX-License-Identifier: GPL-2.0-only
/*
 * Generated with linux-mdss-dsi-panel-driver-generator from vendor device tree.
 * Copyright (c) 2024 David Wronek <david@mainlining.org>
 */

#include <linux/backlight.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/math.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/mutex.h>

static uint anti_mura_floor_dbv = 18;
module_param(anti_mura_floor_dbv, uint, 0644);
MODULE_PARM_DESC(anti_mura_floor_dbv, "Minimum hardware DBV floor to avoid Band-3 OLED cloth-grain Mura (default: 18)");

static bool perceptual_lut = false;
module_param(perceptual_lut, bool, 0644);
MODULE_PARM_DESC(perceptual_lut, "Map backlight slider via CIE perceptual gamma=2.25 curve (default: false; Android DisplayDeviceConfig handles nits spline)");
#include <linux/of.h>
#include <linux/of_device.h>
#include <linux/of_graph.h>
#include <linux/regulator/consumer.h>

#include <video/mipi_display.h>

#include <drm/drm_connector.h>
#include <drm/drm_crtc.h>
#include <drm/drm_mipi_dsi.h>
#include <drm/drm_modes.h>
#include <drm/drm_panel.h>
#include <drm/drm_probe_helper.h>

struct rm69380_panel {
	struct drm_panel panel;
	struct drm_connector *connector;
	struct mipi_dsi_device *dsi[2];
	struct regulator_bulk_data supplies[3];
	struct gpio_desc *reset_gpio;
	struct gpio_desc *enable_gpio;
	struct mutex lock;
	bool prepared;
	/* Last brightness written; see rm69380_bl_get_brightness(). */
	u16 brightness;
	unsigned int vrefresh;
};

#define RM69380_NORMAL_MAX_BRIGHTNESS	2047U
#define RM69380_HBM_MAX_BRIGHTNESS	4095U

static u16 rm69380_calc_hw_dbv(u16 brightness)
{
	u16 hw_dbv = brightness;

	if (brightness > 0) {
		u32 floor_v = clamp_t(u32, anti_mura_floor_dbv, 1U,
				      RM69380_NORMAL_MAX_BRIGHTNESS);
		if (perceptual_lut && brightness < RM69380_NORMAL_MAX_BRIGHTNESS) {
			u32 q24 = ((u32)brightness << 24) /
				  RM69380_NORMAL_MAX_BRIGHTNESS;
			u32 r1 = int_sqrt(q24);
			u32 r2 = int_sqrt(r1 << 12);
			u64 num = (u64)brightness * (u64)brightness * (u64)r2 *
				  (u64)(RM69380_NORMAL_MAX_BRIGHTNESS - floor_v);
			u64 den = (u64)RM69380_NORMAL_MAX_BRIGHTNESS *
				  (u64)RM69380_NORMAL_MAX_BRIGHTNESS * 4096ULL;
			hw_dbv = (u16)clamp_t(u32,
					      floor_v + (u32)DIV64_U64_ROUND_CLOSEST(num, den),
					      floor_v, RM69380_NORMAL_MAX_BRIGHTNESS);
		} else {
			hw_dbv = (u16)clamp_t(u32, brightness, floor_v,
					      RM69380_HBM_MAX_BRIGHTNESS);
		}
	}

	return hw_dbv;
}

static bool rm69380_is_active_mode_switch(struct rm69380_panel *ctx)
{
	struct drm_connector_state *conn_state;
	struct drm_crtc_state *crtc_state;

	if (!ctx->connector || !ctx->connector->state)
		return false;

	conn_state = ctx->connector->state;
	if (!conn_state->crtc || !conn_state->crtc->state)
		return false;

	crtc_state = conn_state->crtc->state;
	return crtc_state->enable && crtc_state->active;
}

static unsigned int rm69380_get_target_vrefresh(struct rm69380_panel *ctx)
{
	if (ctx->connector && ctx->connector->state &&
	    ctx->connector->state->crtc && ctx->connector->state->crtc->state) {
		const struct drm_display_mode *m =
			&ctx->connector->state->crtc->state->adjusted_mode;
		unsigned int fps = drm_mode_vrefresh(m);

		if (fps > 0)
			return fps;
	}

	return ctx->vrefresh ? ctx->vrefresh : 90;
}

static inline
struct rm69380_panel *to_rm69380_panel(struct drm_panel *panel)
{
	return container_of(panel, struct rm69380_panel, panel);
}

static void rm69380_reset(struct rm69380_panel *ctx)
{
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	usleep_range(15000, 16000);
	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	usleep_range(10000, 11000);
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	msleep(50);
}

/* Send a DCS command across both links on dual-DSI panels. */
#define rm69380_dual_write_seq(ctx0, ctx1, cmd, seq...)			\
	do {								\
		mipi_dsi_dcs_write_seq_multi(ctx0, cmd, seq);		\
		if (ctx1)						\
			mipi_dsi_dcs_write_seq_multi(ctx1, cmd, seq);	\
	} while (0)

#define rm69380_dual_tear_on(ctx0, ctx1, mode)				\
	do {								\
		mipi_dsi_dcs_set_tear_on_multi(ctx0, mode);		\
		if (ctx1)						\
			mipi_dsi_dcs_set_tear_on_multi(ctx1, mode);	\
	} while (0)

#define rm69380_dual_exit_sleep(ctx0, ctx1)				\
	do {								\
		mipi_dsi_dcs_exit_sleep_mode_multi(ctx0);		\
		if (ctx1)						\
			mipi_dsi_dcs_exit_sleep_mode_multi(ctx1);	\
	} while (0)

#define rm69380_dual_display_on(ctx0, ctx1)				\
	do {								\
		mipi_dsi_dcs_set_display_on_multi(ctx0);		\
		if (ctx1)						\
			mipi_dsi_dcs_set_display_on_multi(ctx1);	\
	} while (0)

static int rm69380_on(struct rm69380_panel *ctx)
{
	struct mipi_dsi_device *dsi = ctx->dsi[0];
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = dsi };
	/* second link; NULL when the panel is driven single-DSI */
	struct mipi_dsi_multi_context dsi1_ctx = { .dsi = ctx->dsi[1] };
	struct mipi_dsi_multi_context *c1 = ctx->dsi[1] ? &dsi1_ctx : NULL;

	dsi->mode_flags |= MIPI_DSI_MODE_LPM;
	if (ctx->dsi[1])
		ctx->dsi[1]->mode_flags |= MIPI_DSI_MODE_LPM;

	rm69380_dual_write_seq(&dsi_ctx, c1, 0xfe, 0xd4);
	rm69380_dual_write_seq(&dsi_ctx, c1, 0x00, 0x80);
	rm69380_dual_write_seq(&dsi_ctx, c1, 0xfe, 0xd0);
	rm69380_dual_write_seq(&dsi_ctx, c1, 0x48, 0x00);

	/*
	 * In qcom,sync-dual-dsi mode, DSI_0-only writes do not trigger a
	 * transfer; queue Page 0x26 and Page 0x40 settings on both links.
	 */
	rm69380_dual_write_seq(&dsi_ctx, c1, 0xfe, 0x26);
	rm69380_dual_write_seq(&dsi_ctx, c1, 0x75, 0x3f);
	rm69380_dual_write_seq(&dsi_ctx, c1, 0x1d, 0x1a);

	/*
	 * Program DDIC internal refresh rate and TE frequency on Page 0x40
	 * (vendor dtbo timing@0 90Hz: 0xbd = 0x01; timing@1 60Hz: 0xbd = 0x05).
	 */
	{
		unsigned int target_fps = rm69380_get_target_vrefresh(ctx);
		u16 init_dbv = ctx->brightness ?
			       rm69380_calc_hw_dbv(ctx->brightness) : 0;
		u8 dbv_buf[3] = {
			MIPI_DCS_SET_DISPLAY_BRIGHTNESS,
			(u8)(init_dbv >> 8),
			(u8)(init_dbv & 0xff),
		};

		rm69380_dual_write_seq(&dsi_ctx, c1, 0xfe, 0x40);
		if (target_fps <= 60)
			rm69380_dual_write_seq(&dsi_ctx, c1, 0xbd, 0x05);
		else
			rm69380_dual_write_seq(&dsi_ctx, c1, 0xbd, 0x01);

		rm69380_dual_write_seq(&dsi_ctx, c1, 0xfe, 0x00);
		rm69380_dual_write_seq(&dsi_ctx, c1, MIPI_DCS_WRITE_CONTROL_DISPLAY,
				       0x28);
		rm69380_dual_write_seq(&dsi_ctx, c1, 0xc2, 0x08);

		rm69380_dual_tear_on(&dsi_ctx, c1, MIPI_DSI_DCS_TEAR_MODE_VBLANK);

		mipi_dsi_dcs_write_buffer_multi(&dsi_ctx, dbv_buf, sizeof(dbv_buf));
		if (c1)
			mipi_dsi_dcs_write_buffer_multi(c1, dbv_buf, sizeof(dbv_buf));

		rm69380_dual_exit_sleep(&dsi_ctx, c1);
		/* RM69380 3.8.2.4: wait 120ms for dual-DDIC OTP/SPI-Flash Demura LUT settle */
		if (!dsi_ctx.accum_err && (!c1 || !dsi1_ctx.accum_err))
			msleep(120);

		rm69380_dual_display_on(&dsi_ctx, c1);
		if (!dsi_ctx.accum_err && (!c1 || !dsi1_ctx.accum_err))
			msleep(36);

		if (!dsi_ctx.accum_err && (!c1 || !dsi1_ctx.accum_err))
			ctx->vrefresh = (target_fps <= 60) ? 60 : 90;
	}

	return dsi_ctx.accum_err ? dsi_ctx.accum_err : (c1 ? dsi1_ctx.accum_err : 0);
}

static void rm69380_off(struct rm69380_panel *ctx)
{
	struct mipi_dsi_device *dsi = ctx->dsi[0];
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = dsi };
	struct mipi_dsi_multi_context dsi1_ctx = { .dsi = ctx->dsi[1] };
	struct mipi_dsi_multi_context *c1 = ctx->dsi[1] ? &dsi1_ctx : NULL;

	dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;
	if (ctx->dsi[1])
		ctx->dsi[1]->mode_flags &= ~MIPI_DSI_MODE_LPM;

	/* both links must be taken down, mirroring rm69380_on() */
	mipi_dsi_dcs_set_display_off_multi(&dsi_ctx);
	if (c1)
		mipi_dsi_dcs_set_display_off_multi(c1);
	if (!dsi_ctx.accum_err && (!c1 || !dsi1_ctx.accum_err))
		msleep(35);

	mipi_dsi_dcs_enter_sleep_mode_multi(&dsi_ctx);
	if (c1)
		mipi_dsi_dcs_enter_sleep_mode_multi(c1);
	if (!dsi_ctx.accum_err && (!c1 || !dsi1_ctx.accum_err))
		msleep(20);
}

static int rm69380_prepare(struct drm_panel *panel)
{
	struct rm69380_panel *ctx = to_rm69380_panel(panel);
	int ret;

	mutex_lock(&ctx->lock);
	if (ctx->prepared) {
		mutex_unlock(&ctx->lock);
		return 0;
	}

	ret = regulator_bulk_enable(ARRAY_SIZE(ctx->supplies), ctx->supplies);
	if (ret < 0) {
		mutex_unlock(&ctx->lock);
		dev_err(&ctx->dsi[0]->dev,
			"failed to enable regulators: %d\n", ret);
		return ret;
	}

	if (ctx->enable_gpio) {
		ret = gpiod_direction_output(ctx->enable_gpio, 1);
		if (ret < 0) {
			regulator_bulk_disable(ARRAY_SIZE(ctx->supplies),
					       ctx->supplies);
			mutex_unlock(&ctx->lock);
			return ret;
		}
	}

	for (int attempt = 0; attempt < 3; attempt++) {
		rm69380_reset(ctx);
		ret = rm69380_on(ctx);
		if (ret == 0)
			break;
		dev_warn(&ctx->dsi[0]->dev,
			 "panel init attempt %d failed (%d), retrying\n",
			 attempt + 1, ret);
		msleep(20);
	}
	if (ret < 0) {
		gpiod_set_value_cansleep(ctx->reset_gpio, 1);
		gpiod_set_value_cansleep(ctx->enable_gpio, 0);
		regulator_bulk_disable(ARRAY_SIZE(ctx->supplies), ctx->supplies);
	} else {
		ctx->prepared = true;
	}
	mutex_unlock(&ctx->lock);

	return ret;
}

static int rm69380_unprepare(struct drm_panel *panel)
{
	struct rm69380_panel *ctx = to_rm69380_panel(panel);

	mutex_lock(&ctx->lock);
	if (!ctx->prepared) {
		mutex_unlock(&ctx->lock);
		return 0;
	}

	/*
	 * Keep the command-mode panel powered and self-refreshing from GRAM
	 * across runtime refresh-rate modesets; rm69380_enable() switches the
	 * DDIC timing page in HS mode once the DSI link re-enables.
	 */
	if (rm69380_is_active_mode_switch(ctx)) {
		mutex_unlock(&ctx->lock);
		return 0;
	}

	ctx->prepared = false;

	rm69380_off(ctx);

	gpiod_set_value_cansleep(ctx->enable_gpio, 0);
	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	regulator_bulk_disable(ARRAY_SIZE(ctx->supplies), ctx->supplies);
	mutex_unlock(&ctx->lock);

	return 0;
}

/*
 * Express horizontal porches for the full 2560x1600 surface so bonded-DSI
 * halving reproduces the per-link 1362 htotal (200.05 MHz pclk at 90 Hz).
 */
static int rm69380_enable(struct drm_panel *panel)
{
	struct rm69380_panel *ctx = to_rm69380_panel(panel);
	unsigned int target_fps = rm69380_get_target_vrefresh(ctx);
	unsigned int norm_fps = (target_fps <= 60) ? 60 : 90;

	mutex_lock(&ctx->lock);
	if (ctx->prepared && ctx->vrefresh != norm_fps) {
		struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi[0] };
		struct mipi_dsi_multi_context dsi1_ctx = { .dsi = ctx->dsi[1] };
		struct mipi_dsi_multi_context *c1 = ctx->dsi[1] ? &dsi1_ctx : NULL;
		unsigned long flags0 = ctx->dsi[0]->mode_flags;
		unsigned long flags1 = ctx->dsi[1] ? ctx->dsi[1]->mode_flags : 0;

		/* Vendor qcom,mdss-dsi-timing-switch-command runs in dsi_hs_mode */
		ctx->dsi[0]->mode_flags &= ~MIPI_DSI_MODE_LPM;
		if (ctx->dsi[1])
			ctx->dsi[1]->mode_flags &= ~MIPI_DSI_MODE_LPM;

		rm69380_dual_write_seq(&dsi_ctx, c1, 0xfe, 0x40);
		if (norm_fps == 60)
			rm69380_dual_write_seq(&dsi_ctx, c1, 0xbd, 0x05);
		else
			rm69380_dual_write_seq(&dsi_ctx, c1, 0xbd, 0x01);
		rm69380_dual_write_seq(&dsi_ctx, c1, 0xfe, 0x00);

		ctx->dsi[0]->mode_flags = flags0;
		if (ctx->dsi[1])
			ctx->dsi[1]->mode_flags = flags1;

		if (!dsi_ctx.accum_err && (!c1 || !dsi1_ctx.accum_err))
			ctx->vrefresh = norm_fps;
	}
	mutex_unlock(&ctx->lock);

	return 0;
}

static const struct drm_display_mode rm69380_modes[] = {
	{
		.clock = (2560 + 64 + 24 + 76) * (1600 + 20 + 4 + 8) * 90 / 1000,
		.hdisplay = 2560,
		.hsync_start = 2560 + 64,
		.hsync_end = 2560 + 64 + 24,
		.htotal = 2560 + 64 + 24 + 76,
		.vdisplay = 1600,
		.vsync_start = 1600 + 20,
		.vsync_end = 1600 + 20 + 4,
		.vtotal = 1600 + 20 + 4 + 8,
		.width_mm = 248,
		.height_mm = 155,
		.type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED,
	},
	{
		.clock = (2560 + 64 + 24 + 76) * (1600 + 20 + 4 + 8) * 60 / 1000,
		.hdisplay = 2560,
		.hsync_start = 2560 + 64,
		.hsync_end = 2560 + 64 + 24,
		.htotal = 2560 + 64 + 24 + 76,
		.vdisplay = 1600,
		.vsync_start = 1600 + 20,
		.vsync_end = 1600 + 20 + 4,
		.vtotal = 1600 + 20 + 4 + 8,
		.width_mm = 248,
		.height_mm = 155,
		.type = DRM_MODE_TYPE_DRIVER,
	},
};

static int rm69380_get_modes(struct drm_panel *panel,
			     struct drm_connector *connector)
{
	struct rm69380_panel *ctx = to_rm69380_panel(panel);
	struct drm_display_mode *mode;
	int i, count = 0;

	ctx->connector = connector;

	for (i = 0; i < ARRAY_SIZE(rm69380_modes); i++) {
		mode = drm_mode_duplicate(connector->dev, &rm69380_modes[i]);
		if (!mode)
			continue;
		drm_mode_set_name(mode);
		drm_mode_probed_add(connector, mode);
		count++;
	}

	connector->display_info.width_mm = rm69380_modes[0].width_mm;
	connector->display_info.height_mm = rm69380_modes[0].height_mm;

	return count;
}

static const struct drm_panel_funcs rm69380_panel_funcs = {
	.prepare = rm69380_prepare,
	.enable = rm69380_enable,
	.unprepare = rm69380_unprepare,
	.get_modes = rm69380_get_modes,
};

static int rm69380_bl_update_status(struct backlight_device *bl)
{
	struct mipi_dsi_device *dsi = bl_get_data(bl);
	struct rm69380_panel *ctx = mipi_dsi_get_drvdata(dsi);
	u16 brightness, hw_dbv;
	unsigned long mode_flags[2];
	int i, ret = 0;

	if (!ctx)
		return -ENODEV;

	mutex_lock(&ctx->lock);
	brightness = clamp_t(u16, bl->props.brightness, 0,
			     RM69380_HBM_MAX_BRIGHTNESS);
	ctx->brightness = brightness;

	if (!ctx->prepared) {
		mutex_unlock(&ctx->lock);
		return 0;
	}

	hw_dbv = (backlight_is_blank(bl) || brightness == 0) ? 0 :
		 rm69380_calc_hw_dbv(brightness);

	/*
	 * In MSM bonded sync mode a command on DSI_0 returns success without
	 * transmitting. DSI_1 triggers the same payload on both controllers,
	 * so brightness must follow the dual-link initialization sequence.
	 */
	for (i = 0; i < ARRAY_SIZE(ctx->dsi); i++) {
		if (!ctx->dsi[i])
			continue;
		mode_flags[i] = ctx->dsi[i]->mode_flags;
		ctx->dsi[i]->mode_flags &= ~MIPI_DSI_MODE_LPM;
	}

	for (i = 0; i < ARRAY_SIZE(ctx->dsi); i++) {
		if (!ctx->dsi[i])
			continue;
		ret = mipi_dsi_dcs_set_display_brightness_large(ctx->dsi[i],
								hw_dbv);
		if (ret < 0)
			break;
	}

	/* Restore each link's previous transfer mode, including on failure. */
	for (i = 0; i < ARRAY_SIZE(ctx->dsi); i++)
		if (ctx->dsi[i])
			ctx->dsi[i]->mode_flags = mode_flags[i];
	mutex_unlock(&ctx->lock);

	return ret;
}

static int rm69380_bl_get_brightness(struct backlight_device *bl)
{
	struct mipi_dsi_device *dsi = bl_get_data(bl);
	struct rm69380_panel *ctx = mipi_dsi_get_drvdata(dsi);

	/* DCS 0x52 readback is unsupported on this panel; return cached brightness. */
	if (ctx)
		return ctx->brightness;

	return 0;
}

static const struct backlight_ops rm69380_bl_ops = {
	.update_status = rm69380_bl_update_status,
	.get_brightness = rm69380_bl_get_brightness,
};

static struct backlight_device *
rm69380_create_backlight(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	const struct backlight_properties props = {
		.type = BACKLIGHT_RAW,
		.brightness = 1400,
		.max_brightness = RM69380_HBM_MAX_BRIGHTNESS,
	};

	return devm_backlight_device_register(dev, dev_name(dev), dev, dsi,
					      &rm69380_bl_ops, &props);
}

static int rm69380_probe(struct mipi_dsi_device *dsi)
{
	struct mipi_dsi_host *dsi_sec_host;
	struct rm69380_panel *ctx;
	struct device *dev = &dsi->dev;
	struct device_node *dsi_sec;
	int ret, i;

	ctx = devm_drm_panel_alloc(dev, struct rm69380_panel, panel,
				   &rm69380_panel_funcs,
				   DRM_MODE_CONNECTOR_DSI);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);

	mutex_init(&ctx->lock);

	ctx->supplies[0].supply = "vddio";
	ctx->supplies[1].supply = "vdd";
	ctx->supplies[2].supply = "avdd";
	ret = devm_regulator_bulk_get(dev, ARRAY_SIZE(ctx->supplies),
				      ctx->supplies);
	if (ret < 0)
		return dev_err_probe(dev, ret, "Failed to get regulators\n");

	ctx->reset_gpio = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(ctx->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(ctx->reset_gpio),
				     "Failed to get reset-gpios\n");

	ctx->enable_gpio = devm_gpiod_get_optional(dev, "enable", GPIOD_ASIS);
	if (IS_ERR(ctx->enable_gpio))
		return dev_err_probe(dev, PTR_ERR(ctx->enable_gpio),
				     "Failed to get enable-gpios\n");

	dsi_sec = of_graph_get_remote_node(dsi->dev.of_node, 1, -1);

	if (dsi_sec) {
		const struct mipi_dsi_device_info info = { "RM69380 DSI1", 0,
							   dsi_sec };

		dsi_sec_host = of_find_mipi_dsi_host_by_node(dsi_sec);
		of_node_put(dsi_sec);
		if (!dsi_sec_host)
			return dev_err_probe(dev, -EPROBE_DEFER,
					     "Cannot get secondary DSI host\n");

		ctx->dsi[1] =
			devm_mipi_dsi_device_register_full(dev, dsi_sec_host, &info);
		if (IS_ERR(ctx->dsi[1]))
			return dev_err_probe(dev, PTR_ERR(ctx->dsi[1]),
					     "Cannot get secondary DSI node\n");

		mipi_dsi_set_drvdata(ctx->dsi[1], ctx);
	}

	ctx->dsi[0] = dsi;
	mipi_dsi_set_drvdata(dsi, ctx);

	ctx->panel.prepare_prev_first = true;
	ctx->brightness = 1400;
	ctx->vrefresh = 90;

	ctx->panel.backlight = rm69380_create_backlight(dsi);
	if (IS_ERR(ctx->panel.backlight))
		return dev_err_probe(dev, PTR_ERR(ctx->panel.backlight),
				     "Failed to create backlight\n");

	drm_panel_add(&ctx->panel);

	for (i = 0; i < ARRAY_SIZE(ctx->dsi); i++) {
		if (!ctx->dsi[i])
			continue;

		dev_dbg(&ctx->dsi[i]->dev, "Binding DSI %d\n", i);

		ctx->dsi[i]->lanes = 4;
		ctx->dsi[i]->format = MIPI_DSI_FMT_RGB888;
		/*
		 * Omit MIPI_DSI_MODE_VIDEO to select command-mode burst transfer
		 * paced by the panel TE signal on mdp_vsync.
		 */
		ctx->dsi[i]->mode_flags = MIPI_DSI_MODE_VIDEO_BURST |
					  MIPI_DSI_CLOCK_NON_CONTINUOUS;

		ret = devm_mipi_dsi_attach(dev, ctx->dsi[i]);
		if (ret < 0) {
			drm_panel_remove(&ctx->panel);
			return dev_err_probe(dev, ret,
					     "Failed to attach to DSI%d\n", i);
		}
	}

	return 0;
}

static void rm69380_remove(struct mipi_dsi_device *dsi)
{
	struct rm69380_panel *ctx = mipi_dsi_get_drvdata(dsi);

	drm_panel_remove(&ctx->panel);
}

static const struct of_device_id rm69380_of_match[] = {
	{ .compatible = "lenovo,j716f-edo-rm69380" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, rm69380_of_match);

static struct mipi_dsi_driver rm69380_panel_driver = {
	.probe = rm69380_probe,
	.remove = rm69380_remove,
	.driver = {
		.name = "panel-raydium-rm69380",
		.of_match_table = rm69380_of_match,
	},
};
module_mipi_dsi_driver(rm69380_panel_driver);

MODULE_AUTHOR("David Wronek <david@mainlining.org");
MODULE_DESCRIPTION("DRM driver for Raydium RM69380-equipped DSI panels");
MODULE_LICENSE("GPL");
