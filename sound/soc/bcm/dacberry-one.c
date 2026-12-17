// SPDX-License-Identifier: GPL-2.0
/*
 * ASoC machine driver for the OSA Electronics DACBerry ONE and ONE+
 *
 * Copyright (C) 2026 OSA Electronics
 * Author: Oriol Sanchez <oriol.sanchez@osaelectronics.com>
 *
 * Both boards carry a PCM5142 DAC and a WM8804 S/PDIF transceiver (27 MHz
 * crystal) on the same I2S bus. Playback goes to the analogue outputs and,
 * at the same time, to the optical and coaxial S/PDIF outputs. Capture
 * records the S/PDIF input at its own sample rate.
 *
 * DACBerry ONE (DBO4016N): the PCM5142 has no master clock (SCK tied low)
 * and runs its PLL from BCK. The WM8804 is always the I2S clock provider:
 * from its crystal through the PLL when playing, from the clock recovered
 * from the S/PDIF input when recording.
 *
 * DACBerry ONE+ (DBO4018N): two oscillators, enabled with PCM5142 GPIO6
 * (22.5792 MHz) and GPIO3 (24.576 MHz), feed the PCM5142 SCK and the WM8804
 * MCLK pin. For playback the PCM5142 is the clock provider and the WM8804
 * transmits from that MCLK. For capture the oscillators are switched off
 * and the WM8804 drives MCLK, BCLK and LRCLK from the recovered clock while
 * the PCM5142 follows. A play LED sits on PCM5142 GPIO4.
 *
 * In both cases the Raspberry Pi is never the clock provider. Playback and
 * capture can run together only on the input clock: playback opened while
 * recording is limited to the input rate, and capture cannot start while
 * playback runs from the local clocks.
 */

#include <linux/bitfield.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/workqueue.h>

#include <sound/control.h>
#include <sound/core.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>

#include "../codecs/pcm512x.h"
#include "../codecs/wm8804.h"

#define DACBERRY_CLK44_RATE	22579200UL	/* PCM5142 GPIO6 */
#define DACBERRY_CLK48_RATE	24576000UL	/* PCM5142 GPIO3 */
#define DACBERRY_CLK44_GPIO	BIT(5)		/* GPIO6 in PCM512x_GPIO_EN/CONTROL_1 */
#define DACBERRY_CLK48_GPIO	BIT(2)		/* GPIO3 */
#define DACBERRY_LED_GPIO	BIT(3)		/* GPIO4 */

#define DACBERRY_XTAL_RATE	27000000U	/* WM8804 crystal */
#define DACBERRY_RX_PLL		94310400U	/* receiver PLL, 32 to 176.4 kHz */
#define DACBERRY_RX_PLL_192K	98304000U	/* receiver PLL, 192 kHz */
#define DACBERRY_RX_POLL_MS	500

/* WM8804 bits the codec driver does not name */
#define WM8804_SPDSTAT_UNLOCK	BIT(6)
#define WM8804_SPDSTAT_FREQ	GENMASK(5, 4)
#define WM8804_AIFRX_SYNC_OFF	BIT(7)
#define WM8804_SPDTX4_FREQ	GENMASK(3, 0)

enum dacberry_clk {
	DACBERRY_NOCLK,
	DACBERRY_CLK44,
	DACBERRY_CLK48,
};

struct dacberry_variant {
	const char *name;
	const char *long_name;
	bool oscillators;
};

struct dacberry_priv {
	const struct dacberry_variant *var;
	struct snd_soc_card card;
	struct snd_soc_dai_link link;
	struct snd_soc_dai_link_component cpu, codecs[2], platform;

	struct clk *sclk;		/* ONE+: oscillator clock of the PCM5142 */
	struct gpio_desc *mute_gpio;	/* ONE+: XSMT */
	struct snd_soc_dai *dac_dai, *spdif_dai;
	struct snd_kcontrol *in_rate_kctl;

