// SPDX-License-Identifier: GPL-2.0-only
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/nvmem-provider.h>
#include <linux/pm_runtime.h>
#include <linux/of.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/unaligned.h>
#include <media/v4l2-async.h>
#include <media/v4l2-cci.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-subdev.h>

#define VULTURE_MODE		CCI_REG8(0x6018)
#define VULTURE_MODULE		CCI_REG8(0x6019)
#define VULTURE_SERVO		CCI_REG8(0x6020)
#define VULTURE_STATUS		CCI_REG8(0x6024)
#define VULTURE_CMD		CCI_REG32(0x6080)
#define VULTURE_ARG		CCI_REG32(0x6084)
#define VULTURE_SET_POSITION	CCI_REG32(0x6180)
#define VULTURE_GET_POSITION	CCI_REG32(0x6188)
#define VULTURE_SPI_ADDRESS	CCI_REG16(0xfff0)
#define VULTURE_SPI_LENGTH	CCI_REG16(0xfff2)
#define VULTURE_SPI_READ	CCI_REG8(0xfff4)
#define VULTURE_MAX_FOCUS	1023

struct vulture_profile {
	const char *calibration_name;
	u16 calibration_size;
	u16 oscillator_offset;
	u8 module;
};

struct vulture_vcm {
	struct v4l2_subdev sd;
	struct v4l2_ctrl_handler controls;
	const struct vulture_profile *profile;
	struct i2c_client *eeprom;
	struct device *sensor;
	struct regmap *map;
	struct regmap *eeprom_map;
	u8 *calibration;
	bool calibrated;
	u16 near_limit;
	u16 far_limit;
};

static int vulture_ready(struct vulture_vcm *vcm, int *err)
{
	u64 status;
	int ret;

	if (*err)
		return *err;

	ret = read_poll_timeout(cci_read, *err, *err || status == 1 ||
				status == 0xff, 2000, 1000000, false,
				vcm->map, VULTURE_STATUS, &status, NULL);
	if (!*err)
		*err = ret ?: (status == 0xff ? -EIO : 0);
	return *err;
}

static void vulture_command(struct vulture_vcm *vcm, u32 command, u32 argument,
			     int *err)
{
	cci_write(vcm->map, VULTURE_CMD, command, err);
	cci_write(vcm->map, VULTURE_ARG, argument, err);
}

static void vulture_bridge_start(struct vulture_vcm *vcm, u16 offset, u16 size,
				  int *err)
{
	cci_write(vcm->eeprom_map, VULTURE_SPI_ADDRESS, offset, err);
	cci_write(vcm->eeprom_map, VULTURE_SPI_LENGTH, size, err);
	vulture_command(vcm, 0x1082e8e1, 0x10008160, err);
	cci_write(vcm->eeprom_map, VULTURE_SPI_READ, 1, err);
}

static int vulture_prepare_calibration(struct vulture_vcm *vcm)
{
	const struct vulture_profile *profile = vcm->profile;
	u64 osc = vcm->calibrated ? vcm->calibration[profile->oscillator_offset] : 0;
	int stop, ret = 0;

	vulture_command(vcm, 0xc800b4e1, 0, &ret);
	vulture_ready(vcm, &ret);
	vulture_command(vcm, 0xc800b0e1, 1, &ret);
	vulture_ready(vcm, &ret);
	if (!vcm->calibrated) {
		vulture_bridge_start(vcm, profile->oscillator_offset, 1, &ret);
		fsleep(1000);
		vulture_ready(vcm, &ret);
		vulture_command(vcm, 0xc800b4e1, 0x51, &ret);
		fsleep(1000);
		cci_write(vcm->map, CCI_REG8(0), 0, &ret);
		cci_read(vcm->eeprom_map, CCI_REG8(0), &osc, &ret);
		stop = cci_write(vcm->eeprom_map, VULTURE_SPI_READ, 0, NULL);
		ret = ret ?: stop;
	}
	if (ret)
		return ret;
	if (osc == 0 || osc == 0xff)
		return -ENODATA;

	vulture_command(vcm, 0x10868ce1, 0x04068180, &ret);
	vulture_ready(vcm, &ret);
	vulture_command(vcm, 0x108690e1, 0x04068180, &ret);
	vulture_ready(vcm, &ret);
	vulture_command(vcm, 0xc800b4e1, osc / 2, &ret);
	fsleep(1000);
	vulture_ready(vcm, &ret);

	return ret;
}

