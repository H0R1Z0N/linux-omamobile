// SPDX-License-Identifier: GPL-2.0-only
/*
 * Exynos8890 CPU cluster clocks: CMU_APOLLO (Cortex-A53) and CMU_MNGS
 * (Mongoose M1).
 *
 * Each CMU provides one clock, the cluster clock. A rate change parks the
 * cluster on OSCCLK through MUX_<cluster>_PLL, sets the bus dividers of the
 * new level, relocks the PLL and switches back. The PLL settings and divider
 * values are the levels of the Exynos Characteristic Table (ECT) the boot
 * loader leaves in memory on the Galaxy S7.
 */

#include <linux/bitfield.h>
#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/mod_devicetable.h>
#include <linux/platform_device.h>
#include <linux/spinlock.h>
#include <linux/units.h>

#define E8890_PLL_CON0		0x100
#define E8890_PLL_ENABLE	BIT(31)
#define E8890_PLL_LOCKED	BIT(29)
#define E8890_PLL_M		GENMASK(25, 16)
#define E8890_PLL_P		GENMASK(13, 8)
#define E8890_PLL_S		GENMASK(2, 0)
#define E8890_PLL_P_VAL		3

#define E8890_MUX_PLL		0x200	/* 0: OSCCLK, 1: PLL */
#define E8890_MUX_SEL		BIT(12)
#define E8890_MUX_STAT_PLL	0x600
#define E8890_MUX_STAT		GENMASK(13, 12)	/* selected parent + 1 */

#define E8890_DIV_BUSY		BIT(25)
#define E8890_MAX_DIVS		12

#define E8890_TIMEOUT_US	1000

struct e8890_cpu_rate {
	unsigned long rate;
	u16 m;
	u8 s;
	u8 div[E8890_MAX_DIVS];
};

#define RATE(_mhz, _m, _s, ...) \
	{ .rate = (_mhz) * HZ_PER_MHZ, .m = (_m), .s = (_s), .div = { __VA_ARGS__ } }

static const u16 apollo_div_regs[] = { 0x404, 0x410, 0x408, 0x40c, 0x414, 0x420, 0x41c, 0x418 };
static const u8 apollo_div_widths[] = { 3, 4, 4, 4, 4, 3, 3, 3 };
/* ACLK_APOLLO, PCLK_APOLLO, ATCLK_APOLLO, PCLK_DBG_APOLLO, CNTCLK_APOLLO, APOLLO_PLL, SCLK_PROMISE_APOLLO, APOLLO_RUN_MONITOR */
static const struct e8890_cpu_rate apollo_rates[] = {
	RATE(1586, 183, 0, 2, 9, 5, 9, 5, 1, 4, 5),
	RATE(1482, 171, 0, 2, 8, 5, 8, 5, 1, 4, 5),
	RATE(1378, 159, 0, 2, 8, 5, 8, 5, 1, 4, 5),
	RATE(1274, 147, 0, 2, 8, 5, 8, 5, 1, 3, 5),
	RATE(1170, 135, 0, 2, 7, 5, 7, 5, 1, 3, 5),
	RATE(1066, 123, 0, 2, 7, 5, 7, 5, 1, 3, 5),
	RATE( 962, 222, 1, 2, 7, 5, 7, 5, 1, 3, 5),
	RATE( 858, 198, 1, 2, 7, 5, 7, 5, 1, 2, 5),
	RATE( 754, 174, 1, 2, 7, 5, 7, 5, 1, 2, 5),
	RATE( 650, 150, 1, 2, 7, 4, 7, 4, 1, 2, 4),
	RATE( 546, 126, 1, 2, 6, 4, 6, 4, 1, 1, 4),
	RATE( 442, 204, 2, 2, 5, 4, 5, 4, 1, 1, 4),
	RATE( 338, 156, 2, 2, 4, 3, 4, 3, 1, 1, 3),
	RATE( 234, 216, 3, 2, 3, 3, 3, 3, 1, 0, 3),
	RATE( 130, 120, 3, 2, 3, 3, 3, 3, 1, 0, 3),
};

