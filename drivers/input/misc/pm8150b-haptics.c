// SPDX-License-Identifier: GPL-2.0-only
/*
 * PM8150B LRA force feedback. Register definitions and configuration sequence
 * follow Qualcomm's downstream qti-haptics driver.
 */
#include <linux/bitfield.h>
#include <linux/input.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/mod_devicetable.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/workqueue.h>

#define HAP_TYPE	0x04
#define HAP_SUBTYPE	0x05
#define HAP_STATUS	0x0a
#define HAP_SHORT	BIT(3)
#define HAP_ENABLE	0x46
#define HAP_ENABLE_CTL3	0x4a
#define HAP_RES_CTRL	0x4b
#define HAP_ACTUATOR	0x4c
#define HAP_SHAPE	0x4d
#define HAP_SOURCE	0x4e
#define HAP_RES_CFG	0x4f
#define HAP_VMAX	0x51
#define HAP_CURRENT	0x52
#define HAP_RATE_LSB	0x54
#define HAP_RATE_MSB	0x55
#define HAP_CLEAR_SHORT	0x59
#define HAP_PLAY	0x70
#define HAP_ON		BIT(7)
#define HAP_VMAX_MASK	GENMASK(5, 1)
#define HAP_VMAX_STEP	116
#define HAP_RATE_STEP	5

struct pm8150b_haptics {
	struct device *dev;
	struct regmap *map;
	unsigned int base;
	unsigned int max_steps;
	unsigned int magnitude;
	bool shorted;
	bool stopping;
	struct mutex lock;
	struct work_struct playback;
	struct delayed_work deadline;
};

static int hap_write(struct pm8150b_haptics *hap, unsigned int reg, unsigned int value)
{
	return regmap_write(hap->map, hap->base + reg, value);
}

static int hap_stop(struct pm8150b_haptics *hap)
{
	int play = hap_write(hap, HAP_PLAY, 0);
	int enable = hap_write(hap, HAP_ENABLE, 0);

	if (play || enable)
		dev_err(hap->dev, "Could not stop LRA: play=%d enable=%d\n", play, enable);
	return play ?: enable;
}

static void hap_deadline(struct work_struct *work)
{
	struct pm8150b_haptics *hap = container_of(to_delayed_work(work),
						  struct pm8150b_haptics, deadline);

	mutex_lock(&hap->lock);
	hap_stop(hap);
	mutex_unlock(&hap->lock);
}

static void hap_playback(struct work_struct *work)
{
	struct pm8150b_haptics *hap = container_of(work, struct pm8150b_haptics,
						  playback);
	unsigned int magnitude = READ_ONCE(hap->magnitude);
	unsigned int steps;
	int ret;

	mutex_lock(&hap->lock);
	if (!magnitude || hap->shorted || READ_ONCE(hap->stopping)) {
		cancel_delayed_work(&hap->deadline);
		hap_stop(hap);
		goto unlock;
	}

	steps = clamp_t(unsigned int, DIV_ROUND_CLOSEST(magnitude * hap->max_steps,
						       U16_MAX), 1, hap->max_steps);
	ret = regmap_update_bits(hap->map, hap->base + HAP_VMAX, HAP_VMAX_MASK,
				 FIELD_PREP(HAP_VMAX_MASK, steps));
	if (!ret)
		ret = hap_write(hap, HAP_ENABLE, HAP_ON);
	if (!ret)
		ret = hap_write(hap, HAP_PLAY, HAP_ON);
	if (ret) {
		dev_err(hap->dev, "Could not start LRA: %d\n", ret);
		hap_stop(hap);
	} else {
		mod_delayed_work(system_wq, &hap->deadline, msecs_to_jiffies(1000));
	}
unlock:
	mutex_unlock(&hap->lock);
}

static int hap_effect(struct input_dev *input, void *data, struct ff_effect *effect)
{
	struct pm8150b_haptics *hap = data;
	unsigned int strength = max(effect->u.rumble.strong_magnitude,
				    effect->u.rumble.weak_magnitude);

	if (!READ_ONCE(hap->stopping)) {
		WRITE_ONCE(hap->magnitude, strength);
		schedule_work(&hap->playback);
	}
	return 0;
}

static void hap_quiesce(struct pm8150b_haptics *hap)
{
	WRITE_ONCE(hap->magnitude, 0);
	cancel_work_sync(&hap->playback);
	cancel_delayed_work_sync(&hap->deadline);
	mutex_lock(&hap->lock);
	hap_stop(hap);
	mutex_unlock(&hap->lock);
}

static void hap_input_close(struct input_dev *input)
{
	hap_quiesce(input_get_drvdata(input));
}

static irqreturn_t hap_short_irq(int irq, void *data)
{
	struct pm8150b_haptics *hap = data;
	unsigned int status;
	int ret;

	mutex_lock(&hap->lock);
	ret = regmap_read(hap->map, hap->base + HAP_STATUS, &status);
	if (ret || (status & HAP_SHORT)) {
		hap->shorted = true;
		hap_stop(hap);
		if (!ret)
			hap_write(hap, HAP_CLEAR_SHORT, 1);
		dev_err(hap->dev, "LRA short circuit or unreadable status, playback disabled\n");
	}
	mutex_unlock(&hap->lock);

	return IRQ_HANDLED;
}

