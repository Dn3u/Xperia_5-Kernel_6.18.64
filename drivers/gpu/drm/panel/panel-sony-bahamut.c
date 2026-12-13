// SPDX-License-Identifier: GPL-2.0
/*
 * Sony Xperia 5 (bahamut) AMOLED panel - minimal command-mode DSI panel.
 *
 * Panel data was extracted from the stock device tree:
 *   1080x2520, 24bpp, 4 lanes, 60Hz, DSI command mode, TE pin enabled,
 *   bit clock 1132293600 Hz, porches 8/8/8 (h and v).
 * The init sequence below is the vendor on-command sequence (163 bytes).
 */

#include <linux/backlight.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/regulator/consumer.h>

#include <drm/drm_edid.h>
#include <drm/drm_mipi_dsi.h>
#include <drm/drm_modes.h>
#include <drm/drm_panel.h>
#include <video/mipi_display.h>

#define BAHAMUT_DCS(dsi, cmd, ...)				\
	mipi_dsi_dcs_write((dsi), (cmd),			\
			   (const u8[]){ __VA_ARGS__ },		\
			   sizeof((const u8[]){ __VA_ARGS__ }))

#define BAHAMUT_MAX_BRIGHTNESS 1023

struct bahamut_panel {
	struct drm_panel panel;
	struct mipi_dsi_device *dsi;
	struct regulator_bulk_data supplies[2];
	struct gpio_desc *reset_gpio;
	struct mutex dsi_lock;
	bool display_on;
	bool prepared;
	int num_supplies;
};

static inline struct bahamut_panel *to_bahamut(struct drm_panel *p)
{
	return container_of(p, struct bahamut_panel, panel);
}

static const struct drm_display_mode bahamut_mode = {
	/* 1104 x 2544 total pixels at the stock 60 Hz refresh rate. */
	.clock = 168515,
	.hdisplay = 1080,
	.hsync_start = 1080 + 8,
	.hsync_end = 1080 + 8 + 8,
	.htotal = 1080 + 8 + 8 + 8,
	.vdisplay = 2520,
	.vsync_start = 2520 + 8,
	.vsync_end = 2520 + 8 + 8,
	.vtotal = 2520 + 8 + 8 + 8,
	.width_mm = 61,
	.height_mm = 142,
	.type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED,
};

static int bahamut_send_init(struct bahamut_panel *ctx, u16 brightness)
{
	struct mipi_dsi_device *dsi = ctx->dsi;
	int ret;

	/* 0x11 sleep out, then the vendor unlock/param sequence */
	ret = mipi_dsi_dcs_exit_sleep_mode(dsi);
	if (ret < 0)
		return ret;
	msleep(10);

	BAHAMUT_DCS(dsi, 0x35, 0x00);          /* tear on */
	BAHAMUT_DCS(dsi, 0xf0, 0x5a, 0x5a);
	BAHAMUT_DCS(dsi, 0xdf, 0x03);
	BAHAMUT_DCS(dsi, 0xe0, 0x01);
	BAHAMUT_DCS(dsi, 0xf0, 0xa5, 0xa5);

	BAHAMUT_DCS(dsi, 0x2b, 0x00, 0x00, 0x09, 0xd7); /* 0..2519 */
	ret = mipi_dsi_dcs_set_display_brightness_large(dsi, brightness);
	if (ret < 0)
		return ret;
	BAHAMUT_DCS(dsi, 0x53, 0x20);
	BAHAMUT_DCS(dsi, 0x55, 0x00);

	BAHAMUT_DCS(dsi, 0xf0, 0x5a, 0x5a);
	BAHAMUT_DCS(dsi, 0xbe, 0x92, 0x29);
	BAHAMUT_DCS(dsi, 0xf0, 0xa5, 0xa5);

	BAHAMUT_DCS(dsi, 0xf0, 0x5a, 0x5a);
	BAHAMUT_DCS(dsi, 0xb0, 0x06);
	BAHAMUT_DCS(dsi, 0xb6, 0x90);
	BAHAMUT_DCS(dsi, 0xf0, 0xa5, 0xa5);
	msleep(110);

	return 0;
}

static int bahamut_prepare(struct drm_panel *panel)
{
	struct bahamut_panel *ctx = to_bahamut(panel);
	int ret;

	if (ctx->prepared)
		return 0;

	if (ctx->num_supplies) {
		ret = regulator_bulk_enable(ctx->num_supplies, ctx->supplies);
		if (ret < 0)
			return ret;
	}

	if (ctx->reset_gpio) {
		/* Preserve the pin's boot state until the first modeset. */
		ret = gpiod_direction_output(ctx->reset_gpio, 1);
		if (ret)
			goto disable_supplies;
		usleep_range(1000, 2000);
		ret = gpiod_set_value_cansleep(ctx->reset_gpio, 0);
		if (ret)
			goto disable_supplies;
		usleep_range(10000, 11000);
	}

	ctx->prepared = true;
	return 0;

disable_supplies:
	if (ctx->num_supplies)
		regulator_bulk_disable(ctx->num_supplies, ctx->supplies);
	return ret;
}