static int vulture_read_calibration(struct vulture_vcm *vcm)
{
	const struct vulture_profile *profile = vcm->profile;
	unsigned int offset;
	int stop, ret = 0;

	vulture_bridge_start(vcm, 0, profile->calibration_size, &ret);
	fsleep(250000);
	vulture_ready(vcm, &ret);
	cci_write(vcm->map, CCI_REG8(0), 0, &ret);
	for (offset = 0; !ret && offset < profile->calibration_size; offset += 12)
		ret = regmap_bulk_read(vcm->eeprom_map, offset,
				       vcm->calibration + offset,
				       min(12U, profile->calibration_size - offset));
	stop = cci_write(vcm->eeprom_map, VULTURE_SPI_READ, 0, NULL);
	if (ret || stop)
		return ret ?: stop;

	vcm->far_limit = get_unaligned_be16(vcm->calibration + 0x84);
	vcm->near_limit = get_unaligned_be16(vcm->calibration + 0x88);
	if (!vcm->far_limit || vcm->far_limit >= vcm->near_limit ||
	    vcm->near_limit > VULTURE_MAX_FOCUS)
		return -ENODATA;

	vcm->calibrated = true;
	return 0;
}

static void vulture_power_down(struct vulture_vcm *vcm)
{
	cci_write(vcm->map, VULTURE_SERVO, 0, NULL);
	cci_write(vcm->map, VULTURE_MODE, 0, NULL);
	cci_write(vcm->map, VULTURE_MODULE, 0, NULL);
}

static int vulture_resume_result(int error)
{
	/*
	 * The PM core leaves a failed resume suspended and releases the
	 * sensor power dependency. Let the next open retry a hardware
	 * timeout once the module has settled or been power cycled.
	 */
	return error == -ETIMEDOUT ? -EAGAIN : error;
}

static int vulture_runtime_resume(struct device *dev)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct vulture_vcm *vcm = container_of(sd, struct vulture_vcm, sd);
	int ret = 0;

	vulture_ready(vcm, &ret);
	if (ret)
		return vulture_resume_result(ret);

	/*
	 * The SPI bridge and focus servo use separate sessions. Exit
	 * calibration mode before starting the servo, even on a warm reopen.
	 */
	cci_write(vcm->map, VULTURE_MODULE, vcm->profile->module, &ret);
	cci_write(vcm->map, VULTURE_MODE, 0x10, &ret);
	vulture_ready(vcm, &ret);
	if (!ret)
		ret = vulture_prepare_calibration(vcm);
	if (!ret && !vcm->calibrated)
		ret = vulture_read_calibration(vcm);
	if (ret) {
		dev_err(dev, "lens calibration access failed: %d\n", ret);
		vulture_power_down(vcm);
		return vulture_resume_result(ret);
	}

	cci_write(vcm->map, VULTURE_MODE, 0, &ret);
	cci_write(vcm->map, VULTURE_MODULE, 0, &ret);
	vulture_ready(vcm, &ret);
	cci_write(vcm->map, VULTURE_MODULE, vcm->profile->module, &ret);
	cci_write(vcm->map, VULTURE_MODE, 0x10, &ret);
	vulture_ready(vcm, &ret);

	vulture_command(vcm, 0xc800b4e1, 0, &ret);
	vulture_ready(vcm, &ret);
	vulture_command(vcm, 0xc800b0e1, 1, &ret);
	vulture_ready(vcm, &ret);
	if (!ret)
		fsleep(1000);
	cci_write(vcm->map, CCI_REG8(0xf011), 0, &ret);

	/* Keep the vendor power-up-to-servo settling interval. */
	if (!ret)
		fsleep(38000);
	vulture_ready(vcm, &ret);
	cci_write(vcm->map, VULTURE_SERVO, 1, &ret);
	vulture_ready(vcm, &ret);
	if (!ret && get_unaligned_be16(vcm->calibration + 0x1e) >= 3) {
		cci_write(vcm->map, CCI_REG16(0x61bc), 0x1483, &ret);
		fsleep(50000);
		cci_write(vcm->map, CCI_REG8(0x615f), 0x10, &ret);
	}
	cci_write(vcm->map, CCI_REG8(0x60d6), 1, &ret);
	vulture_ready(vcm, &ret);
	cci_write(vcm->map, CCI_REG8(0x6023), 0, &ret);
	vulture_ready(vcm, &ret);
	if (ret) {
		dev_err(dev, "lens initialization failed: %d\n", ret);
		vulture_power_down(vcm);
	}
	return vulture_resume_result(ret);
}

