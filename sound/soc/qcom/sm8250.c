// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2020, Linaro Limited

#include <dt-bindings/sound/qcom,q6afe.h>
#include <linux/module.h>
#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <sound/soc.h>
#include <sound/soc-dapm.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>
#include <sound/cs35l41.h>
#include <linux/soundwire/sdw.h>
#include <sound/jack.h>
#include <linux/input-event-codes.h>
#include "qdsp6/q6afe.h"
#include "common.h"
#include "usb_offload_utils.h"
#include "sdw.h"

#define MI2S_BCLK_RATE		1536000
#define MI2S_BCLK_RATE_24BIT	3072000

struct sm8250_snd_data {
	bool stream_prepared[AFE_PORT_MAX];
	struct snd_soc_card *card;
	struct snd_soc_jack jack;
	struct snd_soc_jack usb_offload_jack;
	bool usb_offload_jack_setup;
	struct snd_soc_jack dp_jack;
	bool jack_setup;
	struct gpio_desc *dmic_en_gpio;
	struct gpio_desc *dmic_sel_gpio;
	int dmic_en_state;
};

static void sm8250_set_dmic_rails(struct sm8250_snd_data *data, int on)
{
	if (data->dmic_sel_gpio)
		gpiod_set_value_cansleep(data->dmic_sel_gpio, on);
	if (data->dmic_en_gpio)
		gpiod_set_value_cansleep(data->dmic_en_gpio, on);
	data->dmic_en_state = on;
}

static int sm8250_dmic_en_get(struct snd_kcontrol *kcontrol,
			      struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_card *card = snd_kcontrol_chip(kcontrol);
	struct sm8250_snd_data *data = snd_soc_card_get_drvdata(card);

	ucontrol->value.integer.value[0] = data->dmic_en_state;
	return 0;
}

static int sm8250_dmic_en_put(struct snd_kcontrol *kcontrol,
			      struct snd_ctl_elem_value *ucontrol)
{
	struct snd_soc_card *card = snd_kcontrol_chip(kcontrol);
	struct sm8250_snd_data *data = snd_soc_card_get_drvdata(card);
	int on = !!ucontrol->value.integer.value[0];

	if (!data->dmic_en_gpio && !data->dmic_sel_gpio)
		return 0;
	if (on == data->dmic_en_state)
		return 0;

	sm8250_set_dmic_rails(data, on);
	usleep_range(5000, 5100);
	snd_soc_dapm_sync(&card->dapm);
	return 0;
}

static const struct snd_kcontrol_new sm8250_dmic_en_control =
	SOC_SINGLE_BOOL_EXT("DMIC EN", 0, sm8250_dmic_en_get, sm8250_dmic_en_put);

static int sm8250_snd_init(struct snd_soc_pcm_runtime *rtd)
{
	struct sm8250_snd_data *data = snd_soc_card_get_drvdata(rtd->card);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);

	switch (cpu_dai->id) {
	case DISPLAY_PORT_RX:
		return qcom_snd_dp_jack_setup(rtd, &data->dp_jack, 0);
	case USB_RX:
		return qcom_snd_usb_offload_jack_setup(rtd, &data->usb_offload_jack,
						       &data->usb_offload_jack_setup);
	default:
		return qcom_snd_wcd_jack_setup(rtd, &data->jack, &data->jack_setup);
	}
}

static void sm8250_snd_exit(struct snd_soc_pcm_runtime *rtd)
{
	struct sm8250_snd_data *data = snd_soc_card_get_drvdata(rtd->card);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);

	if (cpu_dai->id == USB_RX)
		qcom_snd_usb_offload_jack_remove(rtd,
						 &data->usb_offload_jack_setup);

}

static int sm8250_be_hw_params_fixup(struct snd_soc_pcm_runtime *rtd,
				     struct snd_pcm_hw_params *params)
{
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);
	struct snd_interval *rate = hw_param_interval(params, SNDRV_PCM_HW_PARAM_RATE);
	struct snd_interval *channels = hw_param_interval(params, SNDRV_PCM_HW_PARAM_CHANNELS);
	struct snd_mask *fmt = hw_param_mask(params, SNDRV_PCM_HW_PARAM_FORMAT);

	rate->min = rate->max = 48000;
	channels->min = channels->max = 2;
	snd_mask_none(fmt);
	if (cpu_dai->id == PRIMARY_MI2S_RX && of_machine_is_compatible("lenovo,j716f"))
		snd_mask_set_format(fmt, SNDRV_PCM_FORMAT_S24_LE);
	else
		snd_mask_set_format(fmt, SNDRV_PCM_FORMAT_S16_LE);

	if (cpu_dai->driver->ops && cpu_dai->driver->ops->set_channel_map &&
	    ((cpu_dai->id >= VA_CODEC_DMA_TX_0 && cpu_dai->id <= VA_CODEC_DMA_TX_2) ||
	     (cpu_dai->id >= TX_CODEC_DMA_TX_0 && cpu_dai->id <= TX_CODEC_DMA_TX_5))) {
		unsigned int tx_ch = 0x3;
		snd_soc_dai_set_channel_map(cpu_dai, 2, &tx_ch, 0, NULL);
	}
	return 0;
}

