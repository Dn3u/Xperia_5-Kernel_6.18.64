// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2018, The Linux Foundation. All rights reserved.
 */

#include <dt-bindings/sound/qcom,q6afe.h>
#include <linux/gpio/consumer.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <sound/core.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>
#include <sound/jack.h>
#include <sound/soc.h>
#include <sound/tlv.h>
#include <linux/soundwire/sdw.h>
#include <uapi/linux/input-event-codes.h>
#include "common.h"
#include "qdsp6/q6afe.h"
#include "qdsp6/q6asm.h"
#include "qdsp6/q6routing.h"
#include <dt-bindings/sound/qcom,q6asm.h>
#include <dt-bindings/sound/qcom,q6voice.h>
#include "sdw.h"
#include "../codecs/rt5663.h"
#include "../codecs/wsa881x.h"

#define DRIVER_NAME	"sdm845"
#define DEFAULT_SAMPLE_RATE_48K		48000
#define DEFAULT_MCLK_RATE		24576000
#define TDM_BCLK_RATE		6144000
#define MI2S_BCLK_RATE		1536000
#define LEFT_SPK_TDM_TX_MASK    0x30
#define RIGHT_SPK_TDM_TX_MASK   0xC0
#define SPK_TDM_RX_MASK         0x03
#define NUM_TDM_SLOTS           8
#define SLIM_MAX_TX_PORTS 16
#define SLIM_MAX_RX_PORTS 13
#define WCD934X_DEFAULT_MCLK_RATE	9600000
#define BAHAMUT_EARPIECE_MIN_DB		(-24)
#define BAHAMUT_EARPIECE_LEVELS		24
#define BAHAMUT_RX_ZERO_DB		84

struct sdm845_snd_data {
	struct snd_soc_jack jack;
	struct snd_soc_jack dp_jack;
	bool dp_prepare_available;
	struct gpio_descs *usb_c_hph_gpios;
	bool jack_setup;
	bool slim_port_setup;
	struct mutex voice_output_lock;
	bool voice_playback;
	bool media_playback;
	bool earpiece_playback;
	bool earpiece_gain_active;
	unsigned int earpiece_gain;
	unsigned int speaker_gain[2];
	bool speaker_muted;
	struct snd_kcontrol *speaker_rx[2];
	bool voice_speaker;
	bool stream_prepared[AFE_PORT_MAX];
	uint32_t pri_mi2s_clk_count;
	uint32_t sec_mi2s_clk_count;
	uint32_t quat_tdm_clk_count;
	struct sdw_stream_runtime *sruntime[AFE_PORT_MAX];
};

static struct snd_soc_jack_pin sdm845_jack_pins[] = {
	{
		.pin = "Headphone Jack",
		.mask = SND_JACK_HEADPHONE,
	},
	{
		.pin = "Headset Mic",
		.mask = SND_JACK_MICROPHONE,
	},
};

/*
 * Report the playback pin from the codec's final MBHC classification.
 * Powering the headphone path while the MIC ADC is running alters its reading.
 */
static struct snd_soc_jack_pin bahamut_jack_pins[] = {
	{
		.pin = "USB-C Headphones",
		.mask = SND_JACK_HEADPHONE | SND_JACK_LINEOUT,
	},
	{
		.pin = "Headset Mic",
		.mask = SND_JACK_MICROPHONE,
	},
};

static unsigned int tdm_slot_offset[8] = {0, 4, 8, 12, 16, 20, 24, 28};

static int sdm845_slim_snd_hw_params(struct snd_pcm_substream *substream,
				     struct snd_pcm_hw_params *params)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);
	struct snd_soc_dai *codec_dai;
	struct sdm845_snd_data *pdata = snd_soc_card_get_drvdata(rtd->card);
	u32 rx_ch[SLIM_MAX_RX_PORTS], tx_ch[SLIM_MAX_TX_PORTS];
	struct sdw_stream_runtime *sruntime;
	u32 rx_ch_cnt = 0, tx_ch_cnt = 0;
	int ret = 0, i;

	for_each_rtd_codec_dais(rtd, i, codec_dai) {
		sruntime = snd_soc_dai_get_stream(codec_dai,
						  substream->stream);
		if (sruntime != ERR_PTR(-ENOTSUPP))
			pdata->sruntime[cpu_dai->id] = sruntime;

		ret = snd_soc_dai_get_channel_map(codec_dai,
				&tx_ch_cnt, tx_ch, &rx_ch_cnt, rx_ch);

		if (ret != 0 && ret != -ENOTSUPP) {
			pr_err("failed to get codec chan map, err:%d\n", ret);
			return ret;
		} else if (ret == -ENOTSUPP) {
			/* Ignore unsupported */
			continue;
		}

		if (substream->stream == SNDRV_PCM_STREAM_PLAYBACK)
			ret = snd_soc_dai_set_channel_map(cpu_dai, 0, NULL,
							  rx_ch_cnt, rx_ch);
		else
			ret = snd_soc_dai_set_channel_map(cpu_dai, tx_ch_cnt,
							  tx_ch, 0, NULL);
		if (ret != 0 && ret != -ENOTSUPP) {
			dev_err(rtd->dev, "failed to set cpu chan map, err:%d\n", ret);
			return ret;
		}
	}

	return 0;
}

static int sdm845_tdm_snd_hw_params(struct snd_pcm_substream *substream,
					struct snd_pcm_hw_params *params)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);
	struct snd_soc_dai *codec_dai;
	int ret = 0, j;
	int channels, slot_width;

	switch (params_format(params)) {
	case SNDRV_PCM_FORMAT_S16_LE:
		slot_width = 16;
		break;
	default:
		dev_err(rtd->dev, "%s: invalid param format 0x%x\n",
				__func__, params_format(params));
		return -EINVAL;
	}

	channels = params_channels(params);
	if (substream->stream == SNDRV_PCM_STREAM_PLAYBACK) {
		ret = snd_soc_dai_set_tdm_slot(cpu_dai, 0, 0x3,
				8, slot_width);
		if (ret < 0) {
			dev_err(rtd->dev, "%s: failed to set tdm slot, err:%d\n",
					__func__, ret);
			goto end;
		}

		ret = snd_soc_dai_set_channel_map(cpu_dai, 0, NULL,
				channels, tdm_slot_offset);
		if (ret < 0) {
			dev_err(rtd->dev, "%s: failed to set channel map, err:%d\n",
					__func__, ret);
			goto end;
		}
	} else {
		ret = snd_soc_dai_set_tdm_slot(cpu_dai, 0xf, 0,
				8, slot_width);
		if (ret < 0) {
			dev_err(rtd->dev, "%s: failed to set tdm slot, err:%d\n",
					__func__, ret);
			goto end;
		}

		ret = snd_soc_dai_set_channel_map(cpu_dai, channels,
				tdm_slot_offset, 0, NULL);
		if (ret < 0) {
			dev_err(rtd->dev, "%s: failed to set channel map, err:%d\n",
					__func__, ret);
			goto end;
		}
	}

	for_each_rtd_codec_dais(rtd, j, codec_dai) {

		if (!strcmp(codec_dai->component->name_prefix, "Left")) {
			ret = snd_soc_dai_set_tdm_slot(
					codec_dai, LEFT_SPK_TDM_TX_MASK,
					SPK_TDM_RX_MASK, NUM_TDM_SLOTS,
					slot_width);
			if (ret < 0) {
				dev_err(rtd->dev,
					"DEV0 TDM slot err:%d\n", ret);
				return ret;
			}
		}

		if (!strcmp(codec_dai->component->name_prefix, "Right")) {
			ret = snd_soc_dai_set_tdm_slot(
					codec_dai, RIGHT_SPK_TDM_TX_MASK,
					SPK_TDM_RX_MASK, NUM_TDM_SLOTS,
					slot_width);
			if (ret < 0) {
				dev_err(rtd->dev,
					"DEV1 TDM slot err:%d\n", ret);
				return ret;
			}
		}
	}

