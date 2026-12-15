// SPDX-License-Identifier: GPL-2.0
/* A streaming job owns the VCP instance across STOP/START. */
#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt
#include <linux/module.h>
#include <linux/slab.h>
#include <media/v4l2-ctrls.h>
#include <media/v4l2-device.h>
#include <media/v4l2-event.h>
#include <media/v4l2-ioctl.h>
#include <media/v4l2-mem2mem.h>
#include <media/videobuf2-vmalloc.h>
#include "codec.h"
#include "decode.h"

#define MAILBOX_POLL msecs_to_jiffies(10)
#define OUTPUT V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE
#define CAPTURE V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE
#define META_FLAGS (V4L2_BUF_FLAG_TIMECODE | V4L2_BUF_FLAG_TSTAMP_SRC_MASK)

static struct v4l2_device v4l2 = { .name = "mt6991-vdec" };
static struct v4l2_m2m_dev *engine;
static struct video_device video;
static DEFINE_MUTEX(video_lock);
static struct context *owner;

struct context {
	struct v4l2_fh fh;
	struct v4l2_ctrl_handler controls;
	struct work_struct work;
	wait_queue_head_t wait;
	struct vdec_stream stream;
	struct mutex format_lock;
	struct v4l2_pix_format_mplane src, dst;
	u8 *first, *params;
	u32 first_len, params_len;
	u32 input_seq, output_seq, queued, drain_seq;
	u32 capture_width, capture_height;
	bool draining, pending_stop, abort, failed, header, capture_on, paused;
	bool changing, reconfigure, keep_session, seeking, first_ready;
};

static struct context *file_ctx(struct file *file)
{
	return container_of(file_to_v4l2_fh(file), struct context, fh);
}

static struct context *from_stream(struct vdec_stream *s)
{
	return container_of(s, struct context, stream);
}

static void set_pix(struct v4l2_pix_format_mplane *pix, u32 fourcc, u32 w, u32 h,
		    const struct v4l2_pix_format_mplane *src)
{
	bool raw = fourcc == V4L2_PIX_FMT_NV12;
	u32 pitch = raw ? vdec_nv12_pitch(w) : 0;

	*pix = (struct v4l2_pix_format_mplane) {
		.width = w, .height = h, .pixelformat = fourcc,
		.field = V4L2_FIELD_NONE, .num_planes = 1,
		.colorspace = src->colorspace, .xfer_func = src->xfer_func,
		.ycbcr_enc = src->ycbcr_enc, .quantization = src->quantization,
		.plane_fmt[0].sizeimage = raw ? pitch * h * 3 / 2 : VDEC_PAYLOAD,
		.plane_fmt[0].bytesperline = pitch,
	};
}

static bool cancelled(struct vdec_stream *s)
{
	return READ_ONCE(from_stream(s)->abort) || mt6991_vcp_stopping();
}

static bool at_drain(struct context *c)
{
	return smp_load_acquire(&c->draining) && c->drain_seq == c->input_seq;
}

static int next_input(struct vdec_stream *s, void **data, u32 *bytes, struct vdec_metadata *meta)
{
	struct context *c = from_stream(s);
	struct v4l2_m2m_ctx *m = c->fh.m2m_ctx;
	struct vb2_v4l2_buffer *b;
	struct vb2_buffer *vb;
	u32 offset;

	if (!wait_event_idle_timeout(c->wait, cancelled(s) || READ_ONCE(c->draining) ||
				     v4l2_m2m_num_src_bufs_ready(m), MAILBOX_POLL))
		return -EAGAIN;
	if (cancelled(s))
		return -ECANCELED;
	b = v4l2_m2m_next_src_buf(m);
	if (at_drain(c))
		return 0;
	if (!b)
		return -EAGAIN;
	vb = &b->vb2_buf;
	offset = vb->planes[0].data_offset;
	*bytes = vb2_get_plane_payload(vb, 0) - offset;
	*data = vb2_plane_vaddr(vb, 0) + offset;
	if (c->first_ready) {
		*data = c->first;
		*bytes = c->first_len;
	}
	meta->timestamp = vb->timestamp;
	meta->flags = b->flags & META_FLAGS;
	meta->timecode = b->timecode;
	return 1;
}

static void input_done(struct vdec_stream *s)
{
	struct context *c = from_stream(s);
	struct vb2_v4l2_buffer *b = v4l2_m2m_src_buf_remove(c->fh.m2m_ctx);

	if (c->first_ready) {
		c->first_ready = false;
		c->first_len = 0;
	}
	b->sequence = c->input_seq++;
	v4l2_m2m_buf_done(b, VB2_BUF_STATE_DONE);
}

/* Locate the parameter sets preceding the first VCL NAL. AUD and trailing
 * SEI belong to the original picture and must not be replayed on seek.
 */
