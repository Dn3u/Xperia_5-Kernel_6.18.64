// SPDX-License-Identifier: GPL-2.0

/* Copyright (c) 2013-2018, The Linux Foundation. All rights reserved.
 * Copyright (C) 2018-2024 Linaro Ltd.
 */

#include <linux/qrtr.h>
#include <linux/string.h>
#include <linux/types.h>
#include <linux/vmalloc.h>

#include "ipa.h"
#include "ipa_mem.h"
#include "ipa_modem.h"
#include "ipa_qmi_msg.h"
#include "ipa_qmi_filter.h"
#include "ipa_uc.h"

/**
 * DOC: AP/Modem QMI Handshake
 *
 * The AP and modem perform a "handshake" at initialization time to ensure
 * both sides know when everything is ready to begin operating.  The AP
 * driver (this code) uses two QMI handles (endpoints) for this; a client
 * using a service on the modem, and server to service modem requests (and
 * to supply an indication message from the AP).  Once the handshake is
 * complete, the AP and modem may begin IPA operation.  This occurs
 * only when the AP IPA driver, modem IPA driver, and IPA microcontroller
 * are ready.
 *
 * The QMI service on the modem expects to receive an INIT_DRIVER request from
 * the AP, which contains parameters used by the modem during initialization.
 * The AP sends this request as soon as it is knows the modem side service
 * is available.  The modem responds to this request, and if this response
 * contains a success result, the AP knows the modem IPA driver is ready.
 *
 * The modem is responsible for loading firmware on the IPA microcontroller.
 * This occurs only during the initial modem boot.  The modem sends a
 * separate DRIVER_INIT_COMPLETE request to the AP to report that the
 * microcontroller is ready.  The AP may assume the microcontroller is
 * ready and remain so (even if the modem reboots) once it has received
 * and responded to this request.
 *
 * There is one final exchange involved in the handshake.  It is required
 * on the initial modem boot, but optional (but in practice does occur) on
 * subsequent boots.  The modem expects to receive a final INIT_COMPLETE
 * indication message from the AP when it is about to begin its normal
 * operation.  The AP will only send this message after it has received
 * and responded to an INDICATION_REGISTER request from the modem.
 *
 * So in summary:
 * - Whenever the AP learns the modem has booted and its IPA QMI service
 *   is available, it sends an INIT_DRIVER request to the modem.  The
 *   modem supplies a success response when it is ready to operate.
 * - On the initial boot, the modem sets up the IPA microcontroller, and
 *   sends a DRIVER_INIT_COMPLETE request to the AP when this is done.
 * - When the modem is ready to receive an INIT_COMPLETE indication from
 *   the AP, it sends an INDICATION_REGISTER request to the AP.
 * - On the initial modem boot, everything is ready when:
 *	- AP has received a success response from its INIT_DRIVER request
 *	- AP has responded to a DRIVER_INIT_COMPLETE request
 *	- AP has responded to an INDICATION_REGISTER request from the modem
 *	- AP has sent an INIT_COMPLETE indication to the modem
 * - On subsequent modem boots, everything is ready when:
 *	- AP has received a success response from its INIT_DRIVER request
 *	- AP has responded to a DRIVER_INIT_COMPLETE request
 * - The INDICATION_REGISTER request and INIT_COMPLETE indication are
 *   optional for non-initial modem boots, and have no bearing on the
 *   determination of when things are "ready"
 */

#define IPA_HOST_SERVICE_SVC_ID		0x31
#define IPA_HOST_SVC_VERS		1
#define IPA_HOST_SERVICE_INS_ID		1

#define IPA_MODEM_SERVICE_SVC_ID	0x31
#define IPA_MODEM_SERVICE_INS_ID	2
#define IPA_MODEM_SVC_VERS		1

#define QMI_INIT_DRIVER_TIMEOUT		60000	/* A minute in milliseconds */

