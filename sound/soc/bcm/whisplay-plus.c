// SPDX-License-Identifier: GPL-2.0-only
/* PiSugar Whisplay Hat+ with the Everest ES8389 codec */

#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <sound/control.h>
#include <sound/pcm.h>
#include <sound/soc.h>

#include "../codecs/es8389.h"

#define WHISPLAY_MAX_GAIN 100
#define WHISPLAY_DEFAULT_GAIN 80

enum whisplay_control {
	WHISPLAY_SPEAKER,
	WHISPLAY_MIC,
};

struct whisplay {
	struct snd_soc_card card;
	struct snd_soc_dai_link link;
	struct snd_soc_dai_link_component cpu;
	struct snd_soc_dai_link_component codec;
	struct snd_soc_component *component;
	struct mutex lock; /* Serializes stereo gain changes and stream setup. */
	u8 gain[2];
};

/* Board calibration for the 0..100 ALSA controls. */
static const u8 whisplay_playback[WHISPLAY_MAX_GAIN + 1] = {
	108, 108, 109, 109, 109, 110, 110, 111, 112, 112,
	113, 114, 114, 115, 116, 116, 117, 118, 119, 120,
	121, 121, 122, 123, 124, 125, 126, 127, 128, 129,
	130, 131, 132, 133, 134, 135, 136, 137, 138, 139,
	140, 141, 142, 143, 144, 145, 147, 148, 149, 150,
	151, 152, 153, 155, 156, 157, 158, 160, 161, 162,
	163, 164, 166, 167, 168, 169, 171, 172, 173, 175,
	176, 177, 179, 180, 181, 183, 184, 185, 187, 188,
	189, 191, 192, 194, 195, 196, 198, 199, 201, 202,
	203, 205, 206, 208, 209, 211, 212, 214, 215, 217,
	218,
};

static const u8 whisplay_pga[WHISPLAY_MAX_GAIN + 1] = {
	 14,  14,  14,  14,  14,  14,  14,  14,  14,  14,
	 14,  14,  14,  14,  14,  14,  14,  14,  14,  14,
	 14,  14,  14,  14,  14,  14,  11,  11,  11,  11,
	 11,  11,  11,  11,  11,  11,  11,  11,  11,  11,
	 11,  11,  11,  11,  11,  11,  11,  11,  11,  11,
	 11,  12,  12,  12,  12,  12,  12,  12,  12,  12,
	 12,  12,  12,  12,  12,  12,  12,  12,  12,  12,
	 12,  12,  12,  12,  12,  12,  14,  14,  14,  14,
	 14,  14,  14,  14,  14,  14,  14,  14,  14,  14,
	 13,  13,  13,  13,  13,  13,  13,  13,  13,  13,
	 13,
};

static const u8 whisplay_adc[WHISPLAY_MAX_GAIN + 1] = {
	160, 160, 160, 160, 160, 160, 160, 160, 160, 160,
	160, 160, 160, 160, 160, 160, 160, 160, 160, 160,
	160, 160, 160, 160, 160, 160, 176, 176, 176, 176,
	176, 176, 176, 176, 176, 176, 176, 176, 176, 176,
	191, 184, 191, 191, 191, 191, 191, 191, 191, 191,
	191, 191, 191, 191, 191, 191, 191, 191, 191, 191,
	191, 191, 191, 191, 191, 191, 208, 208, 208, 208,
	211, 212, 213, 214, 216, 216, 208, 208, 208, 208,
	208, 208, 209, 211, 211, 213, 213, 215, 215, 216,
	224, 224, 224, 224, 224, 224, 224, 224, 224, 224,
	224,
};

