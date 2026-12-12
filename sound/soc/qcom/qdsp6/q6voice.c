// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2012-2017, The Linux Foundation. All rights reserved.
// Copyright (c) 2020, Stephan Gerhold

#include <linux/device.h>
#include <linux/unaligned.h>
#include <linux/dma-mapping.h>
#include <linux/firmware.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/sizes.h>
#include <dt-bindings/sound/qcom,q6afe.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include "q6afe.h"
#include "q6core.h"
#include "q6cvp.h"
#include "q6cvs.h"
#include "q6mvm.h"
#include "q6voice-common.h"

#define VSS_IVOCPROC_TOPOLOGY_ID_NONE			0x00010F70
#define VSS_IVOCPROC_TOPOLOGY_ID_TX_SM_ECNS		0x00010F71
#define VSS_IVOCPROC_TOPOLOGY_ID_RX_DEFAULT		0x00010F77

struct q6voice_path_runtime {
	struct q6voice_session *sessions[Q6VOICE_SERVICE_COUNT];
	unsigned int started;
	bool host_proxy;
	struct q6voice_calibration *calibration;
};

struct q6voice_path {
	struct q6voice *v;

	enum q6voice_path_type type;
	int tx_port, rx_port;
	u32 tx_topo, rx_topo;
	unsigned int volume;
	bool tx_muted;
	bool calibration_quarantined;
	/* Serialize access to voice path session */
	struct mutex lock;
	struct q6voice_path_runtime *runtime;
};

struct q6voice {
	struct device *dev;
	bool cvd_v2_3;
	bool speaker_calibration;
	struct q6voice_path paths[Q6VOICE_PATH_COUNT];
};

#define Q6VOICE_CAL_PAGE		4096
#define Q6VOICE_CAL_MAX_TABLE		SZ_128K
#define Q6VOICE_CAL_PREFIX		"qcom/sm8150/sony/bahamut/voice-speaker-"

struct q6voice_memory_table {
	u32 next[3];
	u32 addr_lsw;
	u32 addr_msw;
	u32 size;
} __packed;

struct q6voice_calibration {
	struct device *dev;
	void *area;
	dma_addr_t dma;
	size_t size;
	u32 handle;
	unsigned int registered;
};

static struct device *q6voice_dma_device(struct device *dev, u32 *sid)
{
	struct device_node *mvm, *apr, *asm_service, *dais;
	struct of_phandle_args iommu;
	struct platform_device *pdev = NULL;

	mvm = of_get_parent(dev->of_node);
	apr = of_get_parent(mvm);
	of_node_put(mvm);
	asm_service = of_get_compatible_child(apr, "qcom,q6asm");
	of_node_put(apr);
	dais = of_get_compatible_child(asm_service, "qcom,q6asm-dais");
	of_node_put(asm_service);
	if (!dais)
		return NULL;

	if (!of_parse_phandle_with_args(dais, "iommus", "#iommu-cells", 0, &iommu)) {
		if (iommu.args_count) {
			/* The DSP address uses the same stream index as Q6ASM PCM. */
			*sid = iommu.args[0] & GENMASK(3, 0);
			pdev = of_find_device_by_node(dais);
		}
		of_node_put(iommu.np);
	}
	of_node_put(dais);
	return pdev ? &pdev->dev : NULL;
}

static void q6voice_calibration_release(struct q6voice_path *p, bool uncertain)
{
	struct q6voice_path_runtime *runtime = p->runtime;
	struct q6voice_calibration *cal = runtime->calibration;
	struct q6voice_session *mvm = runtime->sessions[Q6VOICE_SERVICE_MVM];
	struct q6voice_session *cvp = runtime->sessions[Q6VOICE_SERVICE_CVP];
	int ret;

	if (!cal)
		return;
	runtime->calibration = NULL;

	if (cal->registered & BIT(1))
		q6cvp_deregister_calibration(cvp, true);
	if (cal->registered & BIT(0))
		q6cvp_deregister_calibration(cvp, false);
	if (cal->handle) {
		ret = q6mvm_unmap_memory(mvm, cal->handle);
		if (ret)
			uncertain = true;
	}

	if (uncertain) {
		/* The DSP could still reach these pages. Keep them pinned. */
		p->calibration_quarantined = true;
		dev_err(p->v->dev, "voice calibration mapping uncertain; DMA pages retained until reboot\n");
	} else {
		dma_free_coherent(cal->dev, cal->size, cal->area, cal->dma);
		put_device(cal->dev);
	}
	kfree(cal);
}

