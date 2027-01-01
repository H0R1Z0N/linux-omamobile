// SPDX-License-Identifier: GPL-2.0-only
/*
 * Krait CPU supply on MSM8974 with PMA8084: the S8-S11 gang, set through the L2
 * SAW2 v2.1. All CPUs share it, the regulator core picks the highest request.
 * The range starts at the bootloader's 0.900 V, so a CPU that has not asked for
 * anything yet can never be undervolted.
 */
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/regulator/driver.h>
#include <linux/regulator/of_regulator.h>

#define SAW2_PMIC_STS	0x14
#define SAW2_RST	0x18
#define SAW2_VCTL	0x1c
#define VCTL_MASK	0x700ff		/* port (0 = voltage) and data */

#define STEP_UV		5000
#define BOOT_UV		900000
#define MAX_UV		1040000

struct krait_saw {
	void __iomem *base;
	unsigned int sel;
};

static int krait_saw_write(struct krait_saw *s, unsigned int sel)
{
	u32 v = readl(s->base + SAW2_VCTL) & ~VCTL_MASK;

	writel(1, s->base + SAW2_RST);
	writel(v | sel, s->base + SAW2_VCTL);
	return readl_poll_timeout(s->base + SAW2_PMIC_STS, v, (v & 0xff) == sel, 1, 500);
}

static int krait_saw_set(struct regulator_dev *rdev, unsigned int sel)
{
	struct krait_saw *s = rdev_get_drvdata(rdev);
	int ret = krait_saw_write(s, sel);

	if (ret) {
		dev_err_ratelimited(rdev_get_dev(rdev), "voltage step %u not confirmed\n", sel);
		return ret;
	}
	s->sel = sel;
	return 0;
}

static int krait_saw_get(struct regulator_dev *rdev)
{
	struct krait_saw *s = rdev_get_drvdata(rdev);

	return s->sel;
}

static const struct regulator_ops krait_saw_ops = {
	.set_voltage_sel = krait_saw_set,
	.get_voltage_sel = krait_saw_get,
	.list_voltage = regulator_list_voltage_linear,
	.map_voltage = regulator_map_voltage_linear,
	.set_voltage_time_sel = regulator_set_voltage_time_sel,
};

static const struct regulator_desc krait_saw_desc = {
	.name = "krait-gang",
	.of_match = "regulator",
	.type = REGULATOR_VOLTAGE,
	.owner = THIS_MODULE,
	.ops = &krait_saw_ops,
	.min_uV = BOOT_UV,
	.uV_step = STEP_UV,
	.linear_min_sel = BOOT_UV / STEP_UV,
	.n_voltages = MAX_UV / STEP_UV + 1,
	.ramp_delay = 2395,
};

static int krait_saw_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct regulator_config cfg = { .dev = dev };
	struct regulator_dev *rdev;
	struct krait_saw *s;
	int ret;

	s = devm_kzalloc(dev, sizeof(*s), GFP_KERNEL);
	if (!s)
		return -ENOMEM;
	s->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(s->base))
		return PTR_ERR(s->base);
	s->sel = BOOT_UV / STEP_UV;
	ret = krait_saw_write(s, s->sel);
	if (ret)
		return dev_err_probe(dev, ret, "SAW does not confirm the boot voltage\n");

	cfg.driver_data = s;
	rdev = devm_regulator_register(dev, &krait_saw_desc, &cfg);
	return PTR_ERR_OR_ZERO(rdev);
}

static const struct of_device_id krait_saw_match[] = {
	{ .compatible = "qcom,msm8974pro-pma8084-krait-supply" },
	{}
};
MODULE_DEVICE_TABLE(of, krait_saw_match);

static struct platform_driver krait_saw_driver = {
	.probe = krait_saw_probe,
	.driver = {
		.name = "krait-saw-regulator",
		.of_match_table = krait_saw_match,
		.suppress_bind_attrs = true,
	},
};
module_platform_driver(krait_saw_driver);

MODULE_DESCRIPTION("Krait CPU supply through SAW2");
MODULE_LICENSE("GPL");
