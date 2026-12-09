// SPDX-License-Identifier: GPL-2.0
/*
 * ALSA SoC machine driver for Samsung Galaxy S6 (SM-G9209 / zeroflte)
 *
 * Hardware topology:
 *
 *   AP (Exynos7420 I2S0 @ 0x11440000, slave)
 *       <== AIF1 (I2S, codec master) ==> WM1840 (CS47L85, SPI0)
 *                                           |-- HPOUT1L/R --> Headphone
 *                                           |-- HPOUT3L/R --> Earpiece
 *                                           |-- AIF4 (I2S master) --> MAX98505 (I2C 0x31) --> Speaker
 *                                           |-- IN1AL + MICBIAS1 <-- Main Mic
 *                                           |-- IN2BL + MICBIAS2 <-- Headset Mic
 *                                           |-- IN3L  + MICBIAS4 <-- Sub Mic
 *
 * Clocking:
 *   - CMU_AUD PLL/mux is left untouched so Bluetooth UART stays intact.
 *   - AP provides MCLK1 = 24 MHz via PMU CLKOUT (PMU_DEBUG 0x105c0a00).
 *   - WM1840 FLL1 multiplies MCLK1 up to SYSCLK_1 (24.576 / 22.5792 MHz family)
 *     and drives both AIF1 (to AP I2S0) and AIF4 (to MAX98505, BCLK-slave).
 *
 * Copyright (c) 2026
 */

#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/mfd/madera/core.h>
#include <linux/mfd/madera/registers.h>
#include <linux/mfd/syscon.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm_runtime.h>
#include <linux/regmap.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>
#include <sound/soc-dai.h>

#include "i2s.h"
#include "../codecs/madera.h"

#define DRV_NAME		"zeroflte-audio"

/* MCLK1 comes from the PMU CLKOUT, which is the 24 MHz XXTI crystal. */
#define ZEROFLTE_MCLK1_HZ	24000000

/*
 * PMU_DEBUG (PMU base 0x105c0000 + 0x0a00).
 *   bit 0      CLKOUT_DISABLE (1 = clock off)
 *   bits 12:8  CLKOUT_SEL, 0x10 = XXTI (24 MHz)
 * vendor writes 0x1000 to enable and 0x1001 to disable.
 */
#define ZEROFLTE_PMU_DEBUG		0x0a00
#define ZEROFLTE_PMU_CLKOUT_MASK	0x1f01
#define ZEROFLTE_PMU_CLKOUT_ON		0x1000

struct zeroflte_priv {
	struct regmap *pmu;
	struct gpio_desc *ldoena;
	struct snd_soc_component *codec_comp;
	unsigned int sysclk_rate;
	unsigned int active_sysclk;
	bool pmu_clkout_on;
};

static unsigned int zeroflte_sysclk_for_rate(unsigned int rate)
{
	/*
	 * CS47L85 / WM1840 FLL1 fout must be in [90 MHz, 100 MHz]
	 * (matching vendor pacific_wm1840_priv.sysclk_rate = 98.304 MHz).
	 */
	if (rate % 4000 == 0)
		return 98304000;		/* 48 kHz family (2048 * 48k) */

	return 90316800;			/* 44.1 kHz family (2048 * 44.1k) */
}

static int zeroflte_start_sysclk(struct snd_soc_card *card, unsigned int rate)
{
	struct zeroflte_priv *priv = snd_soc_card_get_drvdata(card);
	struct snd_soc_component *comp = priv->codec_comp;
	int ret;

	if (!comp)
		return 0;

	if (priv->active_sysclk == rate)
		return 0;

	/* FLL1: 24 MHz MCLK1 -> SYSCLK_1 */
	ret = snd_soc_component_set_pll(comp, MADERA_FLL1_REFCLK,
					MADERA_FLL_SRC_MCLK1,
					ZEROFLTE_MCLK1_HZ, rate);
	if (ret) {
		dev_err(card->dev, "Failed to set FLL1 to %u Hz: %d\n",
			rate, ret);
		return ret;
	}

	ret = snd_soc_component_set_sysclk(comp, MADERA_CLK_SYSCLK_1,
					   MADERA_CLK_SRC_FLL1, rate,
					   SND_SOC_CLOCK_IN);
	if (ret) {
		dev_err(card->dev, "Failed to set SYSCLK_1 to %u Hz: %d\n",
			rate, ret);
		return ret;
	}

	priv->active_sysclk = rate;
	return 0;
}