static bool q6voice_has_speaker_calibration(struct q6voice_path *p)
{
	return p->v->speaker_calibration && p->type == Q6VOICE_PATH_VOICEMMODE1 &&
		p->tx_port == SLIMBUS_0_TX && p->rx_port == SLIMBUS_0_RX &&
		!p->runtime->host_proxy && !p->calibration_quarantined;
}

static u32 q6voice_speaker_rx_topology(struct q6voice_path *p)
{
	const struct firmware *fw;
	u32 topology = p->rx_topo;
	int ret;

	if (!q6voice_has_speaker_calibration(p) || !p->v->cvd_v2_3 ||
	    p->rx_topo != VSS_IVOCPROC_TOPOLOGY_ID_RX_DEFAULT)
		return topology;

	ret = request_firmware_direct(&fw, Q6VOICE_CAL_PREFIX "rx-topology.bin", p->v->dev);
	if (ret)
		return topology;

	/* One AVCS v2 record with the Sony speakerphone RX topology. */
	if (fw->size >= 20 && get_unaligned_le32(fw->data) == 1 &&
	    get_unaligned_le32(fw->data + 4) == 2 &&
	    get_unaligned_le32(fw->data + 8) == 0x10010f8b &&
	    get_unaligned_le32(fw->data + 16) == (fw->size - 20) / 8 &&
	    IS_ALIGNED(fw->size - 20, 8)) {
		ret = q6core_register_inline_topology(fw->data, fw->size);
		if (!ret)
			topology = get_unaligned_le32(fw->data + 8);
	} else {
		ret = -EINVAL;
	}
	release_firmware(fw);
	if (ret)
		dev_warn(p->v->dev, "Sony RX topology registration failed: %d\n", ret);
	return topology;
}

static int q6voice_calibration_load(struct q6voice_path *p,
				    struct q6voice_session *mvm,
				    struct q6voice_session *cvp)
{
	static const char * const table_names[] = {
		Q6VOICE_CAL_PREFIX "static.bin", Q6VOICE_CAL_PREFIX "dynamic.bin",
	};
	static const char * const column_names[] = {
		Q6VOICE_CAL_PREFIX "static.col", Q6VOICE_CAL_PREFIX "dynamic.col",
	};
	const struct firmware *tables[2] = {}, *columns[2] = {};
	struct q6voice_memory_table *descriptor;
	struct q6voice_calibration *cal;
	struct device *dma_dev;
	size_t offsets[2];
	u64 addr;
	u32 sid;
	int i, ret;

	if (!q6voice_has_speaker_calibration(p))
		return -ENODATA;

	for (i = 0; i < ARRAY_SIZE(tables); i++) {
		ret = request_firmware_direct(&tables[i], table_names[i], p->v->dev);
		if (ret)
			goto out;
		ret = request_firmware_direct(&columns[i], column_names[i], p->v->dev);
		if (ret)
			goto out;
		if (tables[i]->size < 16 || tables[i]->size > Q6VOICE_CAL_MAX_TABLE ||
		    columns[i]->size != (i ? 100 : 88)) {
			ret = -EINVAL;
			goto out;
		}
	}

	dma_dev = q6voice_dma_device(p->v->dev, &sid);
	if (!dma_dev) {
		ret = -ENODEV;
		goto out;
	}

