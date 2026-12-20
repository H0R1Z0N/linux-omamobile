// SPDX-License-Identifier: GPL-2.0-only
/*
 * Bring-up hack for Exynos 8890 (herolte): the bootloader leaves DECON_F in
 * MIPI command mode with the TE hardware trigger masked after drawing the
 * logo, so simple-framebuffer writes never reach the panel. Unmask the HW
 * trigger and disable auto-masking so every TE pulse sends a frame.
 * Not for upstream; replaced by a real DECON/DSIM driver later.
 */
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>

#define GLOBAL_CONTROL		0x0000
#define HW_SW_TRIG_CONTROL	0x0070
#define TRIG_AUTO_MASK_TRIG	BIT(12)
#define HW_TRIG_MASK		BIT(5)
#define HW_TRIG_EN		BIT(4)

static int decon_kick_probe(struct platform_device *pdev)
{
	void __iomem *base = devm_platform_ioremap_resource(pdev, 0);
	u32 gc, trig;

	if (IS_ERR(base))
		return PTR_ERR(base);

	gc = readl(base + GLOBAL_CONTROL);
	trig = readl(base + HW_SW_TRIG_CONTROL);
	dev_info(&pdev->dev, "GLOBAL_CONTROL=%#x HW_SW_TRIG_CONTROL=%#x\n", gc, trig);

	if (!(trig & HW_TRIG_EN)) {
		dev_warn(&pdev->dev, "not in HW trigger mode, leaving it alone\n");
		return 0;
	}

	writel(trig & ~(TRIG_AUTO_MASK_TRIG | HW_TRIG_MASK), base + HW_SW_TRIG_CONTROL);
	dev_info(&pdev->dev, "HW trigger unmasked: %#x\n",
		 readl(base + HW_SW_TRIG_CONTROL));
	return 0;
}

static const struct of_device_id decon_kick_of_match[] = {
	{ .compatible = "samsung,exynos8890-decon-kick" },
	{ }
};

static struct platform_driver decon_kick_driver = {
	.probe = decon_kick_probe,
	.driver = {
		.name = "exynos8890-decon-kick",
		.of_match_table = decon_kick_of_match,
	},
};

static int __init decon_kick_init(void)
{
	return platform_driver_register(&decon_kick_driver);
}
arch_initcall(decon_kick_init);