static int zeroflte_stop_sysclk(struct snd_soc_card *card)
{
	struct zeroflte_priv *priv = snd_soc_card_get_drvdata(card);
	struct snd_soc_component *comp = priv->codec_comp;
	int ret;

	if (!comp || !priv->active_sysclk)
		return 0;

	ret = snd_soc_component_set_pll(comp, MADERA_FLL1_REFCLK,
					MADERA_FLL_SRC_MCLK1, 0, 0);
	if (ret)
		dev_err(card->dev, "Failed to stop FLL1: %d\n", ret);

	ret = snd_soc_component_set_sysclk(comp, MADERA_CLK_SYSCLK_1,
					   MADERA_CLK_SRC_FLL1, 0,
					   SND_SOC_CLOCK_IN);
	if (ret)
		dev_err(card->dev, "Failed to stop SYSCLK_1: %d\n", ret);

	priv->active_sysclk = 0;
	return 0;
}

static int zeroflte_hw_params(struct snd_pcm_substream *substream,
			      struct snd_pcm_hw_params *params)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct snd_soc_card *card = rtd->card;
	struct zeroflte_priv *priv = snd_soc_card_get_drvdata(card);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);
	unsigned int rate = params_rate(params);
	unsigned int sysclk = zeroflte_sysclk_for_rate(rate);
	int ret;

	dev_dbg(rtd->dev, "%s: rate %u Hz, sysclk %u Hz\n",
		__func__, rate, sysclk);

	priv->sysclk_rate = sysclk;

	/* Match AIF4 C2C speaker link rate family to SYSCLK_1 (0=48k, 1=44.1k) */
	if (card->num_links > 1) {
		struct snd_soc_pcm_runtime *aif4_rtd;

		aif4_rtd = snd_soc_get_pcm_runtime(card, &card->dai_link[1]);
		if (aif4_rtd)
			aif4_rtd->c2c_params_select = (rate % 4000 == 0) ? 0 : 1;
	}

	ret = zeroflte_start_sysclk(card, sysclk);
	if (ret)
		return ret;

	/* AP I2S0 is BCLK/LRCLK slave: gate CDCLK and run from PCLK */
	ret = snd_soc_dai_set_sysclk(cpu_dai, SAMSUNG_I2S_CDCLK, 0,
				     SND_SOC_CLOCK_IN);
	if (ret)
		return ret;

	return snd_soc_dai_set_sysclk(cpu_dai, SAMSUNG_I2S_OPCLK, 0,
				      SAMSUNG_I2S_OPCLK_PCLK);
}

static const struct snd_soc_ops zeroflte_ops = {
	.hw_params = zeroflte_hw_params,
};

