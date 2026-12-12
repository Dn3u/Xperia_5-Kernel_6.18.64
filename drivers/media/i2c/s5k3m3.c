// SPDX-License-Identifier: GPL-2.0
/*
 * Samsung S5K3M3 13 MP sensor (LG G8x rear wide camera).
 * Only the full 4160x3120 @ 30 fps 4-lane RAW10 mode is supported.
 * Register tables come from LG's vendor CamX sensor module (see
 * s5k3m3-regs.h); the sensor runs from a 19.2 MHz MCLK.
 */
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/firmware.h>
#include <linux/property.h>
#include <linux/unaligned.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/pm_runtime.h>
#include <linux/regulator/consumer.h>
#include <media/mipi-csi2.h>
#include <media/v4l2-cci.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>
#include <media/v4l2-fwnode.h>

struct cam_reg { u16 addr, val, delay_us; };
#include "s5k3m3-regs.h"

#define S5K3M3_REG_CHIP_ID	CCI_REG16(0x0000)
#define S5K3M3_CHIP_ID		0x30d3
#define S5K3M3_REG_MODE_SELECT	CCI_REG16(0x0100)
#define S5K3M3_REG_GROUP_HOLD	CCI_REG16(0x0104)
#define S5K3M3_REG_EXPOSURE	CCI_REG16(0x0202)
#define S5K3M3_REG_AGAIN	CCI_REG16(0x0204)
#define S5K3M3_REG_FLL		CCI_REG16(0x0340)
#define S5K3M3_REG_TEST_PATTERN	CCI_REG16(0x0600)

#define S5K3M3_MCLK		19200000
#define S5K3M3_LINK_FREQ	595200000LL	/* 1190.4 Mbps per lane */
#define S5K3M3_WIDTH		4160
#define S5K3M3_HEIGHT		3120
#define S5K3M3_LLP		4904
#define S5K3M3_FLL		3260		/* 30 fps */
#define S5K3M3_PIXEL_RATE	((u64)S5K3M3_LLP * S5K3M3_FLL * 30)
#define S5K3M3_FLL_MAX		0xfff0
#define S5K3M3_EXP_MARGIN	8
#define S5K3M3_AGAIN_MIN	0x20		/* 1x */
#define S5K3M3_AGAIN_MAX	0x200		/* 16x */
#define S5K3M3_MBUS_CODE	MEDIA_BUS_FMT_SGRBG10_1X10

#define S5K3M3_TELE_FIRMWARE "sony/xperia5/s5k3m3-tele.camregs"
#define S5K3M3_ULTRAWIDE_FIRMWARE "sony/xperia5/s5k3m3-ultrawide.camregs"

struct s5k3m3_sensor_mode {
	const char *firmware;
	s64 link_frequency;
	u64 pixel_rate;
	unsigned long mclk_frequency;
	u16 width, height, line_length, frame_length;
	u16 crop_left, crop_top;
};

static const struct s5k3m3_sensor_mode s5k3m3_default_mode = {
	.link_frequency = S5K3M3_LINK_FREQ,
	.pixel_rate = S5K3M3_PIXEL_RATE,
	.mclk_frequency = S5K3M3_MCLK,
	.width = S5K3M3_WIDTH,
	.height = S5K3M3_HEIGHT,
	.line_length = S5K3M3_LLP,
	.frame_length = S5K3M3_FLL,
	.crop_left = 32, .crop_top = 8,
};

static const struct s5k3m3_sensor_mode s5k3m3_tele_mode = {
	.firmware = S5K3M3_TELE_FIRMWARE,
	.link_frequency = 588000000,
	.pixel_rate = 470400000,
	.mclk_frequency = 24000000,
	.width = 4032, .height = 3024,
	.line_length = 4704, .frame_length = 3399,
	.crop_left = 96, .crop_top = 56,
};

static const struct s5k3m3_sensor_mode s5k3m3_ultrawide_mode = {
	.firmware = S5K3M3_ULTRAWIDE_FIRMWARE,
	.link_frequency = 588000000,
	.pixel_rate = 470400000,
	.mclk_frequency = 24000000,
	.width = 4208, .height = 3120,
	.line_length = 4704, .frame_length = 3399,
	.crop_left = 8, .crop_top = 8,
};

