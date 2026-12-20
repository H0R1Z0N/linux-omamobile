// SPDX-License-Identifier: GPL-2.0-only
/*
 * TI TAS2560 mono class-D smart amplifier, minimal ASoC codec driver.
 *
 * Playback only, I2S slave, 48 kHz, PLL clocked from BCLK (1.536 or
 * 3.072 MHz). The speaker protection algorithm (I/V sense feedback) is
 * not used. Register sequences follow TI's GPL downstream driver as
 * shipped in Motorola kernels (tas2560-core.c).
 *
 * Copyright (c) 2026 HNT
 */

#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/regmap.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>

/* Registers are book 0 only: address = page * 128 + offset */
#define TAS2560_REG(page, reg)		((page) * 128 + (reg))

#define TAS2560_PAGE_SEL		0x00
#define TAS2560_SW_RESET		TAS2560_REG(0, 1)
#define TAS2560_DEV_MODE		TAS2560_REG(0, 2)
#define TAS2560_PWR			TAS2560_REG(0, 7)
#define TAS2560_SR_CTRL1		TAS2560_REG(0, 8)
#define TAS2560_LOAD			TAS2560_REG(0, 9)
#define TAS2560_SR_CTRL2		TAS2560_REG(0, 13)
#define TAS2560_SR_CTRL3		TAS2560_REG(0, 14)
#define TAS2560_CLK_SEL			TAS2560_REG(0, 15)
#define TAS2560_SET_FREQ		TAS2560_REG(0, 16)
#define TAS2560_PLL_D_MSB		TAS2560_REG(0, 17)
#define TAS2560_PLL_D_LSB		TAS2560_REG(0, 18)
#define TAS2560_DAI_FMT			TAS2560_REG(0, 20)
#define TAS2560_ASI_OFFSET_1		TAS2560_REG(0, 22)
#define TAS2560_ASI_CFG_1		TAS2560_REG(0, 24)
#define TAS2560_CLK_ERR_CTRL		TAS2560_REG(0, 33)
#define TAS2560_INT_GEN			TAS2560_REG(0, 37)
#define TAS2560_DR_BOOST_REG_2		TAS2560_REG(0, 60)
#define TAS2560_DR_BOOST_REG_1		TAS2560_REG(0, 73)
#define TAS2560_CLK_ERR_CTRL2		TAS2560_REG(0, 80)
#define TAS2560_PPG			TAS2560_REG(50, 12)
#define TAS2560_HPF_CUTOFF_CTL1		TAS2560_REG(50, 28)
#define TAS2560_HPF_CUTOFF_CTL2		TAS2560_REG(50, 32)
#define TAS2560_HPF_CUTOFF_CTL3		TAS2560_REG(50, 36)
#define TAS2560_ISENSE_PATH_CTL1	TAS2560_REG(50, 40)
#define TAS2560_ISENSE_PATH_CTL2	TAS2560_REG(50, 44)
#define TAS2560_ISENSE_PATH_CTL3	TAS2560_REG(50, 48)
#define TAS2560_IDLE_CHNL_DETECT	TAS2560_REG(50, 108)
#define TAS2560_BOOST_ON		TAS2560_REG(51, 16)
#define TAS2560_BOOST_OFF		TAS2560_REG(51, 20)
#define TAS2560_BOOST_HEAD		TAS2560_REG(51, 24)
#define TAS2560_BOOST_TABLE_CTRL1	TAS2560_REG(51, 32)
#define TAS2560_THERMAL_FOLDBACK	TAS2560_REG(51, 100)
#define TAS2560_VSENSE_DEL_CTL1		TAS2560_REG(52, 52)
#define TAS2560_MAX_REG			TAS2560_REG(52, 127)

#define TAS2560_DAI_FMT_WLEN_MASK	0x03
#define TAS2560_DAI_FMT_FMT_MASK	0x1c	/* 0 = I2S */
#define TAS2560_ASI_DIRINV_MASK		0x3c	/* BCLK/WCLK dir + inv */
#define TAS2560_ASI_CFG_1_BIT1		0x02	/* set by TI driver */

enum { TAS2560_LOAD_8OHM, TAS2560_LOAD_6OHM, TAS2560_LOAD_4OHM };

struct tas2560 {
	struct device *dev;
	struct regmap *regmap;
	struct gpio_desc *reset_gpio;
	u32 load;
	u32 ppg;
	bool powered;
};