/* Send an INIT_COMPLETE indication message to the modem */
static void ipa_server_init_complete(struct ipa_qmi *ipa_qmi)
{
	struct ipa *ipa = container_of(ipa_qmi, struct ipa, qmi);
	struct qmi_handle *qmi = &ipa_qmi->server_handle;
	struct sockaddr_qrtr *sq = ipa->version == IPA_VERSION_4_1 ?
					&ipa_qmi->indication_sq : &ipa_qmi->modem_sq;
	struct ipa_init_complete_ind ind = { };
	int ret;

	ind.status.result = QMI_RESULT_SUCCESS_V01;
	ind.status.error = QMI_ERR_NONE_V01;

	ret = qmi_send_indication(qmi, sq, IPA_QMI_INIT_COMPLETE,
				   IPA_QMI_INIT_COMPLETE_IND_SZ,
				   ipa_init_complete_ind_ei, &ind);
	if (ret)
		dev_err(ipa->dev,
			"error %d sending init complete indication\n", ret);
	else {
		ipa_qmi->indication_sent = true;
		dev_info(ipa->dev, "x5-ipa-qmi: INIT_COMPLETE node=%u port=%u uc_ready=%d\n",
			 sq->sq_node, sq->sq_port, ipa_qmi->uc_ready);
	}
}

/* If requested (and not already sent) send the INIT_COMPLETE indication */
static void ipa_qmi_indication(struct ipa_qmi *ipa_qmi)
{
	if (!ipa_qmi->indication_requested)
		return;

	if (ipa_qmi->indication_sent)
		return;

	ipa_server_init_complete(ipa_qmi);
}

/* Determine whether everything is ready to start normal operation.
 * We know everything (else) is ready when we know the IPA driver on
 * the modem is ready, and the microcontroller is ready.
 *
 * When the modem boots (or reboots), the handshake sequence starts
 * with the AP sending the modem an INIT_DRIVER request.  Within
 * that request, the uc_loaded flag will be zero (false) for an
 * initial boot, non-zero (true) for a subsequent (SSR) boot.
 */
static void ipa_qmi_ready(struct ipa_qmi *ipa_qmi)
{
	struct ipa *ipa;
	int ret;

	ipa = container_of(ipa_qmi, struct ipa, qmi);

	if (!ipa_qmi->modem_ready)
		return;

	/*
	 * Kumano's IPA 4.1 firmware waits for the AP indication before
	 * completing its uC handshake. Data paths still require uC ready.
	 */
	if (ipa->version == IPA_VERSION_4_1 || ipa_qmi->uc_ready)
		ipa_qmi_indication(ipa_qmi);
	if (!ipa_qmi->uc_ready)
		return;

	/* The initial boot requires us to send the indication. */
	if (ipa_qmi->initial_boot) {
		if (!ipa_qmi->indication_sent)
			return;

		/* The initial modem boot completed successfully */
		ipa_qmi->initial_boot = false;
	}

	/* Leave AP WAN down on IPA 4.1 until the staged rules can be applied. */
	if (ipa->version == IPA_VERSION_4_1)
		return;

	/* We're ready.  Start up normal operation */
	ret = ipa_modem_start(ipa);
	if (ret)
		dev_err(ipa->dev, "error %d starting modem\n", ret);
}

/* All QMI clients from the modem node are gone (modem shut down or crashed). */
static void ipa_server_bye(struct qmi_handle *qmi, unsigned int node)
{
	struct ipa_qmi *ipa_qmi;

	ipa_qmi = container_of(qmi, struct ipa_qmi, server_handle);

	mutex_lock(&ipa_qmi->lock);
	if (ipa_qmi->indication_requested && node != ipa_qmi->indication_sq.sq_node) {
		mutex_unlock(&ipa_qmi->lock);
		return;
	}
	kvfree(ipa_qmi->ul_filters);
	ipa_qmi->ul_filters = NULL;
	/* The modem client and server go away at the same time */
	memset(&ipa_qmi->modem_sq, 0, sizeof(ipa_qmi->modem_sq));
	memset(&ipa_qmi->indication_sq, 0, sizeof(ipa_qmi->indication_sq));

	/* initial_boot doesn't change when modem reboots */
	/* uc_ready doesn't change when modem reboots */
	ipa_qmi->modem_ready = false;
	ipa_qmi->indication_requested = false;
	ipa_qmi->indication_sent = false;
	mutex_unlock(&ipa_qmi->lock);
}

static const struct qmi_ops ipa_server_ops = {
	.bye		= ipa_server_bye,
};

/* Callback function to handle an INDICATION_REGISTER request message from the
 * modem.  This informs the AP that the modem is now ready to receive the
 * INIT_COMPLETE indication message.
 */