end:
	return ret;
}

static int sdm845_snd_hw_params(struct snd_pcm_substream *substream,
					struct snd_pcm_hw_params *params)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);
	struct snd_soc_dai *codec_dai = snd_soc_rtd_to_codec(rtd, 0);
	int ret = 0;

	switch (cpu_dai->id) {
	case PRIMARY_MI2S_RX:
	case PRIMARY_MI2S_TX:
		/*
		 * Use ASRC for internal clocks, as PLL rate isn't multiple
		 * of BCLK.
		 */
		rt5663_sel_asrc_clk_src(
			codec_dai->component,
			RT5663_DA_STEREO_FILTER | RT5663_AD_STEREO_FILTER,
			RT5663_CLK_SEL_I2S1_ASRC);
		ret = snd_soc_dai_set_sysclk(
			codec_dai, RT5663_SCLK_S_MCLK, DEFAULT_MCLK_RATE,
			SND_SOC_CLOCK_IN);
		if (ret < 0)
			dev_err(rtd->dev,
				"snd_soc_dai_set_sysclk err = %d\n", ret);
		break;
	case QUATERNARY_TDM_RX_0:
	case QUATERNARY_TDM_TX_0:
		ret = sdm845_tdm_snd_hw_params(substream, params);
		break;
	case SLIMBUS_0_RX...SLIMBUS_6_TX:
		ret = sdm845_slim_snd_hw_params(substream, params);
		break;
	case DISPLAY_PORT_RX:
	case QUATERNARY_MI2S_RX:
	case SECONDARY_MI2S_RX:
		break;
	default:
		pr_err("%s: invalid dai id 0x%x\n", __func__, cpu_dai->id);
		break;
	}
	return ret;
}

static void sdm845_jack_free(struct snd_jack *jack)
{
	struct snd_soc_component *component = jack->private_data;

	snd_soc_component_set_jack(component, NULL, NULL);
}

static int sdm845_dai_init(struct snd_soc_pcm_runtime *rtd)
{
	struct snd_soc_component *component;
	struct snd_soc_card *card = rtd->card;
	struct snd_soc_dai *codec_dai = snd_soc_rtd_to_codec(rtd, 0);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);
	struct sdm845_snd_data *pdata = snd_soc_card_get_drvdata(card);
	struct snd_soc_dai_link *link = rtd->dai_link;
	struct snd_jack *jack;
	/*
	 * Codec SLIMBUS configuration
	 * RX1, RX2, RX3, RX4, RX5, RX6, RX7, RX8, RX9, RX10, RX11, RX12, RX13
	 * TX1, TX2, TX3, TX4, TX5, TX6, TX7, TX8, TX9, TX10, TX11, TX12, TX13
	 * TX14, TX15, TX16
	 */
	unsigned int rx_ch[SLIM_MAX_RX_PORTS] = {144, 145, 146, 147, 148, 149,
					150, 151, 152, 153, 154, 155, 156};
	unsigned int tx_ch[SLIM_MAX_TX_PORTS] = {128, 129, 130, 131, 132, 133,
					    134, 135, 136, 137, 138, 139,
					    140, 141, 142, 143};
	int rval, i;

	if (link->no_pcm && cpu_dai->id == DISPLAY_PORT_RX) {
		link->prepare_codec_first = true;
		return qcom_snd_dp_jack_setup(rtd, &pdata->dp_jack, 0);
	}

	if (!pdata->jack_setup) {
		struct snd_soc_jack_pin *pins = sdm845_jack_pins;
		unsigned int count = ARRAY_SIZE(sdm845_jack_pins);
		int type = SND_JACK_HEADSET | SND_JACK_BTN_0 | SND_JACK_BTN_1 |
			   SND_JACK_BTN_2 | SND_JACK_BTN_3;

		if (pdata->usb_c_hph_gpios) {
			pins = bahamut_jack_pins;
			count = ARRAY_SIZE(bahamut_jack_pins);
			type |= SND_JACK_LINEOUT;
		}

		rval = snd_soc_card_jack_new_pins(card, "Headset Jack", type,
						 &pdata->jack, pins, count);

		if (rval < 0) {
			dev_err(card->dev, "Unable to add Headphone Jack\n");
			return rval;
		}

		jack = pdata->jack.jack;

		snd_jack_set_key(jack, SND_JACK_BTN_0, KEY_PLAYPAUSE);
		snd_jack_set_key(jack, SND_JACK_BTN_1, KEY_VOICECOMMAND);
		snd_jack_set_key(jack, SND_JACK_BTN_2, KEY_VOLUMEUP);
		snd_jack_set_key(jack, SND_JACK_BTN_3, KEY_VOLUMEDOWN);
		pdata->jack_setup = true;
	}

	switch (cpu_dai->id) {
	case PRIMARY_MI2S_RX:
		jack  = pdata->jack.jack;
		component = codec_dai->component;

		jack->private_data = component;
		jack->private_free = sdm845_jack_free;
		rval = snd_soc_component_set_jack(component,
						  &pdata->jack, NULL);
		if (rval != 0 && rval != -ENOTSUPP) {
			dev_warn(card->dev, "Failed to set jack: %d\n", rval);
			return rval;
		}
		break;
	case SLIMBUS_0_RX...SLIMBUS_6_TX:
		/* setting up wcd multiple times for slim port is redundant */
		if (!link->no_pcm ||
		    (pdata->slim_port_setup && !of_machine_is_compatible("sony,bahamut-generic")))
			return 0;

		for_each_rtd_codec_dais(rtd, i, codec_dai) {
			rval = snd_soc_dai_set_channel_map(codec_dai,
							  ARRAY_SIZE(tx_ch),
							  tx_ch,
							  ARRAY_SIZE(rx_ch),
							  rx_ch);
			if (rval != 0 && rval != -ENOTSUPP)
				return rval;

			snd_soc_dai_set_sysclk(codec_dai, 0,
					       WCD934X_DEFAULT_MCLK_RATE,
					       SNDRV_PCM_STREAM_PLAYBACK);

			if (pdata->slim_port_setup)
				continue;

			rval = snd_soc_component_set_jack(codec_dai->component,
							  &pdata->jack, NULL);
			if (rval != 0 && rval != -ENOTSUPP) {
				dev_warn(card->dev, "Failed to set jack: %d\n", rval);
				return rval;
			}
		}

		pdata->slim_port_setup = true;

		break;
	default:
		break;
	}

	return 0;
}