/* 4-byte coefficient writes: register, then 4 bytes */
struct tas2560_coef {
	unsigned int reg;
	u8 val[4];
};

static const struct tas2560_coef tas2560_boost_8ohm[] = {
	{ TAS2560_BOOST_ON,		{ 0x75, 0xc2, 0x8e, 0x00 } },
	{ TAS2560_BOOST_OFF,		{ 0x6e, 0x14, 0x79, 0x00 } },
	{ TAS2560_BOOST_TABLE_CTRL1 + 0,  { 0x1e, 0x00, 0x00, 0x00 } },
	{ TAS2560_BOOST_TABLE_CTRL1 + 4,  { 0x21, 0x3d, 0x71, 0x00 } },
	{ TAS2560_BOOST_TABLE_CTRL1 + 8,  { 0x24, 0x7a, 0xe1, 0x00 } },
	{ TAS2560_BOOST_TABLE_CTRL1 + 12, { 0x27, 0xb8, 0x52, 0x00 } },
	{ TAS2560_BOOST_TABLE_CTRL1 + 16, { 0x2a, 0xf5, 0xc3, 0x00 } },
	{ TAS2560_BOOST_TABLE_CTRL1 + 20, { 0x2e, 0x33, 0x33, 0x00 } },
	{ TAS2560_BOOST_TABLE_CTRL1 + 24, { 0x31, 0x70, 0xa4, 0x00 } },
	{ TAS2560_BOOST_TABLE_CTRL1 + 28, { 0x34, 0xae, 0x14, 0x00 } },
};

static const struct tas2560_coef tas2560_boost_6ohm[] = {
	{ TAS2560_BOOST_ON,		{ 0x73, 0x33, 0x33, 0x33 } },
	{ TAS2560_BOOST_OFF,		{ 0x6b, 0x85, 0x1e, 0xb8 } },
	{ TAS2560_BOOST_TABLE_CTRL1 + 0,  { 0x1d, 0x99, 0x99, 0x99 } },
	{ TAS2560_BOOST_TABLE_CTRL1 + 4,  { 0x20, 0xcc, 0xcc, 0xcc } },
	{ TAS2560_BOOST_TABLE_CTRL1 + 8,  { 0x24, 0x00, 0x00, 0x00 } },
	{ TAS2560_BOOST_TABLE_CTRL1 + 12, { 0x27, 0x33, 0x33, 0x33 } },
	{ TAS2560_BOOST_TABLE_CTRL1 + 16, { 0x2a, 0x66, 0x66, 0x66 } },
	{ TAS2560_BOOST_TABLE_CTRL1 + 20, { 0x2d, 0x99, 0x99, 0x99 } },
	{ TAS2560_BOOST_TABLE_CTRL1 + 24, { 0x30, 0xcc, 0xcc, 0xcc } },
	{ TAS2560_BOOST_TABLE_CTRL1 + 28, { 0x34, 0x00, 0x00, 0x00 } },
};

static const struct tas2560_coef tas2560_postpwrup[] = {
	{ TAS2560_IDLE_CHNL_DETECT,	{ 0x00, 0x00, 0x00, 0x00 } },
	/* I-sense path HPF cut-off 2 Hz, then all-pass HPF */
	{ TAS2560_ISENSE_PATH_CTL1,	{ 0x7f, 0xfb, 0xb5, 0x00 } },
	{ TAS2560_ISENSE_PATH_CTL2,	{ 0x80, 0x04, 0x4c, 0x00 } },
	{ TAS2560_ISENSE_PATH_CTL3,	{ 0x7f, 0xf7, 0x6a, 0x00 } },
	{ TAS2560_HPF_CUTOFF_CTL1,	{ 0x7f, 0xff, 0xff, 0xff } },
	{ TAS2560_HPF_CUTOFF_CTL2,	{ 0x00, 0x00, 0x00, 0x00 } },
	{ TAS2560_HPF_CUTOFF_CTL3,	{ 0x00, 0x00, 0x00, 0x00 } },
};