static int zeroflte_aif2_hw_params(struct snd_pcm_substream *substream,
				   struct snd_pcm_hw_params *params)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct snd_soc_card *card = rtd->card;
	struct zeroflte_priv *priv = snd_soc_card_get_drvdata(card);
	struct snd_soc_component *comp = priv->codec_comp;
	unsigned int rate = params_rate(params);
	unsigned int bclk = (rate == 16000) ? 512000 : 256000;
	unsigned int asyncclk = 98304000;
	int ret;

	/* Ensure SYSCLK_1 is active for ASRC/Speaker/Earpiece/Mic routing */
	ret = zeroflte_start_sysclk(card, asyncclk);
	if (ret)
		return ret;

	if (!comp)
		return 0;

	/* Lock FLL2 to MDM9635 AIF2 BCLK (with MCLK1 ref) -> ASYNCCLK_1 */
	ret = snd_soc_component_set_pll(comp, MADERA_FLL2_REFCLK,
					MADERA_FLL_SRC_MCLK1,
					ZEROFLTE_MCLK1_HZ, asyncclk);
	if (ret) {
		dev_err(card->dev, "Failed to set FLL2 REFCLK: %d\n", ret);
		return ret;
	}

	ret = snd_soc_component_set_pll(comp, MADERA_FLL2_SYNCCLK,
					MADERA_FLL_SRC_AIF2BCLK,
					bclk, asyncclk);
	if (ret) {
		dev_err(card->dev, "Failed to set FLL2 SYNCCLK (%u Hz): %d\n",
			bclk, ret);
		return ret;
	}

	ret = snd_soc_component_set_sysclk(comp, MADERA_CLK_ASYNCCLK_1,
					   MADERA_CLK_SRC_FLL2, asyncclk,
					   SND_SOC_CLOCK_IN);
	if (ret)
		dev_err(card->dev, "Failed to set ASYNCCLK_1: %d\n", ret);

	return ret;
}

static int zeroflte_aif2_hw_free(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct snd_soc_card *card = rtd->card;
	struct zeroflte_priv *priv = snd_soc_card_get_drvdata(card);
	struct snd_soc_component *comp = priv->codec_comp;

	if (!comp)
		return 0;

	snd_soc_component_set_sysclk(comp, MADERA_CLK_ASYNCCLK_1,
				     MADERA_CLK_SRC_FLL2, 0,
				     SND_SOC_CLOCK_IN);
	snd_soc_component_set_pll(comp, MADERA_FLL2_SYNCCLK,
				  MADERA_FLL_SRC_AIF2BCLK, 0, 0);
	snd_soc_component_set_pll(comp, MADERA_FLL2_REFCLK,
				  MADERA_FLL_SRC_MCLK1, 0, 0);
	return 0;
}

static const struct snd_soc_ops zeroflte_aif2_ops = {
	.hw_params = zeroflte_aif2_hw_params,
	.hw_free = zeroflte_aif2_hw_free,
};

static const struct snd_soc_pcm_stream zeroflte_aif4_params[] = {
	[0] = {
		.formats	= SNDRV_PCM_FMTBIT_S16_LE,
		.rate_min	= 48000,
		.rate_max	= 48000,
		.channels_min	= 2,
		.channels_max	= 2,
	},
	[1] = {
		.formats	= SNDRV_PCM_FMTBIT_S16_LE,
		.rate_min	= 44100,
		.rate_max	= 44100,
		.channels_min	= 2,
		.channels_max	= 2,
	},
};

static const struct snd_soc_pcm_stream zeroflte_aif2_params[] = {
	[0] = {
		.formats	= SNDRV_PCM_FMTBIT_S16_LE,
		.rate_min	= 16000,
		.rate_max	= 16000,
		.channels_min	= 2,
		.channels_max	= 2,
	},
	[1] = {
		.formats	= SNDRV_PCM_FMTBIT_S16_LE,
		.rate_min	= 8000,
		.rate_max	= 8000,
		.channels_min	= 2,
		.channels_max	= 2,
	},
};

static const struct snd_soc_dapm_widget zeroflte_modem_widgets[] = {
	SND_SOC_DAPM_MIC("Modem RX", NULL),
	SND_SOC_DAPM_SPK("Modem TX", NULL),
};

static const struct snd_soc_dapm_route zeroflte_modem_routes[] = {
	{ "Modem Capture", NULL, "Modem RX" },
	{ "Modem TX", NULL, "Modem Playback" },
};