static int inspect_first(struct context *c)
{
	bool hevc = c->src.pixelformat == V4L2_PIX_FMT_HEVC;
	bool annex_b = false, param = false, slice = false, key = false;
	u32 i, begin = 0, end = 0, sets = 0;
	const u8 *data = c->first;

	for (i = 0; i + 3 < c->first_len; i++) {
		u32 nal, pos;

		if (data[i] || data[i + 1] || data[i + 2] != 1)
			continue;
		annex_b = true;
		pos = i && !data[i - 1] ? i - 1 : i;
		if (param)
			end = pos;
		nal = data[i + 3];
		if (hevc) {
			nal = (nal >> 1) & 63;
			slice = nal <= 31;
			key = nal >= 16 && nal <= 21;
			param = nal >= 32 && nal <= 34;
		} else {
			nal &= 31;
			slice = nal >= 1 && nal <= 5;
			key = nal == 5;
			param = nal == 7 || nal == 8;
		}
		if (slice)
			break;
		if (param) {
			if (!sets)
				begin = pos;
			sets |= BIT(nal - (hevc ? 32 : 7));
		}
		i += 2;
	}
	if (!annex_b)
		return -EBADMSG;
	if (!slice)
		return c->first_len <= SZ_8K ? 1 : -EMSGSIZE;
	if (sets) {
		c->params_len = 0;
		if (sets == (hevc ? 7 : 3) && end > begin && end - begin <= SZ_8K) {
			if (!c->params) {
				c->params = kmalloc(SZ_8K, GFP_KERNEL);
				if (!c->params)
					return -ENOMEM;
			}
			memcpy(c->params, data + begin, end - begin);
			c->params_len = end - begin;
		}
	}
	if (c->seeking) {
		if (!key || (!sets && !c->params_len)) {
			c->first_len = 0;
			return 1;
		}
		if (!sets) {
			if (c->first_len > VDEC_PAYLOAD - c->params_len)
				return -EMSGSIZE;
			memmove(c->first + c->params_len, data, c->first_len);
			memcpy(c->first, c->params, c->params_len);
			c->first_len += c->params_len;
		}
	}
	c->first_ready = true;
	return 0;
}

/* Like MT6895, submit standalone parameter sets together with the first
 * picture. Until then OUTPUT can advance without starting either VCP core.
 */
static int cache_headers(struct context *c)
{
	struct vb2_v4l2_buffer *b = v4l2_m2m_next_src_buf(c->fh.m2m_ctx);
	struct vb2_buffer *vb;
	u32 bytes, offset;
	int ret;

	if (!b || c->first_ready)
		return 0;
	vb = &b->vb2_buf;
	offset = vb->planes[0].data_offset;
	bytes = vb2_get_plane_payload(vb, 0) - offset;
	if (bytes > VDEC_PAYLOAD - c->first_len)
		return -EMSGSIZE;
	if (!c->first) {
		c->first = kvmalloc(VDEC_PAYLOAD, GFP_KERNEL);
		if (!c->first)
			return -ENOMEM;
	}
	memcpy(c->first + c->first_len, vb2_plane_vaddr(vb, 0) + offset, bytes);
	c->first_len += bytes;
	ret = inspect_first(c);
	if (ret > 0)
		input_done(&c->stream);
	return ret;
}

static void output_done(struct vdec_stream *s, u32 size, const struct vdec_metadata *meta);

/* Finish a mismatched CAPTURE queue without consuming the new sequence's
 * first AU or ending an explicit STOP that spans the format change.
 */
static void check_capture_format(struct context *c)
{
	struct v4l2_m2m_ctx *m = c->fh.m2m_ctx;

	lockdep_assert_held(&c->format_lock);
	if (!c->header || !c->capture_on || c->changing || cancelled(&c->stream))
		return;
	if (!c->reconfigure && c->capture_width == c->dst.width && c->capture_height == c->dst.height)
		return;
	WRITE_ONCE(c->reconfigure, true);
	if (!v4l2_m2m_has_stopped(m) && v4l2_m2m_num_dst_bufs_ready(m))
		output_done(&c->stream, 0, NULL);
}