static int vulture_runtime_suspend(struct device *dev)
{
	struct v4l2_subdev *sd = dev_get_drvdata(dev);
	struct vulture_vcm *vcm = container_of(sd, struct vulture_vcm, sd);

	vulture_power_down(vcm);
	return 0;
}

static int vulture_resume_and_get(struct vulture_vcm *vcm)
{
	int ret = pm_runtime_resume_and_get(vcm->sd.dev);

	/*
	 * A failed consumer resume drops its supplier references without
	 * requesting idle. Allow the camera module to power down before
	 * the next open retries the actuator initialization.
	 */
	if (ret == -EAGAIN)
		pm_request_idle(vcm->sensor);
	return ret;
}

static int vulture_set_focus(struct v4l2_ctrl *ctrl)
{
	struct vulture_vcm *vcm = container_of(ctrl->handler, struct vulture_vcm,
					       controls);
	struct device *dev = vcm->sd.dev;
	unsigned int target;
	int ret;

	ret = vulture_resume_and_get(vcm);
	if (ret < 0)
		return ret;
	target = vcm->far_limit +
		 DIV_ROUND_CLOSEST(ctrl->val * (vcm->near_limit - vcm->far_limit),
				   VULTURE_MAX_FOCUS);
	vulture_ready(vcm, &ret);
	cci_write(vcm->map, VULTURE_SET_POSITION, (target << 16) | 0x0400, &ret);
	vulture_ready(vcm, &ret);
	pm_runtime_put_autosuspend(dev);
	return ret;
}

static int vulture_get_focus(struct v4l2_ctrl *ctrl)
{
	struct vulture_vcm *vcm = container_of(ctrl->handler, struct vulture_vcm,
					       controls);
	struct device *dev = vcm->sd.dev;
	unsigned int position;
	u64 value;
	int ret;

	ret = vulture_resume_and_get(vcm);
	if (ret < 0)
		return ret;
	ret = cci_read(vcm->map, VULTURE_GET_POSITION, &value, NULL);
	if (!ret) {
		position = clamp_t(unsigned int, (value >> 16) & VULTURE_MAX_FOCUS,
				   vcm->far_limit, vcm->near_limit);
		ctrl->val = DIV_ROUND_CLOSEST((position - vcm->far_limit) *
					     VULTURE_MAX_FOCUS,
					     vcm->near_limit - vcm->far_limit);
	}
	pm_runtime_put_autosuspend(dev);
	return ret;
}

static const struct v4l2_ctrl_ops vulture_ctrl_ops = {
	.g_volatile_ctrl = vulture_get_focus,
	.s_ctrl = vulture_set_focus,
};

