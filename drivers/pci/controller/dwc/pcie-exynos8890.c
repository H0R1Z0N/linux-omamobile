// SPDX-License-Identifier: GPL-2.0-only
/*
 * Exynos8890 PCIe root complex (Galaxy S7 Wi-Fi channel), bring-up driver.
 *
 * DesignWare core with a Samsung ELBI glue block and a Samsung PHY that is
 * programmed here directly (26 MHz reference, Gen1). There is no CMU driver
 * yet, so the three PHY clock user-muxes in CMU_FSYS1 are switched from
 * this driver; the bus clocks are left running by the boot loader.
 */

#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/interrupt.h>
#include <linux/mfd/syscon.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/pci.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>

#include "pcie-designware.h"

/* ELBI */
#define ELBI_IRQ_PULSE			0x000
#define ELBI_IRQ_LEVEL			0x004
#define ELBI_IRQ_SPECIAL		0x008
#define ELBI_IRQ_EN_PULSE		0x00c
#define ELBI_IRQ_EN_LEVEL		0x010
#define ELBI_IRQ_EN_SPECIAL		0x014
#define  IRQ_PULSE_LINK_DOWN		BIT(30)
#define  IRQ_PULSE_INTX			(BIT(0) | BIT(2) | BIT(4) | BIT(6))
#define ELBI_SW_WAKE			0x018
#define  SW_WAKE_BUS_EN			BIT(1)
#define ELBI_APP_LTSSM_ENABLE		0x02c
#define ELBI_L1_BUG_FIX_ENABLE		0x038
#define ELBI_RDLH_LINKUP		0x074
#define  LTSSM_STATE_MASK		0x1f
#define  LTSSM_L0			0x11
#define ELBI_APP_REQ_EXIT_L1_MODE	0x0f4
#define  APP_REQ_EXIT_L1_HW		BIT(0)
#define  L1_REQ_NAK_CONTROL_MASTER	BIT(4)
#define ELBI_LINKDOWN_RST_CTRL_SEL	0x1b8
#define  LINKDOWN_RST_MANUAL		BIT(1)
#define ELBI_SOFT_CORE_RESET		0x1d0
#define ELBI_PCS_G_RST			0x288
#define ELBI_PHY_PCS_PMA_RST		0x28c
#define ELBI_MAC_CMN_RST		0x290
#define ELBI_QCH_SEL			0x2c8
#define  QCH_CLOCK_NOT_GATING		0x3

/* PCS */
#define PCS_ELECIDLE_CTRL		0x0ec
#define  PCS_SKIP_RX_ELECIDLE		BIT(3)
#define PCS_L1SS_TIMEOUT		0x00c
#define  PCS_PRGM_TIMEOUT_L1SS		BIT(4)
#define PCS_TX_LATENCY			0x0f8

/* PHY (32-bit registers, one byte of data each) */
#define PHY_REG(n)			((n) * 4)
#define PHY_PWRDN_CTRL			PHY_REG(0x15)
#define PHY_TRSV_BASE			0x30
#define PHY_TX_AMPLITUDE		PHY_REG(0x5c)

/* PMU */
#define PMU_PCIE_PHY_CONTROL(ch)	(0x071c + (ch) * 4)

/* CMU_FSYS1: PHY clock user-muxes, 1 = clock from the PHY */
#define CMU_MUX_PCIE_WIFI0_TX0		0x230
#define CMU_MUX_PCIE_WIFI0_RX0		0x234
#define CMU_MUX_PCIE_WIFI0_DIG_REFCLK	0x240
#define  CMU_MUX_SEL			BIT(12)

/* 26 MHz reference clock, Gen1 */
static const u8 exynos8890_phy_cmn[] = {
	0x01, 0x0f, 0xa6, 0x31, 0x90, 0x62, 0x20, 0x00, 0x00, 0xa7,
	0x0a, 0x37, 0x20, 0x08, 0xef, 0xfc, 0x96, 0x14, 0x00, 0x10,
	0x60, 0x01, 0x00, 0x00, 0x04, 0x10,
};