enum s5k3m3_supply {
	S5K3M3_VDDIO,
	S5K3M3_VDDA,
	S5K3M3_VDDD,
};

static const char * const s5k3m3_supplies[] = {
	[S5K3M3_VDDIO] = "vddio",
	[S5K3M3_VDDA] = "vdda",
	[S5K3M3_VDDD] = "vddd",
};
static const char * const s5k3m3_tp_menu[] = {
	"Disabled", "Solid Colour", "Colour Bars", "Fade to Grey", "PN9",
};

struct s5k3m3 {
	struct device *dev;
	const struct s5k3m3_sensor_mode *mode;
	struct regmap *regmap;
	struct v4l2_subdev sd;
	struct media_pad pad;
	struct clk *mclk;
	struct gpio_desc *reset;
	struct regulator *gyro_supply;
	struct regulator_bulk_data supplies[ARRAY_SIZE(s5k3m3_supplies)];
	struct v4l2_ctrl_handler ctrls;
	struct v4l2_ctrl *exposure, *vblank;
};

static inline struct s5k3m3 *to_s5k3m3(struct v4l2_subdev *sd)
{
	return container_of(sd, struct s5k3m3, sd);
}

static int s5k3m3_write_table(struct s5k3m3 *s, const struct cam_reg *t, size_t n)
{
	int ret = 0;
	size_t i;

	for (i = 0; i < n && !ret; i++) {
		cci_write(s->regmap, CCI_REG16(t[i].addr), t[i].val, &ret);
		if (t[i].delay_us)
			fsleep(t[i].delay_us);
	}
	return ret;
}

static int s5k3m3_power_on(struct device *dev)
{
	struct s5k3m3 *s = to_s5k3m3(dev_get_drvdata(dev));
	int ret;

	ret = regulator_enable(s->supplies[S5K3M3_VDDIO].consumer);
	if (ret)
		return ret;
	fsleep(1000);

	if (s->gyro_supply) {
		ret = regulator_enable(s->gyro_supply);
		if (ret)
			goto disable_vddio;
		fsleep(1000);
	}

	ret = regulator_enable(s->supplies[S5K3M3_VDDA].consumer);
	if (ret)
		goto disable_gyro;
	if (s->gyro_supply)
		fsleep(3000);
	ret = regulator_enable(s->supplies[S5K3M3_VDDD].consumer);
	if (ret)
		goto disable_vdda;
	fsleep(s->gyro_supply ? 3000 : 1000);

	ret = clk_prepare_enable(s->mclk);
	if (ret)
		goto disable_vddd;
	usleep_range(1000, 1500);
	gpiod_set_value_cansleep(s->reset, 0);
	usleep_range(10000, 12000);
	return 0;

disable_vddd:
	regulator_disable(s->supplies[S5K3M3_VDDD].consumer);
disable_vdda:
	regulator_disable(s->supplies[S5K3M3_VDDA].consumer);
disable_gyro:
	if (s->gyro_supply)
		regulator_disable(s->gyro_supply);
disable_vddio:
	regulator_disable(s->supplies[S5K3M3_VDDIO].consumer);
	return ret;
}

static int s5k3m3_power_off(struct device *dev)
{
	struct s5k3m3 *s = to_s5k3m3(dev_get_drvdata(dev));

	gpiod_set_value_cansleep(s->reset, 1);
	if (s->gyro_supply)
		fsleep(5000);
	clk_disable_unprepare(s->mclk);
	regulator_bulk_disable(ARRAY_SIZE(s->supplies) - 1,
			       &s->supplies[S5K3M3_VDDA]);
	if (s->gyro_supply) {
		regulator_disable(s->gyro_supply);
		fsleep(1000);
	}
	regulator_disable(s->supplies[S5K3M3_VDDIO].consumer);
	return 0;
}