static const struct snd_soc_component_driver zeroflte_modem_component = {
	.name			= "zeroflte-modem",
	.dapm_widgets		= zeroflte_modem_widgets,
	.num_dapm_widgets	= ARRAY_SIZE(zeroflte_modem_widgets),
	.dapm_routes		= zeroflte_modem_routes,
	.num_dapm_routes	= ARRAY_SIZE(zeroflte_modem_routes),
	.idle_bias_on		= 1,
	.endianness		= 1,
};

static struct snd_soc_dai_driver zeroflte_ext_dai[] = {
	{
		.name = "MDM9635 Voice",
		.playback = {
			.stream_name = "Modem Playback",
			.channels_min = 1,
			.channels_max = 2,
			.rate_min = 8000,
			.rate_max = 16000,
			.rates = SNDRV_PCM_RATE_8000 | SNDRV_PCM_RATE_16000,
			.formats = SNDRV_PCM_FMTBIT_S16_LE,
		},
		.capture = {
			.stream_name = "Modem Capture",
			.channels_min = 1,
			.channels_max = 2,
			.rate_min = 8000,
			.rate_max = 16000,
			.rates = SNDRV_PCM_RATE_8000 | SNDRV_PCM_RATE_16000,
			.formats = SNDRV_PCM_FMTBIT_S16_LE,
		},
	},
};

SND_SOC_DAILINK_DEFS(aif1,
	DAILINK_COMP_ARRAY(COMP_CPU(SAMSUNG_I2S_DAI)),
	DAILINK_COMP_ARRAY(COMP_CODEC("cs47l85-codec", "cs47l85-aif1")),
	DAILINK_COMP_ARRAY(COMP_PLATFORM("11440000.i2s")));

SND_SOC_DAILINK_DEFS(aif4_spk,
	DAILINK_COMP_ARRAY(COMP_CODEC("cs47l85-codec", "cs47l85-aif4")),
	DAILINK_COMP_ARRAY(COMP_CODEC(NULL, "max98505-aif1")));

SND_SOC_DAILINK_DEFS(aif2_mdm,
	DAILINK_COMP_ARRAY(COMP_CPU("MDM9635 Voice")),
	DAILINK_COMP_ARRAY(COMP_CODEC("cs47l85-codec", "cs47l85-aif2")));

static struct snd_soc_dai_link zeroflte_dai_links[] = {
	{
		.name		= "WM1840 AIF1",
		.stream_name	= "HiFi",
		.dai_fmt	= SND_SOC_DAIFMT_I2S | SND_SOC_DAIFMT_NB_NF |
				  SND_SOC_DAIFMT_CBP_CFP,
		.ops		= &zeroflte_ops,
		SND_SOC_DAILINK_REG(aif1),
	},
	{
		.name		= "WM1840 AIF4-MAX98505",
		.stream_name	= "Speaker",
		.dai_fmt	= SND_SOC_DAIFMT_I2S | SND_SOC_DAIFMT_NB_NF |
				  SND_SOC_DAIFMT_CBC_CFC,
		.c2c_params	= zeroflte_aif4_params,
		.num_c2c_params	= ARRAY_SIZE(zeroflte_aif4_params),
		.ignore_suspend	= 1,
		SND_SOC_DAILINK_REG(aif4_spk),
	},
	{
		.name		= "WM1840 AIF2-Modem",
		.stream_name	= "VoiceCall",
		.dai_fmt	= SND_SOC_DAIFMT_I2S | SND_SOC_DAIFMT_NB_NF |
				  SND_SOC_DAIFMT_CBC_CFC,
		.c2c_params	= zeroflte_aif2_params,
		.num_c2c_params	= ARRAY_SIZE(zeroflte_aif2_params),
		.ops		= &zeroflte_aif2_ops,
		.ignore_suspend	= 1,
		SND_SOC_DAILINK_REG(aif2_mdm),
	},
};