static const u8 exynos8890_phy_trsv[] = {
	0x31, 0xf4, 0xf4, 0x80, 0x25, 0x40, 0xd8, 0x03, 0x35, 0x55,
	0x4c, 0xc3, 0x10, 0x54, 0x70, 0xc5, 0x00, 0x2f, 0x38, 0xa4,
	0x00, 0x3b, 0x30, 0x9a, 0x64, 0x00, 0x1f, 0x83, 0x1b, 0x01,
	0xe0, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1d,
	0x00,
};

struct exynos8890_pcie {
	struct dw_pcie pci;
	void __iomem *phy;
	void __iomem *pcs;
	void __iomem *sysreg;
	void __iomem *cmu;
	struct regmap *pmu;
	struct gpio_desc *perst;
	struct regulator *vpcie;
	int irq;
};

#define to_exynos8890_pcie(x)	dev_get_drvdata((x)->dev)

static void elbi_writel(struct dw_pcie *pci, u32 val, u32 off)
{
	writel(val, pci->elbi_base + off);
}

static u32 elbi_readl(struct dw_pcie *pci, u32 off)
{
	return readl(pci->elbi_base + off);
}

static void elbi_pulse(struct dw_pcie *pci, u32 off)
{
	elbi_writel(pci, 1, off);
	udelay(10);
	elbi_writel(pci, 0, off);
	udelay(10);
	elbi_writel(pci, 1, off);
	udelay(10);
}

static void exynos8890_pcie_phy_init(struct exynos8890_pcie *ep)
{
	struct dw_pcie *pci = &ep->pci;
	u32 val;
	int i;

	/* sysreg: PHY reference and mode selection for this channel */
	writel(readl(ep->sysreg) & ~BIT(1), ep->sysreg);
	val = readl(ep->sysreg + 0xc);
	val &= ~(GENMASK(7, 4) | GENMASK(5, 2) | BIT(1));
	val |= 0x3 << 2;
	writel(val, ep->sysreg + 0xc);

	elbi_pulse(pci, ELBI_PCS_G_RST);

	for (i = 0; i < ARRAY_SIZE(exynos8890_phy_cmn); i++)
		writel(exynos8890_phy_cmn[i], ep->phy + PHY_REG(i));
	for (i = 0; i < ARRAY_SIZE(exynos8890_phy_trsv); i++)
		writel(exynos8890_phy_trsv[i],
		       ep->phy + PHY_REG(PHY_TRSV_BASE + i));

	writel(0x14, ep->phy + PHY_TX_AMPLITUDE);
	writel(0x70, ep->pcs + PCS_TX_LATENCY);
	writel(readl(ep->pcs + PCS_L1SS_TIMEOUT) | PCS_PRGM_TIMEOUT_L1SS,
	       ep->pcs + PCS_L1SS_TIMEOUT);

	elbi_pulse(pci, ELBI_MAC_CMN_RST);
	elbi_pulse(pci, ELBI_PHY_PCS_PMA_RST);
}

static void exynos8890_pcie_phy_clocks(struct exynos8890_pcie *ep, bool on)
{
	static const u32 muxes[] = {
		CMU_MUX_PCIE_WIFI0_DIG_REFCLK,
		CMU_MUX_PCIE_WIFI0_TX0,
		CMU_MUX_PCIE_WIFI0_RX0,
	};
	int i;

	for (i = 0; i < ARRAY_SIZE(muxes); i++) {
		u32 val = readl(ep->cmu + muxes[i]);

		if (on)
			val |= CMU_MUX_SEL;
		else
			val &= ~CMU_MUX_SEL;
		writel(val, ep->cmu + muxes[i]);
	}
}

