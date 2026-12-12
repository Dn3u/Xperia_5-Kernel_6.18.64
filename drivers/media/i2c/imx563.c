// SPDX-License-Identifier: GPL-2.0-only
/* Sony IMX563 image sensor, Xperia 5 full-resolution C-PHY mode. */

#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/firmware.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/pm_runtime.h>
#include <linux/property.h>
#include <linux/regulator/consumer.h>
#include <linux/unaligned.h>

#include <media/mipi-csi2.h>
#include <media/v4l2-cci.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>
#include <media/v4l2-fwnode.h>

#define IMX563_FIRMWARE "sony/xperia5/imx563.camregs"
#define IMX563_WIDTH 4032
#define IMX563_HEIGHT 3024
/* Two register timing units per VT pixel clock. */
#define IMX563_HTS 8008
#define IMX563_VTS 5494
#define IMX563_VTS_MAX 65535
#define IMX563_EXPOSURE_MARGIN 96
#define IMX563_LINK_FREQ 987430000
#define IMX563_PIXEL_RATE 1320000000
#define IMX563_MCLK 24000000

#define IMX563_REG_ID CCI_REG16(0x0016)
#define IMX563_CHIP_ID 0x0563
#define IMX563_REG_PDAF_ENABLE	CCI_REG8(0x3081)
#define IMX563_REG_MODE CCI_REG8(0x0100)

#define IMX563_REG_STROBE_ADJUSTMENT CCI_REG8(0x0c12)
#define IMX563_REG_STROBE_WIDTH CCI_REG16(0x0c18)
#define IMX563_REG_STROBE_TRIGGER CCI_REG8(0x0c1b)
#define IMX563_REG_ORIENTATION CCI_REG8(0x0101)
#define IMX563_REG_GROUP_HOLD CCI_REG8(0x0104)
#define IMX563_REG_EXPOSURE CCI_REG16(0x0202)
#define IMX563_REG_SHORT_EXPOSURE CCI_REG16(0x0224)
#define IMX563_REG_GAIN CCI_REG16(0x0204)
#define IMX563_REG_VTS CCI_REG16(0x0340)

struct imx563 {
	struct device *dev;
	struct regmap *regmap;
	struct clk *clk;
	struct gpio_desc *reset;
	struct regulator_bulk_data supplies[3];

	struct v4l2_subdev sd;
	struct media_pad pad;
	struct v4l2_ctrl_handler controls;
	struct v4l2_ctrl *exposure;
	struct v4l2_ctrl *hflip;
	struct v4l2_ctrl *vflip;
	struct v4l2_ctrl *strobe;
};

static const s64 imx563_link_frequencies[] = { IMX563_LINK_FREQ };

static const u32 imx563_codes[] = {
	MEDIA_BUS_FMT_SRGGB10_1X10, MEDIA_BUS_FMT_SGRBG10_1X10,
	MEDIA_BUS_FMT_SGBRG10_1X10, MEDIA_BUS_FMT_SBGGR10_1X10,
};

static struct imx563 *to_imx563(struct v4l2_subdev *sd)
{
	return container_of(sd, struct imx563, sd);
}

static u8 imx563_orientation(struct imx563 *sensor)
{
	/* The stock module is read with both sensor axes flipped. */
	return 3 ^ (sensor->hflip->val | (sensor->vflip->val << 1));
}

static void imx563_format(struct imx563 *sensor, struct v4l2_mbus_framefmt *fmt)
{
	*fmt = (struct v4l2_mbus_framefmt) {
		.width = IMX563_WIDTH,
		.height = IMX563_HEIGHT,
		.code = imx563_codes[imx563_orientation(sensor)],
		.field = V4L2_FIELD_NONE,
		.colorspace = V4L2_COLORSPACE_RAW,
		.quantization = V4L2_QUANTIZATION_FULL_RANGE,
		.xfer_func = V4L2_XFER_FUNC_NONE,
	};
}

static int imx563_set_format(struct v4l2_subdev *sd,
			     struct v4l2_subdev_state *state,
			     struct v4l2_subdev_format *format)
{
	imx563_format(to_imx563(sd), &format->format);
	*v4l2_subdev_state_get_format(state, 0) = format->format;
	return 0;
}