static int sm8250_snd_startup(struct snd_pcm_substream *substream)
{
	unsigned int fmt = SND_SOC_DAIFMT_BP_FP;
	unsigned int codec_dai_fmt = SND_SOC_DAIFMT_BC_FC;
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);
	struct snd_soc_dai *codec_dai = snd_soc_rtd_to_codec(rtd, 0);
	struct sm8250_snd_data *data = snd_soc_card_get_drvdata(rtd->card);
	int i, ret;

	if ((data->dmic_en_gpio || data->dmic_sel_gpio) &&
	    (cpu_dai->id == TX_CODEC_DMA_TX_3 || cpu_dai->id == VA_CODEC_DMA_TX_0)) {
		sm8250_set_dmic_rails(data, 1);
		usleep_range(2000, 2500);
	}

	switch (cpu_dai->id) {
	case PRIMARY_MI2S_RX: {
		unsigned int bclk = of_machine_is_compatible("lenovo,j716f") ?
				    MI2S_BCLK_RATE_24BIT : MI2S_BCLK_RATE;
		codec_dai_fmt |= SND_SOC_DAIFMT_NB_NF | SND_SOC_DAIFMT_I2S;
		ret = snd_soc_dai_set_sysclk(cpu_dai, Q6AFE_LPASS_CLK_ID_PRI_MI2S_IBIT, bclk, SNDRV_PCM_STREAM_PLAYBACK);
		if (ret) return ret;
		ret = snd_soc_dai_set_fmt(cpu_dai, fmt);
		if (ret) return ret;
		for_each_rtd_codec_dais(rtd, i, codec_dai) {
			if (strstr(codec_dai->name, "cs35l41")) {
				ret = snd_soc_dai_set_sysclk(codec_dai, CS35L41_CLKID_SCLK, bclk, SND_SOC_CLOCK_IN);
				if (ret) return ret;
			}
			ret = snd_soc_dai_set_fmt(codec_dai, codec_dai_fmt);
			if (ret) return ret;
		}
		break;
	}
	case PRIMARY_MI2S_TX:
		codec_dai_fmt |= SND_SOC_DAIFMT_NB_NF | SND_SOC_DAIFMT_I2S;
		snd_soc_dai_set_sysclk(cpu_dai, Q6AFE_LPASS_CLK_ID_PRI_MI2S_IBIT, MI2S_BCLK_RATE, SNDRV_PCM_STREAM_CAPTURE);
		snd_soc_dai_set_fmt(cpu_dai, fmt);
		snd_soc_dai_set_fmt(codec_dai, codec_dai_fmt);
		break;
	case SECONDARY_MI2S_RX:
		codec_dai_fmt |= SND_SOC_DAIFMT_NB_NF | SND_SOC_DAIFMT_I2S;
		snd_soc_dai_set_sysclk(cpu_dai,
			Q6AFE_LPASS_CLK_ID_SEC_MI2S_IBIT,
			MI2S_BCLK_RATE, SNDRV_PCM_STREAM_PLAYBACK);
		snd_soc_dai_set_fmt(cpu_dai, fmt);
		snd_soc_dai_set_fmt(codec_dai, codec_dai_fmt);
		break;
	case TERTIARY_MI2S_RX:
		codec_dai_fmt |= SND_SOC_DAIFMT_NB_NF | SND_SOC_DAIFMT_I2S;
		snd_soc_dai_set_sysclk(cpu_dai,
			Q6AFE_LPASS_CLK_ID_TER_MI2S_IBIT,
			MI2S_BCLK_RATE, SNDRV_PCM_STREAM_PLAYBACK);
		snd_soc_dai_set_fmt(cpu_dai, fmt);
		snd_soc_dai_set_fmt(codec_dai, codec_dai_fmt);
		break;
	default:
		break;
	}

	return qcom_snd_sdw_startup(substream);
}

