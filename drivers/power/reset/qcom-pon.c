// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2017-18 Linaro Limited

#include <linux/delay.h>
#include <linux/errno.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/reboot.h>
#include <linux/reboot-mode.h>
#include <linux/regmap.h>

#define PON_SUBTYPE			0x05
#define PON_SUBTYPE_GEN2_PRIMARY	0x04
#define PON_GEN2_PON_REASON		0xc0
#define PON_GEN2_WARM_REASON		0xc2
#define PON_REASON_HARD_RESET		BIT(0)
#define PON_REASON_DC_CHG		BIT(3)
#define PON_REASON_USB_CHG		BIT(4)
#define PON_REASON_CBLPWR		BIT(6)
#define PON_REASON_KPDPWR		BIT(7)

#define PON_SOFT_RB_SPARE		0x8f

#define GEN1_REASON_SHIFT		2
#define GEN2_REASON_SHIFT		1

#define NO_REASON_SHIFT			0

struct qcom_pon {
	struct device *dev;
	struct regmap *regmap;
	u32 baseaddr;
	struct reboot_mode_driver reboot_mode;
	struct notifier_block xperia_poweroff_notifier;
	long reason_shift;
};

static int qcom_pon_reboot_mode_write(struct reboot_mode_driver *reboot,
				    unsigned int magic)
{
	struct qcom_pon *pon = container_of
			(reboot, struct qcom_pon, reboot_mode);
	int ret;

	ret = regmap_update_bits(pon->regmap,
				 pon->baseaddr + PON_SOFT_RB_SPARE,
				 GENMASK(7, pon->reason_shift),
				 magic << pon->reason_shift);
	if (ret < 0)
		dev_err(pon->dev, "update reboot mode bits failed\n");

	return ret;
}

/*
 * Bahamut's firmware expects the restart-reason field to be clear after a
 * normal power-off. Reset it only on power-off, preserving reboot requests.
 */
static int xperia_pon_poweroff(struct notifier_block *notifier,
			      unsigned long event, void *command)
{
	struct qcom_pon *pon = container_of(notifier, struct qcom_pon,
					   xperia_poweroff_notifier);

	if (event == SYS_POWER_OFF)
		qcom_pon_reboot_mode_write(&pon->reboot_mode, 0);

	return NOTIFY_DONE;
}

static ssize_t power_on_source_show(struct device *dev,
				    struct device_attribute *attr, char *buf)
{
	struct qcom_pon *pon = dev_get_drvdata(dev);
	unsigned int reason, warm;
	int ret;

	ret = regmap_read(pon->regmap, pon->baseaddr + PON_GEN2_WARM_REASON, &warm);
	if (ret)
		return ret;
	ret = regmap_read(pon->regmap, pon->baseaddr + PON_GEN2_PON_REASON, &reason);
	if (ret)
		return ret;

	/* A hardware reset can clear the warm reason and set PON reason 0. */
	if (warm || (reason & PON_REASON_HARD_RESET))
		return sysfs_emit(buf, "restart\n");
	if (reason & PON_REASON_KPDPWR)
		return sysfs_emit(buf, "power-key\n");
	if (reason & (PON_REASON_DC_CHG | PON_REASON_USB_CHG | PON_REASON_CBLPWR))
		return sysfs_emit(buf, "charger\n");

	return sysfs_emit(buf, "other\n");
}
static DEVICE_ATTR_RO(power_on_source);

static int qcom_pon_probe(struct platform_device *pdev)
{
	struct qcom_pon *pon;
	long reason_shift;
	unsigned int subtype;
	int error;

	pon = devm_kzalloc(&pdev->dev, sizeof(*pon), GFP_KERNEL);
	if (!pon)
		return -ENOMEM;

	pon->dev = &pdev->dev;

	pon->regmap = dev_get_regmap(pdev->dev.parent, NULL);
	if (!pon->regmap) {
		dev_err(&pdev->dev, "failed to locate regmap\n");
		return -ENODEV;
	}

	error = of_property_read_u32(pdev->dev.of_node, "reg",
				     &pon->baseaddr);
	if (error)
		return error;

	reason_shift = (long)of_device_get_match_data(&pdev->dev);

	if (reason_shift != NO_REASON_SHIFT) {
		pon->reboot_mode.dev = &pdev->dev;
		pon->reason_shift = reason_shift;
		pon->reboot_mode.write = qcom_pon_reboot_mode_write;
		error = devm_reboot_mode_register(&pdev->dev, &pon->reboot_mode);
		if (error) {
			dev_err(&pdev->dev, "can't register reboot mode\n");
			return error;
		}
	}

	platform_set_drvdata(pdev, pon);

	if (of_device_is_compatible(pdev->dev.of_node, "qcom,pm8998-pon") &&
	    !regmap_read(pon->regmap, pon->baseaddr + PON_SUBTYPE, &subtype) &&
	    subtype == PON_SUBTYPE_GEN2_PRIMARY) {
		if (of_machine_is_compatible("sony,bahamut-generic")) {
			pon->xperia_poweroff_notifier.notifier_call = xperia_pon_poweroff;
			error = devm_register_reboot_notifier(&pdev->dev,
						     &pon->xperia_poweroff_notifier);
			if (error)
				return error;
		}
		error = device_create_file(&pdev->dev, &dev_attr_power_on_source);
		if (error)
			dev_warn(&pdev->dev, "could not expose power-on source: %d\n", error);
	}

	return devm_of_platform_populate(&pdev->dev);
}

static void qcom_pon_remove(struct platform_device *pdev)
{
	device_remove_file(&pdev->dev, &dev_attr_power_on_source);
}

static const struct of_device_id qcom_pon_id_table[] = {
	{ .compatible = "qcom,pm8916-pon", .data = (void *)GEN1_REASON_SHIFT },
	{ .compatible = "qcom,pm8941-pon", .data = (void *)NO_REASON_SHIFT },
	{ .compatible = "qcom,pms405-pon", .data = (void *)GEN1_REASON_SHIFT },
	{ .compatible = "qcom,pm8998-pon", .data = (void *)GEN2_REASON_SHIFT },
	{ .compatible = "qcom,pmk8350-pon", .data = (void *)GEN2_REASON_SHIFT },
	{ }
};
MODULE_DEVICE_TABLE(of, qcom_pon_id_table);

static struct platform_driver qcom_pon_driver = {
	.probe = qcom_pon_probe,
	.remove = qcom_pon_remove,
	.driver = {
		.name = "qcom-pon",
		.of_match_table = qcom_pon_id_table,
	},
};
module_platform_driver(qcom_pon_driver);

MODULE_DESCRIPTION("Qualcomm Power On driver");
MODULE_LICENSE("GPL v2");