static int imx563_init_state(struct v4l2_subdev *sd,
			     struct v4l2_subdev_state *state)
{
	struct v4l2_subdev_format format = { .which = V4L2_SUBDEV_FORMAT_TRY };

	return imx563_set_format(sd, state, &format);
}

static int imx563_enum_code(struct v4l2_subdev *sd,
			    struct v4l2_subdev_state *state,
			    struct v4l2_subdev_mbus_code_enum *code)
{
	if (code->index)
		return -EINVAL;
	code->code = imx563_codes[imx563_orientation(to_imx563(sd))];
	return 0;
}

static int imx563_enum_size(struct v4l2_subdev *sd,
			    struct v4l2_subdev_state *state,
			    struct v4l2_subdev_frame_size_enum *size)
{
	if (size->index ||
	    size->code != imx563_codes[imx563_orientation(to_imx563(sd))])
		return -EINVAL;
	size->min_width = size->max_width = IMX563_WIDTH;
	size->min_height = size->max_height = IMX563_HEIGHT;
	return 0;
}

static int imx563_set_exposure(struct imx563 *sensor, u32 exposure)
{
	int ret = 0;
	int release;

	/*
	 * The Xperia full-resolution mode uses both integration registers.
	 * Apply the single SDR exposure to both to keep the CFA sites balanced.
	 */
	cci_write(sensor->regmap, IMX563_REG_GROUP_HOLD, 1, &ret);
	cci_write(sensor->regmap, IMX563_REG_EXPOSURE, exposure, &ret);
	cci_write(sensor->regmap, IMX563_REG_SHORT_EXPOSURE, exposure, &ret);
	release = cci_write(sensor->regmap, IMX563_REG_GROUP_HOLD, 0, NULL);

	return ret ? ret : release;
}

static int imx563_set_ctrl(struct v4l2_ctrl *ctrl)
{
	struct imx563 *sensor = container_of(ctrl->handler, struct imx563, controls);
	int ret = 0;

	if (ctrl->id == V4L2_CID_VBLANK) {
		s64 limit = IMX563_HEIGHT + ctrl->val - IMX563_EXPOSURE_MARGIN;

		__v4l2_ctrl_modify_range(sensor->exposure, 4, limit, 1, min_t(s64, limit, 1000));
	}

	if (pm_runtime_get_if_active(sensor->dev) <= 0)
		return 0;

	switch (ctrl->id) {
	case V4L2_CID_VBLANK:
		ret = cci_write(sensor->regmap, IMX563_REG_VTS,
				IMX563_HEIGHT + ctrl->val, NULL);
		break;
	case V4L2_CID_EXPOSURE:
		ret = imx563_set_exposure(sensor, ctrl->val);
		break;
	case V4L2_CID_ANALOGUE_GAIN:
		ret = cci_write(sensor->regmap, IMX563_REG_GAIN, ctrl->val, NULL);
		break;
	case V4L2_CID_FLASH_STROBE_OE:
		if (ctrl->val) {
			/* Sensor strobe settings from the Xperia 5 module profile. */
			cci_write(sensor->regmap, IMX563_REG_STROBE_ADJUSTMENT, 0x80, &ret);
			cci_write(sensor->regmap, IMX563_REG_STROBE_WIDTH, 0x8e30, &ret);
		}
		cci_write(sensor->regmap, IMX563_REG_STROBE_TRIGGER, ctrl->val, &ret);
		break;
	case V4L2_CID_HFLIP:
	case V4L2_CID_VFLIP:
		ret = cci_write(sensor->regmap, IMX563_REG_ORIENTATION,
				imx563_orientation(sensor), NULL);
		break;
	}

	pm_runtime_put(sensor->dev);
	return ret;
}

static const struct v4l2_ctrl_ops imx563_ctrl_ops = {
	.s_ctrl = imx563_set_ctrl,
};