static int vulture_open(struct v4l2_subdev *sd, struct v4l2_subdev_fh *fh)
{
	struct vulture_vcm *vcm = container_of(sd, struct vulture_vcm, sd);

	return vulture_resume_and_get(vcm);
}

static int vulture_close(struct v4l2_subdev *sd, struct v4l2_subdev_fh *fh)
{
	pm_runtime_put_autosuspend(sd->dev);
	return 0;
}

static const struct v4l2_subdev_internal_ops vulture_internal_ops = {
	.open = vulture_open,
	.close = vulture_close,
};

static const struct v4l2_subdev_ops vulture_subdev_ops;

static int vulture_nvmem_read(void *priv, unsigned int offset, void *buffer,
			       size_t bytes)
{
	struct vulture_vcm *vcm = priv;
	int ret;

	ret = vulture_resume_and_get(vcm);
	if (ret < 0)
		return ret;
	memcpy(buffer, vcm->calibration + offset, bytes);
	pm_runtime_put_autosuspend(vcm->sd.dev);
	return 0;
}

/*
 * The lens controller shares the camera module's power sequence, including
 * its clock and reset. Resolve the sensor through its existing lens-focus
 * reference and keep the module powered while the lens is active.
 */
static void vulture_put_sensor(void *data)
{
	put_device(data);
}

static int vulture_link_module_power(struct i2c_client *client,
				     struct vulture_vcm *vcm)
{
	struct device *dev = &client->dev;
	struct device_node *bus = dev->of_node->parent;

	for_each_available_child_of_node_scoped(bus, node) {
		struct device_node *lens __free(device_node) =
			of_parse_phandle(node, "lens-focus", 0);
		struct device *sensor;
		struct device_link *link;

		if (lens != dev->of_node)
			continue;

		sensor = bus_find_device_by_of_node(&i2c_bus_type, node);
		if (!sensor)
			return -EPROBE_DEFER;

		link = device_link_add(dev, sensor, DL_FLAG_PM_RUNTIME |
				       DL_FLAG_AUTOREMOVE_CONSUMER);
		if (!link) {
			put_device(sensor);
			return -EINVAL;
		}

		vcm->sensor = sensor;
		return devm_add_action_or_reset(dev, vulture_put_sensor, sensor);
	}

	return -ENODEV;
}