static const struct snd_kcontrol_new zeroflte_controls[] = {
	SOC_DAPM_PIN_SWITCH("Speaker"),
	SOC_DAPM_PIN_SWITCH("Headphone"),
	SOC_DAPM_PIN_SWITCH("Earpiece"),
	SOC_DAPM_PIN_SWITCH("Main Mic"),
	SOC_DAPM_PIN_SWITCH("Sub Mic"),
	SOC_DAPM_PIN_SWITCH("Headset Mic"),
	SOC_DAPM_PIN_SWITCH("Modem RX"),
	SOC_DAPM_PIN_SWITCH("Modem TX"),
};

static const struct snd_soc_dapm_widget zeroflte_widgets[] = {
	SND_SOC_DAPM_SPK("Speaker", NULL),
	SND_SOC_DAPM_HP("Headphone", NULL),
	SND_SOC_DAPM_SPK("Earpiece", NULL),
	SND_SOC_DAPM_MIC("Main Mic", NULL),
	SND_SOC_DAPM_MIC("Sub Mic", NULL),
	SND_SOC_DAPM_MIC("Headset Mic", NULL),
};

static const struct snd_soc_dapm_route zeroflte_routes[] = {
	/* Headphone: WM1840 HPOUT1L/R */
	{ "Headphone", NULL, "HPOUT1L" },
	{ "Headphone", NULL, "HPOUT1R" },

	/* Earpiece (RCV): WM1840 HPOUT3L/R */
	{ "Earpiece", NULL, "HPOUT3L" },
	{ "Earpiece", NULL, "HPOUT3R" },

	/* Microphones (matching vendor pacific_wm1840_dapm_routes) */
	{ "IN1ALN", NULL, "Main Mic" },
	{ "IN1ALP", NULL, "Main Mic" },
	{ "Main Mic", NULL, "MICBIAS1" },

	{ "IN2BLN", NULL, "Headset Mic" },
	{ "IN2BLP", NULL, "Headset Mic" },
	{ "Headset Mic", NULL, "MICBIAS2" },

	{ "IN3LN", NULL, "Sub Mic" },
	{ "IN3LP", NULL, "Sub Mic" },
	{ "Sub Mic", NULL, "MICBIAS4" },
};

static const struct snd_soc_dapm_route zeroflte_spk_routes[] = {
	/* Speaker: WM1840 AIF4 -> MAX98505 SPKOUT */
	{ "Speaker", NULL, "SPKOUT" },
};

/*
 * Codec GPIO pins (0-based) for AIF1..AIF4 + DMIC4 alt function (FN=0).
 *   AIF1  = GPIO15..18 (14..17)  -> AP I2S0
 *   AIF2  = GPIO19..22 (18..21)  -> MDM9635 modem voice (reserved)
 *   AIF3  = GPIO23..26 (22..25)  -> BT SCO (reserved)
 *   AIF4  = GPIO27..30 (26..29)  -> MAX98505 speaker amp
 *   DMIC4 = GPIO31..32 (30..31)  -> digital mic
 */
static const unsigned int zeroflte_alt_pins[] = {
	14, 15, 16, 17,
	18, 19, 20, 21,
	22, 23, 24, 25,
	26, 27, 28, 29,
	30, 31,
};

static int zeroflte_codec_pinmux(struct snd_soc_card *card,
				 struct snd_soc_component *comp)
{
	int i, ret;

	ret = pm_runtime_get_sync(comp->dev);
	if (ret < 0) {
		pm_runtime_put_noidle(comp->dev);
		return ret;
	}

	for (i = 0; i < ARRAY_SIZE(zeroflte_alt_pins); i++) {
		unsigned int pin = zeroflte_alt_pins[i];

		ret = snd_soc_component_update_bits(comp,
				MADERA_GPIO1_CTRL_1 + 2 * pin,
				MADERA_GP1_FN_MASK, 0);
		if (ret < 0)
			goto out;

		/* Match stock4.dts: AIF1..AIF4 (GPIO15..30) CTRL_2 = 0x6000 (DIR=0, bus-hold) */
		if (pin <= 29) {
			ret = snd_soc_component_update_bits(comp,
					MADERA_GPIO1_CTRL_2 + 2 * pin,
					MADERA_GP1_DIR_MASK | MADERA_GP1_PU_MASK |
					MADERA_GP1_PD_MASK,
					MADERA_GP1_PU_MASK | MADERA_GP1_PD_MASK);
			if (ret < 0)
				goto out;
		}
	}