static int whisplay_set_gain(struct whisplay *priv, int control, int value)
{
	struct snd_soc_component *codec = priv->component;
	int ret;

	if (control == WHISPLAY_SPEAKER) {
		ret = snd_soc_component_write(codec, ES8389_DACL_VOL, whisplay_playback[value]);
		if (ret < 0)
			return ret;
		return snd_soc_component_write(codec, ES8389_DACR_VOL, whisplay_playback[value]);
	}

	ret = snd_soc_component_update_bits(codec, ES8389_MIC1_GAIN, 0x0f, whisplay_pga[value]);
	if (ret < 0)
		return ret;
	ret = snd_soc_component_update_bits(codec, ES8389_MIC2_GAIN, 0x0f, whisplay_pga[value]);
	if (ret < 0)
		return ret;
	ret = snd_soc_component_write(codec, ES8389_ADCL_VOL, whisplay_adc[value]);
	if (ret < 0)
		return ret;
	return snd_soc_component_write(codec, ES8389_ADCR_VOL, whisplay_adc[value]);
}

static int whisplay_gain_info(struct snd_kcontrol *kctl, struct snd_ctl_elem_info *info)
{
	info->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
	info->count = 1;
	info->value.integer.min = 0;
	info->value.integer.max = WHISPLAY_MAX_GAIN;
	return 0;
}

static int whisplay_gain_get(struct snd_kcontrol *kctl, struct snd_ctl_elem_value *val)
{
	struct whisplay *priv = snd_soc_card_get_drvdata(snd_kcontrol_chip(kctl));

	guard(mutex)(&priv->lock);
	val->value.integer.value[0] = priv->gain[kctl->private_value];
	return 0;
}

static int whisplay_gain_put(struct snd_kcontrol *kctl, struct snd_ctl_elem_value *val)
{
	struct whisplay *priv = snd_soc_card_get_drvdata(snd_kcontrol_chip(kctl));
	long gain = val->value.integer.value[0];
	int control = kctl->private_value;
	int ret;
	bool changed;

	if (gain < 0 || gain > WHISPLAY_MAX_GAIN)
		return -EINVAL;

	guard(mutex)(&priv->lock);
	changed = priv->gain[control] != gain;
	ret = whisplay_set_gain(priv, control, gain);
	if (ret < 0)
		return ret;
	priv->gain[control] = gain;
	return changed;
}

static const struct snd_kcontrol_new whisplay_controls[] = {
	{
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "speaker",
		.private_value = WHISPLAY_SPEAKER,
		.info = whisplay_gain_info,
		.get = whisplay_gain_get,
		.put = whisplay_gain_put,
	}, {
		.iface = SNDRV_CTL_ELEM_IFACE_MIXER,
		.name = "mic",
		.private_value = WHISPLAY_MIC,
		.info = whisplay_gain_info,
		.get = whisplay_gain_get,
		.put = whisplay_gain_put,
	},
};

static const struct snd_soc_dapm_widget whisplay_widgets[] = {
	SND_SOC_DAPM_MIC("Mic Jack", NULL),
	SND_SOC_DAPM_HP("Headphone Jack", NULL),
};

static const struct snd_soc_dapm_route whisplay_routes[] = {
	{ "Headphone Jack", NULL, "HPOL" },
	{ "Headphone Jack", NULL, "HPOR" },
	{ "INPUT1", NULL, "Mic Jack" },
	{ "INPUT2", NULL, "Mic Jack" },
};

static int whisplay_init(struct snd_soc_pcm_runtime *rtd)
{
	struct whisplay *priv = snd_soc_card_get_drvdata(rtd->card);
	struct snd_soc_dai *dai = snd_soc_rtd_to_codec(rtd, 0);
	int ret;

	priv->component = dai->component;
	ret = snd_soc_dai_set_sysclk(dai, 0, 24576000, SND_SOC_CLOCK_IN);
	if (ret < 0)
		return ret;

	priv->gain[WHISPLAY_SPEAKER] = WHISPLAY_DEFAULT_GAIN;
	priv->gain[WHISPLAY_MIC] = WHISPLAY_DEFAULT_GAIN;
	ret = whisplay_set_gain(priv, WHISPLAY_SPEAKER, WHISPLAY_DEFAULT_GAIN);
	if (ret < 0)
		return ret;
	return whisplay_set_gain(priv, WHISPLAY_MIC, WHISPLAY_DEFAULT_GAIN);
}