static void ipa_server_indication_register(struct qmi_handle *qmi,
					   struct sockaddr_qrtr *sq,
					   struct qmi_txn *txn,
					   const void *decoded)
{
	struct ipa_indication_register_rsp rsp = { };
	struct ipa_qmi *ipa_qmi;
	struct ipa *ipa;
	int ret;

	ipa_qmi = container_of(qmi, struct ipa_qmi, server_handle);
	ipa = container_of(ipa_qmi, struct ipa, qmi);

	rsp.rsp.result = QMI_RESULT_SUCCESS_V01;
	rsp.rsp.error = QMI_ERR_NONE_V01;

	ret = qmi_send_response(qmi, sq, txn, IPA_QMI_INDICATION_REGISTER,
				IPA_QMI_INDICATION_REGISTER_RSP_SZ,
				ipa_indication_register_rsp_ei, &rsp);
	if (!ret) {
		mutex_lock(&ipa_qmi->lock);
		ipa_qmi->indication_sq = *sq;
		ipa_qmi->indication_requested = true;
		dev_info(ipa->dev, "x5-ipa-qmi: INDICATION_REGISTER node=%u port=%u\n",
			 sq->sq_node, sq->sq_port);
		ipa_qmi_ready(ipa_qmi);
		mutex_unlock(&ipa_qmi->lock);
	} else {
		dev_err(ipa->dev,
			"error %d sending register indication response\n", ret);
	}
}

/* Respond to a DRIVER_INIT_COMPLETE request message from the modem. */
static void ipa_server_driver_init_complete(struct qmi_handle *qmi,
					    struct sockaddr_qrtr *sq,
					    struct qmi_txn *txn,
					    const void *decoded)
{
	struct ipa_driver_init_complete_rsp rsp = { };
	struct ipa_qmi *ipa_qmi;
	struct ipa *ipa;
	int ret;

	ipa_qmi = container_of(qmi, struct ipa_qmi, server_handle);
	ipa = container_of(ipa_qmi, struct ipa, qmi);

	rsp.rsp.result = QMI_RESULT_SUCCESS_V01;
	rsp.rsp.error = QMI_ERR_NONE_V01;

	ret = qmi_send_response(qmi, sq, txn, IPA_QMI_DRIVER_INIT_COMPLETE,
				IPA_QMI_DRIVER_INIT_COMPLETE_RSP_SZ,
				ipa_driver_init_complete_rsp_ei, &rsp);
	if (!ret) {
		mutex_lock(&ipa_qmi->lock);
		ipa_qmi->uc_ready = true;
		ipa_uc_trace_snapshot(ipa, "driver-init-complete");
		dev_info(ipa->dev, "x5-ipa-qmi: DRIVER_INIT_COMPLETE node=%u port=%u\n",
			 sq->sq_node, sq->sq_port);
		ipa_qmi_ready(ipa_qmi);
		mutex_unlock(&ipa_qmi->lock);
	} else {
		dev_err(ipa->dev,
			"error %d sending init complete response\n", ret);
	}
}

#define IPA_QMI_INSTALL_FILTER_RULE	0x23
#define IPA_QMI_CONFIG			0x27
#define IPA_QMI_FILTER_REQ_SZ		33705

/* Both requests carry optional TLVs. Neither path consumes their contents. */
static const struct qmi_elem_info ipa_qmi_optional_req_ei[] = {
	{ .data_type = QMI_EOTI },
};

static void ipa_server_status_reply(struct qmi_handle *qmi,
				    struct sockaddr_qrtr *sq,
				    struct qmi_txn *txn, u16 msg_id,
				    u16 error)
{
	struct ipa_qmi *ipa_qmi = container_of(qmi, struct ipa_qmi,
					     server_handle);
	struct ipa *ipa = container_of(ipa_qmi, struct ipa, qmi);
	struct ipa_indication_register_rsp rsp = { };
	int ret;

	if (ipa->version != IPA_VERSION_4_1)
		return;

	mutex_lock(&ipa_qmi->lock);
	if (!ipa_qmi->indication_requested ||
	    sq->sq_node != ipa_qmi->indication_sq.sq_node ||
	    sq->sq_port != ipa_qmi->indication_sq.sq_port) {
		mutex_unlock(&ipa_qmi->lock);
		return;
	}

	rsp.rsp.result = error ? QMI_RESULT_FAILURE_V01 : QMI_RESULT_SUCCESS_V01;
	rsp.rsp.error = error;
	/* All three responses encode the same mandatory result TLV. */
	ret = qmi_send_response(qmi, sq, txn, msg_id,
				IPA_QMI_INDICATION_REGISTER_RSP_SZ,
				ipa_indication_register_rsp_ei, &rsp);
	mutex_unlock(&ipa_qmi->lock);

	dev_info(ipa->dev,
		 "x5-ipa-qmi-reply: msg=%#x txn=%u port=%u result=%u error=%u send=%d\n",
		 msg_id, txn->id, sq->sq_port, rsp.rsp.result, error, ret);
}

