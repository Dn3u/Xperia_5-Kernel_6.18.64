// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2022-2025 Qualcomm Innovation Center, Inc. All rights reserved.
 */

#include <linux/mutex.h>
#include <media/v4l2-event.h>
#include <media/v4l2-mem2mem.h>

#include "iris_buffer.h"
#include "iris_common.h"
#include "iris_ctrls.h"
#include "iris_instance.h"
#include "iris_power.h"
#include "iris_utils.h"
#include "iris_venc.h"
#include "iris_vpu_buffer.h"

int iris_venc_inst_init(struct iris_inst *inst)
{
	struct iris_core *core = inst->core;
	struct v4l2_format *f;

	inst->fmt_src = kzalloc(sizeof(*inst->fmt_src), GFP_KERNEL);
	inst->fmt_dst  = kzalloc(sizeof(*inst->fmt_dst), GFP_KERNEL);
	if (!inst->fmt_src || !inst->fmt_dst) {
		kfree(inst->fmt_src);
		kfree(inst->fmt_dst);
		return -ENOMEM;
	}

	f = inst->fmt_dst;
	f->type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	f->fmt.pix_mp.width = DEFAULT_WIDTH;
	f->fmt.pix_mp.height = DEFAULT_HEIGHT;
	f->fmt.pix_mp.pixelformat = V4L2_PIX_FMT_H264;
	inst->codec = f->fmt.pix_mp.pixelformat;
	f->fmt.pix_mp.num_planes = 1;
	f->fmt.pix_mp.plane_fmt[0].bytesperline = 0;
	f->fmt.pix_mp.plane_fmt[0].sizeimage = iris_get_buffer_size(inst, BUF_OUTPUT);
	f->fmt.pix_mp.field = V4L2_FIELD_NONE;
	f->fmt.pix_mp.colorspace = V4L2_COLORSPACE_DEFAULT;
	f->fmt.pix_mp.xfer_func = V4L2_XFER_FUNC_DEFAULT;
	f->fmt.pix_mp.ycbcr_enc = V4L2_YCBCR_ENC_DEFAULT;
	f->fmt.pix_mp.quantization = V4L2_QUANTIZATION_DEFAULT;
	inst->buffers[BUF_OUTPUT].min_count = iris_vpu_buf_count(inst, BUF_OUTPUT);
	inst->buffers[BUF_OUTPUT].size = f->fmt.pix_mp.plane_fmt[0].sizeimage;

	f = inst->fmt_src;
	f->type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	f->fmt.pix_mp.pixelformat = V4L2_PIX_FMT_NV12;
	f->fmt.pix_mp.width = DEFAULT_WIDTH;
	f->fmt.pix_mp.height = DEFAULT_HEIGHT;
	f->fmt.pix_mp.num_planes = 1;
	f->fmt.pix_mp.plane_fmt[0].bytesperline = ALIGN(DEFAULT_WIDTH, 128);
	f->fmt.pix_mp.plane_fmt[0].sizeimage = iris_get_buffer_size(inst, BUF_INPUT);
	f->fmt.pix_mp.field = V4L2_FIELD_NONE;
	f->fmt.pix_mp.colorspace = V4L2_COLORSPACE_DEFAULT;
	f->fmt.pix_mp.xfer_func = V4L2_XFER_FUNC_DEFAULT;
	f->fmt.pix_mp.ycbcr_enc = V4L2_YCBCR_ENC_DEFAULT;
	f->fmt.pix_mp.quantization = V4L2_QUANTIZATION_DEFAULT;
	inst->buffers[BUF_INPUT].min_count = iris_vpu_buf_count(inst, BUF_INPUT);
	inst->buffers[BUF_INPUT].size = f->fmt.pix_mp.plane_fmt[0].sizeimage;

	inst->crop.left = 0;
	inst->crop.top = 0;
	inst->crop.width = f->fmt.pix_mp.width;
	inst->crop.height = f->fmt.pix_mp.height;

	inst->operating_rate = DEFAULT_FPS;
	inst->frame_rate = DEFAULT_FPS;
	inst->input_interval = (struct v4l2_fract){ 1, DEFAULT_FPS };
	inst->coded_interval = inst->input_interval;

	memcpy(&inst->fw_caps[0], &core->inst_fw_caps_enc[0],
	       INST_FW_CAP_MAX * sizeof(struct platform_inst_fw_cap));

	return iris_ctrls_init(inst);
}