static int exynos8890_pcie_host_init(struct dw_pcie_rp *pp)
{
	struct dw_pcie *pci = to_dw_pcie_from_pp(pp);
	struct exynos8890_pcie *ep = to_exynos8890_pcie(pci);
	u32 val;

	/* release the PHY isolation */
	regmap_update_bits(ep->pmu, PMU_PCIE_PHY_CONTROL(0), BIT(0), BIT(0));

	/* clear the PHY power-down bits */
	val = readl(ep->phy + PHY_PWRDN_CTRL);
	writel(val & ~GENMASK(6, 3), ep->phy + PHY_PWRDN_CTRL);
	writel(0, ep->phy + PHY_REG(0x4e));
	writel(0, ep->phy + PHY_REG(0x4f));

	/* do not wait for RX electrical idle on DBI accesses */
	writel(readl(ep->pcs + PCS_ELECIDLE_CTRL) | PCS_SKIP_RX_ELECIDLE,
	       ep->pcs + PCS_ELECIDLE_CTRL);
	elbi_writel(pci, 0, ELBI_SOFT_CORE_RESET);
	udelay(20);
	elbi_writel(pci, 1, ELBI_SOFT_CORE_RESET);

	/* release the endpoint from reset */
	gpiod_set_value_cansleep(ep->perst, 0);
	usleep_range(18000, 20000);

	val = elbi_readl(pci, ELBI_APP_REQ_EXIT_L1_MODE);
	val |= APP_REQ_EXIT_L1_HW | L1_REQ_NAK_CONTROL_MASTER;
	elbi_writel(pci, val, ELBI_APP_REQ_EXIT_L1_MODE);
	elbi_writel(pci, LINKDOWN_RST_MANUAL, ELBI_LINKDOWN_RST_CTRL_SEL);
	val = elbi_readl(pci, ELBI_QCH_SEL);
	elbi_writel(pci, (val & ~0x3) | QCH_CLOCK_NOT_GATING, ELBI_QCH_SEL);

	exynos8890_pcie_phy_init(ep);
	exynos8890_pcie_phy_clocks(ep, true);

	val = elbi_readl(pci, ELBI_SW_WAKE);
	elbi_writel(pci, val & ~SW_WAKE_BUS_EN, ELBI_SW_WAKE);
	elbi_writel(pci, 1, ELBI_L1_BUG_FIX_ENABLE);

	/*
	 * The iMSI-RX captures MSIs but the glue never forwards them to the
	 * CPU (the vendor kernel never used MSI here either): use INTx.
	 */
	pp->use_imsi_rx = false;
	elbi_writel(pci, elbi_readl(pci, ELBI_IRQ_PULSE), ELBI_IRQ_PULSE);
	elbi_writel(pci, elbi_readl(pci, ELBI_IRQ_LEVEL), ELBI_IRQ_LEVEL);
	elbi_writel(pci, IRQ_PULSE_INTX, ELBI_IRQ_EN_PULSE);
	elbi_writel(pci, 0, ELBI_IRQ_EN_LEVEL);
	elbi_writel(pci, 0, ELBI_IRQ_EN_SPECIAL);

	return 0;
}

static const struct dw_pcie_host_ops exynos8890_pcie_host_ops = {
	.init = exynos8890_pcie_host_init,
};

static int exynos8890_pcie_start_link(struct dw_pcie *pci)
{
	struct exynos8890_pcie *ep = to_exynos8890_pcie(pci);

	writel(readl(ep->pcs + PCS_ELECIDLE_CTRL) & ~PCS_SKIP_RX_ELECIDLE,
	       ep->pcs + PCS_ELECIDLE_CTRL);
	elbi_writel(pci, 1, ELBI_APP_LTSSM_ENABLE);

	return 0;
}

static void exynos8890_pcie_stop_link(struct dw_pcie *pci)
{
	elbi_writel(pci, 0, ELBI_APP_LTSSM_ENABLE);
}

static bool exynos8890_pcie_link_up(struct dw_pcie *pci)
{
	u32 state = elbi_readl(pci, ELBI_RDLH_LINKUP) & LTSSM_STATE_MASK;

	/* L0 through the L1/L2 power states */
	return state >= 0x0d && state <= 0x14;
}

static const struct dw_pcie_ops exynos8890_dw_pcie_ops = {
	.link_up = exynos8890_pcie_link_up,
	.start_link = exynos8890_pcie_start_link,
	.stop_link = exynos8890_pcie_stop_link,
};

/*
 * The endpoint's INTx and the controller's own events share this line.
 * INTx is handled by the endpoint driver on the same (shared) line: here
 * only the latched ELBI status is acknowledged so the line drops.
 */
