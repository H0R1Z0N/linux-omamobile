// SPDX-License-Identifier: GPL-2.0-only
/*
 * CTC PJ055IC 1080x1920 video mode panel of the Asus ZenFone 3 Laser (z01bd).
 *
 * Generated with linux-mdss-dsi-panel-driver-generator from vendor device tree:
 *   Copyright (c) 2013, The Linux Foundation. All rights reserved.
 */

#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/regulator/consumer.h>

#include <video/mipi_display.h>

#include <drm/drm_mipi_dsi.h>
#include <drm/drm_modes.h>
#include <drm/drm_panel.h>
#include <drm/drm_probe_helper.h>

struct pj055ic {
	struct drm_panel panel;
	struct mipi_dsi_device *dsi;
	struct gpio_desc *reset_gpio;
	struct regulator_bulk_data supplies[2];
};

static inline struct pj055ic *to_pj055ic(struct drm_panel *panel)
{
	return container_of_const(panel, struct pj055ic, panel);
}

static void pj055ic_reset(struct pj055ic *ctx)
{
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	usleep_range(5000, 6000);
	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	usleep_range(1000, 2000);
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	usleep_range(5000, 6000);
}

static int pj055ic_on(struct pj055ic *ctx)
{
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x78, 0x07, 0x05);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x03, 0xee);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x04, 0x16);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x05, 0x11);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x00, 0xfb);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x01, 0x3f);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x02, 0x54);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x08, 0x30);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x10, 0x3e);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x12, 0x3d);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x13, 0x3c);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x14, 0x39);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x16, 0x38);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x1c, 0xfe);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x1d, 0x3d);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x1e, 0xfc);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x1f, 0x3a);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x20, 0x3a);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x21, 0xb4);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x22, 0xf0);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x23, 0xee);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x24, 0xfe);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x25, 0x3e);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_SET_GAMMA_CURVE, 0xfd);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x06, 0x20);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x07, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x00, 0x00, 0x00);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_WRITE_CONTROL_DISPLAY,
				     0x24);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x68, 0x04, 0x01);
	/*
	 * Full scale, sent before the video stream starts. The backlight LEDs
	 * are dimmed by their own driver instead: writing the brightness
	 * register in video mode corrupts the picture on this panel.
	 */
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_SET_DISPLAY_BRIGHTNESS,
				     0x0f, 0xff);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_SET_CABC_MIN_BRIGHTNESS,
				     0x00, 0x21);
	mipi_dsi_generic_write_seq_multi(&dsi_ctx, 0x11, 0x00);
	mipi_dsi_msleep(&dsi_ctx, 120);
	mipi_dsi_generic_write_seq_multi(&dsi_ctx, 0x29, 0x00);
	mipi_dsi_msleep(&dsi_ctx, 20);

	return dsi_ctx.accum_err;
}

static int pj055ic_off(struct pj055ic *ctx)
{
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };

	mipi_dsi_dcs_set_display_off_multi(&dsi_ctx);
	mipi_dsi_usleep_range(&dsi_ctx, 10000, 11000);
	mipi_dsi_dcs_enter_sleep_mode_multi(&dsi_ctx);
	mipi_dsi_msleep(&dsi_ctx, 120);

	return dsi_ctx.accum_err;
}

static int pj055ic_prepare(struct drm_panel *panel)
{
	struct pj055ic *ctx = to_pj055ic(panel);
	struct device *dev = &ctx->dsi->dev;
	int ret;

	ret = regulator_bulk_enable(ARRAY_SIZE(ctx->supplies), ctx->supplies);
	if (ret < 0) {
		dev_err(dev, "Failed to enable regulators: %d\n", ret);
		return ret;
	}

	pj055ic_reset(ctx);

	ret = pj055ic_on(ctx);
	if (ret < 0) {
		dev_err(dev, "Failed to initialize panel: %d\n", ret);
		gpiod_set_value_cansleep(ctx->reset_gpio, 1);
		regulator_bulk_disable(ARRAY_SIZE(ctx->supplies), ctx->supplies);
		return ret;
	}

	return 0;
}

/* The DSI host can't send commands any more once the video stream has stopped */
static int pj055ic_disable(struct drm_panel *panel)
{
	struct pj055ic *ctx = to_pj055ic(panel);
	struct device *dev = &ctx->dsi->dev;
	int ret;

	ret = pj055ic_off(ctx);
	if (ret < 0)
		dev_err(dev, "Failed to un-initialize panel: %d\n", ret);

	return 0;
}