static int sdm845_snd_startup(struct snd_pcm_substream *substream)
{
	unsigned int fmt = SND_SOC_DAIFMT_BP_FP;
	unsigned int codec_dai_fmt = SND_SOC_DAIFMT_BC_FC;
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct snd_soc_card *card = rtd->card;
	struct sdm845_snd_data *data = snd_soc_card_get_drvdata(card);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);
	struct snd_soc_dai *codec_dai = snd_soc_rtd_to_codec(rtd, 0);
	int j;
	int ret;

	switch (cpu_dai->id) {
	case PRIMARY_MI2S_RX:
	case PRIMARY_MI2S_TX:
		codec_dai_fmt |= SND_SOC_DAIFMT_NB_NF;
		if (++(data->pri_mi2s_clk_count) == 1) {
			snd_soc_dai_set_sysclk(cpu_dai,
				Q6AFE_LPASS_CLK_ID_MCLK_1,
				DEFAULT_MCLK_RATE, SNDRV_PCM_STREAM_PLAYBACK);
			snd_soc_dai_set_sysclk(cpu_dai,
				Q6AFE_LPASS_CLK_ID_PRI_MI2S_IBIT,
				MI2S_BCLK_RATE, SNDRV_PCM_STREAM_PLAYBACK);
		}
		snd_soc_dai_set_fmt(cpu_dai, fmt);
		snd_soc_dai_set_fmt(codec_dai, codec_dai_fmt);
		break;

	case SECONDARY_MI2S_RX:
	case SECONDARY_MI2S_TX:
		codec_dai_fmt |= SND_SOC_DAIFMT_NB_NF | SND_SOC_DAIFMT_I2S;
		if (++(data->sec_mi2s_clk_count) == 1) {
			snd_soc_dai_set_sysclk(cpu_dai,
				Q6AFE_LPASS_CLK_ID_SEC_MI2S_IBIT,
				MI2S_BCLK_RATE,	SNDRV_PCM_STREAM_CAPTURE);
		}
		snd_soc_dai_set_fmt(cpu_dai, fmt);
		snd_soc_dai_set_fmt(codec_dai, codec_dai_fmt);
		break;
	case QUATERNARY_MI2S_RX:
		snd_soc_dai_set_sysclk(cpu_dai,
			Q6AFE_LPASS_CLK_ID_QUAD_MI2S_IBIT,
			MI2S_BCLK_RATE, SNDRV_PCM_STREAM_PLAYBACK);
		snd_soc_dai_set_fmt(cpu_dai, fmt);
		break;

	case QUATERNARY_TDM_RX_0:
	case QUATERNARY_TDM_TX_0:
		if (++(data->quat_tdm_clk_count) == 1) {
			snd_soc_dai_set_sysclk(cpu_dai,
				Q6AFE_LPASS_CLK_ID_QUAD_TDM_IBIT,
				TDM_BCLK_RATE, SNDRV_PCM_STREAM_PLAYBACK);
		}

		codec_dai_fmt |= SND_SOC_DAIFMT_IB_NF | SND_SOC_DAIFMT_DSP_B;

		for_each_rtd_codec_dais(rtd, j, codec_dai) {

			if (!strcmp(codec_dai->component->name_prefix,
				    "Left")) {
				ret = snd_soc_dai_set_fmt(
						codec_dai, codec_dai_fmt);
				if (ret < 0) {
					dev_err(rtd->dev,
						"Left TDM fmt err:%d\n", ret);
					return ret;
				}
			}

			if (!strcmp(codec_dai->component->name_prefix,
				    "Right")) {
				ret = snd_soc_dai_set_fmt(
						codec_dai, codec_dai_fmt);
				if (ret < 0) {
					dev_err(rtd->dev,
						"Right TDM slot err:%d\n", ret);
					return ret;
				}
			}
		}
		break;
	case DISPLAY_PORT_RX:
	case SLIMBUS_0_RX...SLIMBUS_6_TX:
		break;

	default:
		pr_err("%s: invalid dai id 0x%x\n", __func__, cpu_dai->id);
		break;
	}
	return qcom_snd_sdw_startup(substream);
}

static void  sdm845_snd_shutdown(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct snd_soc_card *card = rtd->card;
	struct sdm845_snd_data *data = snd_soc_card_get_drvdata(card);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);
	struct sdw_stream_runtime *sruntime = data->sruntime[cpu_dai->id];

	switch (cpu_dai->id) {
	case PRIMARY_MI2S_RX:
	case PRIMARY_MI2S_TX:
		if (--(data->pri_mi2s_clk_count) == 0) {
			snd_soc_dai_set_sysclk(cpu_dai,
				Q6AFE_LPASS_CLK_ID_MCLK_1,
				0, SNDRV_PCM_STREAM_PLAYBACK);
			snd_soc_dai_set_sysclk(cpu_dai,
				Q6AFE_LPASS_CLK_ID_PRI_MI2S_IBIT,
				0, SNDRV_PCM_STREAM_PLAYBACK);
		}
		break;

	case SECONDARY_MI2S_RX:
	case SECONDARY_MI2S_TX:
		if (--(data->sec_mi2s_clk_count) == 0) {
			snd_soc_dai_set_sysclk(cpu_dai,
				Q6AFE_LPASS_CLK_ID_SEC_MI2S_IBIT,
				0, SNDRV_PCM_STREAM_CAPTURE);
		}
		break;

	case QUATERNARY_TDM_RX_0:
	case QUATERNARY_TDM_TX_0:
		if (--(data->quat_tdm_clk_count) == 0) {
			snd_soc_dai_set_sysclk(cpu_dai,
				Q6AFE_LPASS_CLK_ID_QUAD_TDM_IBIT,
				0, SNDRV_PCM_STREAM_PLAYBACK);
		}
		break;
	case DISPLAY_PORT_RX:
	case SLIMBUS_0_RX...SLIMBUS_6_TX:
	case QUATERNARY_MI2S_RX:
		break;

	default:
		pr_err("%s: invalid dai id 0x%x\n", __func__, cpu_dai->id);
		break;
	}

	data->sruntime[cpu_dai->id] = NULL;
	sdw_release_stream(sruntime);
}

