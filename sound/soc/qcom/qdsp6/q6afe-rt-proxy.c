// SPDX-License-Identifier: GPL-2.0-only
#include <linux/dma-mapping.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/sizes.h>
#include <linux/workqueue.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>

#include "q6afe.h"

#define PROXY_RATE		48000
#define PROXY_PERIOD_MS		20
#define PROXY_PERIOD_FRAMES	(PROXY_RATE * PROXY_PERIOD_MS / 1000)
#define PROXY_PERIOD_BYTES	(PROXY_PERIOD_FRAMES * sizeof(s16))
#define PROXY_MAX_PERIODS	8
#define PROXY_START_TIMEOUT	msecs_to_jiffies(1000)

struct q6afe_proxy_stream {
	struct snd_pcm_substream *substream;
	struct q6afe_port *port;
	struct delayed_work work;
	spinlock_t lock;
	void *area;
	dma_addr_t address;
	u32 handle;
	snd_pcm_uframes_t position;
	unsigned long deadline;
	unsigned long start_timeout;
	bool running;
	bool mapped;
	bool registered;
	bool started;
	bool failed;
};

struct q6afe_proxy_pcm {
	struct q6afe_proxy_stream stream[2];
};

static const struct snd_pcm_hardware q6afe_proxy_hardware = {
	.info = SNDRV_PCM_INFO_INTERLEAVED | SNDRV_PCM_INFO_BLOCK_TRANSFER,
	.formats = SNDRV_PCM_FMTBIT_S16_LE,
	.rates = SNDRV_PCM_RATE_48000,
	.rate_min = PROXY_RATE,
	.rate_max = PROXY_RATE,
	.channels_min = 1,
	.channels_max = 1,
	.buffer_bytes_max = PROXY_PERIOD_BYTES * PROXY_MAX_PERIODS,
	.period_bytes_min = PROXY_PERIOD_BYTES,
	.period_bytes_max = PROXY_PERIOD_BYTES,
	.periods_min = 2,
	.periods_max = PROXY_MAX_PERIODS,
};

static struct q6afe_proxy_stream *
q6afe_proxy_get_stream(struct snd_soc_component *component,
		       struct snd_pcm_substream *substream)
{
	struct q6afe_proxy_pcm *pcm = snd_soc_component_get_drvdata(component);

	return &pcm->stream[substream->stream];
}

static void q6afe_proxy_period(struct work_struct *work)
{
	struct q6afe_proxy_stream *stream =
		container_of(to_delayed_work(work), struct q6afe_proxy_stream, work);
	struct snd_pcm_substream *substream = stream->substream;
	struct snd_pcm_runtime *runtime = substream->runtime;
	bool playback = substream->stream == SNDRV_PCM_STREAM_PLAYBACK;
	snd_pcm_uframes_t position;
	unsigned long flags, delay = 0;
	void *samples;
	int ret;

	if (!READ_ONCE(stream->running))
		return;

	position = READ_ONCE(stream->position);
	samples = runtime->dma_area + frames_to_bytes(runtime, position);
	if (playback) {
		memcpy(stream->area, samples, PROXY_PERIOD_BYTES);
		dma_wmb();
	}

	ret = q6afe_rt_proxy_transfer(stream->port, stream->address, stream->handle);
	if (ret && !(ret == -EAGAIN && time_before(jiffies, stream->start_timeout))) {
		if (READ_ONCE(stream->running))
			snd_pcm_stop_xrun(substream);
		return;
	}

	if (ret == -EAGAIN) {
		delay = msecs_to_jiffies(PROXY_PERIOD_MS);
	} else {
		if (!READ_ONCE(stream->running))
			return;

		if (!playback) {
			dma_rmb();
			memcpy(samples, stream->area, PROXY_PERIOD_BYTES);
		}
		position += PROXY_PERIOD_FRAMES;
		if (position >= runtime->buffer_size)
			position -= runtime->buffer_size;
		WRITE_ONCE(stream->position, position);
		snd_pcm_period_elapsed(substream);
	}

	spin_lock_irqsave(&stream->lock, flags);
	if (stream->running) {
		if (!delay) {
			stream->deadline += msecs_to_jiffies(PROXY_PERIOD_MS);
			if (time_before(jiffies, stream->deadline))
				delay = stream->deadline - jiffies;
			else
				stream->deadline = jiffies;
		} else {
			stream->deadline = jiffies + delay;
		}
		queue_delayed_work(system_highpri_wq, &stream->work, delay);
	}
	spin_unlock_irqrestore(&stream->lock, flags);
}

static int q6afe_proxy_trigger(struct snd_soc_component *component,
			       struct snd_pcm_substream *substream, int cmd)
{
	struct q6afe_proxy_stream *stream = q6afe_proxy_get_stream(component, substream);
	unsigned long flags;