static const u16 mngs_div_regs[] = { 0x400, 0x404, 0x424, 0x408, 0x41c, 0x428, 0x434, 0x430, 0x40c, 0x410, 0x414, 0x418 };
static const u8 mngs_div_widths[] = { 6, 4, 6, 4, 6, 4, 3, 3, 6, 4, 4, 4 };
/* MNGS, ACLK_MNGS, PCLK_MNGS, ATCLK_MNGS_CORE, PCLK_DBG_MNGS, CNTCLK_MNGS, MNGS_PLL, SCLK_PROMISE_MNGS, ATCLK_MNGS_SOC, ATCLK_MNGS_CSSYS_TRACECLK, ATCLK_MNGS_ASYNCATB_CAM1, ATCLK_MNGS_ASYNCATB_AUD */
static const struct e8890_cpu_rate mngs_rates[] = {
	RATE(2704, 312, 0, 0, 2, 7, 4, 7, 7, 1, 7, 3, 3, 7, 7),
	RATE(2600, 300, 0, 0, 2, 7, 4, 7, 7, 1, 7, 3, 3, 7, 7),
	RATE(2496, 288, 0, 0, 2, 7, 4, 7, 7, 1, 6, 3, 3, 7, 7),
	RATE(2392, 276, 0, 0, 2, 7, 4, 7, 7, 1, 6, 3, 3, 7, 7),
	RATE(2288, 264, 0, 0, 2, 7, 4, 7, 7, 1, 6, 3, 3, 7, 7),
	RATE(2184, 252, 0, 0, 2, 7, 4, 7, 7, 1, 6, 3, 3, 7, 7),
	RATE(2080, 240, 0, 0, 2, 7, 4, 7, 7, 1, 6, 3, 3, 7, 7),
	RATE(1976, 228, 0, 0, 2, 7, 4, 7, 7, 1, 5, 3, 3, 7, 7),
	RATE(1872, 216, 0, 0, 2, 7, 4, 7, 7, 1, 5, 3, 3, 7, 7),
	RATE(1768, 204, 0, 0, 2, 7, 4, 7, 7, 1, 5, 3, 3, 7, 7),
	RATE(1664, 192, 0, 0, 2, 7, 4, 7, 7, 1, 4, 3, 3, 7, 7),
	RATE(1560, 360, 1, 0, 2, 7, 4, 7, 7, 1, 4, 3, 3, 7, 7),
	RATE(1456, 336, 1, 0, 2, 7, 4, 7, 7, 1, 4, 3, 3, 7, 7),
	RATE(1352, 312, 1, 0, 2, 7, 4, 7, 7, 1, 3, 3, 3, 7, 7),
	RATE(1248, 288, 1, 0, 2, 7, 4, 7, 7, 1, 3, 3, 3, 7, 7),
	RATE(1144, 264, 1, 0, 2, 7, 4, 7, 7, 1, 3, 3, 3, 7, 7),
	RATE(1040, 240, 1, 0, 2, 6, 4, 7, 7, 1, 3, 3, 3, 7, 7),
	RATE( 936, 216, 1, 0, 2, 6, 4, 7, 6, 1, 2, 3, 3, 7, 7),
	RATE( 832, 192, 1, 0, 2, 5, 4, 7, 6, 1, 2, 3, 3, 7, 7),
	RATE( 728, 336, 2, 0, 2, 5, 4, 7, 5, 1, 2, 3, 3, 7, 7),
	RATE( 624, 288, 2, 0, 2, 4, 4, 7, 5, 1, 1, 5, 5, 7, 7),
	RATE( 520, 240, 2, 0, 2, 4, 4, 7, 4, 1, 1, 4, 4, 7, 7),
	RATE( 416, 192, 2, 0, 2, 3, 4, 7, 3, 1, 1, 3, 3, 7, 7),
	RATE( 312, 288, 3, 0, 2, 3, 4, 7, 3, 1, 0, 3, 3, 7, 7),
	RATE( 208, 192, 3, 0, 2, 3, 4, 7, 3, 1, 0, 3, 3, 7, 7),
};