static int s5k3m3_set_ctrl(struct v4l2_ctrl *ctrl)
{
	struct s5k3m3 *s = container_of(ctrl->handler, struct s5k3m3, ctrls);
	int ret = 0;

	if (ctrl->id == V4L2_CID_VBLANK) {
		s64 max = s->mode->height + ctrl->val - S5K3M3_EXP_MARGIN;

		__v4l2_ctrl_modify_range(s->exposure, s->exposure->minimum, max,
					 1, min(s->exposure->val, (s32)max));
	}
	if (!pm_runtime_get_if_in_use(s->dev))
		return 0;

	switch (ctrl->id) {
	case V4L2_CID_EXPOSURE:
		cci_write(s->regmap, S5K3M3_REG_EXPOSURE, ctrl->val, &ret);
		break;
	case V4L2_CID_ANALOGUE_GAIN:
		cci_write(s->regmap, S5K3M3_REG_AGAIN, ctrl->val, &ret);
		break;
	case V4L2_CID_VBLANK:
		cci_write(s->regmap, S5K3M3_REG_FLL, s->mode->height + ctrl->val, &ret);
		break;
	case V4L2_CID_TEST_PATTERN:
		cci_write(s->regmap, S5K3M3_REG_TEST_PATTERN, ctrl->val, &ret);
		break;
	}
	pm_runtime_put_autosuspend(s->dev);
	return ret;
}

static const struct v4l2_ctrl_ops s5k3m3_ctrl_ops = { .s_ctrl = s5k3m3_set_ctrl };

static int s5k3m3_init_ctrls(struct s5k3m3 *s)
{
	struct v4l2_ctrl_handler *h = &s->ctrls;
	struct v4l2_fwnode_device_properties props;
	struct v4l2_ctrl *c;
	u32 vb = s->mode->frame_length - s->mode->height;
	u32 hb = s->mode->line_length - s->mode->width;
	int ret;

	v4l2_ctrl_handler_init(h, 10);
	c = v4l2_ctrl_new_int_menu(h, &s5k3m3_ctrl_ops, V4L2_CID_LINK_FREQ, 0, 0,
				   &s->mode->link_frequency);
	if (c)
		c->flags |= V4L2_CTRL_FLAG_READ_ONLY;
	v4l2_ctrl_new_std(h, &s5k3m3_ctrl_ops, V4L2_CID_PIXEL_RATE,
			  s->mode->pixel_rate, s->mode->pixel_rate, 1, s->mode->pixel_rate);
	s->vblank = v4l2_ctrl_new_std(h, &s5k3m3_ctrl_ops, V4L2_CID_VBLANK, vb,
				      S5K3M3_FLL_MAX - s->mode->height, 1, vb);
	c = v4l2_ctrl_new_std(h, &s5k3m3_ctrl_ops, V4L2_CID_HBLANK, hb, hb, 1, hb);
	if (c)
		c->flags |= V4L2_CTRL_FLAG_READ_ONLY;
	/* start at full-frame exposure, software AGC converges from there */
	s->exposure = v4l2_ctrl_new_std(h, &s5k3m3_ctrl_ops, V4L2_CID_EXPOSURE, 4,
					s->mode->frame_length - S5K3M3_EXP_MARGIN, 1,
					s->mode->frame_length - S5K3M3_EXP_MARGIN);
	v4l2_ctrl_new_std(h, &s5k3m3_ctrl_ops, V4L2_CID_ANALOGUE_GAIN,
			  S5K3M3_AGAIN_MIN, S5K3M3_AGAIN_MAX, 1, S5K3M3_AGAIN_MIN * 4);
	v4l2_ctrl_new_std_menu_items(h, &s5k3m3_ctrl_ops, V4L2_CID_TEST_PATTERN,
				     ARRAY_SIZE(s5k3m3_tp_menu) - 1, 0, 0, s5k3m3_tp_menu);
	ret = v4l2_fwnode_device_parse(s->dev, &props);
	if (!ret)
		v4l2_ctrl_new_fwnode_properties(h, &s5k3m3_ctrl_ops, &props);
	if (h->error)
		return h->error;
	s->sd.ctrl_handler = h;
	return 0;
}