static const struct tas2560_coef tas2560_postpwrup_tail[] = {
	{ TAS2560_BOOST_HEAD,		{ 0x06, 0x66, 0x66, 0x00 } },
	{ TAS2560_THERMAL_FOLDBACK,	{ 0x39, 0x80, 0x00, 0x00 } },
	/* V-sense delay biquad, 3/8 sample at 48 kHz */
	{ TAS2560_VSENSE_DEL_CTL1 + 0,	{ 0x3a, 0x46, 0x74, 0x00 } },
	{ TAS2560_VSENSE_DEL_CTL1 + 4,	{ 0x22, 0xf3, 0x07, 0x00 } },
	{ TAS2560_VSENSE_DEL_CTL1 + 8,	{ 0x80, 0x77, 0x61, 0x00 } },
	{ TAS2560_VSENSE_DEL_CTL1 + 12,	{ 0x22, 0xa7, 0xcc, 0x00 } },
	{ TAS2560_VSENSE_DEL_CTL1 + 16,	{ 0x3a, 0x0c, 0x93, 0x00 } },
};

static int tas2560_write_coefs(struct tas2560 *tas,
			       const struct tas2560_coef *c, int n)
{
	int i, ret;

	for (i = 0; i < n; i++) {
		ret = regmap_bulk_write(tas->regmap, c[i].reg, c[i].val, 4);
		if (ret)
			return ret;
	}
	return 0;
}

/* PPG gain: index 0..110, 110 = 0 dB. Q31 value = 10^(dB/20) * 2^31. */
static int tas2560_write_ppg(struct tas2560 *tas)
{
	u8 val[4];
	u64 q31;
	int db_x10 = ((int)tas->ppg - 110) * 5;	/* 0.5 dB per step */
	int i;

	/* 10^(-0.05/20) ~= 0.994260; iterate to avoid floating point */
	q31 = 0x7fffffffULL;
	for (i = 0; i < -db_x10 / 5; i++)
		q31 = q31 * 994260ULL / 1000000ULL;

	val[0] = (q31 >> 24) & 0xff;
	val[1] = (q31 >> 16) & 0xff;
	val[2] = (q31 >> 8) & 0xff;
	val[3] = q31 & 0xff;
	return regmap_bulk_write(tas->regmap, TAS2560_PPG, val, 4);
}

static int tas2560_hw_init(struct tas2560 *tas)
{
	struct regmap *m = tas->regmap;
	static const u8 load_val[] = { 0x83, 0x8b, 0x9b };
	int ret;

	if (tas->reset_gpio) {
		gpiod_set_value_cansleep(tas->reset_gpio, 1);
		usleep_range(1000, 2000);
		gpiod_set_value_cansleep(tas->reset_gpio, 0);
		usleep_range(2000, 3000);
	}

	ret = regmap_write(m, TAS2560_PAGE_SEL, 0);
	if (ret)
		return ret;

	ret = regmap_write(m, TAS2560_SW_RESET, 0x01);
	if (ret)
		return ret;
	usleep_range(1000, 2000);

	/* defaults */
	regmap_write(m, TAS2560_DR_BOOST_REG_1, 0x0c);
	regmap_write(m, TAS2560_DR_BOOST_REG_2, 0x33);
	regmap_write(m, TAS2560_CLK_ERR_CTRL2, 0x21);

	/* PLL from BCLK, P = 1, J set in hw_params, D = 0 */
	regmap_write(m, TAS2560_CLK_SEL, 0x01);
	regmap_write(m, TAS2560_SET_FREQ, 0x20);
	regmap_write(m, TAS2560_PLL_D_MSB, 0x00);
	regmap_write(m, TAS2560_PLL_D_LSB, 0x00);

	/* 48 kHz */
	regmap_write(m, TAS2560_SR_CTRL1, 0x01);
	regmap_write(m, TAS2560_SR_CTRL2, 0x08);
	regmap_write(m, TAS2560_SR_CTRL3, 0x10);

	regmap_write(m, TAS2560_LOAD, load_val[tas->load]);

	/* I2S, BCLK/WCLK inputs, normal polarity, no offset */
	regmap_update_bits(m, TAS2560_ASI_CFG_1,
			   TAS2560_ASI_DIRINV_MASK | TAS2560_ASI_CFG_1_BIT1,
			   TAS2560_ASI_CFG_1_BIT1);
	regmap_update_bits(m, TAS2560_DAI_FMT, TAS2560_DAI_FMT_FMT_MASK, 0);
	ret = regmap_write(m, TAS2560_ASI_OFFSET_1, 0x00);

	tas->powered = false;
	return ret;
}