static void ipa_server_config(struct qmi_handle *qmi, struct sockaddr_qrtr *sq,
			      struct qmi_txn *txn, const void *decoded)
{
	/* The downstream CONFIG request only adjusts legacy MHI transport. */
	ipa_server_status_reply(qmi, sq, txn, IPA_QMI_CONFIG, QMI_ERR_NONE_V01);
}

static bool ipa_qmi_filter_indices_valid(const u32 *indices, u32 length,
					 u32 rules)
{
	u32 i;

	if (length > rules)
		return false;
	for (i = 0; i < length; i++)
		if (indices[i] >= rules)
			return false;

	return true;
}

/*
 * The original firmware can populate fields irrelevant to this stage with
 * sentinel values. For cache acceptance validate the list and equation
 * bounds. Validate usable packet and routing semantics before programming.
 */
static bool ipa_qmi_filter_equations_valid(u8 ihl_ranges, u8 offsets_32,
					   u8 ihl_offsets, u8 offsets_128)
{
	return ihl_ranges <= QMI_IPA_IPFLTR_NUM_IHL_RANGE_16_EQNS_V01 &&
	       offsets_32 <= QMI_IPA_IPFLTR_NUM_MEQ_32_EQNS_V01 &&
	       ihl_offsets <= QMI_IPA_IPFLTR_NUM_IHL_MEQ_32_EQNS_V01 &&
	       offsets_128 <= QMI_IPA_IPFLTR_NUM_MEQ_128_EQNS_V01;
}

static bool ipa_qmi_validate_filter_request(struct device *dev,
			const struct ipa_install_fltr_rule_req_msg_v01 *req)
{
	u32 count, i;

	if (req->filter_spec_ex_list_valid == req->filter_spec_ex2_list_valid)
		return false;

	count = req->filter_spec_ex_list_valid ?
		req->filter_spec_ex_list_len : req->filter_spec_ex2_list_len;
	if (count > IPA_MAX_UL_FILTERS ||
	    !ipa_qmi_filter_indices_valid(req->xlat_filter_indices_list,
					  req->xlat_filter_indices_list_len, count) ||
	    !ipa_qmi_filter_indices_valid(req->ul_firewall_indices_list,
					  req->ul_firewall_indices_list_len, count)) {
		dev_warn(dev, "x5-ipa-filter: invalid list lengths rules=%u XLAT=%u firewall=%u\n",
			 count, req->xlat_filter_indices_list_len,
			 req->ul_firewall_indices_list_len);
		return false;
	}

	for (i = 0; i < count; i++) {
		u8 ihl_ranges, offsets_32, ihl_offsets, offsets_128;
		u32 ip, action;

		if (req->filter_spec_ex_list_valid) {
			const struct ipa_filter_spec_ex_type_v01 *rule =
				&req->filter_spec_ex_list[i];
			const struct ipa_filter_rule_type_v01 *eq = &rule->filter_rule;

			ip = rule->ip_type;
			action = rule->filter_action;
			ihl_ranges = eq->num_ihl_offset_range_16;
			offsets_32 = eq->num_offset_meq_32;
			ihl_offsets = eq->num_ihl_offset_meq_32;
			offsets_128 = eq->num_offset_meq_128;
		} else {
			const struct ipa_filter_spec_ex2_type_v01 *rule =
				&req->filter_spec_ex2_list[i];
			const struct ipa_filter_rule_req2_type_v01 *eq = &rule->filter_rule;

			ip = rule->ip_type;
			action = rule->filter_action;
			ihl_ranges = eq->num_ihl_offset_range_16;
			offsets_32 = eq->num_offset_meq_32;
			ihl_offsets = eq->num_ihl_offset_meq_32;
			offsets_128 = eq->num_offset_meq_128;
		}

		dev_info(dev,
			 "x5-ipa-filter: rule=%u ip=%u action=%u equation-counts=%u/%u/%u/%u\n",
			 i, ip, action, ihl_ranges, offsets_32, ihl_offsets,
			 offsets_128);
		if (!ipa_qmi_filter_equations_valid(ihl_ranges, offsets_32,
						     ihl_offsets, offsets_128))
			return false;
	}

	return true;
}