static int got_format(struct vdec_stream *s, const struct vdec_format *fmt, bool changing)
{
	struct context *c = from_stream(s);
	struct v4l2_m2m_ctx *m = c->fh.m2m_ctx;
	u32 w = fmt->width, h = fmt->height;
	struct v4l2_event ev = {
		.type = V4L2_EVENT_SOURCE_CHANGE,
		.u.src_change.changes = V4L2_EVENT_SRC_CH_RESOLUTION,
	};

	mutex_lock(&c->format_lock);
	c->seeking = false;
	if (!c->header || c->src.width != fmt->coded_w || c->src.height != fmt->coded_h ||
	    c->dst.width != w || c->dst.height != h) {
		c->src.width = fmt->coded_w;
		c->src.height = fmt->coded_h;
		set_pix(&c->dst, V4L2_PIX_FMT_NV12, w, h, &c->src);
		c->header = true;
		c->changing |= changing;
		v4l2_event_queue_fh(&c->fh, &ev);
	}
	/* Keep returning old pictures to CAPTURE until the old instance drains.
	 * The new instance calls back here after parsing the retained AU.
	 */
	if (changing) {
		mutex_unlock(&c->format_lock);
		return 0;
	}
	if (c->changing && c->capture_on)
		WRITE_ONCE(c->reconfigure, true);
	c->changing = false;
	check_capture_format(c);
	mutex_unlock(&c->format_lock);
	/* A client may have preallocated CAPTURE using the container dimensions.
	 * Keep the first AU in OUTPUT until it reconfigures the old queue.
	 */
	while (!wait_event_idle_timeout(c->wait, cancelled(s) ||
			(smp_load_acquire(&c->capture_on) && !smp_load_acquire(&c->reconfigure) &&
			 READ_ONCE(c->capture_width) == w && READ_ONCE(c->capture_height) == h &&
			 v4l2_m2m_num_dst_bufs_ready(m)), HZ / 10))
		continue;
	return cancelled(s) ? -ECANCELED : 0;
}

static void *next_output(struct vdec_stream *s, u32 size)
{
	struct context *c = from_stream(s);
	struct v4l2_m2m_ctx *m = c->fh.m2m_ctx;
	struct vb2_v4l2_buffer *b;

	if (!wait_event_idle_timeout(c->wait, cancelled(s) ||
				     (smp_load_acquire(&c->capture_on) &&
				      v4l2_m2m_num_dst_bufs_ready(m)), MAILBOX_POLL))
		return ERR_PTR(-EAGAIN);
	if (cancelled(s))
		return ERR_PTR(-ECANCELED);
	b = v4l2_m2m_next_dst_buf(m);
	if (!b || vb2_plane_size(&b->vb2_buf, 0) < size)
		return ERR_PTR(-ENOSPC);
	return vb2_plane_vaddr(&b->vb2_buf, 0);
}

static void output_done(struct vdec_stream *s, u32 size, const struct vdec_metadata *meta)
{
	struct context *c = from_stream(s);
	struct v4l2_m2m_ctx *m = c->fh.m2m_ctx;
	struct vb2_v4l2_buffer *b = v4l2_m2m_dst_buf_remove(m);

	b->sequence = c->output_seq++;
	b->field = V4L2_FIELD_NONE;
	b->flags &= ~META_FLAGS;
	if (meta) {
		b->flags |= meta->flags;
		if (meta->flags & V4L2_BUF_FLAG_TIMECODE)
			b->timecode = meta->timecode;
	}
	b->vb2_buf.timestamp = meta ? meta->timestamp : 0;
	b->vb2_buf.copied_timestamp = 1;
	vb2_set_plane_payload(&b->vb2_buf, 0, size);
	if (!size) {
		b->flags |= V4L2_BUF_FLAG_LAST;
		v4l2_m2m_mark_stopped(m);
	} else {
		vb2_vmalloc_sync_for_device(&b->vb2_buf, 0);
	}
	v4l2_m2m_buf_done(b, VB2_BUF_STATE_DONE);
}

static void end_of_stream(struct vdec_stream *s)
{
	struct context *c = from_stream(s);
	struct v4l2_m2m_ctx *m = c->fh.m2m_ctx;
	const struct v4l2_event eos = { .type = V4L2_EVENT_EOS };

	if (cancelled(s))
		return;
	/* Userspace may be waiting for EOS with every buffer dequeued. */
	v4l2_event_queue_fh(&c->fh, &eos);
	while (!wait_event_idle_timeout(c->wait, cancelled(s) || v4l2_m2m_num_dst_bufs_ready(m),
					HZ / 10))
		continue;
	if (cancelled(s))
		return;
	WRITE_ONCE(c->paused, true);
	output_done(s, 0, NULL);
}

static bool drain_complete(struct vdec_stream *s)
{
	struct context *c = from_stream(s);

	do {
		end_of_stream(s);
		/* START may be followed by another STOP before this worker wakes.
		 * Keep LAT and CORE off until there is actually more work to do.
		 */
		while (!wait_event_idle_timeout(c->wait, cancelled(s) ||
				(!smp_load_acquire(&c->paused) && (READ_ONCE(c->draining) ||
				 v4l2_m2m_num_src_bufs_ready(c->fh.m2m_ctx))), HZ / 10))
			continue;
		if (cancelled(s))
			return false;
	} while (at_drain(c));
	return true;
}