	struct mutex lock;		/* the state below */
	struct delayed_work rx_work;
	struct snd_pcm_substream *capture, *playback;
	unsigned int in_rate;		/* S/PDIF input rate, 0 = no signal */
	unsigned int rx_rate;		/* rate the receiver PLL is set for */
	unsigned int rx_seen;		/* last reading, not confirmed yet */
	bool rx_listen;			/* PLL in receiver mode */
	bool rx_clocks;			/* WM8804 drives the bus from the input */

	bool digital_gain_24db;		/* allow +24 dB on the Digital volume */
	bool leds_off;			/* ONE+: play LED always off */
};

static unsigned int dacberry_family(unsigned int rate)
{
	return rate % 11025 ? DACBERRY_CLK48 : DACBERRY_CLK44;
}

/* ONE+: switch the oscillators (only one may run, none while the WM8804 drives MCLK) */
static void dacberry_select_clk(struct dacberry_priv *p, enum dacberry_clk clk)
{
	struct snd_soc_component *dac = p->dac_dai->component;
	unsigned int val = 0;

	if (clk == DACBERRY_CLK44)
		val = DACBERRY_CLK44_GPIO;
	else if (clk == DACBERRY_CLK48)
		val = DACBERRY_CLK48_GPIO;

	/* the running oscillator goes off before the other one starts */
	snd_soc_component_update_bits(dac, PCM512x_GPIO_CONTROL_1,
				      DACBERRY_CLK44_GPIO | DACBERRY_CLK48_GPIO, 0);
	if (val)
		snd_soc_component_update_bits(dac, PCM512x_GPIO_CONTROL_1, val, val);
	usleep_range(3000, 4000);
}

static void dacberry_led(struct dacberry_priv *p, bool on)
{
	if (!p->var->oscillators || p->leds_off)
		return;
	snd_soc_component_update_bits(p->dac_dai->component, PCM512x_GPIO_CONTROL_1,
				      DACBERRY_LED_GPIO, on ? DACBERRY_LED_GPIO : 0);
}

/* clock provider on the bus: the PCM5142 (ONE+ playback) or the WM8804 */
static int dacberry_set_provider(struct dacberry_priv *p, bool spdif)
{
	const unsigned int fmt = SND_SOC_DAIFMT_I2S | SND_SOC_DAIFMT_NB_NF;
	int ret;

	/* the current provider lets go first: never two drivers on BCLK/LRCLK/MCLK */
	if (spdif) {
		ret = snd_soc_dai_set_fmt(p->dac_dai, fmt | SND_SOC_DAIFMT_CBC_CFC);
		if (!ret)
			ret = snd_soc_dai_set_fmt(p->spdif_dai, fmt | SND_SOC_DAIFMT_CBP_CFP);
	} else {
		ret = snd_soc_dai_set_fmt(p->spdif_dai, fmt | SND_SOC_DAIFMT_CBC_CFC);
		if (!ret)
			ret = snd_soc_dai_set_fmt(p->dac_dai, fmt | SND_SOC_DAIFMT_CBP_CFP);
	}
	return ret;
}

/* WM8804 receiver power, through DAPM so that the codec driver keeps track of it */
static void dacberry_rx_power(struct dacberry_priv *p, bool on)
{
	struct snd_soc_dapm_context *dapm =
		snd_soc_component_get_dapm(p->spdif_dai->component);

	if (on)
		snd_soc_dapm_force_enable_pin(dapm, "SPDIFRX");
	else
		snd_soc_dapm_disable_pin(dapm, "SPDIFRX");
	snd_soc_dapm_sync(dapm);
}

/* WM8804 PLL: MCLK = 256 fs, 128 fs above 96 kHz */
static int dacberry_wm8804_pll(struct dacberry_priv *p, unsigned int rate,
			       unsigned int pll_out)
{
	bool fs128 = rate > 96000;
	int ret;

	ret = snd_soc_dai_set_clkdiv(p->spdif_dai, WM8804_MCLK_DIV,
				     fs128 ? WM8804_MCLKDIV_128FS : WM8804_MCLKDIV_256FS);
	if (ret)
		return ret;
	ret = snd_soc_dai_set_pll(p->spdif_dai, 0, 0, DACBERRY_XTAL_RATE, pll_out);
	if (ret)
		return ret;
	return snd_soc_dai_set_sysclk(p->spdif_dai, WM8804_TX_CLKSRC_PLL,
				      DACBERRY_XTAL_RATE, SND_SOC_CLOCK_OUT);
}