void iris_venc_inst_deinit(struct iris_inst *inst)
{
	kfree(inst->fmt_dst);
	kfree(inst->fmt_src);
}

static const struct iris_fmt iris_venc_formats[] = {
	{
		.pixfmt = V4L2_PIX_FMT_H264,
		.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE,
	},
	{
		.pixfmt = V4L2_PIX_FMT_HEVC,
		.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE,
	},
	{
		.pixfmt = V4L2_PIX_FMT_VP8,
		.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE,
	},
};

static const struct iris_fmt *
find_format(struct iris_inst *inst, u32 pixfmt, u32 type)
{
	const struct iris_fmt *fmt = iris_venc_formats;
	unsigned int size = ARRAY_SIZE(iris_venc_formats);
	unsigned int i;

	for (i = 0; i < size; i++) {
		if (fmt[i].pixfmt == pixfmt)
			break;
	}

	if (i == size || fmt[i].type != type ||
	    (pixfmt == V4L2_PIX_FMT_VP8 && !inst->core->iris_platform_data->legacy_vpu5))
		return NULL;

	return &fmt[i];
}

static const struct iris_fmt *
find_format_by_index(struct iris_inst *inst, u32 index, u32 type)
{
	const struct iris_fmt *fmt = iris_venc_formats;
	unsigned int size = ARRAY_SIZE(iris_venc_formats);

	if (index >= size || fmt[index].type != type ||
	    (fmt[index].pixfmt == V4L2_PIX_FMT_VP8 &&
	     !inst->core->iris_platform_data->legacy_vpu5))
		return NULL;

	return &fmt[index];
}

