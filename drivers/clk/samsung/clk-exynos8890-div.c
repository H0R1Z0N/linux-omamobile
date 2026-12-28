// SPDX-License-Identifier: GPL-2.0-only
/*
 * Exynos8890: one CMU_TOP divider register as a clock. Stopgap until there is
 * a CMU driver; the boot loader sets up the muxes and gates around it.
 */

#include <linux/clk-provider.h>
#include <linux/err.h>
#include <linux/mod_devicetable.h>
#include <linux/platform_device.h>

static int e8890_div_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct clk_parent_data parent = { .index = 0 };
	void __iomem *reg;
	struct clk_hw *hw;

	reg = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(reg))
		return PTR_ERR(reg);

	hw = devm_clk_hw_register_divider_parent_data(dev, dev_name(dev), &parent, 0,
						      reg, 0, 4, 0, NULL);
	if (IS_ERR(hw))
		return PTR_ERR(hw);

	return devm_of_clk_add_hw_provider(dev, of_clk_hw_simple_get, hw);
}

static const struct of_device_id e8890_div_of_match[] = {
	{ .compatible = "samsung,exynos8890-top-div" },
	{ }
};

static struct platform_driver e8890_div_driver = {
	.driver = {
		.name = "exynos8890-div",
		.of_match_table = e8890_div_of_match,
		.suppress_bind_attrs = true,
	},
	.probe = e8890_div_probe,
};
builtin_platform_driver(e8890_div_driver);
