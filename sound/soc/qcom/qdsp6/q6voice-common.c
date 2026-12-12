// SPDX-License-Identifier: GPL-2.0
// Copyright (c) 2020, Stephan Gerhold

#include <linux/module.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/soc/qcom/apr.h>
#include "q6dsp-errno.h"
#include "q6voice-common.h"

#define APRV2_IBASIC_CMD_DESTROY_SESSION	0x0001003C

#define TIMEOUT_MS	300

struct q6voice_service {
	struct apr_device *adev;
	enum q6voice_service_type type;

	/* Protect sessions array */
	spinlock_t lock;
	struct q6voice_session *sessions[Q6VOICE_PATH_COUNT];
};

/* Protect q6voice_services */
static DEFINE_SPINLOCK(q6voice_services_lock);
static struct q6voice_service *q6voice_services[Q6VOICE_SERVICE_COUNT] = {0};

int q6voice_common_probe(struct apr_device *adev, enum q6voice_service_type type)
{
	struct device *dev = &adev->dev;
	struct q6voice_service *svc, *current_svc;
	unsigned long flags;

	if (type >= Q6VOICE_SERVICE_COUNT)
		return -EINVAL;

	svc = devm_kzalloc(dev, sizeof(*svc), GFP_KERNEL);
	if (!svc)
		return -ENOMEM;

	svc->adev = adev;
	svc->type = type;
	spin_lock_init(&svc->lock);

	dev_set_drvdata(dev, svc);

	spin_lock_irqsave(&q6voice_services_lock, flags);
	current_svc = q6voice_services[type];
	if (!current_svc)
		q6voice_services[type] = svc;
	spin_unlock_irqrestore(&q6voice_services_lock, flags);

	return current_svc ? -EEXIST : 0;
}
EXPORT_SYMBOL_GPL(q6voice_common_probe);

void q6voice_common_remove(struct apr_device *adev)
{
	struct q6voice_service *svc = dev_get_drvdata(&adev->dev);
	enum q6voice_service_type type = svc->type;
	unsigned long flags;

	spin_lock_irqsave(&q6voice_services_lock, flags);
	if (q6voice_services[type] == svc)
		q6voice_services[type] = NULL;
	spin_unlock_irqrestore(&q6voice_services_lock, flags);

	/* TODO: Should probably free up sessions here??? */
}
EXPORT_SYMBOL_GPL(q6voice_common_remove);

static void q6voice_session_free(struct kref *ref)
{
	struct q6voice_session *s = container_of(ref, struct q6voice_session,
						 refcount);

	kfree(s);
}

static int q6voice_session_destroy(struct q6voice_session *s)
{
	struct apr_pkt cmd;

	cmd.hdr.pkt_size = APR_HDR_SIZE;
	cmd.hdr.opcode = APRV2_IBASIC_CMD_DESTROY_SESSION;

	return q6voice_common_send(s, &cmd.hdr);
}

void q6voice_session_release(struct q6voice_session *s)
{
	struct q6voice_service *svc = s->svc;
	unsigned long flags;

	if (s->handle)
		q6voice_session_destroy(s);

	spin_lock_irqsave(&svc->lock, flags);
	if (svc->sessions[s->port] == s)
		svc->sessions[s->port] = NULL;
	spin_unlock_irqrestore(&svc->lock, flags);

	kref_put(&s->refcount, q6voice_session_free);
}
EXPORT_SYMBOL_GPL(q6voice_session_release);

const char *q6voice_session_name(enum q6voice_path_type path)
{
	switch (path) {
	case Q6VOICE_PATH_VOICE:
		return "default modem voice";
	case Q6VOICE_PATH_VOIP:
		return "10004000";
	case Q6VOICE_PATH_VOLTE:
		return "10C02000";
	case Q6VOICE_PATH_VOICE2:
		return "10DC1000";
	case Q6VOICE_PATH_QCHAT:
		return "10803000";
	case Q6VOICE_PATH_VOWLAN:
		return "10002000";
	case Q6VOICE_PATH_VOICEMMODE1:
		return "11C05000";
	case Q6VOICE_PATH_VOICEMMODE2:
		return "11DC5000";
	default:
		return NULL;
	}
}
EXPORT_SYMBOL_GPL(q6voice_session_name);

