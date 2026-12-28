// SPDX-License-Identifier: GPL-2.0-only
/*
 * Samsung Galaxy S7 sound card: Exynos8890 I2S0, CS47L91 codec
 *
 * From the Galaxy S6 card (zeroflte_wm1840.c). I2S0 <-> codec AIF1 (codec is the
 * clock provider), codec AIF4 -> MAX98506 speaker amplifier, optional for now.
 * All outputs start switched off.
 */

#include <linux/clk.h>
#include <linux/irqchip/irq-madera.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/workqueue.h>
#include <sound/jack.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>

#include <linux/mfd/madera/core.h>
#include <linux/mfd/madera/registers.h>

#include "../codecs/madera.h"
#include "i2s.h"
#include "i2s-regs.h"

#define HEROLTE_AMP_BCLK	1	/* MAX98505: clocked from its bit clock */

struct herolte_card {
	struct snd_soc_card card;
	struct clk *mclk;
	unsigned int sysclk_rate;
	bool sysclk_on;
	struct madera *madera;
	struct snd_soc_jack jack;
	struct delayed_work jack_work;
};

/*
 * The socket has two switches, on JD1 and JD2, both low with a plug in. The
 * codec combines them in its microphone clamp (mode 8, as in Samsung's tree),
 * whose raw status is 0 with a plug in. Insertion only: no microphone or
 * button detection. Outputs are left to user space.
 */
#define HEROLTE_CLAMP_JDL_JD2L	0x8
#define HEROLTE_JACK_SETTLE_MS	300

static void herolte_jack_work(struct work_struct *work)
{
	struct herolte_card *priv = container_of(work, struct herolte_card, jack_work.work);
	unsigned int val;
	int ret;

	ret = pm_runtime_resume_and_get(priv->madera->dev);
	if (!ret) {
		ret = regmap_read(priv->madera->regmap, MADERA_IRQ1_RAW_STATUS_7, &val);
		pm_runtime_put_autosuspend(priv->madera->dev);
	}
	if (ret) {
		dev_err(priv->card.dev, "cannot read the jack state: %d\n", ret);
		return;
	}
	dev_dbg(priv->card.dev, "jack status 0x%x\n", val);
	snd_soc_jack_report(&priv->jack, val & MADERA_MICD_CLAMP_RISE_STS1 ? 0 : SND_JACK_HEADPHONE,
			    SND_JACK_HEADPHONE);
}

static irqreturn_t herolte_jack_irq(int irq, void *data)
{
	struct herolte_card *priv = data;

	mod_delayed_work(system_freezable_wq, &priv->jack_work,
			 msecs_to_jiffies(HEROLTE_JACK_SETTLE_MS));
	return IRQ_HANDLED;
}

static int herolte_jack_init(struct snd_soc_pcm_runtime *rtd)
{
	struct herolte_card *priv = snd_soc_card_get_drvdata(rtd->card);
	struct madera *madera = dev_get_drvdata(snd_soc_rtd_to_codec(rtd, 0)->component->dev->parent);
	int ret;

	priv->madera = madera;
	INIT_DELAYED_WORK(&priv->jack_work, herolte_jack_work);
	ret = snd_soc_card_jack_new(rtd->card, "Headphone Jack", SND_JACK_HEADPHONE, &priv->jack);
	if (ret)
		return ret;

	ret = regmap_update_bits(madera->regmap, MADERA_MICD_CLAMP_CONTROL,
				 MADERA_MICD_CLAMP_MODE_MASK, HEROLTE_CLAMP_JDL_JD2L);
	if (!ret)
		ret = regmap_update_bits(madera->regmap, MADERA_INTERRUPT_DEBOUNCE_7,
					 MADERA_MICD_CLAMP_DB | MADERA_JD1_DB | MADERA_JD2_DB,
					 MADERA_MICD_CLAMP_DB | MADERA_JD1_DB | MADERA_JD2_DB);
	if (!ret)
		ret = regmap_update_bits(madera->regmap, MADERA_JACK_DETECT_ANALOGUE,
					 MADERA_JD1_ENA | MADERA_JD2_ENA,
					 MADERA_JD1_ENA | MADERA_JD2_ENA);
	if (ret)
		return ret;

	ret = madera_request_irq(madera, MADERA_IRQ_MICD_CLAMP_RISE, "jack out",
				 herolte_jack_irq, priv);
	if (ret)
		return ret;
	ret = madera_request_irq(madera, MADERA_IRQ_MICD_CLAMP_FALL, "jack in",
				 herolte_jack_irq, priv);
	if (ret) {
		madera_free_irq(madera, MADERA_IRQ_MICD_CLAMP_RISE, priv);
		return ret;
	}

	queue_delayed_work(system_freezable_wq, &priv->jack_work,
			   msecs_to_jiffies(HEROLTE_JACK_SETTLE_MS));
	return 0;
}