static int tas2560_power_up(struct tas2560 *tas)
{
	struct regmap *m = tas->regmap;
	int ret;

	ret = regmap_write(m, TAS2560_DEV_MODE, 0x02);
	if (ret)
		return ret;
	regmap_write(m, TAS2560_PWR, 0x41);		/* power up, muted */
	usleep_range(2000, 3000);

	tas2560_write_coefs(tas, tas2560_postpwrup,
			    ARRAY_SIZE(tas2560_postpwrup));
	tas2560_write_ppg(tas);
	if (tas->load == TAS2560_LOAD_8OHM)
		tas2560_write_coefs(tas, tas2560_boost_8ohm,
				    ARRAY_SIZE(tas2560_boost_8ohm));
	else if (tas->load == TAS2560_LOAD_6OHM)
		tas2560_write_coefs(tas, tas2560_boost_6ohm,
				    ARRAY_SIZE(tas2560_boost_6ohm));
	tas2560_write_coefs(tas, tas2560_postpwrup_tail,
			    ARRAY_SIZE(tas2560_postpwrup_tail));

	/* unmute */
	regmap_write(m, TAS2560_CLK_ERR_CTRL, 0x0b);
	regmap_write(m, TAS2560_INT_GEN, 0xff);
	ret = regmap_write(m, TAS2560_PWR, 0x40);
	if (!ret)
		tas->powered = true;
	return ret;
}

static int tas2560_power_down(struct tas2560 *tas)
{
	struct regmap *m = tas->regmap;

	regmap_write(m, TAS2560_INT_GEN, 0x00);
	regmap_write(m, TAS2560_CLK_ERR_CTRL, 0x00);
	regmap_write(m, TAS2560_PWR, 0x41);
	msleep(10);
	regmap_write(m, TAS2560_PWR, 0x01);
	msleep(20);
	tas->powered = false;
	return regmap_write(m, TAS2560_DEV_MODE, 0x01);
}

static int tas2560_hw_params(struct snd_pcm_substream *substream,
			     struct snd_pcm_hw_params *params,
			     struct snd_soc_dai *dai)
{
	struct tas2560 *tas = snd_soc_component_get_drvdata(dai->component);
	unsigned int rate = params_rate(params);
	unsigned int width = params_width(params);
	unsigned int bclk = snd_soc_params_to_bclk(params);
	unsigned int wlen, j;

	if (rate != 48000) {
		dev_err(tas->dev, "unsupported rate %u\n", rate);
		return -EINVAL;
	}

	switch (width) {
	case 16: wlen = 0; break;
	case 20: wlen = 1; break;
	case 24: wlen = 2; break;
	case 32: wlen = 3; break;
	default:
		return -EINVAL;
	}

	/* PLL output must be 49.152 MHz: J = 49.152 MHz / BCLK */
	switch (bclk) {
	case 1536000: j = 0x20; break;
	case 3072000: j = 0x10; break;
	default:
		dev_err(tas->dev, "unsupported BCLK %u\n", bclk);
		return -EINVAL;
	}

	regmap_write(tas->regmap, TAS2560_SET_FREQ, j);
	return regmap_update_bits(tas->regmap, TAS2560_DAI_FMT,
				  TAS2560_DAI_FMT_WLEN_MASK, wlen);
}

static int tas2560_set_fmt(struct snd_soc_dai *dai, unsigned int fmt)
{
	if ((fmt & SND_SOC_DAIFMT_CLOCK_PROVIDER_MASK) != SND_SOC_DAIFMT_CBC_CFC)
		return -EINVAL;
	if ((fmt & SND_SOC_DAIFMT_FORMAT_MASK) != SND_SOC_DAIFMT_I2S)
		return -EINVAL;
	if ((fmt & SND_SOC_DAIFMT_INV_MASK) != SND_SOC_DAIFMT_NB_NF)
		return -EINVAL;
	return 0;
}

static int tas2560_mute(struct snd_soc_dai *dai, int mute, int stream)
{
	struct tas2560 *tas = snd_soc_component_get_drvdata(dai->component);

	if (stream != SNDRV_PCM_STREAM_PLAYBACK)
		return 0;
	if (!mute && !tas->powered)
		return tas2560_power_up(tas);
	if (mute && tas->powered)
		return tas2560_power_down(tas);
	return 0;
}

static const struct snd_soc_dai_ops tas2560_dai_ops = {
	.hw_params	= tas2560_hw_params,
	.set_fmt	= tas2560_set_fmt,
	.mute_stream	= tas2560_mute,
	.no_capture_mute = 1,
};