static int imx563_controls_init(struct imx563 *sensor)
{
	struct v4l2_ctrl_handler *controls = &sensor->controls;
	struct v4l2_fwnode_device_properties props;
	struct v4l2_ctrl *ctrl;
	int ret;

	ret = v4l2_ctrl_handler_init(controls, 10);
	if (ret)
		return ret;

	ctrl = v4l2_ctrl_new_int_menu(controls, NULL, V4L2_CID_LINK_FREQ,
				     0, 0, imx563_link_frequencies);
	if (ctrl)
		ctrl->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	v4l2_ctrl_new_std(controls, NULL, V4L2_CID_PIXEL_RATE,
			  IMX563_PIXEL_RATE, IMX563_PIXEL_RATE, 1, IMX563_PIXEL_RATE);
	ctrl = v4l2_ctrl_new_std(controls, NULL, V4L2_CID_HBLANK,
				IMX563_HTS - IMX563_WIDTH,
				IMX563_HTS - IMX563_WIDTH, 1,
				IMX563_HTS - IMX563_WIDTH);
	if (ctrl)
		ctrl->flags |= V4L2_CTRL_FLAG_READ_ONLY;

	v4l2_ctrl_new_std(controls, &imx563_ctrl_ops, V4L2_CID_VBLANK,
			  IMX563_VTS - IMX563_HEIGHT, IMX563_VTS_MAX - IMX563_HEIGHT,
			  1, IMX563_VTS - IMX563_HEIGHT);
	sensor->exposure = v4l2_ctrl_new_std(controls, &imx563_ctrl_ops,
					    V4L2_CID_EXPOSURE, 4,
					    IMX563_VTS - IMX563_EXPOSURE_MARGIN,
					    1, 1000);
	v4l2_ctrl_new_std(controls, &imx563_ctrl_ops,
			  V4L2_CID_ANALOGUE_GAIN, 0, 960, 1, 0);

	sensor->hflip = v4l2_ctrl_new_std(controls, &imx563_ctrl_ops,
					 V4L2_CID_HFLIP, 0, 1, 1, 0);
	sensor->vflip = v4l2_ctrl_new_std(controls, &imx563_ctrl_ops,
					 V4L2_CID_VFLIP, 0, 1, 1, 0);
	if (device_property_present(sensor->dev, "flash-leds"))
		sensor->strobe = v4l2_ctrl_new_std(controls, &imx563_ctrl_ops,
						 V4L2_CID_FLASH_STROBE_OE, 0, 1, 1, 0);
	if (sensor->hflip)
		sensor->hflip->flags |= V4L2_CTRL_FLAG_MODIFY_LAYOUT;
	if (sensor->vflip)
		sensor->vflip->flags |= V4L2_CTRL_FLAG_MODIFY_LAYOUT;

	if (controls->error)
		return controls->error;
	ret = v4l2_fwnode_device_parse(sensor->dev, &props);
	if (ret)
		return ret;
	return v4l2_ctrl_new_fwnode_properties(controls, &imx563_ctrl_ops, &props);
}

static int imx563_write_mode(struct imx563 *sensor)
{
	static const char * const tables[] = { "init", "size", "pll", "timing" };
	const struct firmware *fw;
	const u8 *cursor, *end;
	unsigned int i, j, count;
	int ret;

	ret = request_firmware(&fw, IMX563_FIRMWARE, sensor->dev);
	if (ret)
		return ret;

	cursor = fw->data;
	end = cursor + fw->size;
	ret = -EINVAL;
	if (fw->size < 12 || memcmp(cursor, "CAMREGS1", 8) ||
	    get_unaligned_le32(cursor + 8) != ARRAY_SIZE(tables))
		goto release;
	cursor += 12;

	/* Validate the complete file before writing any sensor registers. */
	for (i = 0; i < ARRAY_SIZE(tables); i++) {
		if (end - cursor < 20 || !memchr(cursor, 0, 16) ||
		    strcmp(cursor, tables[i]))
			goto release;
		count = get_unaligned_le32(cursor + 16);
		cursor += 20;
		if (!count || count > 512 || count > (end - cursor) / 8)
			goto release;
		for (j = 0; j < count; j++, cursor += 8) {
			u16 address = get_unaligned_le16(cursor);
			u16 value = get_unaligned_le16(cursor + 2);

			if (cursor[4] != 1 || value > 255 ||
			    (address == 0x0100 && value) || get_unaligned_le16(cursor + 6))
				goto release;
		}
	}
	if (cursor != end)
		goto release;

	cursor = fw->data + 12;
	ret = 0;
	for (i = 0; i < ARRAY_SIZE(tables) && !ret; i++) {
		count = get_unaligned_le32(cursor + 16);
		cursor += 20;
		for (j = 0; j < count && !ret; j++, cursor += 8)
			cci_write(sensor->regmap, CCI_REG8(get_unaligned_le16(cursor)),
				  get_unaligned_le16(cursor + 2), &ret);
	}

release:
	release_firmware(fw);
	return ret;
}