static int whisplay_startup(struct snd_pcm_substream *substream)
{
	/* Only advertise rates with ES8389 coefficients for 24.576 MHz. */
	static const unsigned int rates[] = { 8000, 16000, 48000, 96000 };
	static const struct snd_pcm_hw_constraint_list list = {
		.count = ARRAY_SIZE(rates),
		.list = rates,
	};

	return snd_pcm_hw_constraint_list(substream->runtime, 0, SNDRV_PCM_HW_PARAM_RATE, &list);
}

static int whisplay_prepare(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct whisplay *priv = snd_soc_card_get_drvdata(rtd->card);

	/* Both streams program OSR_VOL during hw_params. Restore the calibrated level. */
	guard(mutex)(&priv->lock);
	return snd_soc_component_write(priv->component, ES8389_OSR_VOL, 191);
}

static const struct snd_soc_ops whisplay_ops = {
	.startup = whisplay_startup,
	.prepare = whisplay_prepare,
};

static int whisplay_late_probe(struct snd_soc_card *card)
{
	strscpy(card->snd_card->id, "whisplaysound");
	return 0;
}

static void whisplay_put_nodes(void *data)
{
	struct whisplay *priv = data;

	of_node_put(priv->cpu.of_node);
	of_node_put(priv->codec.of_node);
}

static int whisplay_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct whisplay *priv;
	struct snd_soc_dai_link *link;
	struct snd_soc_card *card;
	int ret;

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	mutex_init(&priv->lock);
	priv->cpu.of_node = of_parse_phandle(dev->of_node, "i2s-controller", 0);
	priv->codec.of_node = of_parse_phandle(dev->of_node, "audio-codec", 0);
	ret = devm_add_action_or_reset(dev, whisplay_put_nodes, priv);
	if (ret)
		return ret;
	if (!priv->cpu.of_node || !priv->codec.of_node ||
	    !of_device_is_compatible(priv->codec.of_node, "everest,es8389"))
		return dev_err_probe(dev, -EINVAL, "Missing I2S controller or ES8389\n");

	priv->codec.dai_name = "ES8389 HiFi";
	link = &priv->link;
	link->name = "Whisplay";
	link->stream_name = "Whisplay HiFi";
	link->cpus = &priv->cpu;
	link->num_cpus = 1;
	link->platforms = &priv->cpu;
	link->num_platforms = 1;
	link->codecs = &priv->codec;
	link->num_codecs = 1;
	link->dai_fmt = SND_SOC_DAIFMT_I2S | SND_SOC_DAIFMT_NB_NF |
			SND_SOC_DAIFMT_CBC_CFC | SND_SOC_DAIFMT_CONT;
	link->init = whisplay_init;
	link->ops = &whisplay_ops;

	card = &priv->card;
	card->name = "Whisplay Sound";
	card->owner = THIS_MODULE;
	card->dev = dev;
	card->dai_link = link;
	card->num_links = 1;
	card->controls = whisplay_controls;
	card->num_controls = ARRAY_SIZE(whisplay_controls);
	card->dapm_widgets = whisplay_widgets;
	card->num_dapm_widgets = ARRAY_SIZE(whisplay_widgets);
	card->dapm_routes = whisplay_routes;
	card->num_dapm_routes = ARRAY_SIZE(whisplay_routes);
	card->fully_routed = true;
	card->late_probe = whisplay_late_probe;
	snd_soc_card_set_drvdata(card, priv);

	return devm_snd_soc_register_card(dev, card);
}

static const struct of_device_id whisplay_of_match[] = {
	{ .compatible = "pisugar,whisplay-plus-audio" },
	{ }
};
MODULE_DEVICE_TABLE(of, whisplay_of_match);

static struct platform_driver whisplay_driver = {
	.driver = {
		.name = "whisplay-plus-audio",
		.of_match_table = whisplay_of_match,
		.pm = &snd_soc_pm_ops,
	},
	.probe = whisplay_probe,
};
module_platform_driver(whisplay_driver);

MODULE_DESCRIPTION("PiSugar Whisplay Hat+ ES8389 sound card");
MODULE_LICENSE("GPL");