	switch (cmd) {
	case SNDRV_PCM_TRIGGER_START:
		spin_lock_irqsave(&stream->lock, flags);
		if (!stream->running) {
			stream->deadline = jiffies;
			stream->start_timeout = jiffies + PROXY_START_TIMEOUT;
			WRITE_ONCE(stream->running, true);
			queue_delayed_work(system_highpri_wq, &stream->work, 0);
		}
		spin_unlock_irqrestore(&stream->lock, flags);
		return 0;
	case SNDRV_PCM_TRIGGER_STOP:
	case SNDRV_PCM_TRIGGER_SUSPEND:
		spin_lock_irqsave(&stream->lock, flags);
		WRITE_ONCE(stream->running, false);
		spin_unlock_irqrestore(&stream->lock, flags);
		return 0;
	default:
		return -EINVAL;
	}
}

static int q6afe_proxy_sync_stop(struct snd_soc_component *component,
				 struct snd_pcm_substream *substream)
{
	struct q6afe_proxy_stream *stream = q6afe_proxy_get_stream(component, substream);

	cancel_delayed_work_sync(&stream->work);
	return 0;
}

static int q6afe_proxy_hw_free(struct snd_soc_component *component,
			       struct snd_pcm_substream *substream)
{
	struct q6afe_proxy_stream *stream = q6afe_proxy_get_stream(component, substream);
	int error = 0, ret;

	q6afe_proxy_trigger(component, substream, SNDRV_PCM_TRIGGER_STOP);
	q6afe_proxy_sync_stop(component, substream);

	if (stream->started) {
		ret = q6afe_port_stop(stream->port);
		if (!ret)
			stream->started = false;
		else
			error = ret;
	}
	if (stream->registered) {
		ret = q6afe_rt_proxy_unregister(stream->port);
		if (!ret)
			stream->registered = false;
		else if (!error)
			error = ret;
	}
	if (stream->mapped) {
		ret = q6afe_rt_proxy_unmap(stream->port, stream->handle);
		if (!ret)
			stream->mapped = false;
		else if (!error)
			error = ret;
	}
	if (error)
		dev_warn(component->dev, "could not release RT proxy stream %d: %d\n",
			 substream->stream, error);

	return error;
}

static int q6afe_proxy_prepare(struct snd_soc_component *component,
			       struct snd_pcm_substream *substream)
{
	struct q6afe_proxy_stream *stream = q6afe_proxy_get_stream(component, substream);
	int ret;

	ret = q6afe_proxy_hw_free(component, substream);
	if (ret)
		return ret;

	if (stream->failed || !stream->port)
		return -EIO;

	ret = q6afe_rt_proxy_configure(stream->port, PROXY_RATE, 1, PROXY_PERIOD_BYTES);
	if (ret)
		return ret;

	ret = q6afe_rt_proxy_map(stream->port, stream->address, SZ_4K, &stream->handle);
	if (ret) {
		/* The DSP may have mapped the region before a lost response. */
		if (ret == -ETIMEDOUT)
			stream->failed = true;
		return ret;
	}
	stream->mapped = true;

	ret = q6afe_rt_proxy_register(stream->port);
	if (ret)
		goto err_free;
	stream->registered = true;

	/* A timed-out start still requires a stop during teardown. */
	stream->started = true;
	ret = q6afe_port_start(stream->port);
	if (ret)
		goto err_free;

	stream->position = 0;
	return 0;

err_free:
	q6afe_proxy_hw_free(component, substream);
	return ret;
}

static int q6afe_proxy_open(struct snd_soc_component *component,
			    struct snd_pcm_substream *substream)
{
	struct q6afe_proxy_stream *stream = q6afe_proxy_get_stream(component, substream);
	int id, ret;

	if (stream->failed)
		return -EIO;

	snd_soc_set_runtime_hwparams(substream, &q6afe_proxy_hardware);
	ret = snd_pcm_hw_constraint_integer(substream->runtime, SNDRV_PCM_HW_PARAM_PERIODS);
	if (ret < 0)
		return ret;

	id = substream->stream == SNDRV_PCM_STREAM_PLAYBACK ?
		Q6AFE_RT_PROXY_TX : Q6AFE_RT_PROXY_RX;
	if (!stream->port) {
		stream->port = q6afe_port_get_from_id(component->dev, id);
		if (IS_ERR(stream->port)) {
			ret = PTR_ERR(stream->port);
			stream->port = NULL;
			return ret;
		}
	}
	stream->substream = substream;

	return 0;
}

static int q6afe_proxy_close(struct snd_soc_component *component,
			     struct snd_pcm_substream *substream)
{
	struct q6afe_proxy_stream *stream = q6afe_proxy_get_stream(component, substream);
	int ret;

	ret = q6afe_proxy_hw_free(component, substream);
	stream->substream = NULL;
	if (!ret && stream->port) {
		q6afe_port_put(stream->port);
		stream->port = NULL;
	}

	return ret;
}

static snd_pcm_uframes_t q6afe_proxy_pointer(struct snd_soc_component *component,
					     struct snd_pcm_substream *substream)
{
	struct q6afe_proxy_stream *stream = q6afe_proxy_get_stream(component, substream);