	dev_info(card->dev, "codec AIF1-4/DMIC4 pins muxed\n");

	/*
	 * Power up WM1840 internal MICVDD charge pump (CP2 / LDO2) and
	 * configure MICBIAS1..4 voltage/mode matching ctc_stock.dts:
	 *   - LDO2 (0x0213): VSEL=0x24 (3.0V), BYPASS=0, ENA=1
	 *   - CP2  (0x0200): CPMIC_ENA=1, CPMIC_BYPASS=0
	 *   - MICBIAS1/3/4 (0x0218/21A/21B): 1.8V (LVL=3), DISCH=1, BYPASS=0, EXT_CAP=0
	 *   - MICBIAS2     (0x0219):         2.8V (LVL=13), DISCH=1, BYPASS=0, EXT_CAP=0
	 * Necessary because CONFIG_REGULATOR_ARIZONA_MICSUPP is not enabled and
	 * MICVDD-supply in DTS is a 1.8V placeholder; without CP2 enabled,
	 * MICBIAS1..4 output 0V and all microphones remain unpowered.
	 */
	snd_soc_component_update_bits(comp, MADERA_LDO2_CONTROL_1,
			MADERA_LDO2_VSEL_MASK | MADERA_LDO2_BYPASS_MASK |
			MADERA_LDO2_ENA_MASK,
			(0x24 << MADERA_LDO2_VSEL_SHIFT) | MADERA_LDO2_ENA);
	snd_soc_component_update_bits(comp, MADERA_MIC_CHARGE_PUMP_1,
			MADERA_CPMIC_ENA_MASK | MADERA_CPMIC_BYPASS_MASK,
			MADERA_CPMIC_ENA);
	snd_soc_component_update_bits(comp, MADERA_MIC_BIAS_CTRL_1,
			0x81FE, (3 << MADERA_MICB1_LVL_SHIFT) | 0x0004);
	snd_soc_component_update_bits(comp, MADERA_MIC_BIAS_CTRL_2,
			0x81FE, (13 << MADERA_MICB1_LVL_SHIFT) | 0x0004);
	snd_soc_component_update_bits(comp, MADERA_MIC_BIAS_CTRL_3,
			0x81FE, (3 << MADERA_MICB1_LVL_SHIFT) | 0x0004);
	snd_soc_component_update_bits(comp, MADERA_MIC_BIAS_CTRL_4,
			0x81FE, (3 << MADERA_MICB1_LVL_SHIFT) | 0x0004);
	dev_info(card->dev, "codec MICVDD CP2 (3.0V) & MICBIAS1..4 configured\n");

	ret = 0;
out:
	pm_runtime_put(comp->dev);
	return ret;
}

static int zeroflte_set_bias_level(struct snd_soc_card *card,
				   struct snd_soc_dapm_context *dapm,
				   enum snd_soc_bias_level level)
{
	struct zeroflte_priv *priv = snd_soc_card_get_drvdata(card);

	if (!priv->codec_comp || snd_soc_dapm_to_dev(dapm) != priv->codec_comp->dev)
		return 0;

	if (level == SND_SOC_BIAS_STANDBY &&
	    snd_soc_dapm_get_bias_level(dapm) == SND_SOC_BIAS_OFF)
		return zeroflte_start_sysclk(card, priv->sysclk_rate);

	return 0;
}

static int zeroflte_set_bias_level_post(struct snd_soc_card *card,
					struct snd_soc_dapm_context *dapm,
					enum snd_soc_bias_level level)
{
	struct zeroflte_priv *priv = snd_soc_card_get_drvdata(card);

	if (!priv->codec_comp || snd_soc_dapm_to_dev(dapm) != priv->codec_comp->dev)
		return 0;