static int bahamut_enable(struct drm_panel *panel)
{
	struct bahamut_panel *ctx = to_bahamut(panel);
	int ret;

	mutex_lock(&ctx->dsi_lock);
	ret = bahamut_send_init(ctx, READ_ONCE(panel->backlight->props.brightness));
	if (!ret) {
		msleep(50);
		ret = mipi_dsi_dcs_set_display_on(ctx->dsi);
		ctx->display_on = !ret;
	}
	mutex_unlock(&ctx->dsi_lock);
	return ret;
}

static int bahamut_disable(struct drm_panel *panel)
{
	struct bahamut_panel *ctx = to_bahamut(panel);
	int ret;

	mutex_lock(&ctx->dsi_lock);
	ctx->display_on = false;
	ret = mipi_dsi_dcs_set_display_off(ctx->dsi);
	if (ret < 0)
		dev_warn(&ctx->dsi->dev, "failed to turn off display: %d\n", ret);
	msleep(20);
	ret = mipi_dsi_dcs_enter_sleep_mode(ctx->dsi);
	if (ret < 0)
		dev_warn(&ctx->dsi->dev, "failed to enter sleep mode: %d\n", ret);
	msleep(120);
	mutex_unlock(&ctx->dsi_lock);
	return 0;
}

static int bahamut_backlight_update(struct backlight_device *backlight)
{
	struct bahamut_panel *ctx = bl_get_data(backlight);
	u16 brightness = backlight_get_brightness(backlight);
	int ret = 0;

	mutex_lock(&ctx->dsi_lock);
	if (ctx->display_on)
		ret = mipi_dsi_dcs_set_display_brightness_large(ctx->dsi, brightness);
	mutex_unlock(&ctx->dsi_lock);
	return ret;
}

static int bahamut_backlight_read(struct backlight_device *backlight)
{
	struct bahamut_panel *ctx = bl_get_data(backlight);
	u8 payload[2];
	ssize_t ret = 0;

	mutex_lock(&ctx->dsi_lock);
	if (ctx->display_on) {
		ret = mipi_dsi_dcs_read(ctx->dsi, MIPI_DCS_GET_DISPLAY_BRIGHTNESS,
					payload, sizeof(payload));
		/*
		 * The panel can return no brightness data on the first read.
		 * Retry the read once after allowing it to recover.
		 */
		if (!ret) {
			msleep(50);
			ret = mipi_dsi_dcs_read(ctx->dsi,
					       MIPI_DCS_GET_DISPLAY_BRIGHTNESS,
					       payload, sizeof(payload));
		}
		if (ret == sizeof(payload))
			ret = (payload[0] << 8) | payload[1];
		else if (ret >= 0)
			ret = -EIO;
	}
	mutex_unlock(&ctx->dsi_lock);
	return ret;
}

static const struct backlight_ops bahamut_backlight_ops = {
	.update_status = bahamut_backlight_update,
	.get_brightness = bahamut_backlight_read,
};

static int bahamut_unprepare(struct drm_panel *panel)
{
	struct bahamut_panel *ctx = to_bahamut(panel);

	if (!ctx->prepared)
		return 0;

	if (ctx->reset_gpio)
		gpiod_set_value_cansleep(ctx->reset_gpio, 1);

	if (ctx->num_supplies)
		regulator_bulk_disable(ctx->num_supplies, ctx->supplies);
	ctx->prepared = false;
	return 0;
}

/*
 * Fixed panel capability record for the Xperia 5 SOFEF01-M path.
 * Size and chromaticities come from Sony panel 4. CTA lists the BT.2020
 * RGB and PQ inputs handled by the DPU color conversion path.
 * Peak and average luminance remain unspecified until characterized.
 */