static void ipa_server_install_filter_rule(struct qmi_handle *qmi,
					   struct sockaddr_qrtr *sq,
					   struct qmi_txn *txn,
					   const void *decoded)
{
	struct ipa_qmi *ipa_qmi = container_of(qmi, struct ipa_qmi, server_handle);
	struct ipa *ipa = container_of(ipa_qmi, struct ipa, qmi);
	const struct ipa_install_fltr_rule_req_msg_v01 *req = decoded;
	struct ipa_install_fltr_rule_req_msg_v01 *pending = NULL;
	struct ipa_install_fltr_rule_resp_msg_v01 rsp = {};
	unsigned int i;
	int ret;

	if (ipa->version != IPA_VERSION_4_1)
		return;

	mutex_lock(&ipa_qmi->lock);
	if (!ipa_qmi->indication_requested ||
	    sq->sq_node != ipa_qmi->indication_sq.sq_node ||
	    sq->sq_port != ipa_qmi->indication_sq.sq_port) {
		mutex_unlock(&ipa_qmi->lock);
		return;
	}

	if (!ipa_qmi_validate_filter_request(ipa->dev, req)) {
		rsp.resp.error = QMI_ERR_MALFORMED_MSG_V01;
	} else {
		pending = kvmemdup(req, sizeof(*req), GFP_KERNEL);
		if (!pending)
			rsp.resp.error = QMI_ERR_NO_MEMORY_V01;
	}
	if (rsp.resp.error) {
		rsp.resp.result = QMI_RESULT_FAILURE_V01;
	} else if (req->filter_spec_ex_list_valid) {
		rsp.rule_id_valid = 1;
		rsp.rule_id_len = req->filter_spec_ex_list_len;
		for (i = 0; i < rsp.rule_id_len; i++)
			rsp.rule_id[i] = req->filter_spec_ex_list[i].rule_id;
	}

	/* Success acknowledges receipt; installation has a separate message. */
	ret = qmi_send_response(qmi, sq, txn, IPA_QMI_INSTALL_FILTER_RULE,
				IPA_QMI_FILTER_RSP_SZ, ipa_qmi_filter_response_ei, &rsp);
	if (!ret && pending) {
		kvfree(ipa_qmi->ul_filters);
		ipa_qmi->ul_filters = pending;
		ipa_uc_trace_snapshot(ipa, "filter-cached");
		dev_info(ipa->dev, "x5-ipa-filter: cached EX=%u EX2=%u XLAT=%u firewall=%u ids=%u\n",
			 req->filter_spec_ex_list_len, req->filter_spec_ex2_list_len,
			 req->xlat_filter_indices_list_len,
			 req->ul_firewall_indices_list_len, rsp.rule_id_len);
	} else {
		kvfree(pending);
		dev_warn(ipa->dev, "x5-ipa-filter: uncached EX=%u EX2=%u result=%u error=%u send=%d\n",
			 req->filter_spec_ex_list_len, req->filter_spec_ex2_list_len,
			 rsp.resp.result, rsp.resp.error, ret);
	}
	mutex_unlock(&ipa_qmi->lock);
}

static const struct qmi_msg_handler ipa_server_msg_handlers[] = {
	{
		.type		= QMI_REQUEST,
		.msg_id		= IPA_QMI_INDICATION_REGISTER,
		.ei		= ipa_indication_register_req_ei,
		.decoded_size	= IPA_QMI_INDICATION_REGISTER_REQ_SZ,
		.fn		= ipa_server_indication_register,
	},
	{
		.type		= QMI_REQUEST,
		.msg_id		= IPA_QMI_DRIVER_INIT_COMPLETE,
		.ei		= ipa_driver_init_complete_req_ei,
		.decoded_size	= IPA_QMI_DRIVER_INIT_COMPLETE_REQ_SZ,
		.fn		= ipa_server_driver_init_complete,
	},
	{
		.type		= QMI_REQUEST,
		.msg_id		= IPA_QMI_CONFIG,
		.ei		= ipa_qmi_optional_req_ei,
		.decoded_size	= 1,
		.fn		= ipa_server_config,
	},
	{
		.type		= QMI_REQUEST,
		.msg_id		= IPA_QMI_INSTALL_FILTER_RULE,
		.ei		= ipa_qmi_filter_request_ei,
		.decoded_size	= sizeof(struct ipa_install_fltr_rule_req_msg_v01),
		.fn		= ipa_server_install_filter_rule,
	},
	{ },
};