static int sm8250_snd_prepare(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);
	struct sm8250_snd_data *data = snd_soc_card_get_drvdata(rtd->card);
	struct snd_soc_dai *codec_dai;
	int i, ret;

	/*
	 * Q6AFE DISPLAY_PORT_RX (0x6020) requires the MSM DP controller audio
	 * engine (MMSS_DP_AUDIO_CFG) to be clocked and enabled before
	 * AFE_PORT_CMD_DEVICE_START is sent, otherwise ADSP times out (-110).
	 * Since drm_bridge hdmi-codec enables DP audio in codec_dai->prepare
	 * (after userspace IEC958 status setup) while ASoC runs cpu_dai->prepare
	 * before codec_dai->prepare, pre-prepare codec_dai here first.
	 */
	if (cpu_dai->id == DISPLAY_PORT_RX) {
		for_each_rtd_codec_dais(rtd, i, codec_dai) {
			if (codec_dai->driver->ops &&
			    codec_dai->driver->ops->prepare) {
				ret = codec_dai->driver->ops->prepare(substream,
								     codec_dai);
				if (ret < 0)
					return ret;
			}
		}
	}

	return qcom_snd_sdw_prepare(substream, &data->stream_prepared[cpu_dai->id]);
}

static int sm8250_snd_hw_free(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct sm8250_snd_data *data = snd_soc_card_get_drvdata(rtd->card);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);

	return qcom_snd_sdw_hw_free(substream, &data->stream_prepared[cpu_dai->id]);
}

static void sm8250_snd_shutdown(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);
	struct sm8250_snd_data *data = snd_soc_card_get_drvdata(rtd->card);

	if ((data->dmic_en_gpio || data->dmic_sel_gpio) &&
	    (cpu_dai->id == TX_CODEC_DMA_TX_3 || cpu_dai->id == VA_CODEC_DMA_TX_0))
		sm8250_set_dmic_rails(data, 0);
	qcom_snd_sdw_shutdown(substream);
}

static int sm8250_snd_hw_params(struct snd_pcm_substream *substream, struct snd_pcm_hw_params *params __maybe_unused)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct snd_soc_dai *codec_dai;
	const unsigned int left_slots[] = { 0, 1 }, right_slots[] = { 1, 0 };
	int i, ret;

	for_each_rtd_codec_dais(rtd, i, codec_dai) {
		const unsigned int *rx_slots = left_slots;
		u32 address;
		if (!strstr(codec_dai->name, "cs35l41")) continue;
		if (of_machine_is_compatible("lenovo,j716f")) {
			ret = of_property_read_u32(codec_dai->component->dev->of_node, "reg", &address);
			if (ret) return ret;
			if (address == 0x41 || address == 0x42) rx_slots = right_slots;
		}
		ret = snd_soc_dai_set_channel_map(codec_dai, 0, NULL, ARRAY_SIZE(left_slots), rx_slots);
		if (ret) return ret;
		ret = snd_soc_dai_set_sysclk(codec_dai, CS35L41_CLKID_SCLK,
			of_machine_is_compatible("lenovo,j716f") ? MI2S_BCLK_RATE_24BIT : MI2S_BCLK_RATE,
			SND_SOC_CLOCK_IN);
		if (ret) return ret;
		ret = snd_soc_component_set_sysclk(codec_dai->component, CS35L41_CLKID_SCLK, 0,
			of_machine_is_compatible("lenovo,j716f") ? MI2S_BCLK_RATE_24BIT : MI2S_BCLK_RATE,
			SND_SOC_CLOCK_IN);
		if (ret) return ret;
	}
	return 0;
}


static void sm8250_fe_set_be_widgets(struct snd_soc_pcm_runtime *fe, int stream, int active)
{
	struct snd_soc_dpcm *dpcm;
	struct snd_soc_dai *dai;
	int i;

	for_each_dpcm_be(fe, stream, dpcm) {
		struct snd_soc_pcm_runtime *be = dpcm->be;

		for_each_rtd_dais(be, i, dai) {
			struct snd_soc_dapm_widget *w = snd_soc_dai_get_widget(dai, stream);

			if (w)
				w->active = active;
		}
	}
	snd_soc_dapm_sync(&fe->card->dapm);
}

static int sm8250_fe_startup(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *fe = snd_soc_substream_to_rtd(substream);

	sm8250_fe_set_be_widgets(fe, substream->stream, 1);
	return 0;
}

static void sm8250_fe_shutdown(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *fe = snd_soc_substream_to_rtd(substream);

	sm8250_fe_set_be_widgets(fe, substream->stream, 0);
}