static int imx563_enable_streams(struct v4l2_subdev *sd,
				 struct v4l2_subdev_state *state,
				 u32 pad, u64 mask)
{
	struct imx563 *sensor = to_imx563(sd);
	int ret;

	ret = pm_runtime_resume_and_get(sensor->dev);
	if (ret)
		return ret;

	ret = imx563_write_mode(sensor);
	if (!ret)
		ret = __v4l2_ctrl_handler_setup(&sensor->controls);
	cci_write(sensor->regmap, IMX563_REG_PDAF_ENABLE, 1, &ret);
	cci_write(sensor->regmap, IMX563_REG_MODE, 1, &ret);
	if (ret) {
		pm_runtime_put_sync_suspend(sensor->dev);
		return ret;
	}

	__v4l2_ctrl_grab(sensor->hflip, true);
	__v4l2_ctrl_grab(sensor->vflip, true);
	return 0;
}

static int imx563_disable_streams(struct v4l2_subdev *sd,
				  struct v4l2_subdev_state *state,
				  u32 pad, u64 mask)
{
	struct imx563 *sensor = to_imx563(sd);
	int ret, strobe_ret = 0;

	if (sensor->strobe)
		strobe_ret = __v4l2_ctrl_s_ctrl(sensor->strobe, 0);
	ret = cci_write(sensor->regmap, IMX563_REG_MODE, 0, NULL);
	if (!ret)
		ret = strobe_ret;
	__v4l2_ctrl_grab(sensor->hflip, false);
	__v4l2_ctrl_grab(sensor->vflip, false);
	if (ret)
		pm_runtime_put_sync_suspend(sensor->dev);
	else
		pm_runtime_put_autosuspend(sensor->dev);
	return ret;
}

static int imx563_get_selection(struct v4l2_subdev *sd,
				struct v4l2_subdev_state *state,
				struct v4l2_subdev_selection *sel)
{
	if (sel->pad || sel->stream)
		return -EINVAL;

	/* The full-resolution mode reads the whole addressable array. */
	switch (sel->target) {
	case V4L2_SEL_TGT_NATIVE_SIZE:
	case V4L2_SEL_TGT_CROP_BOUNDS:
	case V4L2_SEL_TGT_CROP_DEFAULT:
	case V4L2_SEL_TGT_CROP:
		sel->r = (struct v4l2_rect) {
			.width = IMX563_WIDTH,
			.height = IMX563_HEIGHT,
		};
		return 0;
	default:
		return -EINVAL;
	}
}

static int imx563_get_frame_desc(struct v4l2_subdev *sd, unsigned int pad,
				struct v4l2_mbus_frame_desc *fd)
{
	if (pad)
		return -EINVAL;

	*fd = (struct v4l2_mbus_frame_desc) {
		.type = V4L2_MBUS_FRAME_DESC_TYPE_CSI2,
		.num_entries = 1,
		.entry[0] = {
			.pixelcode = imx563_codes[imx563_orientation(to_imx563(sd))],
			.bus.csi2 = { .dt = MIPI_CSI2_DT_RAW10 },
		},
	};

	/* The frame begins with two register readback lines. */
	fd->entry[fd->num_entries++] = (struct v4l2_mbus_frame_desc_entry) {
		.flags = V4L2_MBUS_FRAME_DESC_FL_LEN_MAX,
		.stream = 1,
		.pixelcode = MEDIA_BUS_FMT_META_8,
		.length = (IMX563_WIDTH * 10 / 8) *
			  (2 + IMX563_HEIGHT / 4),
		.bus.csi2 = { .dt = MIPI_CSI2_DT_EMBEDDED_8B },
	};