struct e8890_cpu_data {
	const char *name;
	const u16 *div_regs;
	const u8 *div_widths;
	unsigned int num_divs;
	const struct e8890_cpu_rate *rates;
	unsigned int num_rates;
};

static const struct e8890_cpu_data apollo_data = {
	.name		= "apolloclk",
	.div_regs	= apollo_div_regs,
	.div_widths	= apollo_div_widths,
	.num_divs	= ARRAY_SIZE(apollo_div_regs),
	.rates		= apollo_rates,
	.num_rates	= ARRAY_SIZE(apollo_rates),
};

static const struct e8890_cpu_data mngs_data = {
	.name		= "mngsclk",
	.div_regs	= mngs_div_regs,
	.div_widths	= mngs_div_widths,
	.num_divs	= ARRAY_SIZE(mngs_div_regs),
	.rates		= mngs_rates,
	.num_rates	= ARRAY_SIZE(mngs_rates),
};

struct e8890_cpu_clk {
	struct clk_hw hw;
	void __iomem *base;
	const struct e8890_cpu_data *data;
	unsigned long osc_rate;
	spinlock_t lock;
};

#define to_e8890_cpu_clk(_hw) container_of(_hw, struct e8890_cpu_clk, hw)

static const struct e8890_cpu_rate *
e8890_find_rate(const struct e8890_cpu_data *data, unsigned long rate)
{
	unsigned int i;

	for (i = 0; i < data->num_rates; i++)
		if (data->rates[i].rate == rate)
			return &data->rates[i];
	return NULL;
}

static unsigned long e8890_cpu_recalc_rate(struct clk_hw *hw,
					   unsigned long parent_rate)
{
	struct e8890_cpu_clk *c = to_e8890_cpu_clk(hw);
	u32 con;
	u64 rate;

	if (!(readl(c->base + E8890_MUX_PLL) & E8890_MUX_SEL))
		return c->osc_rate;

	con = readl(c->base + E8890_PLL_CON0);
	rate = (u64)c->osc_rate * FIELD_GET(E8890_PLL_M, con);
	do_div(rate, FIELD_GET(E8890_PLL_P, con) << FIELD_GET(E8890_PLL_S, con));
	return rate;
}

static int e8890_cpu_determine_rate(struct clk_hw *hw,
				    struct clk_rate_request *req)
{
	struct e8890_cpu_clk *c = to_e8890_cpu_clk(hw);
	const struct e8890_cpu_rate *best = NULL;
	unsigned int i;

	/* highest table rate not above the request, else the lowest one */
	for (i = 0; i < c->data->num_rates; i++) {
		const struct e8890_cpu_rate *r = &c->data->rates[i];

		if (r->rate <= req->rate && (!best || r->rate > best->rate))
			best = r;
	}
	if (!best)
		best = &c->data->rates[c->data->num_rates - 1];

	req->rate = best->rate;
	return 0;
}

static int e8890_mux_select(struct e8890_cpu_clk *c, bool pll)
{
	u32 val = readl(c->base + E8890_MUX_PLL);

	if (pll)
		val |= E8890_MUX_SEL;
	else
		val &= ~E8890_MUX_SEL;
	writel(val, c->base + E8890_MUX_PLL);

	return readl_poll_timeout_atomic(c->base + E8890_MUX_STAT_PLL, val,
					 FIELD_GET(E8890_MUX_STAT, val) == (pll ? 2 : 1),
					 1, E8890_TIMEOUT_US);
}