static void decode_work(struct work_struct *work)
{
	struct context *c = container_of(work, struct context, work);
	struct v4l2_m2m_ctx *m = c->fh.m2m_ctx;
	int ret = 0;

	if (at_drain(c))
		end_of_stream(&c->stream);
	else if (!cancelled(&c->stream)) {
		ret = cache_headers(c);
		if (!ret)
			ret = mt6991_decode_stream(&c->stream);
	}
	if (ret < 0 && ret != -ECANCELED) {
		pr_err("decode error %d at input=%u output=%u\n", ret, c->input_seq, c->output_seq);
		WRITE_ONCE(c->failed, true);
		vb2_queue_error(v4l2_m2m_get_src_vq(m));
		vb2_queue_error(v4l2_m2m_get_dst_vq(m));
	}
	v4l2_m2m_job_finish(engine, m);
}

static void run_job(void *priv)
{
	struct context *c = priv;

	queue_work(system_dfl_long_wq, &c->work);
}

static int job_ready(void *priv)
{
	struct context *c = priv;

	if (cancelled(&c->stream) || READ_ONCE(c->failed))
		return 0;
	return v4l2_m2m_num_src_bufs_ready(c->fh.m2m_ctx) || READ_ONCE(c->draining);
}

static void cancel_job(void *priv)
{
	struct context *c = priv;

	WRITE_ONCE(c->abort, true);
	wake_up(&c->wait);
}

static const struct v4l2_m2m_ops jobs = {
	.device_run = run_job, .job_ready = job_ready, .job_abort = cancel_job,
};

static int setup(struct vb2_queue *q, unsigned int *n, unsigned int *planes,
		 unsigned int sizes[], struct device *devs[])
{
	struct context *c = vb2_get_drv_priv(q);
	struct v4l2_pix_format_mplane *pix = q->is_output ? &c->src : &c->dst;

	guard(mutex)(&c->format_lock);
	if (*planes && (*planes != 1 || sizes[0] < pix->plane_fmt[0].sizeimage))
		return -EINVAL;
	if (!q->is_output && !vb2_get_num_buffers(q)) {
		WRITE_ONCE(c->capture_width, pix->width);
		WRITE_ONCE(c->capture_height, pix->height);
	}
	if (!*planes)
		sizes[0] = pix->plane_fmt[0].sizeimage;
	*planes = 1;
	return 0;
}

static int prepare(struct vb2_buffer *vb)
{
	u32 offset = vb->planes[0].data_offset;
	u32 used = vb2_get_plane_payload(vb, 0);

	if (vb->vb2_queue->is_output) {
		if (used <= offset || used - offset > VDEC_PAYLOAD || used > vb2_plane_size(vb, 0))
			return -EINVAL;
		to_vb2_v4l2_buffer(vb)->field = V4L2_FIELD_NONE;
	}
	if (!vb2_plane_vaddr(vb, 0))
		return -EFAULT;
	return 0;
}

static void enqueue(struct vb2_buffer *vb)
{
	struct context *c = vb2_get_drv_priv(vb->vb2_queue);

	if (vb->vb2_queue->is_output)
		c->queued++;
	v4l2_m2m_buf_queue(c->fh.m2m_ctx, to_vb2_v4l2_buffer(vb));
	if (!vb->vb2_queue->is_output) {
		guard(mutex)(&c->format_lock);
		check_capture_format(c);
	}
	wake_up(&c->wait);
}

static void resume_decoder(struct context *c)
{
	struct v4l2_m2m_ctx *m = c->fh.m2m_ctx;

	vb2_clear_last_buffer_dequeued(v4l2_m2m_get_dst_vq(m));
	WRITE_ONCE(c->draining, false);
	v4l2_m2m_clear_state(m);
	smp_store_release(&c->paused, false);
}

static int claim_stream(struct vb2_queue *q)
{
	struct context *c = vb2_get_drv_priv(q);

	if (mt6991_vcp_stopping())
		return -ESHUTDOWN;
	if (!q->is_output)
		return READ_ONCE(c->failed) ? -EIO : 0;
	/* One VCP instance owns both coherent pools until OUTPUT streamoff. */
	if (owner)
		return -EBUSY;
	owner = c;
	return 0;
}

static void release_stream(struct vb2_queue *q)
{
	if (q->is_output)
		owner = NULL;
}

static int stream_on(struct vb2_queue *q, unsigned int count)
{
	struct context *c = vb2_get_drv_priv(q);

	WRITE_ONCE(c->abort, false);
	if (q->is_output) {
		c->input_seq = 0;
		WRITE_ONCE(c->failed, false);
		resume_decoder(c);
	} else {
		guard(mutex)(&c->format_lock);

		c->output_seq = 0;
		if (READ_ONCE(c->paused))
			resume_decoder(c);
		if (c->pending_stop) {
			c->pending_stop = false;
			smp_store_release(&c->draining, true);
		}
		smp_store_release(&c->capture_on, true);
		check_capture_format(c);
	}
	wake_up(&c->wait);
	return 0;
}