	cal = kzalloc(sizeof(*cal), GFP_KERNEL);
	if (!cal) {
		ret = -ENOMEM;
		put_device(dma_dev);
		goto out;
	}
	cal->dev = dma_dev;
	offsets[0] = Q6VOICE_CAL_PAGE;
	offsets[1] = offsets[0] + ALIGN(tables[0]->size, Q6VOICE_CAL_PAGE);
	cal->size = offsets[1] + ALIGN(tables[1]->size, Q6VOICE_CAL_PAGE);
	cal->area = dma_alloc_coherent(dma_dev, cal->size, &cal->dma, GFP_KERNEL);
	if (!cal->area) {
		ret = -ENOMEM;
		put_device(dma_dev);
		kfree(cal);
		goto out;
	}
	p->runtime->calibration = cal;

	if (upper_32_bits(cal->dma) || !IS_ALIGNED(cal->dma, Q6VOICE_CAL_PAGE) ||
	    cal->size > U32_MAX - lower_32_bits(cal->dma)) {
		ret = -ERANGE;
		goto release;
	}

	descriptor = cal->area;
	addr = cal->dma | ((u64)sid << 32);
	descriptor->addr_lsw = lower_32_bits(addr + offsets[0]);
	descriptor->addr_msw = upper_32_bits(addr + offsets[0]);
	descriptor->size = cal->size - offsets[0];

	for (i = 0; i < ARRAY_SIZE(tables); i++)
		memcpy(cal->area + offsets[i], tables[i]->data, tables[i]->size);
	dma_wmb();

	ret = q6mvm_map_memory(mvm, addr, sizeof(*descriptor), &cal->handle);
	if (ret) {
		dev_warn(p->v->dev, "voice calibration map failed: %d\n", ret);
		q6voice_calibration_release(p, ret == -ETIMEDOUT || ret == -EPROTO);
		goto out;
	}

	for (i = 0; i < ARRAY_SIZE(tables); i++) {
		ret = q6cvp_register_calibration(cvp, i, cal->handle,
						 addr + offsets[i], tables[i]->size,
						 columns[i]->data, columns[i]->size);
		if (ret)
			goto release;
		cal->registered |= BIT(i);
	}
	goto out;

release:
	q6voice_calibration_release(p, false);
out:
	for (i = 0; i < ARRAY_SIZE(tables); i++) {
		release_firmware(columns[i]);
		release_firmware(tables[i]);
	}
	return ret;
}

static inline struct q6voice_session *session_create(enum q6voice_path_type type,
						     int tx_port, int rx_port,
						     u32 tx_topo, u32 rx_topo)
{
	return q6cvp_session_create(type, tx_port, rx_port, tx_topo, rx_topo);
}

static struct q6voice_session *session_create_v3(enum q6voice_path_type type,
						 int tx_port, int rx_port,
						 u32 tx_topo, u32 rx_topo)
{
	struct q6voice_session *cvp;
	int ret;

	cvp = q6cvp_session_create_v3(type, tx_port, rx_port, tx_topo, rx_topo);
	if (IS_ERR(cvp))
		return cvp;

	ret = q6cvp_send_channel_info(cvp, false);
	if (!ret)
		ret = q6cvp_send_channel_info(cvp, true);
	if (!ret)
		ret = q6cvp_send_media_format(cvp, rx_port, false);
	if (!ret)
		ret = q6cvp_send_media_format(cvp, tx_port, true);
	if (!ret)
		ret = q6cvp_topology_commit(cvp);
	if (!ret)
		return cvp;

	dev_err(cvp->dev, "failed to configure vocproc media: %d\n", ret);
	q6voice_session_release(cvp);
	return ERR_PTR(ret);
}