static void herolte_jack_exit(struct snd_soc_pcm_runtime *rtd)
{
	struct herolte_card *priv = snd_soc_card_get_drvdata(rtd->card);

	madera_free_irq(priv->madera, MADERA_IRQ_MICD_CLAMP_FALL, priv);
	madera_free_irq(priv->madera, MADERA_IRQ_MICD_CLAMP_RISE, priv);
	cancel_delayed_work_sync(&priv->jack_work);
	regmap_update_bits(priv->madera->regmap, MADERA_JACK_DETECT_ANALOGUE,
			   MADERA_JD1_ENA | MADERA_JD2_ENA, 0);
}

static int herolte_start_sysclk(struct snd_soc_card *card)
{
	struct herolte_card *priv = snd_soc_card_get_drvdata(card);
	struct snd_soc_pcm_runtime *rtd = snd_soc_get_pcm_runtime(card, &card->dai_link[0]);
	struct snd_soc_component *codec = snd_soc_rtd_to_codec(rtd, 0)->component;
	int ret;

	if (priv->sysclk_on)
		return 0;

	ret = clk_prepare_enable(priv->mclk);
	if (ret)
		return ret;

	ret = snd_soc_component_set_pll(codec, MADERA_FLL1_REFCLK, MADERA_FLL_SRC_MCLK1,
					clk_get_rate(priv->mclk), priv->sysclk_rate);
	if (ret)
		goto err_clk;

	ret = snd_soc_component_set_sysclk(codec, MADERA_CLK_SYSCLK_1, MADERA_CLK_SRC_FLL1,
					   priv->sysclk_rate, SND_SOC_CLOCK_IN);
	if (ret)
		goto err_pll;

	priv->sysclk_on = true;
	return 0;

err_pll:
	snd_soc_component_set_pll(codec, MADERA_FLL1_REFCLK, MADERA_FLL_SRC_NONE, 0, 0);
err_clk:
	clk_disable_unprepare(priv->mclk);
	dev_err(card->dev, "failed to start the codec clock: %d\n", ret);
	return ret;
}

static void herolte_stop_sysclk(struct snd_soc_card *card)
{
	struct herolte_card *priv = snd_soc_card_get_drvdata(card);
	struct snd_soc_pcm_runtime *rtd = snd_soc_get_pcm_runtime(card, &card->dai_link[0]);
	struct snd_soc_component *codec = snd_soc_rtd_to_codec(rtd, 0)->component;

	if (!priv->sysclk_on)
		return;

	snd_soc_component_set_pll(codec, MADERA_FLL1_REFCLK, MADERA_FLL_SRC_NONE, 0, 0);
	snd_soc_component_set_sysclk(codec, MADERA_CLK_SYSCLK_1, MADERA_CLK_SRC_FLL1, 0, 0);
	clk_disable_unprepare(priv->mclk);
	priv->sysclk_on = false;
}

static int herolte_set_bias_level(struct snd_soc_card *card, struct snd_soc_dapm_context *dapm,
				   enum snd_soc_bias_level level)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_get_pcm_runtime(card, &card->dai_link[0]);

	if (snd_soc_dapm_to_dev(dapm) != snd_soc_rtd_to_codec(rtd, 0)->dev)
		return 0;

	if (level == SND_SOC_BIAS_PREPARE && snd_soc_dapm_get_bias_level(dapm) == SND_SOC_BIAS_STANDBY)
		return herolte_start_sysclk(card);

	return 0;
}

static int herolte_set_bias_level_post(struct snd_soc_card *card,
					struct snd_soc_dapm_context *dapm,
					enum snd_soc_bias_level level)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_get_pcm_runtime(card, &card->dai_link[0]);

	if (snd_soc_dapm_to_dev(dapm) == snd_soc_rtd_to_codec(rtd, 0)->dev && level == SND_SOC_BIAS_STANDBY)
		herolte_stop_sysclk(card);

	return 0;
}