static int vulture_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct nvmem_config config = {
		.dev = dev,
		.type = NVMEM_TYPE_EEPROM,
		.word_size = 1,
		.stride = 1,
		.read_only = true,
		.reg_read = vulture_nvmem_read,
	};
	struct nvmem_device *nvmem;
	struct v4l2_ctrl *focus;
	struct vulture_vcm *vcm;
	int ret;

	vcm = devm_kzalloc(dev, sizeof(*vcm), GFP_KERNEL);
	if (!vcm)
		return -ENOMEM;
	vcm->profile = device_get_match_data(dev);
	vcm->calibration = devm_kmalloc(dev, vcm->profile->calibration_size,
				       GFP_KERNEL);
	if (!vcm->calibration)
		return -ENOMEM;

	ret = vulture_link_module_power(client, vcm);
	if (ret)
		return dev_err_probe(dev, ret, "camera module power unavailable\n");
	vcm->eeprom = devm_i2c_new_dummy_device(dev, client->adapter, 0x50);
	if (IS_ERR(vcm->eeprom))
		return PTR_ERR(vcm->eeprom);
	vcm->eeprom_map = devm_cci_regmap_init_i2c(vcm->eeprom, 16);
	if (IS_ERR(vcm->eeprom_map))
		return PTR_ERR(vcm->eeprom_map);
	vcm->map = devm_cci_regmap_init_i2c(client, 16);
	if (IS_ERR(vcm->map))
		return PTR_ERR(vcm->map);

	v4l2_i2c_subdev_init(&vcm->sd, client, &vulture_subdev_ops);
	vcm->sd.flags |= V4L2_SUBDEV_FL_HAS_DEVNODE;
	vcm->sd.internal_ops = &vulture_internal_ops;
	vcm->sd.entity.function = MEDIA_ENT_F_LENS;
	ret = media_entity_pads_init(&vcm->sd.entity, 0, NULL);
	if (ret)
		return ret;
	v4l2_ctrl_handler_init(&vcm->controls, 1);
	focus = v4l2_ctrl_new_std(&vcm->controls, &vulture_ctrl_ops,
				  V4L2_CID_FOCUS_ABSOLUTE, 0, VULTURE_MAX_FOCUS, 1, 0);
	if (focus)
		focus->flags |= V4L2_CTRL_FLAG_VOLATILE | V4L2_CTRL_FLAG_EXECUTE_ON_WRITE;
	ret = vcm->controls.error;
	if (ret)
		goto cleanup;
	vcm->sd.ctrl_handler = &vcm->controls;

	/* A previous probe instance may have left a runtime-resume error. */
	ret = pm_runtime_set_suspended(dev);
	if (ret)
		goto cleanup;
	pm_runtime_set_autosuspend_delay(dev, 1000);
	pm_runtime_use_autosuspend(dev);
	pm_runtime_enable(dev);
	config.name = vcm->profile->calibration_name;
	config.id = NVMEM_DEVID_NONE;
	config.size = vcm->profile->calibration_size;
	config.priv = vcm;
	nvmem = devm_nvmem_register(dev, &config);
	if (IS_ERR(nvmem)) {
		ret = PTR_ERR(nvmem);
		goto disable_pm;
	}
	ret = v4l2_async_register_subdev(&vcm->sd);
	if (ret)
		goto disable_pm;
	return 0;

disable_pm:
	pm_runtime_disable(dev);
	if (!pm_runtime_status_suspended(dev))
		vulture_runtime_suspend(dev);
cleanup:
	v4l2_ctrl_handler_free(&vcm->controls);
	media_entity_cleanup(&vcm->sd.entity);
	return ret;
}

static void vulture_remove(struct i2c_client *client)
{
	struct v4l2_subdev *sd = i2c_get_clientdata(client);
	struct vulture_vcm *vcm = container_of(sd, struct vulture_vcm, sd);

	v4l2_async_unregister_subdev(sd);
	pm_runtime_disable(&client->dev);
	if (!pm_runtime_status_suspended(&client->dev))
		vulture_runtime_suspend(&client->dev);
	v4l2_ctrl_handler_free(&vcm->controls);
	media_entity_cleanup(&sd->entity);
}

static const struct vulture_profile vulture_wide = {
	.calibration_name = "xperia5-main-calibration",
	.calibration_size = 0x1600,
	.oscillator_offset = 0x1416,
	.module = 0x87,
};

static const struct vulture_profile vulture_tele = {
	.calibration_name = "xperia5-tele-calibration",
	.calibration_size = 0x1000,
	.oscillator_offset = 0x0e16,
	.module = 0x85,
};

static const struct of_device_id vulture_of_match[] = {
	{ .compatible = "sony,sem12bc3-vcm", .data = &vulture_wide },
	{ .compatible = "sony,sem12bs4-vcm", .data = &vulture_tele },
	{ }
};
MODULE_DEVICE_TABLE(of, vulture_of_match);

static DEFINE_RUNTIME_DEV_PM_OPS(vulture_pm_ops, vulture_runtime_suspend,
				 vulture_runtime_resume, NULL);

static struct i2c_driver vulture_driver = {
	.driver = {
		.name = "sony-vulture-vcm",
		.of_match_table = vulture_of_match,
		.pm = pm_ptr(&vulture_pm_ops),
	},
	.probe = vulture_probe,
	.remove = vulture_remove,
};
module_i2c_driver(vulture_driver);

MODULE_DESCRIPTION("Sony Xperia 5 Vulture camera lens controller");
MODULE_LICENSE("GPL");