static int s5k3m3_write_firmware_mode(struct s5k3m3 *s)
{
	const struct firmware *fw;
	const u8 *record;
	u32 count, i;
	int ret;

	ret = request_firmware(&fw, s->mode->firmware, s->dev);
	if (ret)
		return ret;

	ret = -EINVAL;
	if (fw->size < 12 || memcmp(fw->data, "S5KREGS1", 8))
		goto release;
	count = get_unaligned_le32(fw->data + 8);
	if (!count || count > 1024 || fw->size != 12 + count * 8)
		goto release;

	for (i = 0, record = fw->data + 12; i < count; i++, record += 8) {
		u16 addr = get_unaligned_le16(record);
		u16 value = get_unaligned_le16(record + 2);
		u16 delay = get_unaligned_le16(record + 6);

		if (record[5])
			goto release;
		switch (record[4]) {
		case 0:
			if (addr || value || !delay || delay > 10000)
				goto release;
			break;
		case 2:
			if (delay || (addr == 0x0100 && value))
				goto release;
			break;
		default:
			goto release;
		}
	}

	ret = 0;
	for (i = 0, record = fw->data + 12; i < count && !ret; i++, record += 8) {
		if (record[4] == 2)
			cci_write(s->regmap, CCI_REG16(get_unaligned_le16(record)),
				  get_unaligned_le16(record + 2), &ret);
		else
			fsleep(get_unaligned_le16(record + 6));
	}

release:
	release_firmware(fw);
	return ret;
}

static int s5k3m3_enable_streams(struct v4l2_subdev *sd, struct v4l2_subdev_state *st,
				 u32 pad, u64 streams)
{
	struct s5k3m3 *s = to_s5k3m3(sd);
	int ret;

	ret = pm_runtime_resume_and_get(s->dev);
	if (ret)
		return ret;
	if (s->mode->firmware) {
		ret = s5k3m3_write_firmware_mode(s);
		if (!ret && s->mode == &s5k3m3_tele_mode) {
			cci_write(s->regmap, CCI_REG16(0x30e4), 0x2b, &ret);
			cci_write(s->regmap, CCI_REG16(0x30e2), 1, &ret);
		}
	} else {
		ret = s5k3m3_write_table(s, s5k3m3_init_regs, ARRAY_SIZE(s5k3m3_init_regs));
		if (!ret)
			ret = s5k3m3_write_table(s, s5k3m3_mode_regs,
						 ARRAY_SIZE(s5k3m3_mode_regs));
	}
	if (!ret)
		ret = __v4l2_ctrl_handler_setup(&s->ctrls);
	if (!ret)
		ret = cci_write(s->regmap, S5K3M3_REG_MODE_SELECT, 0x0100, NULL);
	if (ret) {
		dev_err(s->dev, "stream on failed: %d\n", ret);
		pm_runtime_put_autosuspend(s->dev);
	}
	return ret;
}

static int s5k3m3_disable_streams(struct v4l2_subdev *sd, struct v4l2_subdev_state *st,
				  u32 pad, u64 streams)
{
	struct s5k3m3 *s = to_s5k3m3(sd);

	int ret;

	ret = cci_write(s->regmap, S5K3M3_REG_MODE_SELECT, 0, NULL);
	if (ret) {
		dev_err(s->dev, "failed to put sensor in standby: %d\n", ret);
		pm_runtime_put_sync_suspend(s->dev);
	} else {
		pm_runtime_put_autosuspend(s->dev);
	}
	return 0;
}

static void s5k3m3_fill_fmt(struct v4l2_subdev *sd, struct v4l2_mbus_framefmt *f)
{
	const struct s5k3m3_sensor_mode *mode = to_s5k3m3(sd)->mode;

	f->code = S5K3M3_MBUS_CODE;
	f->width = mode->width;
	f->height = mode->height;
	f->field = V4L2_FIELD_NONE;
	f->colorspace = V4L2_COLORSPACE_RAW;
	f->ycbcr_enc = V4L2_YCBCR_ENC_601;
	f->quantization = V4L2_QUANTIZATION_FULL_RANGE;
	f->xfer_func = V4L2_XFER_FUNC_NONE;
}

static int s5k3m3_set_fmt(struct v4l2_subdev *sd,
			  struct v4l2_subdev_state *st,
			  struct v4l2_subdev_format *fmt)
{
	s5k3m3_fill_fmt(sd, &fmt->format);
	*v4l2_subdev_state_get_format(st, 0) = fmt->format;
	return 0;
}

static int s5k3m3_enum_mbus_code(struct v4l2_subdev *sd, struct v4l2_subdev_state *st,
				 struct v4l2_subdev_mbus_code_enum *code)
{
	if (code->index)
		return -EINVAL;
	code->code = S5K3M3_MBUS_CODE;
	return 0;
}