/* Handle an INIT_DRIVER response message from the modem. */
static void ipa_client_init_driver(struct qmi_handle *qmi,
				   struct sockaddr_qrtr *sq,
				   struct qmi_txn *txn, const void *decoded)
{
	const struct ipa_init_modem_driver_rsp *rsp = decoded;

	txn->result = rsp->rsp.result == QMI_RESULT_SUCCESS_V01 ? 0 : -EIO;
	complete(&txn->completion);
}

/* The client handles one response message type sent by the modem. */
static const struct qmi_msg_handler ipa_client_msg_handlers[] = {
	{
		.type		= QMI_RESPONSE,
		.msg_id		= IPA_QMI_INIT_DRIVER,
		.ei		= ipa_init_modem_driver_rsp_ei,
		.decoded_size	= IPA_QMI_INIT_DRIVER_RSP_SZ,
		.fn		= ipa_client_init_driver,
	},
	{ },
};

/* Return a pointer to an init modem driver request structure, which contains
 * configuration parameters for the modem.  The modem may be started multiple
 * times, but generally these parameters don't change so we can reuse the
 * request structure once it's initialized.  The only exception is the
 * skip_uc_load field, which will be set only after the microcontroller has
 * reported it has completed its initialization.
 */
static const struct ipa_init_modem_driver_req *
init_modem_driver_req(struct ipa_qmi *ipa_qmi)
{
	struct ipa *ipa = container_of(ipa_qmi, struct ipa, qmi);
	u32 modem_route_count = ipa->modem_route_count;
	static struct ipa_init_modem_driver_req req;
	const struct ipa_mem *mem;

	/* The microcontroller is initialized on the first boot */
	/* Kumano omits this optional TLV before the uC has ever loaded. */
	req.skip_uc_load_valid = ipa->version != IPA_VERSION_4_1 || ipa->uc_loaded;
	req.skip_uc_load = ipa->uc_loaded ? 1 : 0;

	/* We only have to initialize most of it once */
	if (req.platform_type_valid)
		return &req;

	req.platform_type_valid = 1;
	req.platform_type = IPA_QMI_PLATFORM_TYPE_MSM_ANDROID;

	mem = ipa_mem_find(ipa, IPA_MEM_MODEM_HEADER);
	if (mem->size) {
		req.hdr_tbl_info_valid = 1;
		req.hdr_tbl_info.start = ipa->mem_offset + mem->offset;
		req.hdr_tbl_info.end = req.hdr_tbl_info.start + mem->size - 1;
	}

	mem = ipa_mem_find(ipa, IPA_MEM_V4_ROUTE);
	req.v4_route_tbl_info_valid = 1;
	req.v4_route_tbl_info.start = ipa->mem_offset + mem->offset;
	req.v4_route_tbl_info.end = modem_route_count - 1;

	mem = ipa_mem_find(ipa, IPA_MEM_V6_ROUTE);
	req.v6_route_tbl_info_valid = 1;
	req.v6_route_tbl_info.start = ipa->mem_offset + mem->offset;
	req.v6_route_tbl_info.end = modem_route_count - 1;

	mem = ipa_mem_find(ipa, IPA_MEM_V4_FILTER);
	req.v4_filter_tbl_start_valid = 1;
	req.v4_filter_tbl_start = ipa->mem_offset + mem->offset;

	mem = ipa_mem_find(ipa, IPA_MEM_V6_FILTER);
	req.v6_filter_tbl_start_valid = 1;
	req.v6_filter_tbl_start = ipa->mem_offset + mem->offset;

	mem = ipa_mem_find(ipa, IPA_MEM_MODEM);
	if (mem->size) {
		req.modem_mem_info_valid = 1;
		req.modem_mem_info.start = ipa->mem_offset + mem->offset;
		req.modem_mem_info.size = mem->size;
	}

	req.ctrl_comm_dest_end_pt_valid = 1;
	req.ctrl_comm_dest_end_pt =
		ipa->name_map[IPA_ENDPOINT_AP_MODEM_RX]->endpoint_id;

	/* skip_uc_load_valid and skip_uc_load are set above */

	mem = ipa_mem_find(ipa, IPA_MEM_MODEM_PROC_CTX);
	if (mem->size) {
		req.hdr_proc_ctx_tbl_info_valid = 1;
		req.hdr_proc_ctx_tbl_info.start =
			ipa->mem_offset + mem->offset;
		req.hdr_proc_ctx_tbl_info.end =
			req.hdr_proc_ctx_tbl_info.start + mem->size - 1;
	}

	/* Nothing to report for the compression table (zip_tbl_info) */

	mem = ipa_mem_find(ipa, IPA_MEM_V4_ROUTE_HASHED);
	if (mem->size) {
		req.v4_hash_route_tbl_info_valid = 1;
		req.v4_hash_route_tbl_info.start =
				ipa->mem_offset + mem->offset;
		req.v4_hash_route_tbl_info.end = modem_route_count - 1;
	}

	mem = ipa_mem_find(ipa, IPA_MEM_V6_ROUTE_HASHED);
	if (mem->size) {
		req.v6_hash_route_tbl_info_valid = 1;
		req.v6_hash_route_tbl_info.start =
			ipa->mem_offset + mem->offset;
		req.v6_hash_route_tbl_info.end = modem_route_count - 1;
	}

	mem = ipa_mem_find(ipa, IPA_MEM_V4_FILTER_HASHED);
	if (mem->size) {
		req.v4_hash_filter_tbl_start_valid = 1;
		req.v4_hash_filter_tbl_start = ipa->mem_offset + mem->offset;
	}

	mem = ipa_mem_find(ipa, IPA_MEM_V6_FILTER_HASHED);
	if (mem->size) {
		req.v6_hash_filter_tbl_start_valid = 1;
		req.v6_hash_filter_tbl_start = ipa->mem_offset + mem->offset;
	}

	/* The stats fields are only valid for IPA v4.0+ */
	if (ipa->version >= IPA_VERSION_4_0) {
		mem = ipa_mem_find(ipa, IPA_MEM_STATS_QUOTA_MODEM);
		if (mem->size) {
			req.hw_stats_quota_base_addr_valid = 1;
			req.hw_stats_quota_base_addr =
				ipa->mem_offset + mem->offset;
			req.hw_stats_quota_size_valid = 1;
			req.hw_stats_quota_size = mem->size;
		}

		/* If the DROP stats region is defined, include it */
		mem = ipa_mem_find(ipa, IPA_MEM_STATS_DROP);
		if (mem && mem->size) {
			req.hw_stats_drop_base_addr_valid = 1;
			req.hw_stats_drop_base_addr =
				ipa->mem_offset + mem->offset;
			req.hw_stats_drop_size_valid = 1;
			req.hw_stats_drop_size = mem->size;
		}
	}

	return &req;
}

