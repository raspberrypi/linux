// SPDX-License-Identifier: GPL-2.0
/*
 * Freenove FNK0118C 7" 1024x600 MIPI-DSI panel (EK79007)
 */

#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/regulator/consumer.h>

#include <drm/drm_connector.h>
#include <drm/drm_mipi_dsi.h>
#include <drm/drm_modes.h>
#include <drm/drm_panel.h>

struct freenove_panel {
	struct drm_panel base;
	struct mipi_dsi_device *dsi;
	struct regulator *vdd;
	struct regulator *avdd;
	struct gpio_desc *reset;
	enum drm_panel_orientation orientation;
};

static inline struct freenove_panel *to_freenove_panel(struct drm_panel *panel)
{
	return container_of(panel, struct freenove_panel, base);
}

static const struct drm_display_mode freenove_panel_mode = {
	.clock = 51700,

	.hdisplay = 1024,
	.hsync_start = 1024 + 160,
	.hsync_end = 1024 + 160 + 10,
	.htotal = 1024 + 160 + 10 + 160,

	.vdisplay = 600,
	.vsync_start = 600 + 12,
	.vsync_end = 600 + 12 + 1,
	.vtotal = 600 + 12 + 1 + 23,
};

static int freenove_panel_init(struct freenove_panel *ctx)
{
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };

	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x80, 0x8b);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x81, 0x78);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x82, 0x84);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x83, 0x88);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x84, 0xa8);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x85, 0xe3);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x86, 0x88);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0x87, 0x5a);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb0, 0x80);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb1, 0x30);
	mipi_dsi_dcs_write_seq_multi(&dsi_ctx, 0xb2, 0x50);

	mipi_dsi_dcs_exit_sleep_mode_multi(&dsi_ctx);
	mipi_dsi_usleep_range(&dsi_ctx, 5000, 6000);

	return dsi_ctx.accum_err;
}

static int freenove_panel_prepare(struct drm_panel *panel)
{
	struct freenove_panel *ctx = to_freenove_panel(panel);
	int ret;

	ret = regulator_enable(ctx->vdd);
	if (ret)
		return ret;

	ret = regulator_enable(ctx->avdd);
	if (ret)
		goto err_disable_vdd;

	gpiod_set_value_cansleep(ctx->reset, 1);
	msleep(60);
	gpiod_set_value_cansleep(ctx->reset, 0);
	msleep(60);

	ret = freenove_panel_init(ctx);
	if (ret)
		goto err_disable_avdd;

	return 0;

err_disable_avdd:
	gpiod_set_value_cansleep(ctx->reset, 1);
	regulator_disable(ctx->avdd);
err_disable_vdd:
	regulator_disable(ctx->vdd);
	return ret;
}

static int freenove_panel_unprepare(struct drm_panel *panel)
{
	struct freenove_panel *ctx = to_freenove_panel(panel);
	struct mipi_dsi_multi_context dsi_ctx = { .dsi = ctx->dsi };

	mipi_dsi_dcs_enter_sleep_mode_multi(&dsi_ctx);
	msleep(120);

	gpiod_set_value_cansleep(ctx->reset, 1);
	msleep(20);

	regulator_disable(ctx->avdd);
	msleep(20);

	regulator_disable(ctx->vdd);

	return 0;
}

static int freenove_panel_get_modes(struct drm_panel *panel,
				    struct drm_connector *connector)
{
	struct freenove_panel *ctx = to_freenove_panel(panel);
	struct drm_display_mode *mode;

	mode = drm_mode_duplicate(connector->dev, &freenove_panel_mode);
	if (!mode)
		return -ENOMEM;

	mode->type |= DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED;
	drm_mode_set_name(mode);
	drm_mode_probed_add(connector, mode);

	connector->display_info.width_mm = 154;
	connector->display_info.height_mm = 86;

	drm_connector_set_panel_orientation(connector, ctx->orientation);

	return 1;
}

static enum drm_panel_orientation
freenove_panel_get_orientation(struct drm_panel *panel)
{
	struct freenove_panel *ctx = to_freenove_panel(panel);

	return ctx->orientation;
}

static const struct drm_panel_funcs freenove_panel_funcs = {
	.prepare = freenove_panel_prepare,
	.unprepare = freenove_panel_unprepare,
	.get_modes = freenove_panel_get_modes,
	.get_orientation = freenove_panel_get_orientation,
};

static int freenove_panel_probe(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	struct freenove_panel *ctx;
	int ret;

	ctx = devm_drm_panel_alloc(dev, struct freenove_panel, base,
				   &freenove_panel_funcs,
				   DRM_MODE_CONNECTOR_DSI);
	if (IS_ERR(ctx))
		return PTR_ERR(ctx);

	mipi_dsi_set_drvdata(dsi, ctx);
	ctx->dsi = dsi;

	ctx->vdd = devm_regulator_get(dev, "vdd");
	if (IS_ERR(ctx->vdd))
		return dev_err_probe(dev, PTR_ERR(ctx->vdd),
				     "failed to get vdd regulator\n");

	ctx->avdd = devm_regulator_get(dev, "avdd");
	if (IS_ERR(ctx->avdd))
		return dev_err_probe(dev, PTR_ERR(ctx->avdd),
				     "failed to get avdd regulator\n");

	ctx->reset = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(ctx->reset))
		return dev_err_probe(dev, PTR_ERR(ctx->reset),
				     "failed to get reset GPIO\n");

	ret = of_drm_get_panel_orientation(dev->of_node, &ctx->orientation);
	if (ret)
		return dev_err_probe(dev, ret, "failed to get orientation\n");

	ret = drm_panel_of_backlight(&ctx->base);
	if (ret)
		return dev_err_probe(dev, ret, "failed to get backlight\n");

	ctx->base.prepare_prev_first = true;

	dsi->mode_flags = MIPI_DSI_MODE_VIDEO_HSE | MIPI_DSI_MODE_VIDEO |
			  MIPI_DSI_MODE_LPM | MIPI_DSI_CLOCK_NON_CONTINUOUS;
	dsi->format = MIPI_DSI_FMT_RGB888;
	dsi->lanes = 2;

	drm_panel_add(&ctx->base);

	ret = mipi_dsi_attach(dsi);
	if (ret < 0) {
		drm_panel_remove(&ctx->base);
		return dev_err_probe(dev, ret, "failed to attach to DSI host\n");
	}

	return 0;
}

static void freenove_panel_remove(struct mipi_dsi_device *dsi)
{
	struct freenove_panel *ctx = mipi_dsi_get_drvdata(dsi);
	int ret;

	ret = mipi_dsi_detach(dsi);
	if (ret < 0)
		dev_err(&dsi->dev, "failed to detach from DSI host: %d\n", ret);

	drm_panel_remove(&ctx->base);
}

static const struct of_device_id freenove_panel_of_match[] = {
	{ .compatible = "freenove,ek79007-7inch-c" },
	{ }
};
MODULE_DEVICE_TABLE(of, freenove_panel_of_match);

static struct mipi_dsi_driver freenove_panel_dsi_driver = {
	.probe = freenove_panel_probe,
	.remove = freenove_panel_remove,
	.driver = {
		.name = "panel-freenove-ek79007",
		.of_match_table = freenove_panel_of_match,
	},
};
module_mipi_dsi_driver(freenove_panel_dsi_driver);

MODULE_AUTHOR("SuhaylZhao <895761900@qq.com>");
MODULE_DESCRIPTION("DRM driver for the Freenove FNK0118C EK79007 MIPI-DSI panel");
MODULE_LICENSE("GPL");