static int s5k3m3_enum_frame_size(struct v4l2_subdev *sd, struct v4l2_subdev_state *st,
				  struct v4l2_subdev_frame_size_enum *fse)
{
	const struct s5k3m3_sensor_mode *mode = to_s5k3m3(sd)->mode;

	if (fse->index || fse->code != S5K3M3_MBUS_CODE)
		return -EINVAL;
	fse->min_width = mode->width;
	fse->max_width = mode->width;
	fse->min_height = mode->height;
	fse->max_height = mode->height;
	return 0;
}

static int s5k3m3_get_selection(struct v4l2_subdev *sd,
				struct v4l2_subdev_state *st,
				struct v4l2_subdev_selection *sel)
{
	const struct s5k3m3_sensor_mode *mode = to_s5k3m3(sd)->mode;

	switch (sel->target) {
	case V4L2_SEL_TGT_CROP:		/* analogue crop of the mode (0x0344..0x034a) */
		sel->r.left = mode->crop_left;
		sel->r.top = mode->crop_top;
		sel->r.width = mode->width;
		sel->r.height = mode->height;
		return 0;
	case V4L2_SEL_TGT_CROP_DEFAULT:
	case V4L2_SEL_TGT_CROP_BOUNDS:	/* active pixel array */
	case V4L2_SEL_TGT_NATIVE_SIZE:
		sel->r.left = 0;
		sel->r.top = 0;
		sel->r.width = 4224;
		sel->r.height = 3136;
		return 0;
	}
	return -EINVAL;
}

static int s5k3m3_init_state(struct v4l2_subdev *sd, struct v4l2_subdev_state *st)
{
	s5k3m3_fill_fmt(sd, v4l2_subdev_state_get_format(st, 0));
	return 0;
}

static int s5k3m3_get_frame_desc(struct v4l2_subdev *sd, unsigned int pad,
				struct v4l2_mbus_frame_desc *fd)
{
	if (pad)
		return -EINVAL;

	*fd = (struct v4l2_mbus_frame_desc) {
		.type = V4L2_MBUS_FRAME_DESC_TYPE_CSI2,
		.num_entries = 1,
		.entry[0] = {
			.pixelcode = S5K3M3_MBUS_CODE,
			.bus.csi2 = { .dt = MIPI_CSI2_DT_RAW10 },
		},
	};

	if (to_s5k3m3(sd)->mode == &s5k3m3_tele_mode)
		fd->entry[fd->num_entries++] = (struct v4l2_mbus_frame_desc_entry) {
			.flags = V4L2_MBUS_FRAME_DESC_FL_LEN_MAX,
			.stream = 1,
			.pixelcode = MEDIA_BUS_FMT_META_8,
			.length = (128 * 10 / 8) * 736,
			.bus.csi2 = { .vc = 1, .dt = MIPI_CSI2_DT_RAW10 },
		};

	return 0;
}

static const struct v4l2_subdev_pad_ops s5k3m3_pad_ops = {
	.get_frame_desc = s5k3m3_get_frame_desc,
	.enum_mbus_code = s5k3m3_enum_mbus_code,
	.enum_frame_size = s5k3m3_enum_frame_size,
	.get_fmt = v4l2_subdev_get_fmt,
	.set_fmt = s5k3m3_set_fmt,
	.get_selection = s5k3m3_get_selection,
	.enable_streams = s5k3m3_enable_streams,
	.disable_streams = s5k3m3_disable_streams,
};

static const struct v4l2_subdev_video_ops s5k3m3_video_ops = {
	.s_stream = v4l2_subdev_s_stream_helper,
};

static const struct v4l2_subdev_ops s5k3m3_ops = {
	.video = &s5k3m3_video_ops,
	.pad = &s5k3m3_pad_ops,
};

static const struct v4l2_subdev_internal_ops s5k3m3_internal_ops = {
	.init_state = s5k3m3_init_state,
};