	return 0;
}

static const struct v4l2_subdev_pad_ops imx563_pad_ops = {
	.get_frame_desc = imx563_get_frame_desc,
	.enum_mbus_code = imx563_enum_code,
	.enum_frame_size = imx563_enum_size,
	.get_fmt = v4l2_subdev_get_fmt,
	.set_fmt = imx563_set_format,
	.get_selection = imx563_get_selection,
	.enable_streams = imx563_enable_streams,
	.disable_streams = imx563_disable_streams,
};

static const struct v4l2_subdev_video_ops imx563_video_ops = {
	.s_stream = v4l2_subdev_s_stream_helper,
};

static const struct v4l2_subdev_ops imx563_subdev_ops = {
	.video = &imx563_video_ops,
	.pad = &imx563_pad_ops,
};

static const struct v4l2_subdev_internal_ops imx563_internal_ops = {
	.init_state = imx563_init_state,
};

static const struct media_entity_operations imx563_entity_ops = {
	.link_validate = v4l2_subdev_link_validate,
};

static int imx563_power_on(struct device *dev)
{
	struct imx563 *sensor = to_imx563(dev_get_drvdata(dev));
	unsigned int i;
	int ret;

	for (i = 0; i < ARRAY_SIZE(sensor->supplies); i++) {
		ret = regulator_enable(sensor->supplies[i].consumer);
		if (ret)
			goto disable_rails;
		fsleep(i ? 3000 : 1000);
	}

	ret = clk_prepare_enable(sensor->clk);
	if (ret)
		goto disable_rails;
	fsleep(1000);
	gpiod_set_value_cansleep(sensor->reset, 0);
	fsleep(1000);
	return 0;

disable_rails:
	while (i)
		regulator_disable(sensor->supplies[--i].consumer);
	return ret;
}

static int imx563_power_off(struct device *dev)
{
	struct imx563 *sensor = to_imx563(dev_get_drvdata(dev));
	unsigned int i = ARRAY_SIZE(sensor->supplies);

	gpiod_set_value_cansleep(sensor->reset, 1);
	fsleep(5000);
	clk_disable_unprepare(sensor->clk);
	while (i)
		regulator_disable(sensor->supplies[--i].consumer);
	return 0;
}

static int imx563_check_endpoint(struct device *dev)
{
	struct v4l2_fwnode_endpoint bus = { .bus_type = V4L2_MBUS_CSI2_CPHY };
	struct fwnode_handle *endpoint;
	unsigned long bitmap;
	int ret;

	endpoint = fwnode_graph_get_next_endpoint(dev_fwnode(dev), NULL);
	if (!endpoint)
		return -EINVAL;
	ret = v4l2_fwnode_endpoint_alloc_parse(endpoint, &bus);
	fwnode_handle_put(endpoint);
	if (ret)
		return ret;

	if (bus.bus.mipi_csi2.num_data_lanes != 3)
		ret = -EINVAL;
	else
		ret = v4l2_link_freq_to_bitmap(dev, bus.link_frequencies,
					      bus.nr_of_link_frequencies,
					      imx563_link_frequencies,
					      ARRAY_SIZE(imx563_link_frequencies),
					      &bitmap);
	v4l2_fwnode_endpoint_free(&bus);
	return ret;
}