static int sdm845_bahamut_mute_speaker_link(struct snd_soc_pcm_runtime *rtd)
{
	struct snd_soc_dai *codec_dai;
	int i, ret, first_error = 0;

	if (!rtd->dai_link->no_pcm || snd_soc_rtd_to_cpu(rtd, 0)->id != SLIMBUS_0_RX)
		return 0;

	for_each_rtd_codec_dais(rtd, i, codec_dai) {
		if (strcmp(codec_dai->driver->name, "SPKR"))
			continue;

		ret = snd_soc_dai_digital_mute(codec_dai, 1, SNDRV_PCM_STREAM_PLAYBACK);
		if (ret && !first_error)
			first_error = ret;
	}

	return first_error;
}

static int sdm845_snd_prepare(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct sdm845_snd_data *data = snd_soc_card_get_drvdata(rtd->card);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);
	struct sdw_stream_runtime *sruntime = data->sruntime[cpu_dai->id];
	int ret;

	if (!sruntime)
		return 0;

	if (data->stream_prepared[cpu_dai->id]) {
		/* Keep the amplifiers muted while recycling SoundWire ports. */
		if (of_device_is_compatible(rtd->card->dev->of_node, "sony,bahamut-sndcard")) {
			ret = sdm845_bahamut_mute_speaker_link(rtd);
			if (ret)
				return ret;
		}
		sdw_disable_stream(sruntime);
		sdw_deprepare_stream(sruntime);
		data->stream_prepared[cpu_dai->id] = false;
	}

	ret = sdw_prepare_stream(sruntime);
	if (ret)
		return ret;

	/**
	 * NOTE: there is a strict hw requirement about the ordering of port
	 * enables and actual WSA881x PA enable. PA enable should only happen
	 * after soundwire ports are enabled if not DC on the line is
	 * accumulated resulting in Click/Pop Noise
	 * PA enable/mute are handled as part of codec DAPM and digital mute.
	 */

	ret = sdw_enable_stream(sruntime);
	if (ret) {
		sdw_deprepare_stream(sruntime);
		return ret;
	}
	data->stream_prepared[cpu_dai->id] = true;

	return ret;
}

static int sdm845_snd_hw_free(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct sdm845_snd_data *data = snd_soc_card_get_drvdata(rtd->card);
	struct snd_soc_dai *cpu_dai = snd_soc_rtd_to_cpu(rtd, 0);
	struct sdw_stream_runtime *sruntime = data->sruntime[cpu_dai->id];

	if (sruntime && data->stream_prepared[cpu_dai->id]) {
		sdw_disable_stream(sruntime);
		sdw_deprepare_stream(sruntime);
		data->stream_prepared[cpu_dai->id] = false;
	}

	return 0;
}

static bool sdm845_bahamut_dp_be_should_prepare(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct sdm845_snd_data *data = snd_soc_card_get_drvdata(rtd->card);
	bool available;

	if (snd_soc_rtd_to_cpu(rtd, 0)->id != DISPLAY_PORT_RX ||
	    !of_device_is_compatible(rtd->card->dev->of_node, "sony,bahamut-sndcard"))
		return true;

	/*
	 * ALSA clients probe the PCM with no display attached. Leave the
	 * link clocks and DSP port alone while the DP audio jack is absent.
	 */
	available = READ_ONCE(data->dp_jack.status) & SND_JACK_AVOUT;
	WRITE_ONCE(data->dp_prepare_available, available);
	return available;
}

static const struct snd_soc_ops sdm845_be_ops = {
	.hw_params = sdm845_snd_hw_params,
	.hw_free = sdm845_snd_hw_free,
	.should_prepare = sdm845_bahamut_dp_be_should_prepare,
	.prepare = sdm845_snd_prepare,
	.startup = sdm845_snd_startup,
	.shutdown = sdm845_snd_shutdown,
};

static int sdm845_be_hw_params_fixup(struct snd_soc_pcm_runtime *rtd,
				struct snd_pcm_hw_params *params)
{
	struct snd_interval *rate = hw_param_interval(params,
					SNDRV_PCM_HW_PARAM_RATE);
	struct snd_interval *channels = hw_param_interval(params,
					SNDRV_PCM_HW_PARAM_CHANNELS);
	struct snd_mask *fmt = hw_param_mask(params, SNDRV_PCM_HW_PARAM_FORMAT);

	rate->min = rate->max = DEFAULT_SAMPLE_RATE_48K;
	/* Keep the shared speaker bus stereo even when the mono handset opens first. */
	if (!of_machine_is_compatible("sony,bahamut-generic") ||
	    snd_soc_rtd_to_cpu(rtd, 0)->id == SLIMBUS_0_RX)
		channels->min = channels->max = 2;
	snd_mask_set_format(fmt, SNDRV_PCM_FORMAT_S16_LE);

	return 0;
}

static int sdm845_usb_c_hph_event(struct snd_soc_dapm_widget *widget,
				   struct snd_kcontrol *control, int event)
{
	struct snd_soc_card *card = snd_soc_dapm_to_card(widget->dapm);
	struct sdm845_snd_data *data = snd_soc_card_get_drvdata(card);
	bool power = SND_SOC_DAPM_EVENT_ON(event);
	unsigned long levels = power ? GENMASK(1, 0) : 0;
	int ret;

	ret = gpiod_multi_set_value_cansleep(data->usb_c_hph_gpios, &levels);

	return ret;
}

static const struct snd_soc_dapm_widget sdm845_snd_widgets[] = {
	SND_SOC_DAPM_HP("USB-C Headphones", NULL),
	SND_SOC_DAPM_SUPPLY("USB-C Headphone Switch", SND_SOC_NOPM, 0, 0,
			    sdm845_usb_c_hph_event,
			    SND_SOC_DAPM_PRE_PMU | SND_SOC_DAPM_POST_PMD),
	SND_SOC_DAPM_HP("Headphone Jack", NULL),
	SND_SOC_DAPM_MIC("Headset Mic", NULL),
	SND_SOC_DAPM_SPK("Left Spk", NULL),
	SND_SOC_DAPM_SPK("Right Spk", NULL),
	SND_SOC_DAPM_MIC("Int Mic", NULL),
	SND_SOC_DAPM_MIC("Top Mic", NULL),
};

static const struct snd_kcontrol_new sdm845_snd_controls[] = {
	SOC_DAPM_PIN_SWITCH("Headphone Jack"),
	SOC_DAPM_PIN_SWITCH("Headset Mic"),
};

/* Both modem voice and media PCM use the speaker codecs downstream of the DSP. */
static int sdm845_bahamut_apply_gain(struct sdm845_snd_data *data, bool handset)
{
	struct snd_ctl_elem_value value = {};
	struct snd_kcontrol *left = data->speaker_rx[0], *right = data->speaker_rx[1];
	long old;
	int ret;

	ret = left->get(left, &value);
	if (ret < 0)
		return ret;
	old = value.value.integer.value[0];
	value.value.integer.value[0] = 0;

	if (handset)
		value.value.integer.value[0] =
			BAHAMUT_RX_ZERO_DB + BAHAMUT_EARPIECE_MIN_DB + data->earpiece_gain;
	else if (!data->speaker_muted)
		value.value.integer.value[0] = data->speaker_gain[0];

	ret = left->put(left, &value);
	if (ret < 0)
		return ret;

	value.value.integer.value[0] = data->speaker_muted ? 0 : data->speaker_gain[1];
	ret = right->put(right, &value);
	if (ret < 0) {
		value.value.integer.value[0] = old;
		left->put(left, &value);
		return ret;
	}

	data->earpiece_gain_active = handset;
	return 0;
}