struct q6voice_session *
q6voice_session_create(enum q6voice_service_type type,
		       enum q6voice_path_type path, struct apr_hdr *hdr)
{
	struct q6voice_service *svc;
	struct q6voice_session *s;
	unsigned long flags;
	int ret;

	spin_lock_irqsave(&q6voice_services_lock, flags);
	svc = q6voice_services[type];
	spin_unlock_irqrestore(&q6voice_services_lock, flags);
	if (!svc)
		return ERR_PTR(-ENODEV);

	s = kzalloc(sizeof(*s), GFP_KERNEL);
	if (!s)
		return ERR_PTR(-ENOMEM);

	s->dev = &svc->adev->dev;
	s->svc = svc;
	s->port = path;

	kref_init(&s->refcount);
	spin_lock_init(&s->lock);
	init_waitqueue_head(&s->wait);

	spin_lock_irqsave(&svc->lock, flags);
	if (svc->sessions[path]) {
		spin_unlock_irqrestore(&svc->lock, flags);
		kfree(s);
		return ERR_PTR(-EBUSY);
	}
	svc->sessions[path] = s;
	spin_unlock_irqrestore(&svc->lock, flags);

	dev_dbg(s->dev, "create session\n");

	ret = q6voice_common_send(s, hdr);
	if (ret)
		goto err;

	if (!s->handle) {
		dev_warn(s->dev, "failed to receive handle\n");
		ret = -EIO;
		goto err;
	}

	dev_dbg(s->dev, "handle: %d\n", s->handle);

	return s;

err:
	q6voice_session_release(s);
	return ERR_PTR(ret);
}
EXPORT_SYMBOL_GPL(q6voice_session_create);

static void q6voice_session_callback(struct q6voice_session *s,
				     struct apr_resp_pkt *data)
{
	struct aprv2_ibasic_rsp_result_t *result = data->payload;
	unsigned long flags;

	spin_lock_irqsave(&s->lock, flags);
	if (s->reply_opcode && data->hdr.token != s->reply_token)
		goto unlock;

	if (s->reply_opcode && data->hdr.opcode == s->reply_opcode) {
		/* MVM returns memory-map data from the service port (zero). */
		if (data->hdr.src_port && data->hdr.src_port != s->handle)
			goto unlock;
		s->reply_valid = data->payload_size == sizeof(s->reply_word);
		if (s->reply_valid)
			memcpy(&s->reply_word, data->payload, sizeof(s->reply_word));
		goto complete;
	}

	if (data->hdr.opcode != APR_BASIC_RSP_RESULT ||
	    data->payload_size < sizeof(*result))
		goto unlock;

	dev_dbg(s->dev, "basic result: opcode %#x, status: %#x\n",
		result->opcode, result->status);

	if (result->opcode != s->expected_opcode) {
		spin_unlock_irqrestore(&s->lock, flags);
		dev_warn(s->dev, "unexpected reply for opcode %#x (status: %#x)\n",
			 result->opcode, result->status);
		return;
	}

	if (!s->handle) {
		s->handle = data->hdr.src_port;
	} else if (s->handle != data->hdr.src_port) {
		spin_unlock_irqrestore(&s->lock, flags);
		dev_warn(s->dev, "unexpected reply for session %#x (!= %#x)\n",
			 data->hdr.src_port, s->handle);
		return;
	}

	/* A successful basic acknowledgement can precede a separate data reply. */
	if (s->reply_opcode && !result->status)
		goto unlock;
	s->result = result->status;
complete:
	s->expected_opcode = 0;
	s->reply_opcode = 0;
	spin_unlock_irqrestore(&s->lock, flags);