static int imx563_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct imx563 *sensor;
	u64 chip;
	int ret;

	sensor = devm_kzalloc(dev, sizeof(*sensor), GFP_KERNEL);
	if (!sensor)
		return -ENOMEM;

	sensor->dev = dev;
	v4l2_i2c_subdev_init(&sensor->sd, client, &imx563_subdev_ops);
	sensor->regmap = devm_cci_regmap_init_i2c(client, 16);
	if (IS_ERR(sensor->regmap))
		return PTR_ERR(sensor->regmap);
	ret = imx563_check_endpoint(dev);
	if (ret)
		return dev_err_probe(dev, ret, "invalid C-PHY endpoint\n");

	sensor->clk = devm_clk_get(dev, NULL);
	if (IS_ERR(sensor->clk))
		return dev_err_probe(dev, PTR_ERR(sensor->clk), "get MCLK\n");
	ret = clk_set_rate(sensor->clk, IMX563_MCLK);
	if (ret)
		return dev_err_probe(dev, ret, "set MCLK\n");
	sensor->reset = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(sensor->reset))
		return dev_err_probe(dev, PTR_ERR(sensor->reset), "get reset GPIO\n");
	sensor->supplies[0].supply = "vddio";
	sensor->supplies[1].supply = "vdda";
	sensor->supplies[2].supply = "vddd";
	ret = devm_regulator_bulk_get(dev, ARRAY_SIZE(sensor->supplies), sensor->supplies);
	if (ret)
		return dev_err_probe(dev, ret, "get sensor supplies\n");

	ret = imx563_power_on(dev);
	if (ret)
		return dev_err_probe(dev, ret, "power on sensor\n");
	ret = cci_read(sensor->regmap, IMX563_REG_ID, &chip, NULL);
	if (!ret && chip != IMX563_CHIP_ID)
		ret = -ENODEV;
	imx563_power_off(dev);
	if (ret)
		return dev_err_probe(dev, ret, "read IMX563 ID\n");

	ret = imx563_controls_init(sensor);
	if (ret)
		goto free_controls;

	sensor->sd.ctrl_handler = &sensor->controls;
	sensor->sd.state_lock = sensor->controls.lock;
	sensor->sd.internal_ops = &imx563_internal_ops;
	sensor->sd.flags |= V4L2_SUBDEV_FL_HAS_DEVNODE;
	sensor->sd.entity.function = MEDIA_ENT_F_CAM_SENSOR;
	sensor->sd.entity.ops = &imx563_entity_ops;
	sensor->pad.flags = MEDIA_PAD_FL_SOURCE;
	ret = media_entity_pads_init(&sensor->sd.entity, 1, &sensor->pad);
	if (ret)
		goto free_controls;
	ret = v4l2_subdev_init_finalize(&sensor->sd);
	if (ret)
		goto clean_entity;

	pm_runtime_set_autosuspend_delay(dev, 1000);
	pm_runtime_use_autosuspend(dev);
	pm_runtime_enable(dev);
	ret = v4l2_async_register_subdev_sensor(&sensor->sd);
	if (ret)
		goto cleanup_subdev;
	return 0;

cleanup_subdev:
	pm_runtime_disable(dev);
	v4l2_subdev_cleanup(&sensor->sd);
clean_entity:
	media_entity_cleanup(&sensor->sd.entity);
free_controls:
	v4l2_ctrl_handler_free(&sensor->controls);
	return ret;
}

static void imx563_remove(struct i2c_client *client)
{
	struct imx563 *sensor = to_imx563(i2c_get_clientdata(client));

	v4l2_async_unregister_subdev(&sensor->sd);
	pm_runtime_disable(sensor->dev);
	if (!pm_runtime_status_suspended(sensor->dev))
		imx563_power_off(sensor->dev);
	v4l2_subdev_cleanup(&sensor->sd);
	media_entity_cleanup(&sensor->sd.entity);
	v4l2_ctrl_handler_free(&sensor->controls);
}

static DEFINE_RUNTIME_DEV_PM_OPS(imx563_pm_ops, imx563_power_off, imx563_power_on, NULL);

static const struct of_device_id imx563_of_match[] = {
	{ .compatible = "sony,bahamut-imx563" },
	{ }
};
MODULE_DEVICE_TABLE(of, imx563_of_match);

static struct i2c_driver imx563_driver = {
	.driver = {
		.name = "imx563",
		.pm = pm_ptr(&imx563_pm_ops),
		.of_match_table = imx563_of_match,
	},
	.probe = imx563_probe,
	.remove = imx563_remove,
};
module_i2c_driver(imx563_driver);
MODULE_FIRMWARE(IMX563_FIRMWARE);
MODULE_DESCRIPTION("Sony Xperia 5 IMX563 camera sensor");
MODULE_LICENSE("GPL");