static int sdm845_bahamut_earpiece_get(struct snd_kcontrol *control,
				     struct snd_ctl_elem_value *value)
{
	struct snd_soc_card *card = snd_kcontrol_chip(control);
	struct sdm845_snd_data *data = snd_soc_card_get_drvdata(card);

	mutex_lock(&data->voice_output_lock);
	value->value.integer.value[0] = data->earpiece_gain;
	mutex_unlock(&data->voice_output_lock);
	return 0;
}

static int sdm845_bahamut_earpiece_put(struct snd_kcontrol *control,
				     struct snd_ctl_elem_value *value)
{
	struct snd_soc_card *card = snd_kcontrol_chip(control);
	struct sdm845_snd_data *data = snd_soc_card_get_drvdata(card);
	long gain = value->value.integer.value[0];
	unsigned int old;
	int ret = 0;

	if (gain < 0 || gain > BAHAMUT_EARPIECE_LEVELS)
		return -EINVAL;

	mutex_lock(&data->voice_output_lock);
	old = data->earpiece_gain;
	if (gain != old) {
		data->earpiece_gain = gain;
		if (data->earpiece_gain_active)
			ret = sdm845_bahamut_apply_gain(data, true);
		if (ret < 0)
			data->earpiece_gain = old;
		else
			ret = 1;
	}
	mutex_unlock(&data->voice_output_lock);
	return ret;
}

static int sdm845_bahamut_speaker_get(struct snd_kcontrol *control,
				    struct snd_ctl_elem_value *value)
{
	struct snd_soc_card *card = snd_kcontrol_chip(control);
	struct sdm845_snd_data *data = snd_soc_card_get_drvdata(card);

	mutex_lock(&data->voice_output_lock);
	value->value.integer.value[0] = data->speaker_gain[0];
	value->value.integer.value[1] = data->speaker_gain[1];
	mutex_unlock(&data->voice_output_lock);
	return 0;
}

static int sdm845_bahamut_speaker_put(struct snd_kcontrol *control,
				    struct snd_ctl_elem_value *value)
{
	struct snd_soc_card *card = snd_kcontrol_chip(control);
	struct sdm845_snd_data *data = snd_soc_card_get_drvdata(card);
	long left = value->value.integer.value[0], right = value->value.integer.value[1];
	unsigned int old_left, old_right;
	int ret = 0;

	if (left < 0 || left > BAHAMUT_RX_ZERO_DB || right < 0 || right > BAHAMUT_RX_ZERO_DB)
		return -EINVAL;

	mutex_lock(&data->voice_output_lock);
	old_left = data->speaker_gain[0];
	old_right = data->speaker_gain[1];
	if (old_left != left || old_right != right) {
		data->speaker_gain[0] = left;
		data->speaker_gain[1] = right;
		ret = sdm845_bahamut_apply_gain(data, data->earpiece_gain_active);
		if (ret < 0) {
			data->speaker_gain[0] = old_left;
			data->speaker_gain[1] = old_right;
		} else {
			ret = 1;
		}
	}
	mutex_unlock(&data->voice_output_lock);
	return ret;
}

static int sdm845_bahamut_speaker_switch_get(struct snd_kcontrol *control,
					   struct snd_ctl_elem_value *value)
{
	struct snd_soc_card *card = snd_kcontrol_chip(control);
	struct sdm845_snd_data *data = snd_soc_card_get_drvdata(card);

	mutex_lock(&data->voice_output_lock);
	value->value.integer.value[0] = !data->speaker_muted;
	mutex_unlock(&data->voice_output_lock);
	return 0;
}

static int sdm845_bahamut_speaker_switch_put(struct snd_kcontrol *control,
					   struct snd_ctl_elem_value *value)
{
	struct snd_soc_card *card = snd_kcontrol_chip(control);
	struct sdm845_snd_data *data = snd_soc_card_get_drvdata(card);
	bool mute = !value->value.integer.value[0];
	int ret = 0;

	mutex_lock(&data->voice_output_lock);
	if (data->speaker_muted != mute) {
		data->speaker_muted = mute;
		ret = sdm845_bahamut_apply_gain(data, data->earpiece_gain_active);
		if (ret < 0)
			data->speaker_muted = !mute;
		else
			ret = 1;
	}
	mutex_unlock(&data->voice_output_lock);
	return ret;
}

static const DECLARE_TLV_DB_SCALE(bahamut_earpiece_tlv, BAHAMUT_EARPIECE_MIN_DB * 100,
				 100, 0);
static const DECLARE_TLV_DB_SCALE(bahamut_speaker_tlv, -8400, 100, 1);
static const struct snd_kcontrol_new sdm845_bahamut_gain_controls[] = {
	SOC_SINGLE_EXT_TLV("Earpiece Playback Volume", SND_SOC_NOPM, 0,
			   BAHAMUT_EARPIECE_LEVELS, 0, sdm845_bahamut_earpiece_get,
			   sdm845_bahamut_earpiece_put, bahamut_earpiece_tlv),
	SOC_DOUBLE_EXT_TLV("Speaker Playback Volume", SND_SOC_NOPM, 0, 8,
			   BAHAMUT_RX_ZERO_DB, 0, sdm845_bahamut_speaker_get,
			   sdm845_bahamut_speaker_put, bahamut_speaker_tlv),
	SOC_SINGLE_BOOL_EXT("Speaker Playback Switch", 0,
			    sdm845_bahamut_speaker_switch_get,
			    sdm845_bahamut_speaker_switch_put),
};

static int sdm845_bahamut_update_speakers(struct snd_soc_card *card)
{
	struct sdm845_snd_data *data = snd_soc_card_get_drvdata(card);
	struct snd_soc_dai *left = NULL, *right = NULL, *dai;
	struct snd_soc_pcm_runtime *rtd;
	bool handset = data->voice_playback ? !data->voice_speaker : data->earpiece_playback;
	int i, ret;

	for_each_card_rtds(card, rtd) {
		if (!rtd->dai_link->no_pcm || snd_soc_rtd_to_cpu(rtd, 0)->id != SLIMBUS_0_RX)
			continue;

		for_each_rtd_codec_dais(rtd, i, dai) {
			if (strcmp(dai->driver->name, "SPKR") || !dai->component->name_prefix)
				continue;

			if (!strcmp(dai->component->name_prefix, "SpkrLeft"))
				left = dai;
			else if (!strcmp(dai->component->name_prefix, "SpkrRight"))
				right = dai;
		}
	}

	if (!left || !right)
		return -ENODEV;

	/* Limit the earpiece before voice setup, including while the ringtone drains. */
	ret = wsa881x_limit_pa_gain(left, handset);
	if (ret < 0)
		return ret;

	ret = sdm845_bahamut_apply_gain(data, handset);
	if (ret < 0)
		return ret;

	/* Keep the shared WCD and SoundWire paths configured throughout the call. */
	return wsa881x_set_output_mute(right, handset && !data->media_playback);
}