static void stream_off(struct vb2_queue *q)
{
	struct context *c = vb2_get_drv_priv(q);
	struct v4l2_m2m_ctx *m = c->fh.m2m_ctx;
	struct vb2_v4l2_buffer *b;

	if (!c->keep_session)
		flush_work(&c->work);
	if (!q->is_output)
		WRITE_ONCE(c->capture_on, false);
	while ((b = q->is_output ? v4l2_m2m_src_buf_remove(m) : v4l2_m2m_dst_buf_remove(m)))
		v4l2_m2m_buf_done(b, VB2_BUF_STATE_ERROR);
	if (c->changing) {
		c->changing = false;
		/* A client may discard the old pictures as soon as it sees the
		 * event. Keep the pending AU and any explicit STOP boundary.
		 */
		if (!q->is_output && !c->failed)
			return;
		c->header = false;
	}
	if (!c->keep_session) {
		c->seeking = !c->failed && (c->header || c->seeking);
		if (!c->capture_on || c->failed || c->reconfigure)
			c->header = false;
	}
	if (q->is_output) {
		c->pending_stop = false;
		c->first_ready = false;
		c->first_len = 0;
		kvfree(c->first);
		c->first = NULL;
		if (!c->seeking)
			c->params_len = 0;
		c->queued = 0;
		WRITE_ONCE(c->failed, false);
	}
	if (c->reconfigure) {
		WRITE_ONCE(c->reconfigure, false);
		v4l2_m2m_clear_state(m);
	}
	if (!c->keep_session)
		resume_decoder(c);
}

static int reqbufs(struct file *file, void *priv, struct v4l2_requestbuffers *req)
{
	struct context *c = file_ctx(file);
	int ret = v4l2_m2m_ioctl_reqbufs(file, priv, req);

	/* STREAMOFF seeks within this stream. Replacing OUTPUT starts a new one. */
	if (!ret && req->type == OUTPUT) {
		c->header = false;
		c->seeking = false;
		c->params_len = 0;
	}
	return ret;
}

static int prepare_buf(struct file *file, void *priv, struct v4l2_buffer *b)
{
	/* A PREPARE without a payload covers the whole negotiated input slot.
	 * Direct QBUF still requires a nonempty AU. Use STOP for drain.
	 */
	if (b->type == OUTPUT && b->length == 1 && !b->m.planes[0].bytesused &&
	    !b->m.planes[0].data_offset)
		b->m.planes[0].bytesused = VDEC_PAYLOAD;
	return v4l2_m2m_ioctl_prepare_buf(file, priv, b);
}

static int stop_queue(struct file *file, void *priv, enum v4l2_buf_type type)
{
	struct context *c = file_ctx(file);
	struct v4l2_m2m_ctx *m = c->fh.m2m_ctx;
	struct vb2_queue *dst = v4l2_m2m_get_dst_vq(m);
	int ret;

	if (type == CAPTURE) {
		guard(mutex)(&c->format_lock);

		c->keep_session = c->reconfigure ||
			(dst->last_buffer_dequeued && READ_ONCE(c->paused));
	}
	if (!c->keep_session)
		return v4l2_m2m_streamoff(file, m, type);
	/* The worker is parked until CAPTURE restarts. Keep the parsed VSI. */
	ret = vb2_streamoff(dst, type);
	c->keep_session = false;
	return ret;
}

static const struct vb2_ops queue_ops = {
	.queue_setup = setup, .buf_prepare = prepare, .buf_queue = enqueue,
	.prepare_streaming = claim_stream, .unprepare_streaming = release_stream,
	.start_streaming = stream_on, .stop_streaming = stream_off,
};

static int init_queues(void *priv, struct vb2_queue *src, struct vb2_queue *dst)
{
	struct vb2_queue *q;
	int i, ret;

	for (i = 0; i < 2; i++) {
		q = i ? dst : src;
		q->type = i ? CAPTURE : OUTPUT;
		q->io_modes = VB2_MMAP;
		q->allow_zero_bytesused = !i;
		q->drv_priv = priv;
		q->buf_struct_size = sizeof(struct v4l2_m2m_buffer);
		q->ops = &queue_ops;
		q->mem_ops = &vb2_vmalloc_memops;
		q->timestamp_flags = V4L2_BUF_FLAG_TIMESTAMP_COPY;
		q->lock = &video_lock;
		q->dev = &video.dev;
		ret = vb2_queue_init(q);
		if (ret) {
			if (i)
				vb2_queue_release(src);
			return ret;
		}
	}
	return 0;
}

static int querycap(struct file *file, void *priv, struct v4l2_capability *cap)
{
	strscpy(cap->driver, "mt6991-vdec");
	strscpy(cap->card, "MT6991 VCP decoder");
	strscpy(cap->bus_info, "platform:mt6991-vdec");
	return 0;
}