static int herolte_aif1_hw_params(struct snd_pcm_substream *substream,
				   struct snd_pcm_hw_params *params)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct snd_soc_dai *i2s = snd_soc_rtd_to_cpu(rtd, 0);
	int ret;

	ret = snd_soc_dai_set_sysclk(i2s, SAMSUNG_I2S_CDCLK, 0, SND_SOC_CLOCK_IN);
	if (ret)
		return ret;

	return snd_soc_dai_set_sysclk(i2s, SAMSUNG_I2S_OPCLK, 0, MOD_OPCLK_PCLK);
}

static const struct snd_soc_ops herolte_aif1_ops = {
	.hw_params = herolte_aif1_hw_params,
};

static int herolte_amp_init(struct snd_soc_pcm_runtime *rtd)
{
	return snd_soc_dai_set_sysclk(snd_soc_rtd_to_codec(rtd, 0), HEROLTE_AMP_BCLK, 0,
				      SND_SOC_CLOCK_IN);
}

static const struct snd_soc_pcm_stream herolte_amp_params = {
	.formats = SNDRV_PCM_FMTBIT_S16_LE,
	.rate_min = 48000,
	.rate_max = 48000,
	.channels_min = 2,
	.channels_max = 2,
};

SND_SOC_DAILINK_DEFS(aif1,
	DAILINK_COMP_ARRAY(COMP_EMPTY()),
	DAILINK_COMP_ARRAY(COMP_CODEC("cs47l90-codec", "cs47l90-aif1")),
	DAILINK_COMP_ARRAY(COMP_EMPTY()));

SND_SOC_DAILINK_DEFS(amp,
	DAILINK_COMP_ARRAY(COMP_CPU("cs47l90-aif4")),
	DAILINK_COMP_ARRAY(COMP_CODEC(NULL, "max98505-aif1")));

static struct snd_soc_dai_link herolte_links[] = {
	{
		.name = "HiFi",
		.stream_name = "HiFi AIF1",
		.ops = &herolte_aif1_ops,
		.init = herolte_jack_init,
		.exit = herolte_jack_exit,
		.dai_fmt = SND_SOC_DAIFMT_I2S | SND_SOC_DAIFMT_NB_NF | SND_SOC_DAIFMT_CBP_CFP,
		SND_SOC_DAILINK_REG(aif1),
	}, {
		.name = "Speaker Amplifier",
		.stream_name = "Speaker AIF4",
		.init = herolte_amp_init,
		.c2c_params = &herolte_amp_params,
		.num_c2c_params = 1,
		.dai_fmt = SND_SOC_DAIFMT_I2S | SND_SOC_DAIFMT_NB_NF | SND_SOC_DAIFMT_CBC_CFC,
		SND_SOC_DAILINK_REG(amp),
	},
};

static const struct snd_kcontrol_new herolte_controls[] = {
	SOC_DAPM_PIN_SWITCH("SPK"),
	SOC_DAPM_PIN_SWITCH("HP"),
	SOC_DAPM_PIN_SWITCH("RCV"),
	SOC_DAPM_PIN_SWITCH("Main Mic"),
	SOC_DAPM_PIN_SWITCH("Sub Mic"),
};

static const struct snd_soc_dapm_widget herolte_widgets[] = {
	SND_SOC_DAPM_SPK("SPK", NULL),
	SND_SOC_DAPM_HP("HP", NULL),
	SND_SOC_DAPM_SPK("RCV", NULL),
	SND_SOC_DAPM_MIC("Main Mic", NULL),
	SND_SOC_DAPM_MIC("Sub Mic", NULL),
};

static const struct snd_soc_dapm_route herolte_routes[] = {
	{ "HP", NULL, "HPOUT1L" },
	{ "HP", NULL, "HPOUT1R" },
	{ "RCV", NULL, "HPOUT3L" },
	{ "RCV", NULL, "HPOUT3R" },
	/* both are digital microphones */
	{ "Main Mic", NULL, "MICBIAS2A" },
	{ "IN1ARN", NULL, "Main Mic" },
	{ "Sub Mic", NULL, "MICBIAS2B" },
	{ "DMICDAT3", NULL, "Sub Mic" },
};