/* receiver PLL settings: up to 96 kHz, 176.4 kHz (128 fs), 192 kHz (own PLL rate) */
static unsigned int dacberry_rx_mode(unsigned int rate)
{
	if (rate == 192000)
		return 2;
	return rate > 96000 ? 1 : 0;
}

/* receiver mode: the PLL runs at a fixed rate and the receiver recovers the clock */
static int dacberry_rx_pll(struct dacberry_priv *p, unsigned int rate)
{
	unsigned int f2 = rate == 192000 ? DACBERRY_RX_PLL_192K : DACBERRY_RX_PLL;
	int ret;

	/* the PLL output is MCLK times the post divider (2 at 256 fs, 4 at 128 fs) */
	ret = dacberry_wm8804_pll(p, rate, rate > 96000 ? f2 / 4 : f2 / 2);
	if (ret)
		return ret;
	p->rx_listen = true;
	p->rx_rate = rate;
	return 0;
}

/* S/PDIF input rate from the receiver status, 0 = no signal */
static unsigned int dacberry_read_in_rate(struct dacberry_priv *p)
{
	struct snd_soc_component *wm = p->spdif_dai->component;
	unsigned int st, cs0, cs3, code = 0x1;

	st = snd_soc_component_read(wm, WM8804_SPDSTAT);
	if (st & WM8804_SPDSTAT_UNLOCK)
		return 0;

	/* consumer channel status gives the exact rate inside a frequency band */
	cs0 = snd_soc_component_read(wm, WM8804_RXCHAN1);
	cs3 = snd_soc_component_read(wm, WM8804_RXCHAN4);
	if (!(cs0 & 0x1))
		code = cs3 & 0x0f;

	switch (FIELD_GET(WM8804_SPDSTAT_FREQ, st)) {
	case 0:
		return code == 0xc ? 176400 : 192000;
	case 1:
		return code == 0x8 ? 88200 : 96000;
	case 2:
		return code == 0x0 ? 44100 : 48000;
	default:
		return 32000;
	}
}

static void dacberry_stop_streams(struct dacberry_priv *p)
{
	if (p->capture)
		snd_pcm_stop_xrun(p->capture);
	if (p->rx_clocks && p->playback)
		snd_pcm_stop_xrun(p->playback);
}

/* follow the S/PDIF input (p->lock held) */
static void dacberry_rx_check(struct dacberry_priv *p)
{
	unsigned int rate;

	if (!p->rx_listen)
		return;

	rate = dacberry_read_in_rate(p);
	/* 192 kHz and 128 fs need their own PLL setting: retune, read again next time */
	if (rate && dacberry_rx_mode(rate) != dacberry_rx_mode(p->rx_rate)) {
		dacberry_rx_pll(p, rate);
		return;
	}
	if (rate == p->in_rate) {
		p->rx_seen = rate;
		return;
	}
	/* a new rate counts once it is read twice in a row */
	if (rate != p->rx_seen) {
		p->rx_seen = rate;
		return;
	}

	dev_info(p->card.dev, "S/PDIF input: %u Hz\n", rate);
	/* streams running on the input clock stop and can reopen at the new rate */
	if (p->rx_clocks)
		dacberry_stop_streams(p);
	p->in_rate = rate;
	if (p->in_rate_kctl)
		snd_ctl_notify(p->card.snd_card, SNDRV_CTL_EVENT_MASK_VALUE,
			       &p->in_rate_kctl->id);
}

static void dacberry_rx_work(struct work_struct *work)
{
	struct dacberry_priv *p = container_of(to_delayed_work(work),
					       struct dacberry_priv, rx_work);

	mutex_lock(&p->lock);
	dacberry_rx_check(p);
	mutex_unlock(&p->lock);
	schedule_delayed_work(&p->rx_work, msecs_to_jiffies(DACBERRY_RX_POLL_MS));
}