int iris_venc_enum_fmt(struct iris_inst *inst, struct v4l2_fmtdesc *f)
{
	const struct iris_fmt *fmt;

	switch (f->type) {
	case V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE:
		if (f->index)
			return -EINVAL;
		f->pixelformat = V4L2_PIX_FMT_NV12;
		break;
	case V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE:
		fmt = find_format_by_index(inst, f->index, f->type);
		if (!fmt)
			return -EINVAL;

		f->pixelformat = fmt->pixfmt;
		f->flags = V4L2_FMT_FLAG_COMPRESSED | V4L2_FMT_FLAG_ENC_CAP_FRAME_INTERVAL;
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

int iris_venc_try_fmt(struct iris_inst *inst, struct v4l2_format *f)
{
	const struct platform_inst_caps *caps = inst->core->iris_platform_data->inst_caps;
	struct v4l2_pix_format_mplane *pixmp = &f->fmt.pix_mp;

	memset(pixmp->reserved, 0, sizeof(pixmp->reserved));
	memset(pixmp->plane_fmt, 0, sizeof(pixmp->plane_fmt));
	switch (f->type) {
	case V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE:
		if (pixmp->pixelformat != V4L2_PIX_FMT_NV12) {
			pixmp->width = inst->fmt_src->fmt.pix_mp.width;
			pixmp->height = inst->fmt_src->fmt.pix_mp.height;
			pixmp->pixelformat = V4L2_PIX_FMT_NV12;
		}
		pixmp->width = clamp(pixmp->width, caps->min_frame_width, caps->max_frame_width);
		pixmp->height = clamp(pixmp->height, caps->min_frame_height, caps->max_frame_height);
		pixmp->plane_fmt[0].bytesperline = ALIGN(pixmp->width, 128);
		pixmp->plane_fmt[0].sizeimage = iris_yuv_buffer_size_nv12(pixmp->width,
									pixmp->height);
		break;
	case V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE:
		pixmp->width = inst->fmt_dst->fmt.pix_mp.width;
		pixmp->height = inst->fmt_dst->fmt.pix_mp.height;
		if (!find_format(inst, pixmp->pixelformat, f->type))
			pixmp->pixelformat = inst->fmt_dst->fmt.pix_mp.pixelformat;
		if (pixmp->colorspace != V4L2_COLORSPACE_DEFAULT &&
		    pixmp->colorspace != V4L2_COLORSPACE_REC709)
			pixmp->colorspace = V4L2_COLORSPACE_DEFAULT;
		pixmp->plane_fmt[0].sizeimage = iris_get_buffer_size(inst, BUF_OUTPUT);
		break;
	default:
		return -EINVAL;
	}

	pixmp->field = V4L2_FIELD_NONE;
	pixmp->num_planes = 1;
	pixmp->flags = 0;

	return 0;
}

static int iris_venc_s_fmt_output(struct iris_inst *inst, struct v4l2_format *f)
{
	struct v4l2_format *fmt;
	int ret;

	iris_venc_try_fmt(inst, f);

	if (!(find_format(inst, f->fmt.pix_mp.pixelformat, f->type)))
		return -EINVAL;

	/* Queue setup may have opened a session before either queue streamed. */
	if (inst->hfi_session_opened && inst->codec != f->fmt.pix_mp.pixelformat) {
		ret = iris_hfi_session_close(inst);
		if (ret)
			return ret;
	}

	fmt = inst->fmt_dst;
	*fmt = *f;

	inst->buffers[BUF_OUTPUT].min_count = iris_vpu_buf_count(inst, BUF_OUTPUT);
	inst->buffers[BUF_OUTPUT].size = fmt->fmt.pix_mp.plane_fmt[0].sizeimage;
	inst->codec = f->fmt.pix_mp.pixelformat;

	return 0;
}

static int iris_venc_s_fmt_input(struct iris_inst *inst, struct v4l2_format *f)
{
	struct v4l2_format *fmt, *output_fmt;

	iris_venc_try_fmt(inst, f);

	if (f->fmt.pix_mp.pixelformat != V4L2_PIX_FMT_NV12)
		return -EINVAL;

	fmt = inst->fmt_src;
	/* Keep the visible dimensions separate from the DMA layout. */
	*fmt = *f;

	output_fmt = inst->fmt_dst;
	output_fmt->fmt.pix_mp.width = fmt->fmt.pix_mp.width;
	output_fmt->fmt.pix_mp.height = fmt->fmt.pix_mp.height;
	output_fmt->fmt.pix_mp.colorspace = fmt->fmt.pix_mp.colorspace;
	output_fmt->fmt.pix_mp.xfer_func = fmt->fmt.pix_mp.xfer_func;
	output_fmt->fmt.pix_mp.ycbcr_enc = fmt->fmt.pix_mp.ycbcr_enc;
	output_fmt->fmt.pix_mp.quantization = fmt->fmt.pix_mp.quantization;

	inst->buffers[BUF_INPUT].min_count = iris_vpu_buf_count(inst, BUF_INPUT);
	inst->buffers[BUF_INPUT].size = fmt->fmt.pix_mp.plane_fmt[0].sizeimage;

	if (f->fmt.pix_mp.width != inst->crop.width ||
	    f->fmt.pix_mp.height != inst->crop.height) {
		inst->crop.top = 0;
		inst->crop.left = 0;
		inst->crop.width = fmt->fmt.pix_mp.width;
		inst->crop.height = fmt->fmt.pix_mp.height;

		iris_venc_s_fmt_output(inst, output_fmt);
	}

	return 0;
}

int iris_venc_s_fmt(struct iris_inst *inst, struct v4l2_format *f)
{
	struct vb2_queue *q;

	q = v4l2_m2m_get_vq(inst->m2m_ctx, f->type);
	if (!q)
		return -EINVAL;

	if (vb2_is_busy(q))
		return -EBUSY;

	switch (f->type) {
	case V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE:
		/* A new raw geometry also changes the coded buffer size. */
		if (vb2_is_busy(v4l2_m2m_get_dst_vq(inst->m2m_ctx)))
			return -EBUSY;
		return iris_venc_s_fmt_input(inst, f);
	case V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE:
		if (vb2_is_busy(v4l2_m2m_get_src_vq(inst->m2m_ctx)))
			return -EBUSY;
		return iris_venc_s_fmt_output(inst, f);
	default:
		return -EINVAL;
	}
}

int iris_venc_validate_format(struct iris_inst *inst, u32 pixelformat)
{
	const struct iris_fmt *fmt = NULL;

	if (pixelformat != V4L2_PIX_FMT_NV12) {
		fmt = find_format(inst, pixelformat, V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE);
		if (!fmt)
			return -EINVAL;
	}

	return 0;
}

int iris_venc_subscribe_event(struct iris_inst *inst,
			      const struct v4l2_event_subscription *sub)
{
	switch (sub->type) {
	case V4L2_EVENT_EOS:
		return v4l2_event_subscribe(&inst->fh, sub, 0, NULL);
	case V4L2_EVENT_CTRL:
		return v4l2_ctrl_subscribe_event(&inst->fh, sub);
	default:
		return -EINVAL;
	}
}

static int iris_venc_adjust_legacy_crop(struct iris_inst *inst,
				       struct v4l2_selection *s)
{
	const struct platform_inst_caps *caps = inst->core->iris_platform_data->inst_caps;
	const struct v4l2_pix_format_mplane *src = &inst->fmt_src->fmt.pix_mp;
	struct v4l2_rect requested = s->r;
	struct v4l2_rect crop = { .width = src->width, .height = src->height };
	s64 right = (s64)requested.left + requested.width;
	s64 bottom = (s64)requested.top + requested.height;

	/*
	 * VPU5 scales when the two firmware frame sizes differ. For bottom
	 * padding, use the visible frame size on both ports while keeping the
	 * same NV12 stride and aligned luma/chroma plane heights.
	 */
	if (!requested.left && !requested.top && requested.width == src->width &&
	    IS_ALIGNED(requested.height, 2) && requested.height >= caps->min_frame_height &&
	    ALIGN(requested.height, 32) == ALIGN(src->height, 32))
		crop.height = requested.height;

	if ((s->flags & V4L2_SEL_FLAG_GE) &&
	    (requested.left < 0 || requested.top < 0 ||
	     right > crop.width || bottom > crop.height))
		return -ERANGE;
	if ((s->flags & V4L2_SEL_FLAG_LE) &&
	    (requested.left > 0 || requested.top > 0 ||
	     right < crop.width || bottom < crop.height))
		return -ERANGE;

	s->r = crop;
	return 0;
}

int iris_venc_s_selection(struct iris_inst *inst, struct v4l2_selection *s)
{
	if (s->type != V4L2_BUF_TYPE_VIDEO_OUTPUT &&
	    s->type != V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE)
		return -EINVAL;

	guard(mutex)(&inst->ctx_q_lock);
	guard(mutex)(&inst->lock);

	switch (s->target) {
	case V4L2_SEL_TGT_CROP:
		if (vb2_is_busy(v4l2_m2m_get_src_vq(inst->m2m_ctx)) ||
		    vb2_is_busy(v4l2_m2m_get_dst_vq(inst->m2m_ctx)))
			return -EBUSY;

		if (!s->r.width || !s->r.height ||
		    s->r.width > inst->fmt_src->fmt.pix_mp.width ||
		    s->r.height > inst->fmt_src->fmt.pix_mp.height)
			return -EINVAL;

		if (inst->core->iris_platform_data->legacy_vpu5) {
			int ret = iris_venc_adjust_legacy_crop(inst, s);

			if (ret)
				return ret;
		} else {
			s->r.left = 0;
			s->r.top = 0;
		}
		inst->crop.left = s->r.left;
		inst->crop.top = s->r.top;
		inst->crop.width = s->r.width;
		inst->crop.height = s->r.height;
		inst->fmt_dst->fmt.pix_mp.width = inst->crop.width;
		inst->fmt_dst->fmt.pix_mp.height = inst->crop.height;
		return iris_venc_s_fmt_output(inst, inst->fmt_dst);
	default:
		return -EINVAL;
	}
}

static int iris_venc_set_legacy_interval(struct iris_inst *inst,
					 struct v4l2_streamparm *parm)
{
	const struct platform_inst_caps *caps = inst->core->iris_platform_data->inst_caps;
	bool output = V4L2_TYPE_IS_OUTPUT(parm->type);
	struct v4l2_fract *interval = output ? &parm->parm.output.timeperframe :
					     &parm->parm.capture.timeperframe;
	u32 max_rate = output ? min(caps->max_operating_rate, caps->max_frame_rate) :
				caps->max_frame_rate;
	u32 rate;

	guard(mutex)(&inst->ctx_q_lock);
	guard(mutex)(&inst->lock);

	/* The firmware cadence is installed as part of STREAMON. */
	if (vb2_is_streaming(v4l2_m2m_get_src_vq(inst->m2m_ctx)) ||
	    vb2_is_streaming(v4l2_m2m_get_dst_vq(inst->m2m_ctx)))
		return -EBUSY;

	if (!interval->numerator || !interval->denominator) {
		interval->numerator = 1;
		interval->denominator = DEFAULT_FPS;
	}

	if (interval->denominator > (u64)max_rate * interval->numerator)
		return -ENOMEM;
	if (!DIV_ROUND_CLOSEST_ULL((u64)interval->denominator << 16, interval->numerator))
		return -EINVAL;

	/* Keep fractions in the ABI and round up only for admission and votes. */
	rate = DIV_ROUND_UP_ULL(interval->denominator, interval->numerator);
	if (output) {
		parm->parm.output.capability = V4L2_CAP_TIMEPERFRAME;
		inst->input_interval = *interval;
		inst->operating_rate = rate;
	} else {
		parm->parm.capture.capability = V4L2_CAP_TIMEPERFRAME;
	}
	inst->coded_interval = *interval;
	inst->frame_rate = rate;

	return 0;
}

int iris_venc_s_param(struct iris_inst *inst, struct v4l2_streamparm *s_parm)
{
	struct platform_inst_caps *caps = inst->core->iris_platform_data->inst_caps;
	struct vb2_queue *src_q = v4l2_m2m_get_src_vq(inst->m2m_ctx);
	struct vb2_queue *dst_q = v4l2_m2m_get_dst_vq(inst->m2m_ctx);
	struct v4l2_fract *timeperframe = NULL;
	u32 default_rate = DEFAULT_FPS;
	bool is_frame_rate = false;
	u64 us_per_frame, fps;
	u32 max_rate;

	int ret = 0;

	if (inst->core->iris_platform_data->legacy_vpu5)
		return iris_venc_set_legacy_interval(inst, s_parm);

	if (s_parm->type == V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE) {
		timeperframe = &s_parm->parm.output.timeperframe;
		max_rate = caps->max_operating_rate;
		s_parm->parm.output.capability = V4L2_CAP_TIMEPERFRAME;
	} else {
		timeperframe = &s_parm->parm.capture.timeperframe;
		is_frame_rate = true;
		max_rate = caps->max_frame_rate;
		s_parm->parm.capture.capability = V4L2_CAP_TIMEPERFRAME;
	}

	if (!timeperframe->denominator || !timeperframe->numerator) {
		if (!timeperframe->numerator)
			timeperframe->numerator = 1;
		if (!timeperframe->denominator)
			timeperframe->denominator = default_rate;
	}

	us_per_frame = timeperframe->numerator * (u64)USEC_PER_SEC;
	do_div(us_per_frame, timeperframe->denominator);

	if (!us_per_frame)
		return -EINVAL;

	fps = (u64)USEC_PER_SEC;
	do_div(fps, us_per_frame);
	if (fps > max_rate) {
		ret = -ENOMEM;
		goto reset_rate;
	}

	if (is_frame_rate)
		inst->frame_rate = (u32)fps;
	else
		inst->operating_rate = (u32)fps;

	if ((s_parm->type == V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE && vb2_is_streaming(src_q)) ||
	    (s_parm->type == V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE && vb2_is_streaming(dst_q))) {
		ret = iris_check_core_mbpf(inst);
		if (ret)
			goto reset_rate;
		ret = iris_check_core_mbps(inst);
		if (ret)
			goto reset_rate;
	}

	return 0;

reset_rate:
	if (ret) {
		if (is_frame_rate)
			inst->frame_rate = default_rate;
		else
			inst->operating_rate = default_rate;
	}

	return ret;
}

int iris_venc_g_param(struct iris_inst *inst, struct v4l2_streamparm *s_parm)
{
	struct v4l2_fract *timeperframe = NULL;

	if (inst->core->iris_platform_data->legacy_vpu5) {
		guard(mutex)(&inst->lock);

		if (V4L2_TYPE_IS_OUTPUT(s_parm->type)) {
			s_parm->parm.output.timeperframe = inst->input_interval;
			s_parm->parm.output.capability = V4L2_CAP_TIMEPERFRAME;
		} else {
			s_parm->parm.capture.timeperframe = inst->coded_interval;
			s_parm->parm.capture.capability = V4L2_CAP_TIMEPERFRAME;
		}
		return 0;
	}

	if (s_parm->type == V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE) {
		timeperframe = &s_parm->parm.output.timeperframe;
		timeperframe->numerator = 1;
		timeperframe->denominator = inst->operating_rate;
		s_parm->parm.output.capability = V4L2_CAP_TIMEPERFRAME;
	} else {
		timeperframe = &s_parm->parm.capture.timeperframe;
		timeperframe->numerator = 1;
		timeperframe->denominator = inst->frame_rate;
		s_parm->parm.capture.capability = V4L2_CAP_TIMEPERFRAME;
	}

	return 0;
}

static bool iris_venc_needs_input_first(struct iris_inst *inst)
{
	return inst->core->iris_platform_data == &sm8150_data;
}

static int iris_venc_prepare_capture(struct iris_inst *inst)
{
	int ret;

	ret = iris_set_properties(inst, V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE);
	if (ret)
		return ret;

	ret = iris_alloc_and_queue_persist_bufs(inst, BUF_ARP);
	if (ret)
		return ret;

	iris_get_internal_buffers(inst, V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE);

	ret = iris_destroy_dequeued_internal_buffers(inst, V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE);
	if (ret)
		return ret;

	ret = iris_create_internal_buffers(inst, V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE);
	if (ret)
		return ret;

	return iris_queue_internal_buffers(inst, V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE);
}

int iris_venc_streamon_input(struct iris_inst *inst)
{
	bool capture_first = iris_venc_needs_input_first(inst) &&
			     inst->state == IRIS_INST_OUTPUT_STREAMING;
	int ret;

	ret = iris_set_properties(inst, V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE);
	if (ret)
		return ret;

	ret = iris_alloc_and_queue_persist_bufs(inst, BUF_ARP);
	if (ret)
		return ret;

	iris_get_internal_buffers(inst, V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE);

	ret = iris_destroy_dequeued_internal_buffers(inst, V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE);
	if (ret)
		return ret;

	ret = iris_create_internal_buffers(inst, V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE);
	if (ret)
		return ret;

	ret = iris_queue_internal_buffers(inst, V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE);
	if (ret)
		return ret;

	ret = iris_process_streamon_input(inst);
	if (ret || !capture_first)
		return ret;

	return iris_venc_prepare_capture(inst);
}

int iris_venc_streamon_output(struct iris_inst *inst)
{
	int ret;

	/* Register CAPTURE first without sending its setup before HFI START. */
	if (iris_venc_needs_input_first(inst) && inst->state == IRIS_INST_INIT)
		return iris_process_streamon_output(inst);

	ret = iris_venc_prepare_capture(inst);
	if (ret)
		goto error;

	ret = iris_process_streamon_output(inst);
	if (ret)
		goto error;

	return ret;

error:
	inst->start_streaming_rollback_type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	iris_session_streamoff(inst, V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE);
	inst->start_streaming_rollback_type = 0;

	return ret;
}

static int iris_venc_submit_deferred(struct iris_inst *inst)
{
	int ret;

	ret = iris_queue_deferred_buffers(inst, BUF_OUTPUT);
	if (ret)
		return ret;

	ret = iris_queue_deferred_buffers(inst, BUF_INPUT);
	if (!ret)
		inst->gen1_enc_waiting_for_input = false;

	return ret;
}

int iris_venc_qbuf(struct iris_inst *inst, struct vb2_v4l2_buffer *vbuf)
{
	struct iris_buffer *buf = to_iris_buffer(vbuf);
	struct vb2_buffer *vb2 = &vbuf->vb2_buf;
	struct vb2_queue *q;
	int ret;

	ret = iris_vb2_buffer_to_driver(vb2, buf);
	if (ret)
		return ret;

	if (buf->type == BUF_INPUT)
		iris_set_ts_metadata(inst, vbuf);

	q = v4l2_m2m_get_vq(inst->m2m_ctx, vb2->type);
	if (!vb2_is_streaming(q) ||
	    (iris_venc_needs_input_first(inst) && inst->state != IRIS_INST_STREAMING)) {
		buf->attr |= BUF_ATTR_DEFERRED;
		return 0;
	}

	if (inst->core->iris_platform_data->legacy_vpu5 &&
	    ((buf->type == BUF_INPUT && (inst->sub_state & IRIS_INST_SUB_DRAIN)) ||
	     (buf->type == BUF_OUTPUT && (inst->gen1_enc_waiting_for_input ||
					  (inst->sub_state & IRIS_INST_SUB_DRAIN_LAST))))) {
		buf->attr |= BUF_ATTR_DEFERRED;
		return 0;
	}

	if (buf->type == BUF_INPUT && inst->gen1_enc_waiting_for_input) {
		ret = iris_venc_submit_deferred(inst);
		if (ret)
			return ret;
	}

	iris_scale_power(inst);

	return iris_queue_buffer(inst, buf);
}

int iris_venc_start_cmd(struct iris_inst *inst)
{
	const struct iris_hfi_command_ops *hfi_ops = inst->core->hfi_ops;
	enum iris_inst_sub_state clear_sub_state = 0;
	bool legacy = inst->core->iris_platform_data->legacy_vpu5;
	struct v4l2_m2m_buffer *buffer;
	struct vb2_queue *dst_vq;
	int ret;

	if (legacy && inst->flush_responses_pending) {
		ret = iris_wait_for_session_response(inst, true);
		if (ret)
			return ret;
		if (inst->state == IRIS_INST_ERROR)
			return -EIO;
	}

	dst_vq = v4l2_m2m_get_dst_vq(inst->m2m_ctx);

	if (inst->sub_state & IRIS_INST_SUB_DRAIN &&
	    inst->sub_state & IRIS_INST_SUB_DRAIN_LAST) {
		vb2_clear_last_buffer_dequeued(dst_vq);
		clear_sub_state = IRIS_INST_SUB_DRAIN | IRIS_INST_SUB_DRAIN_LAST;
		if (inst->sub_state & IRIS_INST_SUB_INPUT_PAUSE) {
			if (hfi_ops->session_resume_drain) {
				ret = hfi_ops->session_resume_drain(inst,
					V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE);
				if (ret)
					return ret;
			}
			clear_sub_state |= IRIS_INST_SUB_INPUT_PAUSE;
		}
		if (inst->sub_state & IRIS_INST_SUB_OUTPUT_PAUSE) {
			if (hfi_ops->session_resume_drain) {
				ret = hfi_ops->session_resume_drain(inst,
					V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE);
				if (ret)
					return ret;
			}
			clear_sub_state |= IRIS_INST_SUB_OUTPUT_PAUSE;
		}
	} else {
		dev_err(inst->core->dev, "start called before receiving last_flag\n");
		iris_inst_change_state(inst, IRIS_INST_ERROR);
		return -EBUSY;
	}

	inst->last_buffer_dequeued = false;
	ret = iris_inst_change_sub_state(inst, clear_sub_state, 0);
	if (ret || !legacy)
		return ret;

	v4l2_m2m_clear_state(inst->m2m_ctx);
	inst->gen1_enc_waiting_for_input = true;
	v4l2_m2m_for_each_src_buf(inst->m2m_ctx, buffer) {
		if (to_iris_buffer(&buffer->vb)->attr & BUF_ATTR_DEFERRED)
			return iris_venc_submit_deferred(inst);
	}

	return 0;
}

static int iris_venc_finish_empty_drain(struct iris_inst *inst)
{
	struct v4l2_m2m_buffer *buffer;
	int ret;

	if (inst->sub_state & IRIS_INST_SUB_DRAIN)
		return -EBUSY;

	ret = iris_inst_change_sub_state(inst, 0,
					IRIS_INST_SUB_DRAIN | IRIS_INST_SUB_DRAIN_LAST);
	if (ret)
		return ret;

	/*
	 * No input was sent after START. Complete a CAPTURE buffer held by
	 * the driver, or let buf_queue complete the next one that arrives.
	 */
	v4l2_m2m_for_each_dst_buf(inst->m2m_ctx, buffer) {
		struct iris_buffer *buf = to_iris_buffer(&buffer->vb);

		if (!(buf->attr & BUF_ATTR_DEFERRED))
			continue;

		buf->attr = BUF_ATTR_BUFFER_DONE;
		buf->data_size = 0;
		buf->timestamp = 0;
		buf->flags = V4L2_BUF_FLAG_LAST;
		return iris_vb2_buffer_done(inst, buf);
	}

	return 0;
}

int iris_venc_stop_cmd(struct iris_inst *inst)
{
	const struct iris_hfi_command_ops *hfi_ops = inst->core->hfi_ops;
	int ret;

	if (inst->gen1_enc_waiting_for_input)
		return iris_venc_finish_empty_drain(inst);

	ret = hfi_ops->session_drain(inst, V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE);
	if (ret)
		return ret;

	ret = iris_inst_change_sub_state(inst, 0, IRIS_INST_SUB_DRAIN);

	iris_scale_power(inst);

	return ret;
}