static int enum_fmt(struct file *file, void *priv, struct v4l2_fmtdesc *f)
{
	if (f->type == OUTPUT && f->index <= 1) {
		f->pixelformat = f->index ? V4L2_PIX_FMT_HEVC : V4L2_PIX_FMT_H264;
		f->flags = V4L2_FMT_FLAG_COMPRESSED | V4L2_FMT_FLAG_DYN_RESOLUTION;
	} else if (f->type == CAPTURE && !f->index) {
		f->pixelformat = V4L2_PIX_FMT_NV12;
	} else {
		return -EINVAL;
	}
	return 0;
}

/* The visible NV12 picture can be smaller than a coded macroblock. */
static const struct v4l2_frmsize_stepwise frame_sizes = {
	.min_width = 64, .max_width = 1920, .step_width = 2,
	.min_height = 64, .max_height = 1088, .step_height = 2,
};

static int enum_framesizes(struct file *file, void *priv, struct v4l2_frmsizeenum *s)
{
	if (s->index || (s->pixel_format != V4L2_PIX_FMT_H264 &&
			 s->pixel_format != V4L2_PIX_FMT_HEVC &&
			 s->pixel_format != V4L2_PIX_FMT_NV12))
		return -EINVAL;
	s->type = V4L2_FRMSIZE_TYPE_STEPWISE;
	s->stepwise = frame_sizes;
	return 0;
}

static int get_fmt(struct file *file, void *priv, struct v4l2_format *f)
{
	struct context *c = file_ctx(file);

	guard(mutex)(&c->format_lock);
	f->fmt.pix_mp = f->type == OUTPUT ? c->src : c->dst;
	return 0;
}

static int try_fmt(struct file *file, void *priv, struct v4l2_format *f)
{
	struct v4l2_pix_format_mplane *p = &f->fmt.pix_mp;
	u32 fmt = p->pixelformat;

	if (f->type == CAPTURE)
		return get_fmt(file, priv, f);
	if (fmt != V4L2_PIX_FMT_HEVC)
		fmt = V4L2_PIX_FMT_H264;
	set_pix(p, fmt, ALIGN(clamp(p->width, frame_sizes.min_width, frame_sizes.max_width),
			      frame_sizes.step_width),
		ALIGN(clamp(p->height, frame_sizes.min_height, frame_sizes.max_height),
		      frame_sizes.step_height), p);
	return 0;
}

static int set_fmt(struct file *file, void *priv, struct v4l2_format *f)
{
	struct context *c = file_ctx(file);
	struct v4l2_m2m_ctx *m = c->fh.m2m_ctx;

	if (vb2_is_busy(v4l2_m2m_get_vq(m, f->type)))
		return -EBUSY;
	if (f->type == CAPTURE)
		return get_fmt(file, priv, f);
	if (vb2_is_busy(v4l2_m2m_get_dst_vq(m)))
		return -EBUSY;
	try_fmt(file, priv, f);
	c->src = f->fmt.pix_mp;
	c->stream.fourcc = c->src.pixelformat;
	set_pix(&c->dst, V4L2_PIX_FMT_NV12, c->src.width, c->src.height, &c->src);
	return 0;
}

static int selection(struct file *file, void *priv, struct v4l2_selection *sel)
{
	struct context *c = file_ctx(file);

	if (sel->type != V4L2_BUF_TYPE_VIDEO_CAPTURE && sel->type != CAPTURE)
		return -EINVAL;
	guard(mutex)(&c->format_lock);
	switch (sel->target) {
	case V4L2_SEL_TGT_CROP_BOUNDS:
		sel->r = (struct v4l2_rect){ 0, 0, c->src.width, c->src.height };
		return 0;
	case V4L2_SEL_TGT_CROP:
	case V4L2_SEL_TGT_CROP_DEFAULT:
	case V4L2_SEL_TGT_COMPOSE:
	case V4L2_SEL_TGT_COMPOSE_BOUNDS:
	case V4L2_SEL_TGT_COMPOSE_DEFAULT:
	case V4L2_SEL_TGT_COMPOSE_PADDED:
		break;
	default:
		return -EINVAL;
	}
	sel->r = (struct v4l2_rect){ 0, 0, c->dst.width, c->dst.height };
	return 0;
}

static int subscribe(struct v4l2_fh *fh, const struct v4l2_event_subscription *sub)
{
	if (sub->type == V4L2_EVENT_SOURCE_CHANGE)
		return v4l2_src_change_event_subscribe(fh, sub);
	if (sub->type == V4L2_EVENT_EOS)
		return v4l2_event_subscribe(fh, sub, 2, NULL);
	return v4l2_ctrl_subscribe_event(fh, sub);
}