static int e8890_cpu_set_rate(struct clk_hw *hw, unsigned long rate,
			      unsigned long parent_rate)
{
	struct e8890_cpu_clk *c = to_e8890_cpu_clk(hw);
	const struct e8890_cpu_data *data = c->data;
	const struct e8890_cpu_rate *r = e8890_find_rate(data, rate);
	unsigned long flags;
	unsigned int i;
	u32 val;
	int ret;

	if (!r)
		return -EINVAL;

	spin_lock_irqsave(&c->lock, flags);

	/* run the cluster from OSCCLK while the PLL relocks */
	ret = e8890_mux_select(c, false);
	if (ret)
		goto out;

	for (i = 0; i < data->num_divs; i++) {
		void __iomem *reg = c->base + data->div_regs[i];
		u32 mask = GENMASK(data->div_widths[i] - 1, 0);

		val = readl(reg);
		writel((val & ~mask) | (r->div[i] & mask), reg);
		ret = readl_poll_timeout_atomic(reg, val, !(val & E8890_DIV_BUSY),
						1, E8890_TIMEOUT_US);
		if (ret)
			goto out;
	}

	val = readl(c->base + E8890_PLL_CON0);
	val &= ~(E8890_PLL_M | E8890_PLL_P | E8890_PLL_S);
	val |= E8890_PLL_ENABLE | FIELD_PREP(E8890_PLL_M, r->m) |
	       FIELD_PREP(E8890_PLL_P, E8890_PLL_P_VAL) | FIELD_PREP(E8890_PLL_S, r->s);
	writel(val, c->base + E8890_PLL_CON0);
	ret = readl_poll_timeout_atomic(c->base + E8890_PLL_CON0, val,
					val & E8890_PLL_LOCKED, 1, E8890_TIMEOUT_US);
	if (ret)
		goto out;	/* stay on OSCCLK rather than run an unlocked PLL */

	ret = e8890_mux_select(c, true);
out:
	spin_unlock_irqrestore(&c->lock, flags);
	if (ret)
		pr_err("%s: switch to %lu Hz failed: %d\n", data->name, rate, ret);
	return ret;
}

static const struct clk_ops e8890_cpu_clk_ops = {
	.recalc_rate	= e8890_cpu_recalc_rate,
	.determine_rate	= e8890_cpu_determine_rate,
	.set_rate	= e8890_cpu_set_rate,
};

static int e8890_cpu_clk_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct clk_init_data init = {};
	struct e8890_cpu_clk *c;
	struct clk *osc;
	int ret;

	c = devm_kzalloc(dev, sizeof(*c), GFP_KERNEL);
	if (!c)
		return -ENOMEM;

	c->data = device_get_match_data(dev);
	spin_lock_init(&c->lock);

	c->base = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(c->base))
		return PTR_ERR(c->base);

	osc = devm_clk_get_enabled(dev, "oscclk");
	if (IS_ERR(osc))
		return dev_err_probe(dev, PTR_ERR(osc), "no oscclk\n");
	c->osc_rate = clk_get_rate(osc);

	init.name = c->data->name;
	init.ops = &e8890_cpu_clk_ops;
	init.flags = CLK_GET_RATE_NOCACHE;
	c->hw.init = &init;

	ret = devm_clk_hw_register(dev, &c->hw);
	if (ret)
		return ret;

	dev_info(dev, "%s at %lu kHz\n", c->data->name,
		 clk_hw_get_rate(&c->hw) / HZ_PER_KHZ);

	return devm_of_clk_add_hw_provider(dev, of_clk_hw_simple_get, &c->hw);
}

static const struct of_device_id e8890_cpu_clk_of_match[] = {
	{ .compatible = "samsung,exynos8890-cmu-apollo", .data = &apollo_data },
	{ .compatible = "samsung,exynos8890-cmu-mngs", .data = &mngs_data },
	{ }
};

static struct platform_driver e8890_cpu_clk_driver = {
	.driver = {
		.name = "exynos8890-cpu-clk",
		.of_match_table = e8890_cpu_clk_of_match,
		.suppress_bind_attrs = true,
	},
	.probe = e8890_cpu_clk_probe,
};

static int __init e8890_cpu_clk_init(void)
{
	return platform_driver_register(&e8890_cpu_clk_driver);
}
core_initcall(e8890_cpu_clk_init);