static int q6voice_path_start(struct q6voice_path *p)
{
	struct device *dev = p->v->dev;
	struct q6voice_session *mvm, *cvs, *cvp;
	bool host_proxy = p->runtime->host_proxy;
	int tx = q6afe_get_port_id(host_proxy ? Q6AFE_RT_PROXY_TX : p->tx_port);
	int rx = q6afe_get_port_id(host_proxy ? Q6AFE_RT_PROXY_RX : p->rx_port);
	u32 tx_topology = host_proxy ? VSS_IVOCPROC_TOPOLOGY_ID_NONE : p->tx_topo;
	u32 default_rx = host_proxy ? VSS_IVOCPROC_TOPOLOGY_ID_NONE : p->rx_topo;
	int ret;

	dev_dbg(dev, "start path %d\n", p->type);

	mvm = p->runtime->sessions[Q6VOICE_SERVICE_MVM];
	if (!mvm) {
		mvm = q6mvm_session_create(p->type);
		if (IS_ERR(mvm))
			return PTR_ERR(mvm);
		p->runtime->sessions[Q6VOICE_SERVICE_MVM] = mvm;
	}

	cvs = p->runtime->sessions[Q6VOICE_SERVICE_CVS];
	if (!cvs) {
		cvs = q6cvs_session_create(p->type);
		if (IS_ERR(cvs))
			return PTR_ERR(cvs);
		p->runtime->sessions[Q6VOICE_SERVICE_CVS] = cvs;
	}

	cvp = p->runtime->sessions[Q6VOICE_SERVICE_CVP];
	if (!cvp) {
		if (p->v->cvd_v2_3) {
			u32 rx_topology = host_proxy ? default_rx : q6voice_speaker_rx_topology(p);

			cvp = session_create_v3(p->type, tx, rx, tx_topology, rx_topology);
			if (IS_ERR(cvp) && rx_topology != default_rx) {
				dev_warn(dev, "Sony RX session failed: %ld; retrying default RX\n",
					 PTR_ERR(cvp));
				cvp = session_create_v3(p->type, tx, rx, tx_topology, default_rx);
			}
		} else {
			cvp = session_create(p->type, tx, rx, tx_topology, default_rx);
		}
		if (IS_ERR(cvp))
			return PTR_ERR(cvp);
		p->runtime->sessions[Q6VOICE_SERVICE_CVP] = cvp;
	}

	ret = q6voice_calibration_load(p, mvm, cvp);
	if (ret && ret != -ENOENT && ret != -ENODATA)
		dev_warn(dev, "voice calibration unavailable: %d\n", ret);

	ret = q6cvp_enable(cvp, true);
	if (ret) {
		dev_err(dev, "failed to enable cvp: %d\n", ret);
		goto cvp_err;
	}

	ret = q6mvm_attach(mvm, cvp, true);
	if (ret) {
		dev_err(dev, "failed to attach cvp to mvm: %d\n", ret);
		goto attach_err;
	}

	if (p->tx_muted) {
		ret = q6cvs_set_tx_mute(cvs, true);
		if (ret)
			goto start_err;
	}

	ret = q6mvm_start(mvm, true);
	if (ret) {
		dev_err(dev, "failed to start voice: %d\n", ret);
		goto start_err;
	}

	if (p->runtime->calibration) {
		ret = q6cvp_set_rx_volume(cvp, Q6VOICE_SPEAKER_VOLUME_MAX - p->volume);
		if (ret)
			dev_warn(dev, "initial voice volume failed: %d\n", ret);
	}

	return 0;

start_err:
	q6mvm_start(mvm, false);
attach_err:
	q6mvm_attach(mvm, cvp, false);
cvp_err:
	q6cvp_enable(cvp, false);
	q6voice_calibration_release(p, false);
	return ret;
}

int q6voice_start(struct q6voice *v, enum q6voice_path_type path, bool capture,
		  bool host_proxy)
{
	struct q6voice_path *p = &v->paths[path];
	int ret = 0;

	mutex_lock(&p->lock);
	if (!p->runtime) {
		p->runtime = kzalloc(sizeof(*p), GFP_KERNEL);
		if (!p->runtime) {
			ret = -ENOMEM;
			goto out;
		}
		p->runtime->host_proxy = host_proxy;
	} else if (p->runtime->host_proxy != host_proxy) {
		ret = -EBUSY;
		goto out;
	}

	if (p->runtime->started & BIT(capture)) {
		ret = -EALREADY;
		goto out;
	}

	p->runtime->started |= BIT(capture);

	/* FIXME: For now we only start if both RX/TX are active */
	if (p->runtime->started != 3)
		goto out;

	ret = q6voice_path_start(p);
	if (ret) {
		p->runtime->started &= ~BIT(capture);
		dev_err(v->dev, "failed to start path %d: %d\n", path, ret);
		goto out;
	}

out:
	mutex_unlock(&p->lock);
	return ret;
}
EXPORT_SYMBOL_GPL(q6voice_start);