static irqreturn_t exynos8890_pcie_irq(int irq, void *arg)
{
	struct exynos8890_pcie *ep = arg;
	struct dw_pcie *pci = &ep->pci;
	u32 pulse, level, special;

	pulse = elbi_readl(pci, ELBI_IRQ_PULSE);
	level = elbi_readl(pci, ELBI_IRQ_LEVEL);
	special = elbi_readl(pci, ELBI_IRQ_SPECIAL);
	elbi_writel(pci, pulse, ELBI_IRQ_PULSE);
	elbi_writel(pci, level, ELBI_IRQ_LEVEL);
	elbi_writel(pci, special, ELBI_IRQ_SPECIAL);
	if (pulse & IRQ_PULSE_LINK_DOWN)
		dev_warn_ratelimited(pci->dev, "link down\n");

	return (pulse & IRQ_PULSE_INTX) ? IRQ_HANDLED : IRQ_NONE;
}

static int exynos8890_pcie_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct exynos8890_pcie *ep;
	struct dw_pcie_rp *pp;
	int ret;

	ep = devm_kzalloc(dev, sizeof(*ep), GFP_KERNEL);
	if (!ep)
		return -ENOMEM;

	ep->pci.dev = dev;
	ep->pci.ops = &exynos8890_dw_pcie_ops;
	pp = &ep->pci.pp;
	pp->ops = &exynos8890_pcie_host_ops;
	platform_set_drvdata(pdev, ep);

	ep->phy = devm_platform_ioremap_resource_byname(pdev, "phy");
	if (IS_ERR(ep->phy))
		return PTR_ERR(ep->phy);
	ep->pcs = devm_platform_ioremap_resource_byname(pdev, "pcs");
	if (IS_ERR(ep->pcs))
		return PTR_ERR(ep->pcs);
	ep->sysreg = devm_platform_ioremap_resource_byname(pdev, "sysreg");
	if (IS_ERR(ep->sysreg))
		return PTR_ERR(ep->sysreg);
	/* shared with every other FSYS1 clock: do not request the region */
	{
		struct resource *res = platform_get_resource_byname(pdev,
						IORESOURCE_MEM, "cmu");

		if (!res)
			return -EINVAL;
		ep->cmu = devm_ioremap(dev, res->start, resource_size(res));
		if (!ep->cmu)
			return -ENOMEM;
	}

	ep->pmu = syscon_regmap_lookup_by_phandle(dev->of_node,
						  "samsung,pmu-syscon");
	if (IS_ERR(ep->pmu))
		return dev_err_probe(dev, PTR_ERR(ep->pmu), "no PMU\n");

	/* PERST# asserted until the PHY is up */
	ep->perst = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(ep->perst))
		return dev_err_probe(dev, PTR_ERR(ep->perst), "no PERST#\n");

	ep->vpcie = devm_regulator_get(dev, "vpcie");
	if (IS_ERR(ep->vpcie))
		return PTR_ERR(ep->vpcie);
	ret = regulator_enable(ep->vpcie);
	if (ret)
		return dev_err_probe(dev, ret, "cannot power the endpoint\n");

	ep->irq = platform_get_irq(pdev, 0);
	if (ep->irq < 0) {
		ret = ep->irq;
		goto err_reg;
	}
	ret = devm_request_irq(dev, ep->irq, exynos8890_pcie_irq, IRQF_SHARED,
			       "exynos8890-pcie", ep);
	if (ret)
		goto err_reg;

	ret = dw_pcie_host_init(pp);
	if (ret) {
		dev_err(dev, "host init failed: %d (LTSSM 0x%02x)\n", ret,
			elbi_readl(&ep->pci, ELBI_RDLH_LINKUP) & LTSSM_STATE_MASK);
		goto err_reg;
	}

	return 0;

err_reg:
	gpiod_set_value_cansleep(ep->perst, 1);
	regulator_disable(ep->vpcie);
	return ret;
}

static const struct of_device_id exynos8890_pcie_of_match[] = {
	{ .compatible = "samsung,exynos8890-pcie" },
	{ }
};

static struct platform_driver exynos8890_pcie_driver = {
	.probe = exynos8890_pcie_probe,
	.driver = {
		.name = "exynos8890-pcie",
		.of_match_table = exynos8890_pcie_of_match,
		.suppress_bind_attrs = true,
	},
};
builtin_platform_driver(exynos8890_pcie_driver);