static int hap_configure(struct pm8150b_haptics *hap, unsigned int rate)
{
	const struct reg_sequence sequence[] = {
		{ hap->base + HAP_ACTUATOR, 0 },
		{ hap->base + HAP_SHAPE, 0 },
		{ hap->base + HAP_CURRENT, BIT(1) },
		{ hap->base + HAP_ENABLE_CTL3, 0xfd },
		{ hap->base + HAP_RATE_LSB, rate & 0xff },
		{ hap->base + HAP_RATE_MSB, (rate >> 8) & 0x0f },
		{ hap->base + HAP_SOURCE, 0 },
		{ hap->base + HAP_RES_CFG, 0x8a },
		{ hap->base + HAP_RES_CTRL, 0xec },
	};
	unsigned int i;
	int ret;

	for (i = 0; i < ARRAY_SIZE(sequence); i++) {
		ret = regmap_write(hap->map, sequence[i].reg, sequence[i].def);
		if (ret)
			return ret;
	}
	return 0;
}

static int hap_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct pm8150b_haptics *hap;
	struct input_dev *input;
	unsigned int type, subtype, vmax, rate;
	const char *actuator;
	int ret, irq;

	hap = devm_kzalloc(dev, sizeof(*hap), GFP_KERNEL);
	if (!hap)
		return -ENOMEM;
	hap->dev = dev;
	hap->map = dev_get_regmap(dev->parent, NULL);
	if (!hap->map)
		return -ENODEV;

	ret = device_property_read_u32(dev, "reg", &hap->base);
	ret |= device_property_read_u32(dev, "qcom,vmax-mv", &vmax);
	ret |= device_property_read_u32(dev, "qcom,play-rate-us", &rate);
	ret |= device_property_read_string(dev, "qcom,actuator-type", &actuator);
	if (ret || strcmp(actuator, "lra") || vmax < HAP_VMAX_STEP ||
	    vmax > 2121 || rate < 1000 || rate > 20000)
		return dev_err_probe(dev, -EINVAL, "Invalid LRA configuration\n");

	hap->max_steps = vmax / HAP_VMAX_STEP;
	ret = regmap_read(hap->map, hap->base + HAP_TYPE, &type);
	if (!ret)
		ret = regmap_read(hap->map, hap->base + HAP_SUBTYPE, &subtype);
	if (ret)
		return dev_err_probe(dev, ret, "Cannot read LRA peripheral ID\n");
	if (type != 0x15 || subtype != 0x09)
		return dev_err_probe(dev, -ENODEV, "Unexpected peripheral ID %02x/%02x\n",
				     type, subtype);

	mutex_init(&hap->lock);
	INIT_WORK(&hap->playback, hap_playback);
	INIT_DELAYED_WORK(&hap->deadline, hap_deadline);
	ret = hap_stop(hap);
	if (ret)
		return ret;
	irq = platform_get_irq_byname(pdev, "hap-sc-irq");
	if (irq < 0)
		return irq;
	ret = devm_request_threaded_irq(dev, irq, NULL, hap_short_irq, IRQF_ONESHOT,
					dev_name(dev), hap);
	if (ret)
		return ret;
	ret = hap_configure(hap, rate / HAP_RATE_STEP);
	if (ret)
		return dev_err_probe(dev, ret, "Cannot configure LRA\n");

	input = devm_input_allocate_device(dev);
	if (!input)
		return -ENOMEM;
	input->name = "PM8150B LRA";
	input->id.bustype = BUS_HOST;
	input->close = hap_input_close;
	input_set_drvdata(input, hap);
	input_set_capability(input, EV_FF, FF_RUMBLE);
	ret = input_ff_create_memless(input, hap, hap_effect);
	if (ret)
		return ret;
	ret = input_register_device(input);
	if (ret)
		return ret;
	platform_set_drvdata(pdev, hap);
	dev_info(dev, "LRA initialized, vmax ceiling %u mV, period %u us\n", vmax, rate);
	return 0;
}

static void hap_shutdown(struct platform_device *pdev)
{
	struct pm8150b_haptics *hap = platform_get_drvdata(pdev);

	WRITE_ONCE(hap->stopping, true);
	hap_quiesce(hap);
}

static const struct of_device_id hap_of_match[] = {
	{ .compatible = "qcom,pm8150b-haptics" },
	{ }
};
MODULE_DEVICE_TABLE(of, hap_of_match);

static struct platform_driver hap_driver = {
	.probe = hap_probe,
	.remove = hap_shutdown,
	.shutdown = hap_shutdown,
	.driver = {
		.name = "pm8150b-haptics",
		.of_match_table = hap_of_match,
	},
};
module_platform_driver(hap_driver);

MODULE_DESCRIPTION("PM8150B linear resonant actuator force feedback");
MODULE_LICENSE("GPL");
