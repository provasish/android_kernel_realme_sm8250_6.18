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
#include <linux/input/qpnp-power-on.h>

#define PON_SOFT_RB_SPARE		0x8f
#define QPNP_PON_SW_RST_S2_CTL		0x62
#define QPNP_PON_SW_RST_S2_CTL2		0x63
#define QPNP_PON_SW_RST_GO		0x64
#define QPNP_PON_RESET_EN		BIT(7)
#define QPNP_PON_SW_RST_GO_VAL		0xa5

#define GEN1_REASON_SHIFT		2
#define GEN2_REASON_SHIFT		1

#define NO_REASON_SHIFT			0

struct qcom_pon {
	struct device *dev;
	struct regmap *regmap;
	u32 baseaddr;
	struct reboot_mode_driver reboot_mode;
	struct notifier_block disarm_nb;
	long reason_shift;
};

static struct qcom_pon *modem_reset_pon;

int qpnp_pon_modem_pwr_off(enum pon_power_off_type type)
{
	struct qcom_pon *pon = READ_ONCE(modem_reset_pon);
	int ret;

	if (!pon)
		return -ENODEV;

	ret = regmap_write(pon->regmap, pon->baseaddr + QPNP_PON_SW_RST_S2_CTL2, 0);
	if (ret) {
		dev_err(pon->dev, "modem PON reset disable failed: %d\n", ret);
		return ret;
	}

	/* Wait for at least 10 sleep clock cycles. */
	udelay(500);

	ret = regmap_write(pon->regmap, pon->baseaddr + QPNP_PON_SW_RST_S2_CTL, type);
	if (ret) {
		dev_err(pon->dev, "modem PON reset type write failed: %d\n", ret);
		return ret;
	}

	ret = regmap_write(pon->regmap, pon->baseaddr + QPNP_PON_SW_RST_S2_CTL2,
			   QPNP_PON_RESET_EN);
	if (ret) {
		dev_err(pon->dev, "modem PON reset enable failed: %d\n", ret);
		return ret;
	}

	/* Wait for at least 10 sleep clock cycles. */
	udelay(500);

	ret = regmap_write(pon->regmap, pon->baseaddr + QPNP_PON_SW_RST_GO,
			   QPNP_PON_SW_RST_GO_VAL);
	if (ret) {
		dev_err(pon->dev, "modem PON reset GO write failed: %d\n", ret);
		return ret;
	}

	dev_info(pon->dev, "modem PMIC SW reset triggered (type=0x%02x)\n", type);
	return 0;
}
EXPORT_SYMBOL_GPL(qpnp_pon_modem_pwr_off);

/*
 * Debug aid: write this reboot-mode magic at probe, so that an unexpected
 * warm reset (watchdog, firmware) is handled by the bootloader like
 * "reboot <mode>" (e.g. 2 = bootloader with the pm8150 PON), keeping
 * pstore for the next boot. An orderly reboot or power off clears it again.
 * 0 (default) changes nothing.
 */
static unsigned int sticky_mode;
module_param(sticky_mode, uint, 0444);
MODULE_PARM_DESC(sticky_mode, "reboot-mode magic to arm at probe (debug)");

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

/* Runs before the reboot-mode core, which then writes the requested mode. */
static int qcom_pon_disarm(struct notifier_block *nb, unsigned long action,
			   void *cmd)
{
	struct qcom_pon *pon = container_of(nb, struct qcom_pon, disarm_nb);

	qcom_pon_reboot_mode_write(&pon->reboot_mode, 0);
	return NOTIFY_DONE;
}

static int qcom_pon_probe(struct platform_device *pdev)
{
	struct qcom_pon *pon;
	long reason_shift;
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

	{
		/* Debug: why did the last boot end? PON/POFF/fault reasons, raw. */
		u8 r1[8], r2[16];

		if (!regmap_bulk_read(pon->regmap, pon->baseaddr + 0x08, r1, sizeof(r1)) &&
		    !regmap_bulk_read(pon->regmap, pon->baseaddr + 0xc0, r2, sizeof(r2)))
			dev_info(&pdev->dev, "reset regs 08: %*ph c0: %*ph\n",
				 (int)sizeof(r1), r1, (int)sizeof(r2), r2);
	}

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
		if (sticky_mode) {
			pon->disarm_nb.notifier_call = qcom_pon_disarm;
			pon->disarm_nb.priority = 128;
			error = devm_register_reboot_notifier(&pdev->dev,
							      &pon->disarm_nb);
			if (!error && !qcom_pon_reboot_mode_write(&pon->reboot_mode,
								  sticky_mode))
				dev_info(&pdev->dev, "armed reboot mode 0x%x\n",
					 sticky_mode);
		}
	}

	platform_set_drvdata(pdev, pon);

	if (of_property_read_bool(pdev->dev.of_node, "qcom,modem-reset")) {
		WRITE_ONCE(modem_reset_pon, pon);
		dev_info(&pdev->dev, "registered modem PMIC PON reset at 0x%x\n",
			 pon->baseaddr);
	}

	return devm_of_platform_populate(&pdev->dev);
}

static void qcom_pon_remove(struct platform_device *pdev)
{
	struct qcom_pon *pon = platform_get_drvdata(pdev);

	if (READ_ONCE(modem_reset_pon) == pon)
		WRITE_ONCE(modem_reset_pon, NULL);
}

static const struct of_device_id qcom_pon_id_table[] = {
	{ .compatible = "qcom,pm8916-pon", .data = (void *)GEN1_REASON_SHIFT },
	{ .compatible = "qcom,pm8941-pon", .data = (void *)NO_REASON_SHIFT },
	{ .compatible = "qcom,pms405-pon", .data = (void *)GEN1_REASON_SHIFT },
	{ .compatible = "qcom,pm8998-pon", .data = (void *)GEN2_REASON_SHIFT },
	{ .compatible = "qcom,pmk8350-pon", .data = (void *)GEN2_REASON_SHIFT },
	{ .compatible = "qcom,pmx55-pon", .data = (void *)NO_REASON_SHIFT },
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