static u8 dacberry_cs_freq(unsigned int rate)
{
	switch (rate) {
	case 32000:
		return 0x3;
	case 44100:
		return 0x0;
	case 88200:
		return 0x8;
	case 96000:
		return 0xa;
	case 176400:
		return 0xc;
	case 192000:
		return 0xe;
	default:
		return 0x2;	/* 48 kHz */
	}
}

static int dacberry_in_rate_info(struct snd_kcontrol *kcontrol,
				 struct snd_ctl_elem_info *uinfo)
{
	uinfo->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
	uinfo->count = 1;
	uinfo->value.integer.min = 0;
	uinfo->value.integer.max = 192000;
	return 0;
}

static int dacberry_in_rate_get(struct snd_kcontrol *kcontrol,
				struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_card *card = snd_kcontrol_chip(kcontrol);
	struct dacberry_priv *p = snd_soc_card_get_drvdata(card);

	ucontrol->value.integer.value[0] = READ_ONCE(p->in_rate);
	return 0;
}

static const struct snd_kcontrol_new dacberry_controls[] = {
	{
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "S/PDIF In Rate",
		.access = SNDRV_CTL_ELEM_ACCESS_READ | SNDRV_CTL_ELEM_ACCESS_VOLATILE,
		.info = dacberry_in_rate_info,
		.get = dacberry_in_rate_get,
	},
};

static int dacberry_init(struct snd_soc_pcm_runtime *rtd)
{
	struct dacberry_priv *p = snd_soc_card_get_drvdata(rtd->card);
	struct snd_soc_component *dac, *wm;
	struct snd_soc_dai *dai;
	int i, ret;

	for_each_rtd_codec_dais(rtd, i, dai) {
		if (!strcmp(dai->driver->name, "wm8804-spdif"))
			p->spdif_dai = dai;
		else
			p->dac_dai = dai;
	}
	if (!p->dac_dai || !p->spdif_dai)
		return -ENODEV;
	dac = p->dac_dai->component;

	/* the Pi always follows; ONE+: the PCM5142 leads, ONE: the WM8804 */
	ret = snd_soc_dai_set_fmt(snd_soc_rtd_to_cpu(rtd, 0), SND_SOC_DAIFMT_I2S |
				  SND_SOC_DAIFMT_NB_NF | SND_SOC_DAIFMT_BC_FC);
	if (!ret)
		ret = dacberry_set_provider(p, !p->var->oscillators);
	if (ret)
		return ret;
	wm = p->spdif_dai->component;

	if (p->var->oscillators) {
		/* GPIO3, GPIO4 and GPIO6 are register-controlled outputs */
		snd_soc_component_update_bits(dac, PCM512x_GPIO_EN,
					      DACBERRY_CLK44_GPIO | DACBERRY_CLK48_GPIO |
					      DACBERRY_LED_GPIO,
					      DACBERRY_CLK44_GPIO | DACBERRY_CLK48_GPIO |
					      DACBERRY_LED_GPIO);
		snd_soc_component_update_bits(dac, PCM512x_GPIO_OUTPUT_3, 0x0f, 0x02);
		snd_soc_component_update_bits(dac, PCM512x_GPIO_OUTPUT_4, 0x0f, 0x02);
		snd_soc_component_update_bits(dac, PCM512x_GPIO_OUTPUT_6, 0x0f, 0x02);
		dacberry_select_clk(p, DACBERRY_NOCLK);
		dacberry_led(p, false);
	}

	if (!p->digital_gain_24db) {
		ret = snd_soc_limit_volume(rtd->card, "Digital Playback Volume", 207);
		if (ret < 0)
			dev_warn(rtd->card->dev, "Failed to set volume limit: %d\n", ret);
	}

	/* keep BCLK/LRCLK running when the input goes away while recording */
	snd_soc_component_update_bits(wm, WM8804_AIFRX, WM8804_AIFRX_SYNC_OFF,
				      WM8804_AIFRX_SYNC_OFF);

	/* listen to the S/PDIF input while idle: "S/PDIF In Rate" */
	ret = dacberry_rx_pll(p, 48000);
	if (ret)
		return ret;
	dacberry_rx_power(p, true);

	if (p->mute_gpio)
		gpiod_set_value_cansleep(p->mute_gpio, 0);
	return 0;
}