static void q6voice_path_stop(struct q6voice_path *p)
{
	struct device *dev = p->v->dev;
	struct q6voice_session *mvm = p->runtime->sessions[Q6VOICE_SERVICE_MVM];
	struct q6voice_session *cvp = p->runtime->sessions[Q6VOICE_SERVICE_CVP];
	int ret;

	dev_dbg(dev, "stop path %d\n", p->type);

	ret = q6mvm_start(mvm, false);
	if (ret)
		dev_err(dev, "failed to stop voice: %d\n", ret);

	ret = q6mvm_attach(mvm, cvp, false);
	if (ret)
		dev_err(dev, "failed to detach cvp from mvm: %d\n", ret);

	ret = q6cvp_enable(cvp, false);
	if (ret)
		dev_err(dev, "failed to disable cvp: %d\n", ret);
	q6voice_calibration_release(p, false);
}

static void q6voice_path_destroy(struct q6voice_path *p)
{
	struct q6voice_path_runtime *runtime = p->runtime;
	enum q6voice_service_type svc;

	for (svc = 0; svc < Q6VOICE_SERVICE_COUNT; ++svc) {
		if (runtime->sessions[svc])
			q6voice_session_release(runtime->sessions[svc]);
	}

	p->runtime = NULL;
	kfree(runtime);
}

int q6voice_stop(struct q6voice *v, enum q6voice_path_type path, bool capture,
		  bool host_proxy)
{
	struct q6voice_path *p = &v->paths[path];
	int ret = 0;

	mutex_lock(&p->lock);
	if (!p->runtime || p->runtime->host_proxy != host_proxy ||
	    !(p->runtime->started & BIT(capture)))
		goto out;

	if (p->runtime->started == 3)
		q6voice_path_stop(p);

	p->runtime->started &= ~BIT(capture);

	if (p->runtime->started == 0)
		q6voice_path_destroy(p);

out:
	mutex_unlock(&p->lock);
	return ret;
}
EXPORT_SYMBOL_GPL(q6voice_stop);

static void q6voice_free(void *data)
{
	struct q6voice *v = data;
	enum q6voice_path_type path;

	for (path = 0; path < Q6VOICE_PATH_COUNT; ++path) {
		struct q6voice_path *p = &v->paths[path];

		mutex_lock(&p->lock);
		if (p->runtime) {
			dev_warn(v->dev,
				 "q6voice_remove() called while path %d is active\n",
				 path);

			if (p->runtime->started == 3)
				q6voice_path_stop(p);
			q6voice_path_destroy(p);
		}
		mutex_unlock(&p->lock);
		mutex_destroy(&p->lock);
	}
}

struct q6voice *q6voice_create(struct device *dev, bool cvd_v2_3)
{
	struct q6voice *v;
	enum q6voice_path_type path;
	int ret;

	v = devm_kzalloc(dev, sizeof(*v), GFP_KERNEL);
	if (!v)
		return ERR_PTR(-ENOMEM);

	v->dev = dev;
	v->cvd_v2_3 = cvd_v2_3;

	for (path = 0; path < Q6VOICE_PATH_COUNT; ++path) {
		struct q6voice_path *p = &v->paths[path];

		p->v = v;
		p->type = path;
		p->volume = 4;
		p->tx_topo = VSS_IVOCPROC_TOPOLOGY_ID_TX_SM_ECNS;
		p->rx_topo = VSS_IVOCPROC_TOPOLOGY_ID_RX_DEFAULT;
		mutex_init(&p->lock);
	}

	ret = devm_add_action(dev, q6voice_free, v);
	if (ret)
		return ERR_PTR(ret);

	return v;
}
EXPORT_SYMBOL_GPL(q6voice_create);