/* CREATE_BUFS can mix buffers of different sizes in the same queue. */
static bool capture_fits(struct vb2_queue *q, u32 size)
{
	unsigned int i;

	for (i = 0; i < q->max_num_buffers; i++) {
		struct vb2_buffer *vb = vb2_get_buffer(q, i);

		if (vb && vb2_plane_size(vb, 0) < size)
			return false;
	}
	return true;
}

static int decoder_cmd(struct file *file, void *priv, struct v4l2_decoder_cmd *cmd)
{
	struct context *c = file_ctx(file);
	struct v4l2_m2m_ctx *m = c->fh.m2m_ctx;
	struct vb2_queue *src = v4l2_m2m_get_src_vq(m);
	struct vb2_queue *dst = v4l2_m2m_get_dst_vq(m);
	int ret = v4l2_m2m_ioctl_try_decoder_cmd(file, priv, cmd);

	if (ret || !vb2_is_streaming(src))
		return ret;
	if (READ_ONCE(c->failed))
		return -EIO;
	if (!vb2_is_streaming(dst)) {
		/* GStreamer can send STOP on a short clip before its capture
		 * thread receives SOURCE_CHANGE. Remember the queued AU boundary
		 * but don't start draining until both queues stream.
		 */
		if (cmd->cmd == V4L2_DEC_CMD_START)
			c->pending_stop = false;
		else if (!c->draining && !c->pending_stop && v4l2_m2m_num_src_bufs_ready(m)) {
			c->drain_seq = c->queued;
			c->pending_stop = true;
		}
		return 0;
	}
	if (cmd->cmd == V4L2_DEC_CMD_START) {
		guard(mutex)(&c->format_lock);

		if (c->changing)
			return -EBUSY;
		if (c->reconfigure) {
			if (!dst->last_buffer_dequeued ||
			    !capture_fits(dst, c->dst.plane_fmt[0].sizeimage))
				return -EBUSY;
			/* A smaller picture can reuse the current buffer set. This
			 * resumes implicit drain only, not a concurrent STOP.
			 */
			vb2_clear_last_buffer_dequeued(dst);
			v4l2_m2m_clear_state(m);
			WRITE_ONCE(c->capture_width, c->dst.width);
			WRITE_ONCE(c->capture_height, c->dst.height);
			smp_store_release(&c->reconfigure, false);
			wake_up(&c->wait);
			return 0;
		}
	}
	if (c->draining) {
		/* vb2 counts queued buffers through DQBUF, including completed AUs. */
		if (!dst->last_buffer_dequeued || c->queued - src->queued_count != c->drain_seq)
			return -EBUSY;
		if (cmd->cmd == V4L2_DEC_CMD_STOP)
			return 0;
		resume_decoder(c);
	} else if (cmd->cmd == V4L2_DEC_CMD_STOP) {
		c->drain_seq = c->queued;
		smp_store_release(&c->draining, true);
	}
	wake_up(&c->wait);
	v4l2_m2m_try_schedule(m);
	return 0;
}

static const struct v4l2_ioctl_ops ioctls = {
	.vidioc_querycap = querycap,
	.vidioc_enum_framesizes = enum_framesizes,
	.vidioc_enum_fmt_vid_out = enum_fmt, .vidioc_enum_fmt_vid_cap = enum_fmt,
	.vidioc_try_fmt_vid_out_mplane = try_fmt, .vidioc_try_fmt_vid_cap_mplane = try_fmt,
	.vidioc_g_fmt_vid_out_mplane = get_fmt, .vidioc_g_fmt_vid_cap_mplane = get_fmt,
	.vidioc_s_fmt_vid_out_mplane = set_fmt, .vidioc_s_fmt_vid_cap_mplane = set_fmt,
	.vidioc_g_selection = selection,
	.vidioc_reqbufs = reqbufs, .vidioc_querybuf = v4l2_m2m_ioctl_querybuf,
	.vidioc_create_bufs = v4l2_m2m_ioctl_create_bufs,
	.vidioc_remove_bufs = v4l2_m2m_ioctl_remove_bufs,
	.vidioc_prepare_buf = prepare_buf, .vidioc_expbuf = v4l2_m2m_ioctl_expbuf,
	.vidioc_qbuf = v4l2_m2m_ioctl_qbuf, .vidioc_dqbuf = v4l2_m2m_ioctl_dqbuf,
	.vidioc_streamon = v4l2_m2m_ioctl_streamon, .vidioc_streamoff = stop_queue,
	.vidioc_decoder_cmd = decoder_cmd, .vidioc_try_decoder_cmd = v4l2_m2m_ioctl_try_decoder_cmd,
	.vidioc_subscribe_event = subscribe, .vidioc_unsubscribe_event = v4l2_event_unsubscribe,
};