static struct snd_soc_dai_driver tas2560_dai = {
	.name = "tas2560-asi1",
	.playback = {
		.stream_name	= "ASI1 Playback",
		.channels_min	= 1,
		.channels_max	= 2,
		.rates		= SNDRV_PCM_RATE_48000,
		.formats	= SNDRV_PCM_FMTBIT_S16_LE |
				  SNDRV_PCM_FMTBIT_S24_LE |
				  SNDRV_PCM_FMTBIT_S32_LE,
	},
	.ops = &tas2560_dai_ops,
};

static const struct snd_soc_dapm_widget tas2560_dapm_widgets[] = {
	SND_SOC_DAPM_AIF_IN("ASI1 IN", "ASI1 Playback", 0, SND_SOC_NOPM, 0, 0),
	SND_SOC_DAPM_OUTPUT("OUT"),
};

static const struct snd_soc_dapm_route tas2560_dapm_routes[] = {
	{ "OUT", NULL, "ASI1 IN" },
};

static const struct snd_soc_component_driver tas2560_component = {
	.dapm_widgets		= tas2560_dapm_widgets,
	.num_dapm_widgets	= ARRAY_SIZE(tas2560_dapm_widgets),
	.dapm_routes		= tas2560_dapm_routes,
	.num_dapm_routes	= ARRAY_SIZE(tas2560_dapm_routes),
	.endianness		= 1,
};

static const struct regmap_range_cfg tas2560_ranges[] = {
	{
		.range_min	= 0,
		.range_max	= TAS2560_MAX_REG,
		.selector_reg	= TAS2560_PAGE_SEL,
		.selector_mask	= 0xff,
		.selector_shift	= 0,
		.window_start	= 0,
		.window_len	= 128,
	},
};

static const struct regmap_config tas2560_regmap = {
	.reg_bits	= 8,
	.val_bits	= 8,
	.max_register	= TAS2560_MAX_REG,
	.ranges		= tas2560_ranges,
	.num_ranges	= ARRAY_SIZE(tas2560_ranges),
	.cache_type	= REGCACHE_NONE,
};

static int tas2560_i2c_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct tas2560 *tas;
	int ret;

	tas = devm_kzalloc(dev, sizeof(*tas), GFP_KERNEL);
	if (!tas)
		return -ENOMEM;
	tas->dev = dev;
	i2c_set_clientdata(client, tas);

	tas->load = TAS2560_LOAD_8OHM;
	of_property_read_u32(dev->of_node, "ti,load", &tas->load);
	if (tas->load > TAS2560_LOAD_4OHM)
		return dev_err_probe(dev, -EINVAL, "invalid ti,load\n");
	tas->ppg = 110;
	of_property_read_u32(dev->of_node, "ti,ppg", &tas->ppg);
	if (tas->ppg > 110)
		tas->ppg = 110;

	tas->reset_gpio = devm_gpiod_get_optional(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(tas->reset_gpio))
		return dev_err_probe(dev, PTR_ERR(tas->reset_gpio),
				     "failed to get reset gpio\n");

	tas->regmap = devm_regmap_init_i2c(client, &tas2560_regmap);
	if (IS_ERR(tas->regmap))
		return dev_err_probe(dev, PTR_ERR(tas->regmap),
				     "failed to init regmap\n");

	ret = tas2560_hw_init(tas);
	if (ret)
		return dev_err_probe(dev, ret, "failed to initialise amplifier\n");

	return devm_snd_soc_register_component(dev, &tas2560_component,
					       &tas2560_dai, 1);
}

static const struct of_device_id tas2560_of_match[] = {
	{ .compatible = "ti,tas2560" },
	{ }
};
MODULE_DEVICE_TABLE(of, tas2560_of_match);

static const struct i2c_device_id tas2560_i2c_id[] = {
	{ "tas2560" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, tas2560_i2c_id);

static struct i2c_driver tas2560_i2c_driver = {
	.driver = {
		.name		= "tas2560",
		.of_match_table	= tas2560_of_match,
	},
	.probe		= tas2560_i2c_probe,
	.id_table	= tas2560_i2c_id,
};
module_i2c_driver(tas2560_i2c_driver);

MODULE_DESCRIPTION("TI TAS2560 smart amplifier driver (minimal)");
MODULE_AUTHOR("HNT");
MODULE_LICENSE("GPL");
