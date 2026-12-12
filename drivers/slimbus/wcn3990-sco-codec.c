// SPDX-License-Identifier: GPL-2.0-only
#include <linux/bitops.h>
#include <linux/device.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/pm_runtime.h>
#include <linux/slimbus.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>

#define WCN_SCO_RX_PORT		16
#define WCN_SCO_TX_PORT		0
#define WCN_SCO_RX_CHANNEL	157
#define WCN_SCO_TX_CHANNEL	161
#define WCN_RX_PORT_ENABLE	0x840
#define WCN_TX_PORT_ENABLE	0x850
#define WCN_RX_MULTICHANNEL	0x980
#define WCN_TX_MULTICHANNEL	0x900
#define WCN_TX_FIFO_RECOVERY	0x9f0
#define WCN_PORT_ENABLE		BIT(0)
#define WCN_RX_WATERMARK	(11 << 1)
#define WCN_TX_WATERMARK	BIT(1)
#define WCN_FIFO_RECOVERY	(BIT(0) | BIT(1))

struct wcn_sco {
	struct slim_device *pgd;
	struct slim_device *ifd[2];
	struct slim_stream_runtime *stream[2];
	bool enabled[2];
};

static int wcn_sco_startup(struct snd_pcm_substream *substream,
			  struct snd_soc_dai *dai)
{
	struct wcn_sco *wcn = snd_soc_component_get_drvdata(dai->component);
	struct device *controller = wcn->pgd->dev.parent;
	int dir = substream->stream;
	struct device_node *node;
	int ret;

	ret = pm_runtime_resume_and_get(controller);
	if (ret < 0)
		return ret;

	node = of_parse_phandle(dai->dev->of_node, "qcom,interface-device", 0);
	if (!node) {
		ret = -EINVAL;
		goto release_power;
	}
	wcn->ifd[dir] = of_slim_get_device(wcn->pgd->ctrl, node);
	of_node_put(node);
	if (!wcn->ifd[dir]) {
		ret = -ENODEV;
		goto release_power;
	}

	ret = slim_get_logical_addr(wcn->pgd);
	if (!ret)
		ret = slim_get_logical_addr(wcn->ifd[dir]);
	if (ret)
		goto release_ifd;

	/*
	 * ALSA clients may open an idle PCM to query its capabilities.
	 * The peripheral only needs to answer once hw_params programs it.
	 */
	wcn->stream[dir] = slim_stream_allocate(wcn->pgd, dai->name);
	if (!IS_ERR(wcn->stream[dir]))
		return 0;

	ret = PTR_ERR(wcn->stream[dir]);
	wcn->stream[dir] = NULL;

release_ifd:
	put_device(&wcn->ifd[dir]->dev);
	wcn->ifd[dir] = NULL;
release_power:
	pm_runtime_put_autosuspend(controller);
	return ret;
}

static int wcn_sco_get_channel_map(const struct snd_soc_dai *dai,
				   unsigned int *tx_num, unsigned int *tx_slot,
				   unsigned int *rx_num, unsigned int *rx_slot)
{
	if (dai->id == SNDRV_PCM_STREAM_PLAYBACK) {
		*rx_num = 1;
		*rx_slot = WCN_SCO_RX_CHANNEL;
		*tx_num = 0;
	} else {
		*tx_num = 1;
		*tx_slot = WCN_SCO_TX_CHANNEL;
		*rx_num = 0;
	}

	return 0;
}

static void wcn_sco_stop(struct wcn_sco *wcn, int dir)
{
	unsigned int port_reg = dir == SNDRV_PCM_STREAM_PLAYBACK ?
				WCN_RX_PORT_ENABLE : WCN_TX_PORT_ENABLE;
	int ret;

	if (!wcn->enabled[dir])
		return;

	ret = slim_stream_disable(wcn->stream[dir]);
	/*
	 * The capture port is disabled below. After NGD has committed channel
	 * removal, the WCN3990 does not need a separate port disconnect.
	 */
	if (dir != SNDRV_PCM_STREAM_CAPTURE || ret ||
	    slim_stream_unprepare_removed(wcn->stream[dir]))
		slim_stream_unprepare(wcn->stream[dir]);

	if (ret)
		dev_err(&wcn->pgd->dev, "SCO channel remove failed: %d\n", ret);
	ret = slim_writeb(wcn->ifd[dir], port_reg, 0);
	if (ret)
		dev_err(&wcn->pgd->dev, "SCO port disable failed: %d\n", ret);

	wcn->enabled[dir] = false;
}

static int wcn_sco_hw_params(struct snd_pcm_substream *substream,
			     struct snd_pcm_hw_params *params, struct snd_soc_dai *dai)
{
	struct wcn_sco *wcn = snd_soc_component_get_drvdata(dai->component);
	int dir = substream->stream;
	bool playback = dir == SNDRV_PCM_STREAM_PLAYBACK;
	unsigned int channel = playback ? WCN_SCO_RX_CHANNEL : WCN_SCO_TX_CHANNEL;
	unsigned int port_reg = playback ? WCN_RX_PORT_ENABLE : WCN_TX_PORT_ENABLE;
	struct slim_stream_config config = {
		.rate = params_rate(params),
		.bps = 16,
		.ch_count = 1,
		.chs = &channel,
		.port_mask = BIT(playback ? WCN_SCO_RX_PORT : WCN_SCO_TX_PORT),
		.direction = dir,
		.data_fmt = SLIM_CH_DATA_FMT_LPCM_AUDIO,
	};
	int ret;