static int dacberry_startup(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct dacberry_priv *p = snd_soc_card_get_drvdata(rtd->card);
	bool capture = substream->stream == SNDRV_PCM_STREAM_CAPTURE;
	unsigned int rate = 0;
	int ret = 0;

	mutex_lock(&p->lock);
	if (!capture) {
		p->playback = substream;
		rate = p->rx_clocks ? p->in_rate : 0;
		dacberry_led(p, true);
		goto out;
	}

	if (p->playback && !p->rx_clocks) {
		dev_dbg(rtd->card->dev, "S/PDIF capture: playback is running on the local clock\n");
		ret = -EBUSY;
		goto out;
	}
	dacberry_rx_check(p);
	if (!p->in_rate)
		dacberry_rx_check(p);	/* a fresh lock needs a second reading */
	rate = p->in_rate;
	if (!rate) {
		dev_dbg(rtd->card->dev, "S/PDIF capture: no input signal\n");
		ret = -EIO;
		goto out;
	}
	if (!p->rx_clocks) {
		if (p->var->oscillators) {
			/* oscillators off before the WM8804 drives MCLK from its PLL */
			dacberry_select_clk(p, DACBERRY_NOCLK);
			ret = snd_soc_dai_set_sysclk(p->spdif_dai, WM8804_TX_CLKSRC_PLL,
						     DACBERRY_XTAL_RATE, SND_SOC_CLOCK_OUT);
			if (!ret)
				ret = dacberry_set_provider(p, true);
			if (ret)
				goto out;
		}
		p->rx_clocks = true;
	}
	p->capture = substream;
out:
	mutex_unlock(&p->lock);
	if (!ret && rate)
		ret = snd_pcm_hw_constraint_single(substream->runtime,
						   SNDRV_PCM_HW_PARAM_RATE, rate);
	return ret;
}

/* ONE+: exact rate from the oscillator, as BCLK = SCK / divider */
static void dacberry_rate_den(struct snd_pcm_hw_params *params, unsigned long sck)
{
	const struct snd_ratnum rat = {
		.num = sck / 64,
		.den_min = 1,
		.den_max = 128,
		.den_step = 1,
	};
	unsigned int num = 0, den = 0;
	int err;

	err = snd_interval_ratnum(hw_param_interval(params, SNDRV_PCM_HW_PARAM_RATE),
				  1, &rat, &num, &den);
	if (err >= 0 && den) {
		params->rate_num = num;
		params->rate_den = den;
	}
}

static int dacberry_hw_params(struct snd_pcm_substream *substream,
			      struct snd_pcm_hw_params *params)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct dacberry_priv *p = snd_soc_card_get_drvdata(rtd->card);
	unsigned int rate = params_rate(params);
	int ret = 0;

	mutex_lock(&p->lock);
	if (substream->stream == SNDRV_PCM_STREAM_PLAYBACK && !p->rx_clocks) {
		if (p->var->oscillators) {
			unsigned int family = dacberry_family(rate);
			unsigned long sck;

			/* tell pcm512x which oscillator runs, then switch it on */
			ret = clk_set_rate(p->sclk, family == DACBERRY_CLK44 ?
					   DACBERRY_CLK44_RATE : DACBERRY_CLK48_RATE);
			if (ret)
				goto out;
			sck = clk_get_rate(p->sclk);
			dacberry_select_clk(p, family);
			dacberry_rate_den(params, sck);
			/* transmit from the oscillator on the MCLK pin, not from the PLL */
			ret = snd_soc_dai_set_sysclk(p->spdif_dai, WM8804_TX_CLKSRC_MCLK, sck,
						     SND_SOC_CLOCK_IN);
			if (ret)
				goto out;
		} else {
			/* ONE: the receiver gives the PLL to the transmitter */
			if (p->rx_listen) {
				dacberry_rx_power(p, false);
				p->rx_listen = false;
				if (p->in_rate) {
					p->in_rate = 0;
					if (p->in_rate_kctl)
						snd_ctl_notify(p->card.snd_card,
							       SNDRV_CTL_EVENT_MASK_VALUE,
							       &p->in_rate_kctl->id);
				}
			}
			ret = dacberry_wm8804_pll(p, rate, rate * (rate > 96000 ? 128 : 256));
			if (ret)
				goto out;
		}
		snd_soc_component_update_bits(p->spdif_dai->component, WM8804_SPDTX4,
					      WM8804_SPDTX4_FREQ, dacberry_cs_freq(rate));
	}