enum bahamut_playback {
	BAHAMUT_MEDIA,
	BAHAMUT_EARPIECE,
	BAHAMUT_VOICE,
};

static int sdm845_bahamut_playback_state(struct snd_pcm_substream *substream,
					enum bahamut_playback playback, bool open)
{
	struct snd_soc_card *card = snd_soc_substream_to_rtd(substream)->card;
	struct sdm845_snd_data *data = snd_soc_card_get_drvdata(card);
	bool *stream = &data->media_playback;
	int ret;

	if (substream->stream != SNDRV_PCM_STREAM_PLAYBACK)
		return 0;

	if (playback == BAHAMUT_VOICE)
		stream = &data->voice_playback;
	else if (playback == BAHAMUT_EARPIECE)
		stream = &data->earpiece_playback;

	mutex_lock(&data->voice_output_lock);
	*stream = open;
	ret = sdm845_bahamut_update_speakers(card);
	if (ret < 0 && open) {
		*stream = false;
		sdm845_bahamut_update_speakers(card);
	}
	mutex_unlock(&data->voice_output_lock);

	return ret;
}

static int sdm845_bahamut_voice_startup(struct snd_pcm_substream *substream)
{
	return sdm845_bahamut_playback_state(substream, BAHAMUT_VOICE, true);
}

static void sdm845_bahamut_voice_shutdown(struct snd_pcm_substream *substream)
{
	sdm845_bahamut_playback_state(substream, BAHAMUT_VOICE, false);
}

static const struct snd_soc_ops sdm845_bahamut_voice_ops = {
	.startup = sdm845_bahamut_voice_startup,
	.shutdown = sdm845_bahamut_voice_shutdown,
};

static const char * const sdm845_bahamut_voice_outputs[] = { "Earpiece", "Speaker" };
static SOC_ENUM_SINGLE_EXT_DECL(sdm845_bahamut_voice_output_enum,
			       sdm845_bahamut_voice_outputs);

static int sdm845_bahamut_voice_output_get(struct snd_kcontrol *kcontrol,
					  struct snd_ctl_elem_value *value)
{
	struct snd_soc_card *card = snd_kcontrol_chip(kcontrol);
	struct sdm845_snd_data *data = snd_soc_card_get_drvdata(card);

	mutex_lock(&data->voice_output_lock);
	value->value.enumerated.item[0] = data->voice_speaker;
	mutex_unlock(&data->voice_output_lock);
	return 0;
}

static int sdm845_bahamut_voice_output_put(struct snd_kcontrol *kcontrol,
					  struct snd_ctl_elem_value *value)
{
	struct snd_soc_card *card = snd_kcontrol_chip(kcontrol);
	struct sdm845_snd_data *data = snd_soc_card_get_drvdata(card);
	unsigned int output = value->value.enumerated.item[0];
	int ret = 0;

	if (output >= ARRAY_SIZE(sdm845_bahamut_voice_outputs))
		return -EINVAL;

	mutex_lock(&data->voice_output_lock);
	if (output != data->voice_speaker) {
		data->voice_speaker = output;
		ret = sdm845_bahamut_update_speakers(card);
		if (ret < 0) {
			data->voice_speaker = !output;
			sdm845_bahamut_update_speakers(card);
		} else {
			ret = 1;
		}
	}
	mutex_unlock(&data->voice_output_lock);

	return ret;
}

static const struct snd_kcontrol_new sdm845_bahamut_voice_output =
	SOC_ENUM_EXT("Voice Call Output", sdm845_bahamut_voice_output_enum,
		     sdm845_bahamut_voice_output_get, sdm845_bahamut_voice_output_put);

static bool sdm845_bahamut_has_stereo_mic(struct snd_soc_card *card)
{
	struct device_node *link;

	link = of_get_child_by_name(card->dev->of_node, "stereo-capture-dai-link");
	if (!link)
		return false;
	of_node_put(link);
	return true;
}

static const struct snd_kcontrol_new sdm845_bahamut_top_mic =
	SOC_DAPM_PIN_SWITCH("Top Mic");

static int sdm845_bahamut_fe_startup(struct snd_pcm_substream *substream)
{
	struct snd_pcm_runtime *runtime = substream->runtime;
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	unsigned int channels = substream->stream == SNDRV_PCM_STREAM_PLAYBACK ? 2 : 1;
	int ret;

	if (substream->stream == SNDRV_PCM_STREAM_CAPTURE &&
	    rtd->dai_link->id == MSM_FRONTEND_DAI_MULTIMEDIA2 &&
	    sdm845_bahamut_has_stereo_mic(rtd->card))
		channels = 2;

	/* The Bahamut SLIMbus links use 48-kHz, 16-bit slots. */
	ret = snd_pcm_hw_constraint_mask64(runtime, SNDRV_PCM_HW_PARAM_FORMAT,
					   SNDRV_PCM_FMTBIT_S16_LE);
	if (ret)
		return ret;

	ret = snd_pcm_hw_constraint_single(runtime, SNDRV_PCM_HW_PARAM_RATE,
					   DEFAULT_SAMPLE_RATE_48K);
	if (ret < 0)
		return ret;

	ret = snd_pcm_hw_constraint_single(runtime, SNDRV_PCM_HW_PARAM_CHANNELS, channels);
	return ret < 0 ? ret : 0;
}

static int sdm845_bahamut_earpiece_startup(struct snd_pcm_substream *substream)
{
	struct snd_pcm_runtime *runtime = substream->runtime;
	int ret;

	ret = snd_pcm_hw_constraint_mask64(runtime, SNDRV_PCM_HW_PARAM_FORMAT,
					   SNDRV_PCM_FMTBIT_S16_LE);
	if (ret)
		return ret;
	ret = snd_pcm_hw_constraint_single(runtime, SNDRV_PCM_HW_PARAM_RATE,
					   DEFAULT_SAMPLE_RATE_48K);
	if (ret < 0)
		return ret;
	ret = snd_pcm_hw_constraint_single(runtime, SNDRV_PCM_HW_PARAM_CHANNELS, 1);
	if (ret < 0)
		return ret;

	return sdm845_bahamut_playback_state(substream, BAHAMUT_EARPIECE, true);
}

static void sdm845_bahamut_earpiece_shutdown(struct snd_pcm_substream *substream)
{
	sdm845_bahamut_playback_state(substream, BAHAMUT_EARPIECE, false);
}