	return READ_ONCE(stream->position);
}

static int q6afe_proxy_pcm_construct(struct snd_soc_component *component,
				     struct snd_soc_pcm_runtime *rtd)
{
	return snd_pcm_set_fixed_buffer_all(rtd->pcm, SNDRV_DMA_TYPE_VMALLOC, NULL,
					    q6afe_proxy_hardware.buffer_bytes_max);
}

static const struct snd_soc_component_driver q6afe_proxy_component = {
	.name = "q6afe-rt-proxy",
	.open = q6afe_proxy_open,
	.close = q6afe_proxy_close,
	.hw_free = q6afe_proxy_hw_free,
	.prepare = q6afe_proxy_prepare,
	.trigger = q6afe_proxy_trigger,
	.sync_stop = q6afe_proxy_sync_stop,
	.pointer = q6afe_proxy_pointer,
	.pcm_construct = q6afe_proxy_pcm_construct,
};

static struct snd_soc_dai_driver q6afe_proxy_dai = {
	.name = "q6afe-rt-proxy",
	.playback = {
		.stream_name = "Voice Proxy Uplink",
		.channels_min = 1,
		.channels_max = 1,
		.rates = SNDRV_PCM_RATE_48000,
		.formats = SNDRV_PCM_FMTBIT_S16_LE,
	},
	.capture = {
		.stream_name = "Voice Proxy Downlink",
		.channels_min = 1,
		.channels_max = 1,
		.rates = SNDRV_PCM_RATE_48000,
		.formats = SNDRV_PCM_FMTBIT_S16_LE,
	},
};

static int q6afe_proxy_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct of_phandle_args iommu;
	struct q6afe_proxy_pcm *pcm;
	dma_addr_t address;
	void *area;
	int ret, i;
	u64 sid;

	ret = of_parse_phandle_with_args(dev->of_node, "iommus", "#iommu-cells", 0, &iommu);
	if (ret)
		return dev_err_probe(dev, ret, "missing RT proxy IOMMU stream\n");

	if (!iommu.args_count) {
		of_node_put(iommu.np);
		return -EINVAL;
	}

	sid = (u64)(iommu.args[0] & 0xf) << 32;
	of_node_put(iommu.np);

	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(32));
	if (ret)
		return dev_err_probe(dev, ret, "no 32-bit DMA for RT proxy\n");

	pcm = devm_kzalloc(dev, sizeof(*pcm), GFP_KERNEL);
	if (!pcm)
		return -ENOMEM;

	/*
	 * AFE rejects a mapping whose exclusive end wraps the low 32 bits.
	 * Allocate a trailing page that is never exposed to the DSP, so both
	 * stream buffers end strictly below the 4 GiB boundary.
	 */
	area = dmam_alloc_coherent(dev, (ARRAY_SIZE(pcm->stream) + 1) * SZ_4K,
				   &address, GFP_KERNEL);
	if (!area)
		return -ENOMEM;

	for (i = 0; i < ARRAY_SIZE(pcm->stream); i++) {
		struct q6afe_proxy_stream *stream = &pcm->stream[i];

		stream->area = area + i * SZ_4K;
		stream->address = (address + i * SZ_4K) | sid;
		spin_lock_init(&stream->lock);
		INIT_DELAYED_WORK(&stream->work, q6afe_proxy_period);
	}

	platform_set_drvdata(pdev, pcm);

	return devm_snd_soc_register_component(dev, &q6afe_proxy_component, &q6afe_proxy_dai, 1);
}

bool q6afe_rt_proxy_pcm_running(struct snd_soc_card *card)
{
	struct snd_soc_pcm_runtime *rtd;

	for_each_card_rtds(card, rtd) {
		struct snd_soc_component *component = snd_soc_rtd_to_cpu(rtd, 0)->component;
		struct q6afe_proxy_pcm *pcm;

		if (component->driver != &q6afe_proxy_component)
			continue;

		pcm = snd_soc_component_get_drvdata(component);
		return READ_ONCE(pcm->stream[SNDRV_PCM_STREAM_PLAYBACK].running) &&
		       READ_ONCE(pcm->stream[SNDRV_PCM_STREAM_CAPTURE].running);
	}

	return false;
}
EXPORT_SYMBOL_GPL(q6afe_rt_proxy_pcm_running);

static const struct of_device_id q6afe_proxy_of_match[] = {
	{ .compatible = "qcom,q6afe-rt-proxy" },
	{}
};
MODULE_DEVICE_TABLE(of, q6afe_proxy_of_match);

static struct platform_driver q6afe_proxy_driver = {
	.probe = q6afe_proxy_probe,
	.driver = {
		.name = "q6afe-rt-proxy",
		.of_match_table = q6afe_proxy_of_match,
		.suppress_bind_attrs = true,
	},
};
module_platform_driver(q6afe_proxy_driver);

MODULE_DESCRIPTION("Qualcomm AFE real-time proxy PCM");
MODULE_LICENSE("GPL");