static int video_open(struct file *file)
{
	struct context *c;
	int ret;

	c = kzalloc(sizeof(*c), GFP_KERNEL);
	if (!c)
		return -ENOMEM;
	mutex_init(&c->format_lock);
	init_waitqueue_head(&c->wait);
	INIT_WORK(&c->work, decode_work);
	c->stream = (struct vdec_stream) {
		.fourcc = V4L2_PIX_FMT_H264, .next = next_input, .consumed = input_done,
		.cancelled = cancelled, .drained = drain_complete,
		.format = got_format, .output = next_output, .display = output_done,
	};
	set_pix(&c->src, V4L2_PIX_FMT_H264, 640, 360, &c->src);
	set_pix(&c->dst, V4L2_PIX_FMT_NV12, 640, 360, &c->src);
	v4l2_fh_init(&c->fh, &video);
	v4l2_ctrl_handler_init(&c->controls, 1);
	v4l2_ctrl_new_std(&c->controls, NULL, V4L2_CID_MIN_BUFFERS_FOR_CAPTURE, 2, 2, 1, 2);
	ret = c->controls.error;
	if (ret)
		goto free;
	c->fh.ctrl_handler = &c->controls;
	c->fh.m2m_ctx = v4l2_m2m_ctx_init(engine, c, init_queues);
	if (IS_ERR(c->fh.m2m_ctx)) {
		ret = PTR_ERR(c->fh.m2m_ctx);
		goto free;
	}
	c->fh.m2m_ctx->ignore_cap_streaming = true;
	v4l2_m2m_set_src_buffered(c->fh.m2m_ctx, true);
	v4l2_m2m_set_dst_buffered(c->fh.m2m_ctx, true);
	v4l2_fh_add(&c->fh, file);
	return 0;
free:
	v4l2_ctrl_handler_free(&c->controls);
	v4l2_fh_exit(&c->fh);
	kfree(c);
	return ret;
}

static int video_close(struct file *file)
{
	struct context *c = file_ctx(file);

	guard(mutex)(&video_lock);
	cancel_job(c);
	v4l2_m2m_ctx_release(c->fh.m2m_ctx);
	flush_work(&c->work);
	v4l2_fh_del(&c->fh, file);
	v4l2_ctrl_handler_free(&c->controls);
	v4l2_fh_exit(&c->fh);
	kfree(c->params);
	kfree(c);
	return 0;
}

static __poll_t video_poll(struct file *file, poll_table *wait)
{
	struct context *c = file_ctx(file);
	struct v4l2_m2m_ctx *m = c->fh.m2m_ctx;
	struct vb2_queue *src = v4l2_m2m_get_src_vq(m);
	struct vb2_queue *dst = v4l2_m2m_get_dst_vq(m);
	__poll_t mask;

	guard(mutex)(&video_lock);
	mask = v4l2_m2m_poll(file, m, wait);
	/* During drain, userspace may hold every CAPTURE buffer and have
	 * reclaimed all OUTPUT buffers. Keep the poll waiter for the delayed
	 * pictures and LAST until the compositor returns a buffer.
	 */
	if ((mask & EPOLLERR) && READ_ONCE(c->draining) && !cancelled(&c->stream) &&
	    vb2_is_streaming(src) && vb2_is_streaming(dst) && !src->error && !dst->error &&
	    list_empty(&src->queued_list) && list_empty(&dst->queued_list))
		mask &= ~EPOLLERR;
	return mask;
}

static const struct v4l2_file_operations fops = {
	.owner = THIS_MODULE, .open = video_open, .release = video_close,
	.poll = video_poll, .mmap = v4l2_m2m_fop_mmap, .unlocked_ioctl = video_ioctl2,
};

int mt6991_video_register(void)
{
	int ret = v4l2_device_register(NULL, &v4l2);

	if (ret)
		return ret;
	engine = v4l2_m2m_init(&jobs);
	if (IS_ERR(engine)) {
		ret = PTR_ERR(engine);
		goto unregister;
	}
	strscpy(video.name, "MT6991 VCP decoder");
	video.v4l2_dev = &v4l2;
	video.fops = &fops;
	video.ioctl_ops = &ioctls;
	video.release = video_device_release_empty;
	video.lock = &video_lock;
	video.vfl_dir = VFL_DIR_M2M;
	video.device_caps = V4L2_CAP_VIDEO_M2M_MPLANE | V4L2_CAP_STREAMING;
	ret = video_register_device(&video, VFL_TYPE_VIDEO, 32);
	if (!ret) {
		pr_info("registered /dev/%s\n", video_device_node_name(&video));
		return 0;
	}
	v4l2_m2m_release(engine);
unregister:
	v4l2_device_unregister(&v4l2);
	return ret;
}

void mt6991_video_unregister(void)
{
	video_unregister_device(&video);
	v4l2_m2m_release(engine);
	v4l2_device_unregister(&v4l2);
}