	wake_up(&s->wait);
	return;

unlock:
	spin_unlock_irqrestore(&s->lock, flags);
}

int q6voice_common_callback(struct apr_device *adev, struct apr_resp_pkt *data)
{
	struct device *dev = &adev->dev;
	struct q6voice_service *v = dev_get_drvdata(dev);
	struct q6voice_session *s;
	unsigned long flags;

	dev_dbg(dev, "callback: %#x\n", data->hdr.opcode);

	if (data->hdr.dest_port >= Q6VOICE_PATH_COUNT) {
		dev_warn(dev, "callback() called for unhandled/invalid path: %d\n",
			 data->hdr.dest_port);
		return 0;
	}

	spin_lock_irqsave(&v->lock, flags);
	s = v->sessions[data->hdr.dest_port];
	if (s)
		kref_get(&s->refcount);
	spin_unlock_irqrestore(&v->lock, flags);

	if (s) {
		q6voice_session_callback(s, data);
		kref_put(&s->refcount, q6voice_session_free);
	} else {
		dev_warn(dev, "callback() called for inactive path: %d\n",
			 data->hdr.dest_port);
	}

	return 0;
}
EXPORT_SYMBOL_GPL(q6voice_common_callback);

static int q6voice_send(struct q6voice_session *s, struct apr_hdr *hdr,
			u32 reply_opcode, u32 *word, bool allow_already)
{
	unsigned long flags;
	u32 status;
	int ret;

	hdr->hdr_field = APR_HDR_FIELD(APR_MSG_TYPE_SEQ_CMD,
				       APR_HDR_LEN(APR_HDR_SIZE), APR_PKT_VER);
	hdr->src_port = s->port;
	hdr->dest_port = s->handle;

	spin_lock_irqsave(&s->lock, flags);
	hdr->token = reply_opcode ? ++s->reply_token : 0;
	s->expected_opcode = hdr->opcode;
	s->reply_opcode = reply_opcode;
	s->reply_valid = false;
	s->result = 0;
	spin_unlock_irqrestore(&s->lock, flags);

	ret = apr_send_pkt(s->svc->adev, (struct apr_pkt *)hdr);
	if (ret >= 0 &&
	    !wait_event_timeout(s->wait, !READ_ONCE(s->expected_opcode),
				msecs_to_jiffies(TIMEOUT_MS)))
		ret = -ETIMEDOUT;

	spin_lock_irqsave(&s->lock, flags);
	s->expected_opcode = 0;
	s->reply_opcode = 0;
	status = s->result;
	if (ret >= 0 && word) {
		if (s->reply_valid)
			*word = s->reply_word;
		else
			ret = -EPROTO;
	}
	spin_unlock_irqrestore(&s->lock, flags);

	if (allow_already && status == ADSP_EALREADY)
		return 0;
	if (status) {
		dev_err(s->dev, "command %#x failed with error %u\n",
			hdr->opcode, status);
		return -EIO;
	}

	return min(ret, 0);
}

int q6voice_common_send(struct q6voice_session *s, struct apr_hdr *hdr)
{
	return q6voice_send(s, hdr, 0, NULL, false);
}
EXPORT_SYMBOL_GPL(q6voice_common_send);

int q6voice_common_send_word(struct q6voice_session *s, struct apr_hdr *hdr,
			    u32 reply_opcode, u32 *word)
{
	return q6voice_send(s, hdr, reply_opcode, word, false);
}
EXPORT_SYMBOL_GPL(q6voice_common_send_word);

int q6voice_common_send_idempotent(struct q6voice_session *s, struct apr_hdr *hdr)
{
	return q6voice_send(s, hdr, 0, NULL, true);
}
EXPORT_SYMBOL_GPL(q6voice_common_send_idempotent);

MODULE_AUTHOR("Stephan Gerhold <stephan@gerhold.net>");
MODULE_DESCRIPTION("Q6Voice common session management");
MODULE_LICENSE("GPL v2");