static int s5k3m3_read_chip_id(struct s5k3m3 *s, u64 *id)
{
	struct i2c_client *client = v4l2_get_subdevdata(&s->sd);
	u8 address[2] = { 0, 0 };
	u8 value[2];
	struct i2c_msg select = {
		.addr = client->addr,
		.len = sizeof(address),
		.buf = address,
	};
	struct i2c_msg read = {
		.addr = client->addr,
		.flags = I2C_M_RD,
		.len = sizeof(value),
		.buf = value,
	};
	int ret;

	if (s->mode != &s5k3m3_ultrawide_mode)
		return cci_read(s->regmap, S5K3M3_REG_CHIP_ID, id, NULL);

	/*
	 * SUN13BS1 can stall the CCI repeated START at cold probe.
	 * Insert a STOP between selecting the ID register and reading it.
	 * Keep both transfers under the adapter lock to preserve the pointer.
	 */
	i2c_lock_bus(client->adapter, I2C_LOCK_SEGMENT);
	ret = __i2c_transfer(client->adapter, &select, 1);
	if (ret == 1)
		ret = __i2c_transfer(client->adapter, &read, 1);
	i2c_unlock_bus(client->adapter, I2C_LOCK_SEGMENT);
	if (ret != 1)
		return ret < 0 ? ret : -EIO;

	*id = get_unaligned_be16(value);
	return 0;
}

static int s5k3m3_check_hw(struct s5k3m3 *s)
{
	/* Retry a transient CCI timeout after the rails have had time to fall. */
	static const unsigned int retry_us[] = { 10000, 120000, 500000 };
	const bool ultrawide = s->mode == &s5k3m3_ultrawide_mode;
	const unsigned int retries = ultrawide ? ARRAY_SIZE(retry_us) : 1;
	struct fwnode_handle *ep;
	struct v4l2_fwnode_endpoint bus = { .bus_type = V4L2_MBUS_CSI2_DPHY };
	u64 id = 0;
	int attempt, ret;

	ep = fwnode_graph_get_next_endpoint(dev_fwnode(s->dev), NULL);
	if (!ep)
		return -EPROBE_DEFER;
	ret = v4l2_fwnode_endpoint_alloc_parse(ep, &bus);
	fwnode_handle_put(ep);
	if (ret)
		return ret;
	if (bus.bus.mipi_csi2.num_data_lanes != 4)
		ret = dev_err_probe(s->dev, -EINVAL, "need 4 data lanes\n");
	v4l2_fwnode_endpoint_free(&bus);
	if (ret)
		return ret;

	for (attempt = 0; attempt <= retries; attempt++) {
		ret = s5k3m3_power_on(s->dev);
		if (ret)
			return ret;

		ret = s5k3m3_read_chip_id(s, &id);
		if (!ret && id == S5K3M3_CHIP_ID) {
			if (attempt && ultrawide)
				dev_info(s->dev, "chip ID read succeeded after %d retries\n", attempt);
			return 0;
		}
		s5k3m3_power_off(s->dev);
		if (ret != -ETIMEDOUT || attempt == retries)
			break;

		dev_dbg(s->dev, "chip ID timed out, restarting sensor\n");
		fsleep(retry_us[attempt]);
	}

	return dev_err_probe(s->dev, ret ?: -ENODEV, "chip ID %#llx\n", id);
}