	if (level == SND_SOC_BIAS_OFF)
		return zeroflte_stop_sysclk(card);

	return 0;
}

static int zeroflte_late_probe(struct snd_soc_card *card)
{
	struct zeroflte_priv *priv = snd_soc_card_get_drvdata(card);
	struct snd_soc_pcm_runtime *rtd;
	struct snd_soc_dai *aif1_dai;
	int ret;

	rtd = snd_soc_get_pcm_runtime(card, &card->dai_link[0]);
	aif1_dai = snd_soc_rtd_to_codec(rtd, 0);
	priv->codec_comp = aif1_dai->component;

	if (priv->pmu) {
		/* Turn on the 24 MHz PMU CLKOUT that feeds codec MCLK1. */
		ret = regmap_update_bits(priv->pmu, ZEROFLTE_PMU_DEBUG,
					 ZEROFLTE_PMU_CLKOUT_MASK,
					 ZEROFLTE_PMU_CLKOUT_ON);
		if (ret) {
			dev_err(card->dev, "Failed to enable PMU CLKOUT: %d\n", ret);
			return ret;
		}
		priv->pmu_clkout_on = true;
		dev_info(card->dev, "PMU CLKOUT enabled (MCLK1 = %u Hz)\n",
			 ZEROFLTE_MCLK1_HZ);
		msleep(10);
	}

	ret = zeroflte_codec_pinmux(card, priv->codec_comp);
	if (ret)
		dev_warn(card->dev, "Failed to mux codec AIF pins: %d\n", ret);

	/* Bind AIF1 to SYSCLK_1 */
	ret = snd_soc_dai_set_sysclk(aif1_dai, MADERA_CLK_SYSCLK_1, 0,
				     SND_SOC_CLOCK_IN);
	if (ret)
		dev_warn(card->dev, "Failed to bind AIF1 to SYSCLK_1: %d\n", ret);

	if (card->num_links > 1) {
		struct snd_soc_pcm_runtime *aif4_rtd;
		struct snd_soc_dai *aif4_dai;

		aif4_rtd = snd_soc_get_pcm_runtime(card, &card->dai_link[1]);
		aif4_dai = snd_soc_rtd_to_cpu(aif4_rtd, 0);

		ret = snd_soc_dai_set_sysclk(aif4_dai, MADERA_CLK_SYSCLK_1, 0,
					     SND_SOC_CLOCK_IN);
		if (ret)
			dev_warn(card->dev, "Failed to bind AIF4 to SYSCLK_1: %d\n",
				 ret);

		ret = snd_soc_dapm_add_routes(card->dapm, zeroflte_spk_routes,
					      ARRAY_SIZE(zeroflte_spk_routes));
		if (ret)
			dev_warn(card->dev, "Failed to add speaker route: %d\n", ret);
	}

	if (card->num_links > 2) {
		struct snd_soc_pcm_runtime *aif2_rtd;
		struct snd_soc_dai *aif2_dai;

		aif2_rtd = snd_soc_get_pcm_runtime(card, &card->dai_link[2]);
		aif2_dai = snd_soc_rtd_to_codec(aif2_rtd, 0);

		ret = snd_soc_dai_set_sysclk(aif2_dai, MADERA_CLK_ASYNCCLK_1, 0,
					     SND_SOC_CLOCK_IN);
		if (ret)
			dev_warn(card->dev, "Failed to bind AIF2 to ASYNCCLK_1: %d\n",
				 ret);
	}

	return 0;
}

static struct snd_soc_card zeroflte_card = {
	.name			= "zeroflte",
	.owner			= THIS_MODULE,
	.dai_link		= zeroflte_dai_links,
	.num_links		= ARRAY_SIZE(zeroflte_dai_links),
	.controls		= zeroflte_controls,
	.num_controls		= ARRAY_SIZE(zeroflte_controls),
	.dapm_widgets		= zeroflte_widgets,
	.num_dapm_widgets	= ARRAY_SIZE(zeroflte_widgets),
	.dapm_routes		= zeroflte_routes,
	.num_dapm_routes	= ARRAY_SIZE(zeroflte_routes),
	.late_probe		= zeroflte_late_probe,
	.set_bias_level		= zeroflte_set_bias_level,
	.set_bias_level_post	= zeroflte_set_bias_level_post,
};