static const struct snd_soc_ops sdm845_bahamut_earpiece_ops = {
	.startup = sdm845_bahamut_earpiece_startup,
	.shutdown = sdm845_bahamut_earpiece_shutdown,
};

static const struct snd_soc_ops sdm845_bahamut_fe_ops = {
	.startup = sdm845_bahamut_fe_startup,
};

static int sdm845_bahamut_media_startup(struct snd_pcm_substream *substream)
{
	int ret;

	ret = sdm845_bahamut_fe_startup(substream);
	if (ret < 0)
		return ret;

	return sdm845_bahamut_playback_state(substream, BAHAMUT_MEDIA, true);
}

static void sdm845_bahamut_media_shutdown(struct snd_pcm_substream *substream)
{
	sdm845_bahamut_playback_state(substream, BAHAMUT_MEDIA, false);
}

static const struct snd_soc_ops sdm845_bahamut_media_ops = {
	.startup = sdm845_bahamut_media_startup,
	.shutdown = sdm845_bahamut_media_shutdown,
};

static bool sdm845_bahamut_dp_fe_should_prepare(struct snd_pcm_substream *substream)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct sdm845_snd_data *data = snd_soc_card_get_drvdata(rtd->card);

	return READ_ONCE(data->dp_prepare_available);
}

static int sdm845_bahamut_dp_fe_trigger(struct snd_pcm_substream *substream, int cmd)
{
	struct snd_soc_pcm_runtime *rtd = snd_soc_substream_to_rtd(substream);
	struct sdm845_snd_data *data = snd_soc_card_get_drvdata(rtd->card);

	switch (cmd) {
	case SNDRV_PCM_TRIGGER_START:
	case SNDRV_PCM_TRIGGER_RESUME:
	case SNDRV_PCM_TRIGGER_PAUSE_RELEASE:
		if (!READ_ONCE(data->dp_prepare_available) ||
		    !(READ_ONCE(data->dp_jack.status) & SND_JACK_AVOUT))
			return -ENODEV;
		break;
	}

	return 0;
}

static const struct snd_soc_ops sdm845_bahamut_dp_fe_ops = {
	.startup = sdm845_bahamut_fe_startup,
	.should_prepare = sdm845_bahamut_dp_fe_should_prepare,
	.trigger = sdm845_bahamut_dp_fe_trigger,
};

static int sdm845_bahamut_sco_fe_startup(struct snd_pcm_substream *substream)
{
	struct snd_pcm_runtime *runtime = substream->runtime;
	int ret;

	ret = snd_pcm_hw_constraint_mask64(runtime, SNDRV_PCM_HW_PARAM_FORMAT,
					   SNDRV_PCM_FMTBIT_S16_LE);
	if (ret < 0)
		return ret;
	ret = snd_pcm_hw_constraint_single(runtime, SNDRV_PCM_HW_PARAM_CHANNELS, 1);
	if (ret < 0)
		return ret;
	return snd_pcm_hw_constraint_minmax(runtime, SNDRV_PCM_HW_PARAM_RATE, 8000, 16000);
}

static const struct snd_soc_ops sdm845_bahamut_sco_fe_ops = {
	.startup = sdm845_bahamut_sco_fe_startup,
};

static const struct snd_soc_ops sdm845_bahamut_sco_be_ops = {
	.hw_params = sdm845_slim_snd_hw_params,
};

static void sdm845_add_ops(struct snd_soc_card *card)
{
	struct snd_soc_dai_link *link;
	int i;

	for_each_card_prelinks(card, i, link) {
		if (of_device_is_compatible(link->cpus->of_node, "qcom,q6afe-rt-proxy")) {
			/* The host PCM owns the AFE transport and has no DPCM backend. */
			link->dynamic = 0;
			link->ignore_suspend = 0;
			continue;
		}

		if (link->no_pcm && (link->id == SLIMBUS_7_RX || link->id == SLIMBUS_7_TX)) {
			link->ops = &sdm845_bahamut_sco_be_ops;
		} else if (link->no_pcm == 1) {
			link->ops = &sdm845_be_ops;
			link->be_hw_params_fixup = sdm845_be_hw_params_fixup;
		} else if (of_device_is_compatible(card->dev->of_node, "sony,bahamut-sndcard")) {
			if (of_device_is_compatible(link->cpus->of_node, "qcom,q6voice-dais")) {
				if (link->id == VOICEMMODE1_HOST) {
					link->dynamic = 0;
					link->ignore_suspend = 0;
					continue;
				}
				if (link->id == VOICEMMODE1)
					link->ops = &sdm845_bahamut_voice_ops;
			} else if (link->id == MSM_FRONTEND_DAI_MULTIMEDIA1) {
				link->ops = &sdm845_bahamut_media_ops;
			} else if (link->id == MSM_FRONTEND_DAI_MULTIMEDIA8) {
				link->ops = &sdm845_bahamut_earpiece_ops;
			} else if (link->id == MSM_FRONTEND_DAI_MULTIMEDIA6 ||
				   link->id == MSM_FRONTEND_DAI_MULTIMEDIA7) {
				link->ops = &sdm845_bahamut_sco_fe_ops;
			} else {
				link->ops = &sdm845_bahamut_fe_ops;
			}
		}
		link->init = sdm845_dai_init;
	}
}

static int sdm845_bahamut_setup_stereo_mic(struct snd_soc_card *card)
{
	static const struct snd_soc_dapm_route capture = {
		"MM_UL2", NULL, "SLIMBUS_2_TX",
	};
	struct snd_soc_pcm_runtime *rtd;
	int ret;

	if (!sdm845_bahamut_has_stereo_mic(card))
		return 0;

	for_each_card_rtds(card, rtd) {
		if (!rtd->dai_link->no_pcm ||
		    snd_soc_rtd_to_cpu(rtd, 0)->id != SLIMBUS_2_TX)
			continue;

		ret = q6routing_set_fixed_route(rtd, MSM_FRONTEND_DAI_MULTIMEDIA2,
						SLIMBUS_2_TX, &capture);
		if (ret)
			return ret;
		return snd_soc_add_card_controls(card, &sdm845_bahamut_top_mic, 1);
	}
	return -ENODEV;
}

static int sdm845_bahamut_setup_sco_routes(struct snd_soc_card *card)
{
	static const struct snd_soc_dapm_route playback = {
		"SLIMBUS_7_RX", NULL, "MM_DL6",
	};
	static const struct snd_soc_dapm_route capture = {
		"MM_UL7", NULL, "SLIMBUS_7_TX",
	};
	struct snd_soc_pcm_runtime *rtd;
	int ret;

	for_each_card_rtds(card, rtd) {
		if (!rtd->dai_link->no_pcm)
			continue;

		switch (snd_soc_rtd_to_cpu(rtd, 0)->id) {
		case SLIMBUS_7_RX:
			ret = q6routing_set_fixed_route(rtd, MSM_FRONTEND_DAI_MULTIMEDIA6,
							SLIMBUS_7_RX, &playback);
			break;
		case SLIMBUS_7_TX:
			ret = q6routing_set_fixed_route(rtd, MSM_FRONTEND_DAI_MULTIMEDIA7,
							SLIMBUS_7_TX, &capture);
			break;
		default:
			continue;
		}

		if (ret)
			return ret;
	}

	return 0;
}

