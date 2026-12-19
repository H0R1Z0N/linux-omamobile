// SPDX-License-Identifier: GPL-2.0-only
/*
 * Tianma 5.7" 720x1440 video mode panel of the Motorola Moto G6 Play (jeter).
 *
 * Generated with linux-mdss-dsi-panel-driver-generator from Motorola's device
 * tree ("mot_tianma_570_hd_video"), after the msm89x7-mainline project's
 * generated driver.
 */

#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>

#include <video/mipi_display.h>

#include <drm/drm_mipi_dsi.h>
#include <drm/drm_modes.h>
#include <drm/drm_panel.h>
#include <drm/drm_probe_helper.h>

struct jeter_tianma {
	struct drm_panel panel;
	struct mipi_dsi_device *dsi;
	struct gpio_desc *reset_gpio;
};

static inline struct jeter_tianma *to_jeter_tianma(struct drm_panel *panel)
{
	return container_of_const(panel, struct jeter_tianma, panel);
}

static void jeter_tianma_reset(struct jeter_tianma *ctx)
{
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	usleep_range(1000, 2000);
	gpiod_set_value_cansleep(ctx->reset_gpio, 1);
	usleep_range(5000, 6000);
	gpiod_set_value_cansleep(ctx->reset_gpio, 0);
	usleep_range(10000, 11000);
}

static int jeter_tianma_on(struct jeter_tianma *ctx)
{
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x23);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x08, 0x04);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xfb, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x24);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xfb, 0x01);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x0b, 0x20);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x0c, 0x20);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x16, 0x20);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x21, 0x20);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x22, 0x20);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xff, 0x10);
	mipi_dsi_dcs_set_display_brightness_multi(&dsi_ctx, 0x00b4);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_WRITE_CONTROL_DISPLAY,
				     0x24);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, MIPI_DCS_WRITE_POWER_SAVE, 0x01);
	mipi_dsi_dcs_set_display_on_multi(&dsi_ctx);
	mipi_dsi_dcs_exit_sleep_mode_multi(&dsi_ctx);
	mipi_dsi_msleep(&dsi_ctx, 85);

	return dsi_ctx.accum_err;
}

static int jeter_tianma_off(struct jeter_tianma *ctx)
{
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };

	mipi_dsi_dcs_set_display_off_multi(&dsi_ctx);
	mipi_dsi_msleep(&dsi_ctx, 20);
	mipi_dsi_dcs_enter_sleep_mode_multi(&dsi_ctx);
	mipi_dsi_msleep(&dsi_ctx, 120);

	return dsi_ctx.accum_err;
}

static int jeter_tianma_prepare(struct drm_panel *panel)
{
	struct jeter_tianma *ctx = to_jeter_tianma(panel);
	struct device *dev = &ctx->dsi->dev;
	int ret;

	jeter_tianma_reset(ctx);

	ret = jeter_tianma_on(ctx);
	if (ret < 0) {
		dev_err(dev, "Failed to initialize panel: %d\n", ret);
		gpiod_set_value_cansleep(ctx->reset_gpio, 1);
		return ret;
	}

	return 0;
}

/* The DSI host only sends commands between video frames, so do it while the video still runs */
static int jeter_tianma_disable(struct drm_panel *panel)
{
	struct jeter_tianma *ctx = to_jeter_tianma(panel);
	int ret;

	ret = jeter_tianma_off(ctx);
	if (ret < 0)
		dev_err(&ctx->dsi->dev, "Failed to un-initialize panel: %d\n", ret);

	return 0;
}

static int jeter_tianma_unprepare(struct drm_panel *panel)
{
	struct jeter_tianma *ctx = to_jeter_tianma(panel);

	gpiod_set_value_cansleep(ctx->reset_gpio, 1);

	return 0;
}

static const struct drm_display_mode jeter_tianma_mode = {
	.clock = (720 + 312 + 20 + 24) * (1440 + 10 + 2 + 8) * 60 / 1000,
	.hdisplay = 720,
	.hsync_start = 720 + 312,
	.hsync_end = 720 + 312 + 20,
	.htotal = 720 + 312 + 20 + 24,
	.vdisplay = 1440,
	.vsync_start = 1440 + 10,
	.vsync_end = 1440 + 10 + 2,
	.vtotal = 1440 + 10 + 2 + 8,
	.width_mm = 65,
	.height_mm = 130,
	.type = DRM_MODE_TYPE_DRIVER,
};

static int jeter_tianma_get_modes(struct drm_panel *panel,
				  struct drm_connector *connector)
{
	return drm_connector_helper_get_modes_fixed(connector, &jeter_tianma_mode);
}

static const struct drm_panel_funcs jeter_tianma_panel_funcs = {
	.prepare = jeter_tianma_prepare,
	.disable = jeter_tianma_disable,
	.unprepare = jeter_tianma_unprepare,
	.get_modes = jeter_tianma_get_modes,
};

static int jeter_tianma_probe(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	struct jeter_tianma *ctx;
	int ret;

	ctx = devm_drm_panel_alloc(dev, struct jeter_tianma, panel,
				   &jeter_tianma_panel_funcs,
				   DRM_MODE_CONNECTOR_DSI);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);

	ctx->reset_gpio = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(ctx->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(ctx->reset_gpio),
				     "Failed to get reset-gpios\n");

	ctx->dsi = dsi;
	mipi_dsi_set_drvdata(dsi, ctx);

	dsi->lanes = 4;
	dsi->format = MIPI_DSI_FMT_RGB888;
	dsi->mode_flags = MIPI_DSI_MODE_VIDEO | MIPI_DSI_MODE_VIDEO_BURST |
			  MIPI_DSI_CLOCK_NON_CONTINUOUS |
			  MIPI_DSI_MODE_VIDEO_NO_HFP | MIPI_DSI_MODE_LPM;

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

static void jeter_tianma_remove(struct mipi_dsi_device *dsi)
{
	struct jeter_tianma *ctx = mipi_dsi_get_drvdata(dsi);
	int ret;

	ret = mipi_dsi_detach(dsi);
	if (ret < 0)
		dev_err(&dsi->dev, "Failed to detach from DSI host: %d\n", ret);

	drm_panel_remove(&ctx->panel);
}

static const struct of_device_id jeter_tianma_of_match[] = {
	{ .compatible = "motorola,jeter-570-tianma" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, jeter_tianma_of_match);

static struct mipi_dsi_driver jeter_tianma_driver = {
	.probe = jeter_tianma_probe,
	.remove = jeter_tianma_remove,
	.driver = {
		.name = "panel-motorola-jeter-tianma",
		.of_match_table = jeter_tianma_of_match,
	},
};
module_mipi_dsi_driver(jeter_tianma_driver);

MODULE_AUTHOR("H0R1Z0N <H0R1Z0N@users.noreply.github.com>");
MODULE_DESCRIPTION("DRM driver for the Moto G6 Play Tianma 5.7\" panel");
MODULE_LICENSE("GPL");