static int zeroflte_probe(struct platform_device *pdev)
{
	struct snd_soc_card *card = &zeroflte_card;
	struct device_node *amp_np;
	struct zeroflte_priv *priv;
	int ret;

	priv = devm_kzalloc(&pdev->dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->sysclk_rate = 98304000;

	priv->ldoena = devm_gpiod_get_optional(&pdev->dev, "ldoena",
					       GPIOD_OUT_HIGH);
	if (IS_ERR(priv->ldoena)) {
		dev_warn(&pdev->dev, "Failed to get LDOENA GPIO: %ld\n",
			 PTR_ERR(priv->ldoena));
		priv->ldoena = NULL;
	}

	priv->pmu = syscon_regmap_lookup_by_phandle(pdev->dev.of_node,
						   "samsung,pmu-syscon");
	if (IS_ERR(priv->pmu)) {
		dev_warn(&pdev->dev,
			 "No samsung,pmu-syscon (%ld), PMU CLKOUT not controlled\n",
			 PTR_ERR(priv->pmu));
		priv->pmu = NULL;
	}

	ret = devm_snd_soc_register_component(&pdev->dev,
					      &zeroflte_modem_component,
					      zeroflte_ext_dai,
					      ARRAY_SIZE(zeroflte_ext_dai));
	if (ret) {
		dev_err(&pdev->dev, "Failed to register modem voice DAI: %d\n", ret);
		return ret;
	}

	/* Optional MAX98505 speaker amplifier on WM1840 AIF4 + MDM9635 voice on AIF2 */
	amp_np = of_parse_phandle(pdev->dev.of_node, "speaker-amp", 0);
	if (amp_np) {
		zeroflte_dai_links[1].codecs[0].of_node = amp_np;
		card->num_links = ARRAY_SIZE(zeroflte_dai_links);
	} else {
		card->num_links = 1;
	}

	card->dev = &pdev->dev;
	snd_soc_card_set_drvdata(card, priv);

	ret = snd_soc_of_parse_card_name(card, "model");
	if (ret) {
		zeroflte_dai_links[1].codecs[0].of_node = NULL;
		of_node_put(amp_np);
		dev_err(&pdev->dev, "Failed to parse card name: %d\n", ret);
		return ret;
	}

	ret = devm_snd_soc_register_card(&pdev->dev, card);
	if (ret) {
		zeroflte_dai_links[1].codecs[0].of_node = NULL;
		of_node_put(amp_np);
	}
	return ret;
}

static const struct of_device_id zeroflte_of_match[] = {
	{ .compatible = "samsung,zeroflte-audio" },
	{}
};
MODULE_DEVICE_TABLE(of, zeroflte_of_match);

static struct platform_driver zeroflte_driver = {
	.probe	= zeroflte_probe,
	.driver	= {
		.name		= DRV_NAME,
		.of_match_table	= zeroflte_of_match,
	},
};
module_platform_driver(zeroflte_driver);

MODULE_DESCRIPTION("ASoC machine driver for Samsung Galaxy S6 (zeroflte)");
MODULE_AUTHOR("G9209 mainline port");
MODULE_LICENSE("GPL");
MODULE_ALIAS("platform:" DRV_NAME);
MODULE_SOFTDEP("pre: reset-exynos7420-lpass pl330 spi-bitbang spi-gpio "
	       "madera irq-madera pinctrl-madera madera-spi snd-soc-madera "
	       "snd-soc-wm-adsp snd-soc-cs47l85 snd-soc-max98505 "
	       "snd-soc-s3c-dma snd-soc-i2s");