static const struct snd_soc_dapm_route herolte_amp_routes[] = {
	{ "SPK", NULL, "SPKOUT" },
};

static int herolte_late_probe(struct snd_soc_card *card)
{
	static const char * const pins[] = { "SPK", "HP", "RCV", "Main Mic", "Sub Mic" };
	struct snd_soc_pcm_runtime *rtd = snd_soc_get_pcm_runtime(card, &card->dai_link[0]);
	int i, ret;

	for (i = 0; i < ARRAY_SIZE(pins); i++)
		snd_soc_dapm_disable_pin(snd_soc_card_to_dapm(card), pins[i]);

	/* 1.8 V for the microphones: 1.5 V + 3 x 0.1 V */
	ret = snd_soc_component_update_bits(snd_soc_rtd_to_codec(rtd, 0)->component,
					    MADERA_MIC_BIAS_CTRL_2, MADERA_MICB1_LVL_MASK,
					    3 << MADERA_MICB1_LVL_SHIFT);
	if (ret < 0)
		return ret;

	ret = snd_soc_dai_set_sysclk(snd_soc_rtd_to_codec(rtd, 0), MADERA_CLK_SYSCLK_1, 0, 0);
	if (ret)
		return ret;

	if (card->num_links < 2)
		return snd_soc_dapm_sync(snd_soc_card_to_dapm(card));

	ret = snd_soc_dapm_add_routes(snd_soc_card_to_dapm(card), herolte_amp_routes,
				      ARRAY_SIZE(herolte_amp_routes));
	if (ret)
		return ret;

	rtd = snd_soc_get_pcm_runtime(card, &card->dai_link[1]);
	ret = snd_soc_dai_set_sysclk(snd_soc_rtd_to_cpu(rtd, 0), MADERA_CLK_SYSCLK_1, 0, 0);
	if (ret)
		return ret;

	return snd_soc_dapm_sync(snd_soc_card_to_dapm(card));
}

static int herolte_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *i2s, *amp;
	struct herolte_card *priv;
	struct snd_soc_card *card;
	int ret;

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->sysclk_rate = 98304000;
	priv->mclk = devm_clk_get(dev, "mclk");
	if (IS_ERR(priv->mclk))
		return dev_err_probe(dev, PTR_ERR(priv->mclk), "no codec clock\n");

	i2s = of_parse_phandle(dev->of_node, "samsung,i2s-controller", 0);
	amp = of_parse_phandle(dev->of_node, "samsung,speaker-amplifier", 0);
	if (!i2s) {
		of_node_put(amp);
		return dev_err_probe(dev, -EINVAL, "I2S controller missing\n");
	}
	/* Kept for as long as the static links point to them */
	herolte_links[0].cpus->of_node = i2s;
	herolte_links[0].platforms->of_node = i2s;
	herolte_links[1].codecs->of_node = amp;

	card = &priv->card;
	card->name = "Galaxy S7";
	card->owner = THIS_MODULE;
	card->dev = dev;
	card->dai_link = herolte_links;
	card->num_links = amp ? 2 : 1;
	card->controls = herolte_controls;
	card->num_controls = ARRAY_SIZE(herolte_controls);
	card->dapm_widgets = herolte_widgets;
	card->num_dapm_widgets = ARRAY_SIZE(herolte_widgets);
	card->dapm_routes = herolte_routes;
	card->num_dapm_routes = ARRAY_SIZE(herolte_routes);
	card->late_probe = herolte_late_probe;
	card->set_bias_level = herolte_set_bias_level;
	card->set_bias_level_post = herolte_set_bias_level_post;
	snd_soc_card_set_drvdata(card, priv);

	ret = devm_snd_soc_register_card(dev, card);
	if (ret)
		return dev_err_probe(dev, ret, "failed to register the sound card\n");

	return 0;
}

static const struct of_device_id herolte_of_match[] = {
	{ .compatible = "samsung,herolte-audio" },
	{ }
};
MODULE_DEVICE_TABLE(of, herolte_of_match);

static struct platform_driver herolte_driver = {
	.driver = {
		.name = "herolte-audio",
		.pm = &snd_soc_pm_ops,
		.of_match_table = herolte_of_match,
	},
	.probe = herolte_probe,
};
module_platform_driver(herolte_driver);

MODULE_DESCRIPTION("Samsung Galaxy S7 sound card");
MODULE_LICENSE("GPL");