	wcn_sco_stop(wcn, dir);
	ret = slim_writeb(wcn->ifd[dir], playback ? WCN_RX_MULTICHANNEL :
			 WCN_TX_MULTICHANNEL, BIT(0));
	if (!ret && !playback)
		ret = slim_writeb(wcn->ifd[dir], WCN_TX_FIFO_RECOVERY, WCN_FIFO_RECOVERY);
	if (!ret)
		ret = slim_writeb(wcn->ifd[dir], port_reg, WCN_PORT_ENABLE |
				  (playback ? WCN_RX_WATERMARK : WCN_TX_WATERMARK));
	if (ret)
		return ret;

	ret = slim_stream_prepare(wcn->stream[dir], &config);
	if (ret)
		goto disable_port;

	ret = slim_stream_enable(wcn->stream[dir]);
	if (ret) {
		slim_stream_unprepare(wcn->stream[dir]);
		goto disable_port;
	}

	wcn->enabled[dir] = true;
	return 0;

disable_port:
	slim_writeb(wcn->ifd[dir], port_reg, 0);
	return ret;
}

static int wcn_sco_hw_free(struct snd_pcm_substream *substream,
			  struct snd_soc_dai *dai)
{
	struct wcn_sco *wcn = snd_soc_component_get_drvdata(dai->component);

	wcn_sco_stop(wcn, substream->stream);
	return 0;
}

static void wcn_sco_shutdown(struct snd_pcm_substream *substream,
			     struct snd_soc_dai *dai)
{
	struct wcn_sco *wcn = snd_soc_component_get_drvdata(dai->component);
	int dir = substream->stream;

	if (!wcn->stream[dir])
		return;
	wcn_sco_stop(wcn, dir);
	slim_stream_free(wcn->stream[dir]);
	wcn->stream[dir] = NULL;
	put_device(&wcn->ifd[dir]->dev);
	wcn->ifd[dir] = NULL;
	pm_runtime_mark_last_busy(wcn->pgd->dev.parent);
	pm_runtime_put_autosuspend(wcn->pgd->dev.parent);
}

static const struct snd_soc_dai_ops wcn_sco_ops = {
	.startup = wcn_sco_startup,
	.get_channel_map = wcn_sco_get_channel_map,
	.hw_params = wcn_sco_hw_params,
	.hw_free = wcn_sco_hw_free,
	.shutdown = wcn_sco_shutdown,
};

static struct snd_soc_dai_driver wcn_sco_dais[] = {
	{
		.name = "wcn3990-sco-playback",
		.id = SNDRV_PCM_STREAM_PLAYBACK,
		.playback = {
			.stream_name = "WCN3990 SCO Playback",
			.channels_min = 1,
			.channels_max = 1,
			.rates = SNDRV_PCM_RATE_8000 | SNDRV_PCM_RATE_16000,
			.formats = SNDRV_PCM_FMTBIT_S16_LE,
		},
		.ops = &wcn_sco_ops,
	}, {
		.name = "wcn3990-sco-capture",
		.id = SNDRV_PCM_STREAM_CAPTURE,
		.capture = {
			.stream_name = "WCN3990 SCO Capture",
			.channels_min = 1,
			.channels_max = 1,
			.rates = SNDRV_PCM_RATE_8000 | SNDRV_PCM_RATE_16000,
			.formats = SNDRV_PCM_FMTBIT_S16_LE,
		},
		.ops = &wcn_sco_ops,
	},
};

static const struct snd_soc_dapm_widget wcn_sco_widgets[] = {
	SND_SOC_DAPM_OUTPUT("WCN3990 SCO Out"),
	SND_SOC_DAPM_INPUT("WCN3990 SCO In"),
};

static const struct snd_soc_dapm_route wcn_sco_routes[] = {
	{ "WCN3990 SCO Out", NULL, "WCN3990 SCO Playback" },
	{ "WCN3990 SCO Capture", NULL, "WCN3990 SCO In" },
};

static const struct snd_soc_component_driver wcn_sco_component = {
	.name = "wcn3990-sco-codec",
	.dapm_widgets = wcn_sco_widgets,
	.num_dapm_widgets = ARRAY_SIZE(wcn_sco_widgets),
	.dapm_routes = wcn_sco_routes,
	.num_dapm_routes = ARRAY_SIZE(wcn_sco_routes),
};

static int wcn_sco_probe(struct slim_device *pgd)
{
	struct device *dev = &pgd->dev;
	struct wcn_sco *wcn;

	wcn = devm_kzalloc(dev, sizeof(*wcn), GFP_KERNEL);
	if (!wcn)
		return -ENOMEM;

	wcn->pgd = pgd;
	slim_set_devicedata(pgd, wcn);
	return devm_snd_soc_register_component(dev, &wcn_sco_component,
					      wcn_sco_dais, ARRAY_SIZE(wcn_sco_dais));
}

static const struct of_device_id wcn_sco_matches[] = {
	{ .compatible = "qcom,wcn3990-slim-codec" },
	{}
};
MODULE_DEVICE_TABLE(of, wcn_sco_matches);

static const struct slim_device_id wcn_sco_ids[] = {
	{ .manf_id = 0x217, .prod_code = 0x220, .dev_index = 1, .instance = 0 },
	{}
};
MODULE_DEVICE_TABLE(slim, wcn_sco_ids);

static struct slim_driver wcn_sco_driver = {
	.id_table = wcn_sco_ids,
	.defer_laddr = true,
	.driver = {
		.name = "wcn3990-sco-codec",
		.of_match_table = wcn_sco_matches,
	},
	.probe = wcn_sco_probe,
};
module_slim_driver(wcn_sco_driver);

MODULE_DESCRIPTION("Qualcomm WCN3990 SLIMbus SCO codec");
MODULE_LICENSE("GPL");