/* Send an INIT_DRIVER request to the modem, and wait for it to complete. */
static void ipa_client_init_driver_work(struct work_struct *work)
{
	unsigned long timeout = msecs_to_jiffies(QMI_INIT_DRIVER_TIMEOUT);
	const struct ipa_init_modem_driver_req *req;
	struct ipa_qmi *ipa_qmi;
	struct qmi_handle *qmi;
	struct qmi_txn txn;
	struct device *dev;
	struct ipa *ipa;
	int ret;

	ipa_qmi = container_of(work, struct ipa_qmi, init_driver_work);
	qmi = &ipa_qmi->client_handle;

	ipa = container_of(ipa_qmi, struct ipa, qmi);
	dev = ipa->dev;

	ret = qmi_txn_init(qmi, &txn, NULL, NULL);
	if (ret < 0) {
		dev_err(dev, "error %d preparing init driver request\n", ret);
		return;
	}

	/* Send the request, and if successful wait for its response */
	req = init_modem_driver_req(ipa_qmi);
	dev_info(dev, "x5-ipa-qmi: skip_uc_load present=%u value=%u\n",
		 req->skip_uc_load_valid, req->skip_uc_load);
	ret = qmi_send_request(qmi, &ipa_qmi->modem_sq, &txn,
			       IPA_QMI_INIT_DRIVER, IPA_QMI_INIT_DRIVER_REQ_SZ,
			       ipa_init_modem_driver_req_ei, req);
	if (ret)
		dev_err(dev, "error %d sending init driver request\n", ret);
	else if ((ret = qmi_txn_wait(&txn, timeout)))
		dev_err(dev, "error %d awaiting init driver response\n", ret);

	if (!ret) {
		mutex_lock(&ipa_qmi->lock);
		ipa_qmi->modem_ready = true;
		dev_info(dev, "x5-ipa-qmi: INIT_DRIVER response accepted\n");
		ipa_qmi_ready(ipa_qmi);
		mutex_unlock(&ipa_qmi->lock);
	} else {
		/* If any error occurs we need to cancel the transaction */
		qmi_txn_cancel(&txn);
	}
}

