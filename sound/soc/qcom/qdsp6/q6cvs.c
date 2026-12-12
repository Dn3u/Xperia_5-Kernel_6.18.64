// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2012-2017, The Linux Foundation. All rights reserved.
// Copyright (c) 2020, Stephan Gerhold

#include <linux/module.h>
#include <linux/of.h>
#include <linux/soc/qcom/apr.h>
#include "q6cvs.h"
#include "q6voice-common.h"

#define VSS_ISTREAM_CMD_CREATE_PASSIVE_CONTROL_SESSION 0x00011140
#define VSS_IVOLUME_CMD_MUTE_V2 0x0001138B
#define VSS_IVOLUME_DIRECTION_TX 0

struct vss_istream_cmd_create_passive_control_session {
	struct apr_hdr hdr;
	char name[20];
} __packed;

struct q6voice_session *q6cvs_session_create(enum q6voice_path_type path)
{
	struct vss_istream_cmd_create_passive_control_session cmd = {};
	const char *name;

	if (path == Q6VOICE_PATH_VOLTE)
		name = "default volte voice";
	else
		name = q6voice_session_name(path);
	if (!name)
		return ERR_PTR(-EINVAL);

	cmd.hdr.pkt_size = sizeof(cmd);
	cmd.hdr.opcode = VSS_ISTREAM_CMD_CREATE_PASSIVE_CONTROL_SESSION;
	strscpy(cmd.name, name, sizeof(cmd.name));

	return q6voice_session_create(Q6VOICE_SERVICE_CVS, path, &cmd.hdr);
}
EXPORT_SYMBOL_GPL(q6cvs_session_create);

struct vss_ivolume_cmd_mute {
	struct apr_hdr hdr;
	u16 direction;
	u16 mute;
	u16 ramp_ms;
} __packed;

int q6cvs_set_tx_mute(struct q6voice_session *cvs, bool mute)
{
	struct vss_ivolume_cmd_mute cmd = {
		.hdr.pkt_size = sizeof(cmd),
		.hdr.opcode = VSS_IVOLUME_CMD_MUTE_V2,
		.direction = VSS_IVOLUME_DIRECTION_TX,
		.mute = mute,
		.ramp_ms = 20,
	};

	return q6voice_common_send_idempotent(cvs, &cmd.hdr);
}
EXPORT_SYMBOL_GPL(q6cvs_set_tx_mute);

static int q6cvs_probe(struct apr_device *adev)
{
	return q6voice_common_probe(adev, Q6VOICE_SERVICE_CVS);
}

static const struct of_device_id q6cvs_device_id[]  = {
	{ .compatible = "qcom,q6cvs" },
	{},
};
MODULE_DEVICE_TABLE(of, q6cvs_device_id);

static struct apr_driver qcom_q6cvs_driver = {
	.probe = q6cvs_probe,
	.remove = q6voice_common_remove,
	.callback = q6voice_common_callback,
	.driver = {
		.name = "qcom-q6cvs",
		.of_match_table = of_match_ptr(q6cvs_device_id),
	},
};

module_apr_driver(qcom_q6cvs_driver);

MODULE_AUTHOR("Stephan Gerhold <stephan@gerhold.net>");
MODULE_DESCRIPTION("Q6 Core Voice Stream");
MODULE_LICENSE("GPL v2");