static int pj055ic_unprepare(struct drm_panel *panel)
{
	struct pj055ic *ctx = to_pj055ic(panel);

	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	regulator_bulk_disable(ARRAY_SIZE(ctx->supplies), ctx->supplies);

	return 0;
}

static const struct drm_display_mode pj055ic_mode = {
	.clock = (1080 + 120 + 6 + 80) * (1920 + 8 + 6 + 8) * 60 / 1000,
	.hdisplay = 1080,
	.hsync_start = 1080 + 120,
	.hsync_end = 1080 + 120 + 6,
	.htotal = 1080 + 120 + 6 + 80,
	.vdisplay = 1920,
	.vsync_start = 1920 + 8,
	.vsync_end = 1920 + 8 + 6,
	.vtotal = 1920 + 8 + 6 + 8,
	.width_mm = 68,
	.height_mm = 121,
	.type = DRM_MODE_TYPE_DRIVER,
};

static int pj055ic_get_modes(struct drm_panel *panel,
			     struct drm_connector *connector)
{
	return drm_connector_helper_get_modes_fixed(connector, &pj055ic_mode);
}

static const struct drm_panel_funcs pj055ic_panel_funcs = {
	.prepare = pj055ic_prepare,
	.disable = pj055ic_disable,
	.unprepare = pj055ic_unprepare,
	.get_modes = pj055ic_get_modes,
};

static int pj055ic_probe(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	struct pj055ic *ctx;
	int ret;

	ctx = devm_drm_panel_alloc(dev, struct pj055ic, panel,
				   &pj055ic_panel_funcs,
				   DRM_MODE_CONNECTOR_DSI);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);

	ctx->supplies[0].supply = "vdd";
	ctx->supplies[1].supply = "vddio";
	ret = devm_regulator_bulk_get(dev, ARRAY_SIZE(ctx->supplies), ctx->supplies);
	if (ret < 0)
		return dev_err_probe(dev, ret, "Failed to get regulators\n");

	ctx->reset_gpio = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(ctx->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(ctx->reset_gpio),
				     "Failed to get reset-gpios\n");

	ctx->dsi = dsi;
	mipi_dsi_set_drvdata(dsi, ctx);

	dsi->lanes = 4;
	dsi->format = MIPI_DSI_FMT_RGB888;
	dsi->mode_flags = MIPI_DSI_MODE_VIDEO | MIPI_DSI_MODE_VIDEO_BURST |
			  MIPI_DSI_MODE_VIDEO_HSE | MIPI_DSI_MODE_NO_EOT_PACKET |
			  MIPI_DSI_CLOCK_NON_CONTINUOUS | MIPI_DSI_MODE_LPM;

	ctx->panel.prepare_prev_first = true;

	ret = drm_panel_of_backlight(&ctx->panel);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to get backlight\n");

	drm_panel_add(&ctx->panel);

	ret = mipi_dsi_attach(dsi);
	if (ret < 0) {
		drm_panel_remove(&ctx->panel);
		return dev_err_probe(dev, ret, "Failed to attach to DSI host\n");
	}

	return 0;
}

static void pj055ic_remove(struct mipi_dsi_device *dsi)
{
	struct pj055ic *ctx = mipi_dsi_get_drvdata(dsi);
	int ret;

	ret = mipi_dsi_detach(dsi);
	if (ret < 0)
		dev_err(&dsi->dev, "Failed to detach from DSI host: %d\n", ret);

	drm_panel_remove(&ctx->panel);
}

static const struct of_device_id pj055ic_of_match[] = {
	{ .compatible = "asus,z01bd-pj055ic" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, pj055ic_of_match);

static struct mipi_dsi_driver pj055ic_driver = {
	.probe = pj055ic_probe,
	.remove = pj055ic_remove,
	.driver = {
		.name = "panel-asus-z01bd-pj055ic",
		.of_match_table = pj055ic_of_match,
	},
};
module_mipi_dsi_driver(pj055ic_driver);

MODULE_DESCRIPTION("DRM driver for CTC PJ055IC 1080p video mode DSI panel");
MODULE_LICENSE("GPL");