/* The modem server is now available.  We will send an INIT_DRIVER request
 * to the modem, but can't wait for it to complete in this callback thread.
 * Schedule a worker on the global workqueue to do that for us.
 */
static int
ipa_client_new_server(struct qmi_handle *qmi, struct qmi_service *svc)
{
	struct ipa_qmi *ipa_qmi;

	ipa_qmi = container_of(qmi, struct ipa_qmi, client_handle);

	ipa_qmi->modem_sq.sq_family = AF_QIPCRTR;
	ipa_qmi->modem_sq.sq_node = svc->node;
	ipa_qmi->modem_sq.sq_port = svc->port;

	schedule_work(&ipa_qmi->init_driver_work);

	return 0;
}

static const struct qmi_ops ipa_client_ops = {
	.new_server	= ipa_client_new_server,
};

/* Set up for QMI message exchange */
int ipa_qmi_setup(struct ipa *ipa)
{
	struct ipa_qmi *ipa_qmi = &ipa->qmi;
	int ret;

	mutex_init(&ipa_qmi->lock);
	ipa_qmi->initial_boot = true;

	/* The server handle is used to handle the DRIVER_INIT_COMPLETE
	 * request on the first modem boot.  It also receives the
	 * INDICATION_REGISTER request on the first boot and (optionally)
	 * subsequent boots.  The INIT_COMPLETE indication message is
	 * sent over the server handle if requested.
	 */
	ret = qmi_handle_init(&ipa_qmi->server_handle,
			      ipa->version == IPA_VERSION_4_1 ?
			      IPA_QMI_FILTER_REQ_SZ : IPA_QMI_SERVER_MAX_RCV_SZ,
			      &ipa_server_ops,
			      ipa_server_msg_handlers);
	if (ret)
		return ret;

	ret = qmi_add_server(&ipa_qmi->server_handle, IPA_HOST_SERVICE_SVC_ID,
			     IPA_HOST_SVC_VERS, IPA_HOST_SERVICE_INS_ID);
	if (ret)
		goto err_server_handle_release;

	/* The client handle is only used for sending an INIT_DRIVER request
	 * to the modem, and receiving its response message.
	 */
	ret = qmi_handle_init(&ipa_qmi->client_handle,
			      IPA_QMI_CLIENT_MAX_RCV_SZ, &ipa_client_ops,
			      ipa_client_msg_handlers);
	if (ret)
		goto err_server_handle_release;

	/* We need this ready before the service lookup is added */
	INIT_WORK(&ipa_qmi->init_driver_work, ipa_client_init_driver_work);

	ret = qmi_add_lookup(&ipa_qmi->client_handle, IPA_MODEM_SERVICE_SVC_ID,
			     IPA_MODEM_SVC_VERS, IPA_MODEM_SERVICE_INS_ID);
	if (ret)
		goto err_client_handle_release;

	return 0;

err_client_handle_release:
	/* Releasing the handle also removes registered lookups */
	qmi_handle_release(&ipa_qmi->client_handle);
	memset(&ipa_qmi->client_handle, 0, sizeof(ipa_qmi->client_handle));
err_server_handle_release:
	/* Releasing the handle also removes registered services */
	qmi_handle_release(&ipa_qmi->server_handle);
	memset(&ipa_qmi->server_handle, 0, sizeof(ipa_qmi->server_handle));

	return ret;
}

/* Tear down IPA QMI handles */
void ipa_qmi_teardown(struct ipa *ipa)
{
	cancel_work_sync(&ipa->qmi.init_driver_work);

	qmi_handle_release(&ipa->qmi.client_handle);
	memset(&ipa->qmi.client_handle, 0, sizeof(ipa->qmi.client_handle));

	qmi_handle_release(&ipa->qmi.server_handle);
	memset(&ipa->qmi.server_handle, 0, sizeof(ipa->qmi.server_handle));
	kvfree(ipa->qmi.ul_filters);
	ipa->qmi.ul_filters = NULL;
}