static int s5k3m3_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct s5k3m3 *s;
	unsigned int i;
	int ret;

	s = devm_kzalloc(dev, sizeof(*s), GFP_KERNEL);
	if (!s)
		return -ENOMEM;
	s->dev = dev;
	s->mode = device_get_match_data(dev);
	if (!s->mode)
		s->mode = &s5k3m3_default_mode;
	v4l2_i2c_subdev_init(&s->sd, client, &s5k3m3_ops);
	s->sd.internal_ops = &s5k3m3_internal_ops;

	s->regmap = devm_cci_regmap_init_i2c(client, 16);
	if (IS_ERR(s->regmap))
		return PTR_ERR(s->regmap);
	s->mclk = devm_clk_get(dev, NULL);
	if (IS_ERR(s->mclk))
		return dev_err_probe(dev, PTR_ERR(s->mclk), "no clock\n");
	ret = clk_set_rate(s->mclk, s->mode->mclk_frequency);
	if (ret)
		return ret;
	s->reset = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(s->reset))
		return dev_err_probe(dev, PTR_ERR(s->reset), "no reset gpio\n");
	for (i = 0; i < ARRAY_SIZE(s5k3m3_supplies); i++)
		s->supplies[i].supply = s5k3m3_supplies[i];
	ret = devm_regulator_bulk_get(dev, ARRAY_SIZE(s->supplies), s->supplies);
	if (ret)
		return ret;

	s->gyro_supply = devm_regulator_get_optional(dev, "vddgyro");
	if (IS_ERR(s->gyro_supply)) {
		ret = PTR_ERR(s->gyro_supply);
		if (ret != -ENODEV)
			return dev_err_probe(dev, ret, "failed to get gyro supply\n");
		s->gyro_supply = NULL;
	}

	ret = s5k3m3_check_hw(s);
	if (ret)
		return ret;

	ret = s5k3m3_init_ctrls(s);
	if (ret)
		goto err_power;
	s->sd.flags |= V4L2_SUBDEV_FL_HAS_DEVNODE;
	s->sd.entity.function = MEDIA_ENT_F_CAM_SENSOR;
	s->pad.flags = MEDIA_PAD_FL_SOURCE;
	ret = media_entity_pads_init(&s->sd.entity, 1, &s->pad);
	if (ret)
		goto err_ctrls;
	s->sd.state_lock = s->ctrls.lock;
	ret = v4l2_subdev_init_finalize(&s->sd);
	if (ret)
		goto err_entity;

	pm_runtime_set_active(dev);
	pm_runtime_set_autosuspend_delay(dev, 1000);
	pm_runtime_use_autosuspend(dev);
	pm_runtime_mark_last_busy(dev);
	pm_runtime_enable(dev);
	ret = v4l2_async_register_subdev_sensor(&s->sd);
	if (ret)
		goto err_pm;
	pm_runtime_idle(dev);
	return 0;

err_pm:
	pm_runtime_disable(dev);
	pm_runtime_dont_use_autosuspend(dev);
	pm_runtime_set_suspended(dev);
	v4l2_subdev_cleanup(&s->sd);
err_entity:
	media_entity_cleanup(&s->sd.entity);
err_ctrls:
	v4l2_ctrl_handler_free(&s->ctrls);
err_power:
	s5k3m3_power_off(dev);
	return ret;
}

static void s5k3m3_remove(struct i2c_client *client)
{
	struct v4l2_subdev *sd = i2c_get_clientdata(client);
	struct s5k3m3 *s = to_s5k3m3(sd);

	v4l2_async_unregister_subdev(sd);
	v4l2_subdev_cleanup(sd);
	media_entity_cleanup(&sd->entity);
	v4l2_ctrl_handler_free(&s->ctrls);
	pm_runtime_disable(&client->dev);
	pm_runtime_dont_use_autosuspend(&client->dev);
	if (!pm_runtime_status_suspended(&client->dev))
		s5k3m3_power_off(&client->dev);
	pm_runtime_set_suspended(&client->dev);
}

static DEFINE_RUNTIME_DEV_PM_OPS(s5k3m3_pm_ops, s5k3m3_power_off, s5k3m3_power_on, NULL);

static const struct of_device_id s5k3m3_of_match[] = {
	{ .compatible = "samsung,s5k3m3", .data = &s5k3m3_default_mode },
	{ .compatible = "sony,sem12bs4-s5k3m3", .data = &s5k3m3_tele_mode },
	{ .compatible = "sony,sun13bs1-s5k3m3", .data = &s5k3m3_ultrawide_mode },
	{ }
};
MODULE_DEVICE_TABLE(of, s5k3m3_of_match);

static struct i2c_driver s5k3m3_driver = {
	.driver = {
		.name = "s5k3m3",
		.of_match_table = s5k3m3_of_match,
		.pm = pm_ptr(&s5k3m3_pm_ops),
	},
	.probe = s5k3m3_probe,
	.remove = s5k3m3_remove,
};
module_i2c_driver(s5k3m3_driver);

MODULE_DESCRIPTION("Samsung S5K3M3 image sensor driver");
MODULE_LICENSE("GPL");
MODULE_FIRMWARE(S5K3M3_TELE_FIRMWARE);

MODULE_FIRMWARE(S5K3M3_ULTRAWIDE_FIRMWARE);