out:
	mutex_unlock(&p->lock);
	if (ret)
		return ret;

	/*
	 * BCLK is always 64 fs: the WM8804 provides 64 fs, and as a consumer it
	 * takes 24-bit words, which 16-bit slots cannot hold
	 */
	ret = snd_soc_dai_set_bclk_ratio(snd_soc_rtd_to_cpu(rtd, 0), 64);
	if (ret)
		return ret;
	return snd_soc_dai_set_bclk_ratio(p->dac_dai, 64);
}

static void dacberry_shutdown(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct dacberry_priv *p = snd_soc_card_get_drvdata(rtd->card);

	mutex_lock(&p->lock);
	if (substream->stream == SNDRV_PCM_STREAM_PLAYBACK) {
		p->playback = NULL;
		dacberry_led(p, false);
	} else {
		p->capture = NULL;
	}
	if (p->playback || p->capture)
		goto out;

	if (p->rx_clocks) {
		/* ONE+: MCLK back to an input before any oscillator comes on */
		if (p->var->oscillators)
			dacberry_set_provider(p, false);
		p->rx_clocks = false;
	}
	if (!p->rx_listen) {
		/* ONE: from the crystal back to listening to the input */
		dacberry_rx_pll(p, 48000);
		dacberry_rx_power(p, true);
	}
out:
	mutex_unlock(&p->lock);
}

static const struct snd_soc_ops dacberry_ops = {
	.startup = dacberry_startup,
	.hw_params = dacberry_hw_params,
	.shutdown = dacberry_shutdown,
};

static int dacberry_late_probe(struct snd_soc_card *card)
{
	struct dacberry_priv *p = snd_soc_card_get_drvdata(card);

	p->in_rate_kctl = snd_soc_card_get_kcontrol(card, "S/PDIF In Rate");
	schedule_delayed_work(&p->rx_work, 0);
	return 0;
}

/* added after the card: runs before the card goes away */
static void dacberry_stop_rx(void *data)
{
	struct dacberry_priv *p = data;

	cancel_delayed_work_sync(&p->rx_work);
	if (p->mute_gpio)
		gpiod_set_value_cansleep(p->mute_gpio, 1);
}

static void dacberry_put_clk(void *data)
{
	clk_put(data);
}

static void dacberry_put_node(void *data)
{
	of_node_put(data);
}

static const struct dacberry_variant dacberry_one = {
	.name = "DACBerryONE",
	.long_name = "OSA Electronics DACBerry ONE",
};

static const struct dacberry_variant dacberry_oneplus = {
	.name = "DACBerryONEplus",
	.long_name = "OSA Electronics DACBerry ONE+",
	.oscillators = true,
};