static int sdm845_bahamut_late_probe(struct snd_soc_card *card)
{
	static const struct snd_soc_dapm_route dp_route = {
		"DISPLAY_PORT_RX", NULL, "MM_DL5",
	};
	struct sdm845_snd_data *data = snd_soc_card_get_drvdata(card);
	struct snd_soc_pcm_runtime *rtd, *fe = NULL, *be = NULL;
	int ret;

	data->speaker_rx[0] = snd_soc_card_get_kcontrol(card, "RX7 Digital Volume");
	data->speaker_rx[1] = snd_soc_card_get_kcontrol(card, "RX8 Digital Volume");
	if (!data->speaker_rx[0] || !data->speaker_rx[1])
		return -ENODEV;

	data->earpiece_gain = BAHAMUT_EARPIECE_LEVELS;
	data->speaker_gain[0] = BAHAMUT_RX_ZERO_DB;
	data->speaker_gain[1] = BAHAMUT_RX_ZERO_DB;
	ret = snd_soc_add_card_controls(card, sdm845_bahamut_gain_controls,
					ARRAY_SIZE(sdm845_bahamut_gain_controls));
	if (ret)
		return ret;

	ret = snd_soc_add_card_controls(card, &sdm845_bahamut_voice_output, 1);
	if (ret)
		return ret;

	ret = sdm845_bahamut_setup_sco_routes(card);
	if (ret)
		return ret;

	ret = sdm845_bahamut_setup_stereo_mic(card);
	if (ret)
		return ret;

	for_each_card_rtds(card, rtd) {
		if (rtd->dai_link->no_pcm) {
			if (snd_soc_rtd_to_cpu(rtd, 0)->id == DISPLAY_PORT_RX)
				be = rtd;
		} else if (rtd->dai_link->ops == &sdm845_bahamut_earpiece_ops) {
			ret = q6asm_dai_set_mono_left(snd_soc_rtd_to_cpu(rtd, 0));
			if (ret)
				return ret;
		} else if (rtd->dai_link->id == MSM_FRONTEND_DAI_MULTIMEDIA5) {
			fe = rtd;
		}
	}

	if (!be)
		return 0;
	if (!fe)
		return -EINVAL;

	fe->dai_link->ops = &sdm845_bahamut_dp_fe_ops;
	return q6routing_set_fixed_route(be, MSM_FRONTEND_DAI_MULTIMEDIA5,
					    DISPLAY_PORT_RX, &dp_route);
}

static int sdm845_snd_platform_probe(struct platform_device *pdev)
{
	struct snd_soc_card *card;
	struct sdm845_snd_data *data;
	struct device *dev = &pdev->dev;
	int ret;

	card = devm_kzalloc(dev, sizeof(*card), GFP_KERNEL);
	if (!card)
		return -ENOMEM;

	/* Allocate the private data */
	data = devm_kzalloc(dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;

	card->driver_name = DRIVER_NAME;
	card->dapm_widgets = sdm845_snd_widgets;
	card->num_dapm_widgets = ARRAY_SIZE(sdm845_snd_widgets);
	card->controls = sdm845_snd_controls;
	card->num_controls = ARRAY_SIZE(sdm845_snd_controls);
	card->dev = dev;
	card->owner = THIS_MODULE;
	dev_set_drvdata(dev, card);
	ret = qcom_snd_parse_of(card);
	if (ret)
		return ret;

	mutex_init(&data->voice_output_lock);
	snd_soc_card_set_drvdata(card, data);
	if (of_device_is_compatible(dev->of_node, "sony,bahamut-sndcard"))
		card->late_probe = sdm845_bahamut_late_probe;

	if (of_device_is_compatible(dev->of_node, "sony,bahamut-sndcard") &&
	    of_property_present(dev->of_node, "extcon")) {
		data->usb_c_hph_gpios = devm_gpiod_get_array(dev, "headphone-enable",
							   GPIOD_OUT_LOW);
		if (IS_ERR(data->usb_c_hph_gpios))
			return dev_err_probe(dev, PTR_ERR(data->usb_c_hph_gpios),
					     "Could not get headphone switch GPIOs\n");
		if (data->usb_c_hph_gpios->ndescs != 2)
			return -EINVAL;

	}

	sdm845_add_ops(card);
	return devm_snd_soc_register_card(dev, card);
}

static const struct of_device_id sdm845_snd_device_id[]  = {
	{ .compatible = "qcom,sdm845-sndcard" },
	/* Do not grow the list for compatible devices */
	{ .compatible = "qcom,db845c-sndcard" },
	{ .compatible = "lenovo,yoga-c630-sndcard" },
	{},
};
MODULE_DEVICE_TABLE(of, sdm845_snd_device_id);

static void sdm845_bahamut_mute_speakers(struct snd_soc_card *card)
{
	struct sdm845_snd_data *data = snd_soc_card_get_drvdata(card);
	struct snd_soc_pcm_runtime *rtd;
	int ret;

	if (!data->stream_prepared[SLIMBUS_0_RX])
		return;

	/* Mute both WSA amplifiers before the active SoundWire link is stopped. */
	for_each_card_rtds(card, rtd) {
		ret = sdm845_bahamut_mute_speaker_link(rtd);
		if (ret)
			dev_warn(card->dev, "Speaker suspend mute failed: %d\n", ret);
	}
}

static int sdm845_bahamut_suspend(struct device *dev)
{
	if (!of_device_is_compatible(dev->of_node, "sony,bahamut-sndcard"))
		return 0;

	if (snd_soc_card_is_instantiated(dev_get_drvdata(dev)))
		sdm845_bahamut_mute_speakers(dev_get_drvdata(dev));
	return snd_soc_suspend(dev);
}

static int sdm845_bahamut_resume(struct device *dev)
{
	if (!of_device_is_compatible(dev->of_node, "sony,bahamut-sndcard"))
		return 0;

	return snd_soc_resume(dev);
}

static DEFINE_SIMPLE_DEV_PM_OPS(sdm845_snd_pm_ops, sdm845_bahamut_suspend,
				sdm845_bahamut_resume);

static struct platform_driver sdm845_snd_driver = {
	.probe = sdm845_snd_platform_probe,
	.driver = {
		.name = "msm-snd-sdm845",
		.of_match_table = sdm845_snd_device_id,
		.pm = pm_sleep_ptr(&sdm845_snd_pm_ops),
	},
};
module_platform_driver(sdm845_snd_driver);

MODULE_DESCRIPTION("sdm845 ASoC Machine Driver");
MODULE_LICENSE("GPL");