int q6voice_get_port(struct q6voice *v, enum q6voice_path_type path,
		     bool capture)
{
	struct q6voice_path *p = &v->paths[path];

	if (capture)
		return p->tx_port;
	else
		return p->rx_port;
}
EXPORT_SYMBOL_GPL(q6voice_get_port);

void q6voice_set_port(struct q6voice *v, enum q6voice_path_type path,
		      bool capture, int index)
{
	struct q6voice_path *p = &v->paths[path];

	if (capture)
		p->tx_port = index;
	else
		p->rx_port = index;
}
EXPORT_SYMBOL_GPL(q6voice_set_port);

u32 q6voice_get_topology(struct q6voice *v, enum q6voice_path_type path,
			 bool capture)
{
	struct q6voice_path *p = &v->paths[path];

	if (capture)
		return p->tx_topo;
	else
		return p->rx_topo;
}
EXPORT_SYMBOL_GPL(q6voice_get_topology);

void q6voice_set_topology(struct q6voice *v, enum q6voice_path_type path,
			  bool capture, u32 topo)
{
	struct q6voice_path *p = &v->paths[path];

	if (capture)
		p->tx_topo = topo;
	else
		p->rx_topo = topo;
}
EXPORT_SYMBOL_GPL(q6voice_set_topology);

void q6voice_enable_speaker_calibration(struct q6voice *v)
{
	v->speaker_calibration = true;
}
EXPORT_SYMBOL_GPL(q6voice_enable_speaker_calibration);

unsigned int q6voice_get_volume(struct q6voice *v)
{
	struct q6voice_path *p = &v->paths[Q6VOICE_PATH_VOICEMMODE1];

	return READ_ONCE(p->volume);
}
EXPORT_SYMBOL_GPL(q6voice_get_volume);

int q6voice_set_volume(struct q6voice *v, unsigned int value)
{
	struct q6voice_path *p = &v->paths[Q6VOICE_PATH_VOICEMMODE1];
	int ret = 0;

	if (value > Q6VOICE_SPEAKER_VOLUME_MAX)
		return -EINVAL;

	mutex_lock(&p->lock);
	if (value == p->volume)
		goto out;
	if (p->runtime && p->runtime->started == 3) {
		if (!p->runtime->calibration) {
			ret = -ENODATA;
			goto out;
		}
		/* Sony ACDB index zero has the highest gain. ALSA uses the inverse. */
		ret = q6cvp_set_rx_volume(p->runtime->sessions[Q6VOICE_SERVICE_CVP],
					  Q6VOICE_SPEAKER_VOLUME_MAX - value);
		if (ret)
			goto out;
	}
	WRITE_ONCE(p->volume, value);
	ret = 1;
out:
	mutex_unlock(&p->lock);
	return ret;
}
EXPORT_SYMBOL_GPL(q6voice_set_volume);

bool q6voice_get_tx_mute(struct q6voice *v)
{
	return READ_ONCE(v->paths[Q6VOICE_PATH_VOICEMMODE1].tx_muted);
}
EXPORT_SYMBOL_GPL(q6voice_get_tx_mute);

int q6voice_set_tx_mute(struct q6voice *v, bool mute)
{
	struct q6voice_path *p = &v->paths[Q6VOICE_PATH_VOICEMMODE1];
	int ret = 0;

	mutex_lock(&p->lock);
	if (p->tx_muted == mute)
		goto out;

	if (p->runtime && p->runtime->started == 3) {
		ret = q6cvs_set_tx_mute(p->runtime->sessions[Q6VOICE_SERVICE_CVS], mute);
		if (ret)
			goto out;
	}
	WRITE_ONCE(p->tx_muted, mute);
	ret = 1;
out:
	mutex_unlock(&p->lock);
	return ret;
}
EXPORT_SYMBOL_GPL(q6voice_set_tx_mute);

MODULE_AUTHOR("Stephan Gerhold <stephan@gerhold.net>");
MODULE_DESCRIPTION("Q6Voice driver");
MODULE_LICENSE("GPL v2");