static int dacberry_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *np = dev->of_node, *dac_np, *spdif_np;
	struct snd_soc_dai_link_component *dac, *spdif;
	struct dacberry_priv *p;
	int ret;

	p = devm_kzalloc(dev, sizeof(*p), GFP_KERNEL);
	if (!p)
		return -ENOMEM;
	p->var = of_device_get_match_data(dev);
	ret = devm_mutex_init(dev, &p->lock);
	if (ret)
		return ret;
	INIT_DELAYED_WORK(&p->rx_work, dacberry_rx_work);

	/* the card keeps these nodes until it goes away */
	p->cpu.of_node = of_parse_phandle(np, "i2s-controller", 0);
	ret = devm_add_action_or_reset(dev, dacberry_put_node, p->cpu.of_node);
	if (ret)
		return ret;
	dac_np = of_parse_phandle(np, "osaelectronics,dac", 0);
	ret = devm_add_action_or_reset(dev, dacberry_put_node, dac_np);
	if (ret)
		return ret;
	spdif_np = of_parse_phandle(np, "osaelectronics,spdif", 0);
	ret = devm_add_action_or_reset(dev, dacberry_put_node, spdif_np);
	if (ret)
		return ret;
	if (!p->cpu.of_node || !dac_np || !spdif_np)
		return dev_err_probe(dev, -EINVAL,
				     "i2s-controller, osaelectronics,dac and osaelectronics,spdif are required\n");
	p->platform.of_node = p->cpu.of_node;
	p->digital_gain_24db = of_property_read_bool(np, "osaelectronics,24db-digital-gain");
	p->leds_off = of_property_read_bool(np, "osaelectronics,leds-off");

	dac = &p->codecs[0];
	spdif = &p->codecs[1];
	dac->of_node = dac_np;
	dac->dai_name = "pcm512x-hifi";
	spdif->of_node = spdif_np;
	spdif->dai_name = "wm8804-spdif";

	if (p->var->oscillators) {
		p->sclk = of_clk_get(dac_np, 0);
		if (IS_ERR(p->sclk))
			return dev_err_probe(dev, PTR_ERR(p->sclk),
					     "PCM5142 oscillator clock missing\n");
		ret = devm_add_action_or_reset(dev, dacberry_put_clk, p->sclk);
		if (ret)
			return ret;

		/* XSMT: muted until the card is ready */
		p->mute_gpio = devm_gpiod_get_optional(dev, "mute", GPIOD_OUT_HIGH);
		if (IS_ERR(p->mute_gpio))
			return dev_err_probe(dev, PTR_ERR(p->mute_gpio),
					     "Failed to get mute GPIO\n");
	}

	p->link.name = p->var->long_name;
	p->link.stream_name = p->var->long_name;
	p->link.cpus = &p->cpu;
	p->link.num_cpus = 1;
	p->link.codecs = p->codecs;
	p->link.num_codecs = ARRAY_SIZE(p->codecs);
	p->link.platforms = &p->platform;
	p->link.num_platforms = 1;
	/* formats and clock roles are set per DAI in dacberry_init() */
	p->link.init = dacberry_init;
	p->link.ops = &dacberry_ops;

	p->card.dev = dev;
	p->card.owner = THIS_MODULE;
	p->card.name = p->var->name;
	p->card.driver_name = p->var->name;
	p->card.long_name = p->var->long_name;
	p->card.dai_link = &p->link;
	p->card.num_links = 1;
	p->card.controls = dacberry_controls;
	p->card.num_controls = ARRAY_SIZE(dacberry_controls);
	p->card.late_probe = dacberry_late_probe;
	snd_soc_card_set_drvdata(&p->card, p);

	ret = devm_snd_soc_register_card(dev, &p->card);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to register card\n");
	return devm_add_action_or_reset(dev, dacberry_stop_rx, p);
}

static const struct of_device_id dacberry_of_match[] = {
	{ .compatible = "osaelectronics,dacberry-one", .data = &dacberry_one },
	{ .compatible = "osaelectronics,dacberry-oneplus", .data = &dacberry_oneplus },
	{ }
};
MODULE_DEVICE_TABLE(of, dacberry_of_match);

static struct platform_driver dacberry_driver = {
	.driver = {
		.name = "snd-dacberry-one",
		.of_match_table = dacberry_of_match,
	},
	.probe = dacberry_probe,
};
module_platform_driver(dacberry_driver);

MODULE_AUTHOR("Oriol Sanchez <oriol.sanchez@osaelectronics.com>");
MODULE_DESCRIPTION("ASoC driver for the OSA Electronics DACBerry ONE and ONE+");
MODULE_LICENSE("GPL");