static const u8 bahamut_hdr_edid[] = {
	0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00,
	0x4d, 0xd9, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x01, 0x04, 0xa0, 0x06, 0x0e, 0xff,
	0x02, 0xdd, 0x7a, 0xae, 0x51, 0x3f, 0xb4, 0x23,
	0x0c, 0x4e, 0x51, 0x00, 0x00, 0x00, 0x01, 0x01,
	0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
	0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0xd4, 0x41,
	0x38, 0x18, 0x40, 0xd8, 0x18, 0x90, 0x08, 0x08,
	0x88, 0x00, 0x3d, 0x8e, 0x00, 0x00, 0x00, 0x18,
	0x00, 0x00, 0x00, 0xfc, 0x00, 0x58, 0x70, 0x65,
	0x72, 0x69, 0x61, 0x20, 0x35, 0x0a, 0x20, 0x20,
	0x20, 0x20, 0x00, 0x00, 0x00, 0x10, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0xf6,
	0x02, 0x03, 0x0c, 0x00, 0xe3, 0x05, 0x80, 0x00,
	0xe3, 0x06, 0x05, 0x01, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x98,
};

static int bahamut_get_modes(struct drm_panel *panel, struct drm_connector *connector)
{
	struct drm_display_mode *mode;
	const struct drm_edid *edid;

	edid = drm_edid_alloc(bahamut_hdr_edid, sizeof(bahamut_hdr_edid));
	if (edid) {
		drm_edid_connector_update(connector, edid);
		drm_edid_free(edid);
	}

	mode = drm_mode_duplicate(connector->dev, &bahamut_mode);
	if (!mode)
		return -ENOMEM;
	connector->display_info.bpc = 8;
	drm_mode_set_name(mode);
	drm_mode_probed_add(connector, mode);
	return 1;
}

static const struct drm_panel_funcs bahamut_funcs = {
	.prepare = bahamut_prepare,
	.enable = bahamut_enable,
	.disable = bahamut_disable,
	.unprepare = bahamut_unprepare,
	.get_modes = bahamut_get_modes,
};

static int bahamut_probe(struct mipi_dsi_device *dsi)
{
	const struct backlight_properties backlight_props = {
		.type = BACKLIGHT_RAW,
		.brightness = BAHAMUT_MAX_BRIGHTNESS,
		.max_brightness = BAHAMUT_MAX_BRIGHTNESS,
		.power = BACKLIGHT_POWER_OFF,
	};
	struct bahamut_panel *ctx;
	int ret;

	ctx = devm_kzalloc(&dsi->dev, sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;

	ctx->supplies[0].supply = "vddi";
	ctx->supplies[1].supply = "vdd";
	ret = devm_regulator_bulk_get(&dsi->dev,
				    ARRAY_SIZE(ctx->supplies), ctx->supplies);
	if (ret == -ENODEV)
		ctx->num_supplies = 0;
	else if (ret < 0)
		return ret;
	else
		ctx->num_supplies = ARRAY_SIZE(ctx->supplies);

	ctx->reset_gpio = devm_gpiod_get_optional(&dsi->dev, "reset", GPIOD_ASIS);
	if (IS_ERR(ctx->reset_gpio))
		return PTR_ERR(ctx->reset_gpio);

	ctx->dsi = dsi;
	mutex_init(&ctx->dsi_lock);
	mipi_dsi_set_drvdata(dsi, ctx);

	drm_panel_init(&ctx->panel, &dsi->dev, &bahamut_funcs, DRM_MODE_CONNECTOR_DSI);
	ctx->panel.backlight = devm_backlight_device_register(&dsi->dev, "bahamut-oled",
				&dsi->dev, ctx, &bahamut_backlight_ops, &backlight_props);
	if (IS_ERR(ctx->panel.backlight))
		return PTR_ERR(ctx->panel.backlight);
	drm_panel_add(&ctx->panel);

	dsi->lanes = 4;
	dsi->format = MIPI_DSI_FMT_RGB888;
	dsi->mode_flags = 0;	/* command mode */

	ret = mipi_dsi_attach(dsi);
	if (ret < 0) {
		drm_panel_remove(&ctx->panel);
		return ret;
	}
	dev_info(&dsi->dev, "Xperia 5 panel attached\n");
	return 0;
}

static void bahamut_remove(struct mipi_dsi_device *dsi)
{
	struct bahamut_panel *ctx = mipi_dsi_get_drvdata(dsi);

	mipi_dsi_detach(dsi);
	drm_panel_remove(&ctx->panel);
}

static const struct of_device_id bahamut_of_match[] = {
	{ .compatible = "sony,bahamut-panel" },
	{ }
};
MODULE_DEVICE_TABLE(of, bahamut_of_match);

static struct mipi_dsi_driver bahamut_driver = {
	.probe = bahamut_probe,
	.remove = bahamut_remove,
	.driver = {
		.name = "panel-sony-bahamut",
		.of_match_table = bahamut_of_match,
	},
};
module_mipi_dsi_driver(bahamut_driver);

MODULE_DESCRIPTION("Sony Xperia 5 (bahamut) AMOLED panel");
MODULE_LICENSE("GPL");