static int sm8250_fe_prepare(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *fe = snd_soc_substream_to_rtd(substream);
	int stream = substream->stream;
	struct snd_soc_dpcm *dpcm;
	int i, ret;

	sm8250_fe_set_be_widgets(fe, stream, 1);

	for_each_dpcm_be(fe, stream, dpcm) {
		struct snd_soc_pcm_runtime *be = dpcm->be;
		struct snd_pcm_substream *be_sub = snd_soc_dpcm_get_substream(be, stream);
		struct snd_soc_dai *dai;

		if (be->dpcm[stream].state != SND_SOC_DPCM_STATE_HW_PARAMS)
			continue;
		if (!be_sub)
			continue;

		if (be->dai_link->ops && be->dai_link->ops->prepare) {
			ret = be->dai_link->ops->prepare(be_sub);
			if (ret < 0)
				return ret;
		}
		for_each_rtd_dais(be, i, dai) {
			if (dai->driver->ops && dai->driver->ops->prepare) {
				ret = dai->driver->ops->prepare(be_sub, dai);
				if (ret < 0)
					return ret;
			}
		}
		be->dpcm[stream].state = SND_SOC_DPCM_STATE_PREPARE;
	}
	return 0;
}

static const struct snd_soc_ops sm8250_fe_ops = {
	.startup = sm8250_fe_startup,
	.shutdown = sm8250_fe_shutdown,
	.prepare = sm8250_fe_prepare,
};

static const struct snd_soc_ops sm8250_be_ops = {
	.startup = sm8250_snd_startup,
	.shutdown = sm8250_snd_shutdown,
	.hw_params = sm8250_snd_hw_params,
	.hw_free = sm8250_snd_hw_free,
	.prepare = sm8250_snd_prepare,
};

static void sm8250_add_be_ops(struct snd_soc_card *card)
{
	struct snd_soc_dai_link *link;
	int i;

	for_each_card_prelinks(card, i, link) {
		if (link->no_pcm == 1) {
			link->init = sm8250_snd_init;
			link->exit = sm8250_snd_exit;
			link->be_hw_params_fixup = sm8250_be_hw_params_fixup;
			link->ops = &sm8250_be_ops;
		} else if (link->num_codecs > 0 && link->codecs && link->codecs[0].dai_name && strstr(link->codecs[0].dai_name, "TX_AIF")) {
			link->ops = &sm8250_be_ops;
		} else if (!link->no_pcm && !link->ops) {
			link->ops = &sm8250_fe_ops;
		}
	}
}

static int sm8250_platform_probe(struct platform_device *pdev)
{
	struct snd_soc_card *card;
	struct sm8250_snd_data *data;
	struct device *dev = &pdev->dev;
	int ret;

	card = devm_kzalloc(dev, sizeof(*card), GFP_KERNEL);
	if (!card)
		return -ENOMEM;

	card->owner = THIS_MODULE;
	/* Allocate the private data */
	data = devm_kzalloc(dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;

	card->dev = dev;
	dev_set_drvdata(dev, card);
	snd_soc_card_set_drvdata(card, data);

	data->dmic_en_gpio = devm_gpiod_get_optional(dev, "qcom,msm-dmic-en", GPIOD_OUT_LOW);
	if (IS_ERR(data->dmic_en_gpio))
		return dev_err_probe(dev, PTR_ERR(data->dmic_en_gpio), "failed to get DMIC enable gpio\n");
	data->dmic_sel_gpio = devm_gpiod_get_optional(dev, "qcom,msm-dmic-sel", GPIOD_OUT_LOW);
	if (IS_ERR(data->dmic_sel_gpio))
		return dev_err_probe(dev, PTR_ERR(data->dmic_sel_gpio), "failed to get DMIC select gpio\n");

	ret = qcom_snd_parse_of(card);
	if (ret) return ret;
	card->driver_name = of_device_get_match_data(dev);
	sm8250_add_be_ops(card);
	ret = devm_snd_soc_register_card(dev, card);
	if (ret) return ret;
	if (data->dmic_en_gpio || data->dmic_sel_gpio)
		snd_soc_add_card_controls(card, &sm8250_dmic_en_control, 1);
	return 0;
}

static const struct of_device_id snd_sm8250_dt_match[] = {
	{ .compatible = "fairphone,fp4-sndcard", .data = "sm7225" },
	{ .compatible = "fairphone,fp5-sndcard", .data = "qcm6490" },
	{ .compatible = "qcom,qrb4210-rb2-sndcard", .data = "sm4250" },
	{ .compatible = "qcom,qrb5165-rb5-sndcard", .data = "sm8250" },
	{ .compatible = "qcom,sm8250-sndcard", .data = "sm8250" },
	{}
};

MODULE_DEVICE_TABLE(of, snd_sm8250_dt_match);

static struct platform_driver snd_sm8250_driver = {
	.probe  = sm8250_platform_probe,
	.driver = {
		.name = "snd-sm8250",
		.of_match_table = snd_sm8250_dt_match,
	},
};
module_platform_driver(snd_sm8250_driver);
MODULE_AUTHOR("Srinivas Kandagatla <srinivas.kandagatla@linaro.org");
MODULE_DESCRIPTION("SM8250 ASoC Machine Driver");
MODULE_LICENSE("GPL");
