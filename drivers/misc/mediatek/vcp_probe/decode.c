// SPDX-License-Identifier: GPL-2.0
/* MT6991 VCP decoder protocol, MM21 surfaces and optional sequence diagnostic. */
#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt
#include <linux/dma-mapping.h>
#include <linux/ctype.h>
#include <linux/fs.h>
#include <linux/iopoll.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/slab.h>
#include <linux/unaligned.h>
#include <linux/videodev2.h>
#include <linux/vmalloc.h>
#include "codec.h"
#include "decode.h"
#include "hfrp.h"

#define DEC_INIT	0xa000
#define DEC_START	0xa001
#define DEC_DEINIT	0xa002
#define DEC_RESET	0xa003
#define DEC_PARAM	0xa004
#define DEC_FRAME	0xa005
#define DEC_POWER	0xa103
#define SMI_GET		0
#define SMI_PUT		2
#define VDEC_CORE	0
#define VDEC_LAT	1
#define DEC_PUT		0xc000
#define DEC_ALLOC	0xc005
#define DEC_FREE	0xc006
#define DEC_CHECK	0xc008
#define DEC_PUT_ASYNC	0xe000
#define COMPRESSED_MODE	2
#define COMPRESSED_OFF	2
#define CODEC_H264	1
#define CODEC_HEVC	2
#define SESSION		0xdec010ULL
#define FRAME_BASE	0xfb0000ULL
#define BS_COOKIE	0xba0000ULL
#define MAX_FRAMES	16
#define MAX_UNITS	128
#define MAX_OUTPUT	SZ_64M
#define RING_SIZE	64
#define COMMON		1
#define RESOURCE	2
#define RX_PIN		9
#define BS_SLOTS	(BS_BYTES / VDEC_SLOT_SIZE)

static bool diagnostic;
module_param(diagnostic, bool, 0400);
MODULE_PARM_DESC(diagnostic, "Use the bounded sequence misc device instead of V4L2");

static unsigned int step = 3;
module_param(step, uint, 0400);
MODULE_PARM_DESC(step, "1 init/deinit, 2 parse header, 3 decode and drain");

static unsigned int codec = CODEC_H264;
module_param(codec, uint, 0400);
MODULE_PARM_DESC(codec, "1 H.264, 2 HEVC");

/* MT6991 vdec_ipi_msg.h. Both requests and replies use 64-bit instances. */
struct packet {
	__le32 service, len;
	__le32 id, ctx;
	__le64 instance;
	union {
		__le32 args[12];
		struct {
			__le32 status, reserved;
			union {
				__le64 vsi;
				struct {
					__le32 type, bytes;
					__le64 iova, pa, cookie;
				} mem;
				struct {
					__le64 cookie, y, uv, general;
					__le32 size, index;
				} fb;
			};
		};
	};
};

struct ring {
	__le32 read, write, count, pad;
};

struct fb_entry {
	__le64 cookie, timestamp;
	__le16 field, type;
	__le32 flags;
};

struct frame_ring {
	struct fb_entry entries[RING_SIZE];
	struct ring ring;
};

struct dec_info {
	__le32 dpb, changed;
	__le64 bs, bs_fd, bs_uncached, fb[8], fd[8], bs_cookie, fb_cookie;
	__le32 planes, index, errors, hw_error[4], pad;
	__le64 timestamp;
};

struct picture {
	__le32 width, height, stride, rows, size[8], depth, layout, fourcc, field;
};

struct vsi {
	__le64 bs[RING_SIZE];
	struct ring free_bs;
	struct frame_ring free_fb, display;
	u8 params[80];
	struct dec_info dec;
	struct picture pic;
	u8 color[72];
	__le32 left, top, width, height, interval[2], aspect, fixed, interlaced, codec;
	u8 driven, async, low_power, group, hint;
	u8 paths[512];
	__le64 general;
	__le32 general_fd, general_bytes;
	__le64 meta;
	__le32 meta_fd, meta_bytes, blocked;
};

static_assert(sizeof(struct packet) == 72);
static_assert(offsetof(struct packet, mem) == 32);
static_assert(offsetof(struct vsi, dec) == 3712);
static_assert(offsetof(struct vsi, pic) == 3928);
static_assert(offsetof(struct vsi, driven) == 4104);

struct surface {
	u32 y, uv;
	bool busy, displayed;
	struct list_head pending;
	u64 cookie;
	struct vdec_metadata meta;
};

struct access_unit {
	u32 offset, bytes, capacity;
};

struct decoder {
	struct vdec_link *link;
	struct vdec_stream *stream;
	u32 codec_id, level;
	u64 slots[BS_SLOTS];
	struct vsi *vsi;
	__le64 instance;
	struct surface frames[MAX_FRAMES];
	struct list_head pending;
	struct access_unit units[MAX_UNITS];
	u32 nunits;
	u32 nframes, display, sw_used, hw_used, hw_bytes, returned_bs;
	typeof(((struct packet *)0)->mem) work[128];
	u32 allocated;
	void *input, *output;
	size_t bytes, length, capacity;
	struct vdec_format format;
	u32 stride, rows;
	bool discard, header_returned, res_change;
};

static int transmit(struct decoder *d, struct packet *p)
{
	void __iomem *box = d->link->box;
	u32 busy;
	int ret;

	ret = readl_poll_timeout(box + MBOX_SET, busy, !(busy & BIT(0)), 10, 50000);
	if (ret)
		return ret;
	dma_wmb();
	__iowrite32_copy(box, p, sizeof(*p) / 4);
	writel(BIT(0), box + MBOX_SET);
	return readl_poll_timeout(box + MBOX_SET, busy, !(busy & BIT(0)), 10, 50000);
}

static int memory(struct decoder *d, struct packet *p)
{
	u32 type = le32_to_cpu(p->mem.type), bytes = le32_to_cpu(p->mem.bytes);
	u32 *used = type ? &d->hw_used : &d->sw_used;
	u32 limit = type ? d->hw_bytes : SW_BYTES - BS_BYTES;
	u64 base = type ? VDE_WORK : VCP_WORK;
	u64 cookie = le64_to_cpu(p->mem.cookie);

	if (le32_to_cpu(p->len) != 64 || type > 3 || !bytes)
		return -EPROTO;
	if (le32_to_cpu(p->id) == DEC_FREE) {
		if (!cookie || cookie > d->allocated ||
		    memcmp(&d->work[cookie - 1], &p->mem, sizeof(p->mem)))
			return -EINVAL;
		d->work[cookie - 1].cookie = 0;
		return 0;
	}
	/* Delay reuse of work memory until both firmware cores have reset. */
	if (d->allocated >= ARRAY_SIZE(d->work) || bytes > limit - *used)
		return -ENOMEM;
	p->mem.iova = cpu_to_le64(base + *used);
	p->mem.pa = p->mem.iova;
	p->mem.cookie = cpu_to_le64(d->allocated + 1);
	d->work[d->allocated++] = p->mem;
	*used += PAGE_ALIGN(bytes);
	pr_info("work type=%u bytes=%u iova=%llx\n", type, bytes, le64_to_cpu(p->mem.iova));
	return 0;
}

static int capture(struct decoder *d, struct surface *s);

static int return_bitstream(struct decoder *d, u64 cookie)
{
	u32 i;

	/* The parse submission shares the first picture but has its own ID. */
	if (cookie == BS_COOKIE && !d->header_returned) {
		d->header_returned = true;
		return 0;
	}
	if (!d->stream) {
		/* Diagnostic inputs remain mapped until both cores stop. */
		if (cookie > BS_COOKIE && cookie <= BS_COOKIE + d->nunits)
			d->returned_bs++;
		return 0;
	}
	for (i = 0; i < BS_SLOTS; i++) {
		if (cookie && d->slots[i] == cookie) {
			d->slots[i] = 0;
			d->returned_bs++;
			return 0;
		}
	}
	pr_err("invalid bitstream cookie=%llx after %u inputs\n", cookie, d->nunits);
	return -EPROTO;
}

static int collect(struct decoder *d)
{
	struct vsi *v = d->vsi;
	struct ring *rings[] = { &v->display.ring, &v->free_fb.ring, &v->free_bs };
	u32 free_wr = le32_to_cpu(READ_ONCE(v->free_fb.ring.write));
	unsigned int i;

	/* A second frame can arrive while detiling. Only release buffers already
	 * committed before the display snapshot, never a newer batch of frames.
	 */
	dma_rmb();
	for (i = 0; i < ARRAY_SIZE(rings); i++) {
		struct ring *r = rings[i];
		u32 rd = le32_to_cpu(READ_ONCE(r->read));
		u32 wr = i == 1 ? free_wr : le32_to_cpu(READ_ONCE(r->write));

		if (rd >= RING_SIZE || wr >= RING_SIZE)
			return -EPROTO;
		if (rd == wr)
			continue;
		dma_rmb();
		while (rd != wr) {
			if (i < 2) {
				struct frame_ring *frames = i ? &v->free_fb : &v->display;
				struct fb_entry *f = &frames->entries[rd];
				u64 cookie = le64_to_cpu(f->cookie);
				u32 idx = (cookie - FRAME_BASE) % MAX_FRAMES;
				struct surface *s = &d->frames[idx];

				if (idx >= d->nframes || !s->busy || cookie != s->cookie) {
					pr_err("ring=%u rd=%u wr=%u cookie=%llx expected=%llx busy=%u\n",
					       i, rd, wr, cookie, s->cookie, s->busy);
					return -EPROTO;
				}
				if (i) {
					s->busy = false;
				} else if (!d->discard) {
					pr_debug("display cookie=%llx ts=%llu type=%u flags=%x\n",
						cookie, le64_to_cpu(f->timestamp),
						le16_to_cpu(f->type), le32_to_cpu(f->flags));
					if (s->displayed)
						return -EPROTO;
					s->displayed = true;
					list_add_tail(&s->pending, &d->pending);
				}
			} else if (return_bitstream(d, le64_to_cpu(v->bs[rd]))) {
				return -EPROTO;
			}
			rd = (rd + 1) % RING_SIZE;
		}
		WRITE_ONCE(r->read, cpu_to_le32(rd));
		WRITE_ONCE(r->count, cpu_to_le32((le32_to_cpu(READ_ONCE(r->write)) + RING_SIZE - rd) % RING_SIZE));
	}
	return 0;
}

static int callback(struct decoder *d, struct packet *p)
{
	u32 id = le32_to_cpu(p->id);
	int ret;

	switch (id) {
	case DEC_ALLOC:
	case DEC_FREE:
		ret = memory(d, p);
		if (ret && id == DEC_ALLOC)
			p->mem.iova = p->mem.pa = p->mem.cookie = 0;
		break;
	case DEC_CHECK:
		/* Firmware tries each codec until the host confirms a match. */
		p->status = cpu_to_le32(le32_to_cpu(p->args[2]) == d->codec_id && !p->status ? 0 : -1);
		p->id = cpu_to_le32(id + 0x1000);
		p->ctx = cpu_to_le32(1);
		return transmit(d, p);
	case DEC_PUT:
	case DEC_PUT_ASYNC:
		ret = d->vsi ? collect(d) : -EPROTO;
		if (id == DEC_PUT_ASYNC)
			return ret;
		break;
	default:
		return -EOPNOTSUPP;
	}
	p->id = cpu_to_le32(id + 0x1000);
	p->ctx = cpu_to_le32(1);
	p->service = cpu_to_le32(COMMON);
	p->status = cpu_to_le32(ret);
	return transmit(d, p) ?: ret;
}

static void vcp_last_log(void)
{
	void __iomem *box = ioremap(0x31ba0000, 0x110);
	void __iomem *sram;
	u32 buf, write, size, n, end, i, pos = 0;
	char line[192];

	if (!box)
		return;
	if (readl(box + 64) != 0x4c4f4701)
		goto unmap;
	buf = readl(box + 72);
	write = readl(box + 80);
	size = readl(box + 84);
	pr_info("VCP LOG buf=%x write=%x size=%x\n", buf, write, size);
	if (!size || size > 0x60000 || buf > 0x60000 - size || write > 0x5fffc || write % 4)
		goto unmap;
	sram = ioremap(0x31800000, 0x60000);
	if (!sram)
		goto unmap;
	end = readl(sram + write);
	if (end < size) {
		n = min(size, 12288U);
		for (i = 0; i < n; i++) {
			u8 c = readb(sram + buf + (end + size - n + i) % size);

			if (isprint(c))
				line[pos++] = c;
			if (pos && (c == '\n' || pos == sizeof(line) || i == n - 1)) {
				pr_info("FW %.*s\n", (int)pos, line);
				pos = 0;
			}
		}
	}
	iounmap(sram);
unmap:
	iounmap(box);
}

static int receive(struct decoder *d, struct packet *p)
{
	void __iomem *box = d->link->box;
	u32 len, service;

	if (!(readl(box + MBOX_CLR) & BIT(RX_PIN)))
		return -EAGAIN;
	__ioread32_copy(p, box + RX_PIN * 8, sizeof(*p) / 4);
	writel(BIT(RX_PIN), box + MBOX_CLR);
	dma_rmb();
	len = le32_to_cpu(p->len);
	service = le32_to_cpu(p->service);
	pr_debug("rx %u id=%x len=%u ctx=%x inst=%llx status=%d data=%x/%x\n",
		 service, le32_to_cpu(p->id), len, le32_to_cpu(p->ctx), le64_to_cpu(p->instance),
		 le32_to_cpu(p->status), le32_to_cpu(p->args[2]), le32_to_cpu(p->args[3]));
	if ((service != COMMON && service != RESOURCE) || len < 24 || len > 64 ||
	    le64_to_cpu(p->instance) != SESSION)
		return -EPROTO;
	return 0;
}

static int service_pending(struct decoder *d)
{
	struct packet p;
	int ret;

	if (d->stream && d->stream->cancelled(d->stream))
		return -ECANCELED;
	ret = receive(d, &p);
	if (ret == -EAGAIN)
		return collect(d);
	if (ret)
		return ret;
	if (le32_to_cpu(p.len) < 40)
		return -EPROTO;
	return callback(d, &p);
}

/* Only wait for CAPTURE between commands. Firmware can release a surface
 * before the player takes it, or post another notification during a pause.
 */
static int deliver_frames(struct decoder *d)
{
	while (!list_empty(&d->pending)) {
		struct surface *s = list_first_entry(&d->pending, struct surface, pending);
		int ret = capture(d, s);

		if (ret)
			return ret;
		list_del_init(&s->pending);
	}
	return 0;
}

static int collect_frames(struct decoder *d)
{
	return collect(d) ?: deliver_frames(d);
}

static int command(struct decoder *d, u32 id, struct packet *p)
{
	ktime_t start = ktime_get();
	bool sampled = false;
	u32 size = id == DEC_START ? 40 : (id == DEC_FRAME || id == DEC_PARAM) ? 64 : 24;
	int ret, error = 0;

	if (id == DEC_POWER)
		size = 48;
	p->service = cpu_to_le32(id == DEC_FRAME ? RESOURCE : COMMON);
	p->len = cpu_to_le32(size);
	p->id = cpu_to_le32(id);
	p->ctx = cpu_to_le32(1);
	p->instance = id == DEC_INIT || id == DEC_POWER ? cpu_to_le64(SESSION) : d->instance;
	pr_debug("tx id=%x arg=%x/%x\n", id, le32_to_cpu(p->args[0]), le32_to_cpu(p->args[1]));
	ret = transmit(d, p);
	if (ret)
		return ret;
	while (ktime_ms_delta(ktime_get(), start) < 2400) {
		u32 rx, len;

		ret = receive(d, p);
		if (ret == -EAGAIN) {
			if (!sampled && ktime_ms_delta(ktime_get(), start) > 80) {
				sampled = true;
				vcp_last_log();
			}
			usleep_range(20, 50);
			continue;
		}
		if (ret)
			return ret;
		rx = le32_to_cpu(p->id);
		len = le32_to_cpu(p->len);
		if (rx == id + 0x1000) {
			if (id == DEC_INIT && len != 32)
				return -EPROTO;
			return p->status ? -EREMOTEIO : error;
		}
		if (len < 40)
			return -EPROTO;
		if (error && rx == DEC_PUT_ASYNC)
			continue;
		ret = callback(d, p);
		if (ret == -EOPNOTSUPP || ret == -ETIMEDOUT)
			return ret;
		if (ret && !error)
			error = ret;
	}
	if (d->vsi)
		pr_err("timeout %x free_bs=%u/%u free_fb=%u/%u display=%u/%u blocked=%x\n",
		       id, d->vsi->free_bs.read, d->vsi->free_bs.write,
		       d->vsi->free_fb.ring.read, d->vsi->free_fb.ring.write,
		       d->vsi->display.ring.read, d->vsi->display.ring.write, d->vsi->blocked);
	vcp_last_log();
	return -ETIMEDOUT;
}

static int power(struct decoder *d, u32 hw, u32 op)
{
	struct packet p = {};
	int ret;

	p.args[2] = cpu_to_le32(0xdec020 + hw);
	p.args[4] = cpu_to_le32(op);
	p.args[5] = cpu_to_le32(hw);
	ret = command(d, DEC_POWER, &p);
	pr_info("power hw=%u op=%u rpc=%d result=%d\n", hw, op, ret, le32_to_cpu(p.args[6]));
	if (ret)
		return ret;
	if (le32_to_cpu(p.len) != 48 || le32_to_cpu(p.args[2]) != 0xdec020 + hw ||
	    (s32)le32_to_cpu(p.args[6]) < 0)
		return -EPROTO;
	return 0;
}

static int wait_for_buffer(struct decoder *d, bool bitstream)
{
	ktime_t deadline = ktime_add_ms(ktime_get(), 500);
	u32 i;
	int ret;

	for (;;) {
		if (bitstream) {
			for (i = 0; i < BS_SLOTS; i++) {
				u32 slot = (d->nunits + i) % BS_SLOTS;

				if (!d->slots[slot])
					return slot;
			}
		} else {
			for (i = 0; i < d->nframes; i++)
				if (!d->frames[i].busy && list_empty(&d->frames[i].pending))
					return i;
		}
		if (ktime_after(ktime_get(), deadline)) {
			pr_err("no free %s after %u inputs, returned_bs=%u displayed=%u\n",
			       bitstream ? "bitstream" : "surface", d->nunits,
			       d->returned_bs, d->display);
			return -ENOBUFS;
		}
		usleep_range(100, 200);
		ret = service_pending(d);
		if (ret)
			return ret;
		if (!list_empty(&d->pending)) {
			ktime_t before = ktime_get();

			ret = deliver_frames(d);
			if (ret)
				return ret;
			deadline = ktime_add(deadline, ktime_sub(ktime_get(), before));
		}
	}
}

static int read_format(const struct vsi *v, struct vdec_format *fmt)
{
	u32 w = le32_to_cpu(v->pic.width), h = le32_to_cpu(v->pic.height);
	u32 crop_w = le32_to_cpu(v->width), crop_h = le32_to_cpu(v->height);

	if (!w || !h || w > 4096 || h > 4096 || w % 2 || h % 2 || v->left || v->top)
		return -EOPNOTSUPP;
	if (crop_w || crop_h) {
		if (!crop_w || !crop_h || crop_w % 2 || crop_h % 2 || crop_w > w || crop_h > h)
			return -ERANGE;
	}
	*fmt = (struct vdec_format){ w, h, crop_w ?: w, crop_h ?: h };
	return 0;
}

static int start(struct decoder *d, bool parse, u32 unit, const struct vdec_metadata *meta)
{
	struct dec_info *dec = &d->vsi->dec;
	struct access_unit *au = &d->units[d->stream ? unit % BS_SLOTS : unit];
	struct packet p = {};
	int ret;

	dec->bs = cpu_to_le64(VCP_BS + au->offset);
	dec->bs_cookie = cpu_to_le64(BS_COOKIE + unit + !parse);
	dec->timestamp = cpu_to_le64(meta->timestamp);
	dec->planes = cpu_to_le32(2);
	if (!d->vsi->driven) {
		dec->index = cpu_to_le32(0xff);
		dec->fb_cookie = 0;
		if (!parse) {
			struct surface *s;
			int i = wait_for_buffer(d, false);

			if (i < 0)
				return i;
			s = &d->frames[i];
			s->busy = true;
			s->displayed = false;
			s->meta = *meta;
			s->cookie = FRAME_BASE + (u64)unit * MAX_FRAMES + i;
			dec->index = cpu_to_le32(i);
			dec->fb_cookie = cpu_to_le64(s->cookie);
			dec->fb[0] = cpu_to_le64(VDE_WORK + s->y);
			dec->fb[1] = cpu_to_le64(VDE_WORK + s->uv);
			d->vsi->general_fd = cpu_to_le32(-1);
		}
	}
	if (d->stream && !parse)
		d->slots[au->offset / VDEC_SLOT_SIZE] = le64_to_cpu(dec->bs_cookie);
	p.args[0] = cpu_to_le32(au->bytes);
	p.args[1] = cpu_to_le32(au->capacity);
	ret = command(d, DEC_START, &p);
	pr_debug("START parse=%d result=%d changed=%x errors=%x hw=%x/%x dpb=%u driven=%u async=%u\n",
		parse, ret, le32_to_cpu(dec->changed), le32_to_cpu(dec->errors),
		le32_to_cpu(dec->hw_error[0]), le32_to_cpu(dec->hw_error[1]),
		le32_to_cpu(dec->dpb), d->vsi->driven, d->vsi->async);
	if (ret)
		return ret;
	if (le32_to_cpu(dec->changed) & (BIT(2) | BIT(3)) || dec->errors ||
	    dec->hw_error[0] || dec->hw_error[1])
		return -EBADMSG;
	if (!parse && (le32_to_cpu(dec->changed) & BIT(0))) {
		struct vdec_format next;

		/* VDEC_RES_CHANGE leaves the new AU unconsumed. Don't retry a
		 * sequence that cannot decode even its first parsed picture.
		 */
		if (!d->stream || !unit)
			return -EOPNOTSUPP;
		/* Publish the new geometry before draining. Old surfaces still
		 * use the geometry captured when they were allocated.
		 */
		ret = read_format(d->vsi, &next);
		if (ret)
			return ret;
		ret = d->stream->format(d->stream, &next, true);
		if (ret)
			return ret;
		d->res_change = true;
	} else if (!parse && (le32_to_cpu(dec->changed) & BIT(4))) {
		return -EOPNOTSUPP;
	}
	return collect_frames(d);
}

static int prepare_frames(struct decoder *d)
{
	struct picture *p = &d->vsi->pic;
	struct vdec_format *fmt = &d->format;
	u32 dpb = le32_to_cpu(d->vsi->dec.dpb);
	u32 y = le32_to_cpu(p->size[0]), uv = le32_to_cpu(p->size[1]);
	u8 driven = d->vsi->driven;
	u32 i, count, frame_bytes, required;
	int ret;

	ret = read_format(d->vsi, fmt);
	if (ret)
		return ret;
	d->stride = le32_to_cpu(p->stride);
	d->rows = le32_to_cpu(p->rows);
	pr_info("picture=%ux%u buffer=%ux%u planes=%u/%u fmt=%p4cc depth=%u layout=%x crop=%u,%u %ux%u\n",
		fmt->coded_w, fmt->coded_h, d->stride, d->rows, y, uv, &p->fourcc,
		le32_to_cpu(p->depth), le32_to_cpu(p->layout), le32_to_cpu(d->vsi->left),
		le32_to_cpu(d->vsi->top), le32_to_cpu(d->vsi->width), le32_to_cpu(d->vsi->height));
	if (fmt->coded_w > d->stride || fmt->coded_h > d->rows ||
	    d->stride > 4096 || d->rows > 4096 || d->stride % 16 || d->rows % 32 ||
	    le32_to_cpu(p->fourcc) != V4L2_PIX_FMT_MM21 || le32_to_cpu(p->depth) != 8 ||
	    y != d->stride * d->rows || uv != y / 2 || (driven && driven != 2) ||
	    !dpb || dpb > MAX_FRAMES - 2)
		return -EOPNOTSUPP;
	if (d->level == 2)
		return 0;
	if (driven && (d->stream || d->nunits > 1))
		return -EOPNOTSUPP;
	if (!d->stream) {
		d->capacity = (size_t)fmt->width * fmt->height * 3 / 2 * d->nunits;
		if (d->capacity > MAX_OUTPUT)
			return -E2BIG;
		d->output = kvmalloc(d->capacity, GFP_KERNEL);
		if (!d->output)
			return -ENOMEM;
	}
	frame_bytes = PAGE_ALIGN(y) + PAGE_ALIGN(uv);
	count = min_t(u32, MAX_FRAMES, (d->hw_bytes - d->hw_used) / frame_bytes);
	required = d->stream || driven ? dpb + 2 : min(d->nunits, dpb + 2);
	if (count < required) {
		pr_err("insufficient surfaces: available=%u required=%u work=%u frame=%u pool=%u\n",
		       count, required, d->hw_used, frame_bytes, d->hw_bytes);
		return -ENOSPC;
	}
	if (!d->stream)
		count = driven ? dpb + 2 : min3(d->nunits, dpb + 5, count);
	pr_info("surfaces=%u dpb=%u work=%u frame=%u pool=%u\n",
		count, dpb, d->hw_used, frame_bytes, d->hw_bytes);
	for (i = 0; i < count; i++) {
		struct packet pkt = {};
		struct surface *s = &d->frames[i];

		INIT_LIST_HEAD(&s->pending);
		s->y = d->hw_used;
		s->uv = s->y + PAGE_ALIGN(y);
		d->hw_used = s->uv + PAGE_ALIGN(uv);
		d->nframes++;
		if (!driven)
			continue;
		s->busy = true;
		s->cookie = FRAME_BASE + i;
		pkt.fb.cookie = cpu_to_le64(s->cookie);
		pkt.fb.y = cpu_to_le64(VDE_WORK + s->y);
		pkt.fb.uv = cpu_to_le64(VDE_WORK + s->uv);
		pkt.fb.general = cpu_to_le64(-1);
		pkt.fb.index = cpu_to_le32(i);
		ret = command(d, DEC_FRAME, &pkt);
		if (ret)
			return ret;
	}
	return 0;
}

static void detile(u8 *out, u32 pitch, const u8 *src, u32 width, u32 height, u32 stride, u32 tile)
{
	u32 x, y;

	for (y = 0; y < height; y++) {
		u32 row = y / tile * stride * tile + (y % tile) * 16;

		for (x = 0; x < width; x += 16)
			memcpy(out + x, src + row + x * tile, min(16U, width - x));
		if (pitch > width)
			memset(out + width, 0, pitch - width);
		out += pitch;
	}
}

static int capture(struct decoder *d, struct surface *s)
{
	u32 w = d->format.width, h = d->format.height;
	u32 pitch = d->stream ? vdec_nv12_pitch(w) : w;
	u32 luma = pitch * h;
	u32 size = luma + luma / 2;
	void *out;

	if (d->discard)
		return 0;
	if (d->stream) {
		for (;;) {
			int ret;

			out = d->stream->output(d->stream, size);
			if (out != ERR_PTR(-EAGAIN))
				break;
			ret = service_pending(d);
			if (ret)
				return ret;
		}
		if (IS_ERR(out)) {
			d->discard = true;
			return PTR_ERR(out);
		}
	} else {
		if (size > d->capacity - d->length)
			return -EOVERFLOW;
		out = d->output + d->length;
	}
	dma_rmb();
	detile(out, pitch, d->link->hw + s->y, w, h, d->stride, 32);
	detile(out + luma, pitch, d->link->hw + s->uv, w, h / 2, d->stride, 16);
	d->display++;
	d->length += size;
	if (d->stream)
		d->stream->display(d->stream, size, &s->meta);
	return 0;
}

/* Userspace prefixes each Annex B access unit with a little-endian length.
 * Keep all access units mapped so asynchronous LAT never reads recycled data.
 */
static int unpack(struct decoder *d)
{
	u32 used = 0, pos = 0, capacity = 0, i;

	while (pos < d->bytes) {
		struct access_unit *au;
		u32 bytes;

		if (d->bytes - pos < 4 || d->nunits == MAX_UNITS)
			return -EINVAL;
		bytes = get_unaligned_le32(d->input + pos);
		pos += 4;
		if (!bytes || bytes > d->bytes - pos)
			return -EINVAL;
		capacity = max(capacity, ALIGN(bytes + 128, 512));
		au = &d->units[d->nunits++];
		au->offset = pos;
		au->bytes = bytes;
		pos += bytes;
	}
	if (capacity > BS_BYTES / d->nunits)
		return -E2BIG;
	for (i = 0; i < d->nunits; i++) {
		struct access_unit *au = &d->units[i];

		memcpy(d->link->sw + used, d->input + au->offset, au->bytes);
		au->offset = used;
		au->capacity = capacity;
		used += capacity;
	}
	return 0;
}

static int stream_input(struct decoder *d, struct vdec_metadata *meta)
{
	struct vdec_stream *stream = d->stream;
	u32 slot = d->nunits % BS_SLOTS;
	struct access_unit *au = &d->units[slot];
	void *src;
	int ret;

	for (;;) {
		ret = stream->next(stream, &src, &au->bytes, meta);
		if (ret != -EAGAIN)
			break;
		if (d->vsi) {
			ret = service_pending(d) ?: deliver_frames(d);
			if (ret)
				return ret;
		}
	}
	if (ret <= 0)
		return ret;
	if (!au->bytes || au->bytes > VDEC_PAYLOAD)
		return -EMSGSIZE;
	if (d->nunits) {
		ret = collect_frames(d);
		if (ret)
			return ret;
		ret = wait_for_buffer(d, true);
		if (ret < 0)
			return ret;
		slot = ret;
	}
	au->offset = slot * VDEC_SLOT_SIZE;
	au->capacity = VDEC_SLOT_SIZE;
	memcpy(d->link->sw + au->offset, src, au->bytes);
	memset(d->link->sw + au->offset + au->bytes, 0, 128);
	return 1;
}

static int submit_units(struct decoder *d, struct vdec_metadata *meta)
{
	struct vdec_stream *stream = d->stream;
	struct packet p = {};
	u32 i;
	int ret;

	for (i = stream ? d->nunits : 0; stream || i < d->nunits; i++) {
		if (mt6991_vcp_stopping())
			return -ECANCELED;
		if (stream) {
			if (i) {
				ret = stream_input(d, meta);
				if (ret < 0)
					return ret;
				if (!ret)
					break;
			}
		} else {
			meta->timestamp = 1000000ULL * (i + 1);
		}
		ret = start(d, false, i, meta);
		if (ret)
			return ret;
		if (d->res_change)
			break;
		if (stream) {
			d->nunits++;
			stream->consumed(stream);
		}
	}
	p.args[0] = cpu_to_le32(1); /* VDEC_DRAIN */
	ret = command(d, DEC_RESET, &p);
	if (!ret)
		ret = collect_frames(d);
	if (!ret && d->res_change) {
		/* Flush the unconsumed AU before DEINIT. The next job reparses
		 * it on fresh surfaces without touching the userspace queue.
		 */
		p = (struct packet){};
		ret = command(d, DEC_RESET, &p);
		if (!ret)
			ret = collect_frames(d);
	}
	if (!ret && !stream && d->display != d->nunits)
		ret = -ENODATA;
	return ret;
}

static int decode_batch(struct decoder *d, struct vdec_metadata *meta)
{
	struct packet p = {};
	int ret;

	ret = power(d, VDEC_LAT, SMI_GET);
	if (ret)
		return ret;
	ret = power(d, VDEC_CORE, SMI_GET);
	if (ret)
		goto put_lat;
	if (d->stream && d->nunits) {
		/* Leave drain mode on the existing instance, as on MT6895. */
		ret = command(d, DEC_RESET, &p); /* VDEC_FLUSH */
		if (!ret)
			ret = collect_frames(d);
		if (ret)
			goto put_core;
	}
	ret = submit_units(d, meta);
	if (ret && ret != -ETIMEDOUT) {
		d->discard = true;
		p = (struct packet){};
		ret = command(d, DEC_RESET, &p) ?: ret;
	}
put_core:
	if (ret != -ETIMEDOUT)
		ret = power(d, VDEC_CORE, SMI_PUT) ?: ret;
put_lat:
	if (ret != -ETIMEDOUT)
		ret = power(d, VDEC_LAT, SMI_PUT) ?: ret;
	return ret;
}

static int decode_units(struct vdec_link *link, void *data)
{
	struct decoder *d = data;
	struct packet p = {};
	struct vdec_metadata meta = { .timestamp = 1000000 };
	u32 offset;
	int ret;

	INIT_LIST_HEAD(&d->pending);
	d->link = link;
	d->hw_bytes = mt6991_vcp_hw_bytes();
	memset(link->sw, 0, SW_BYTES);
	memset(link->hw, 0, d->hw_bytes);
	if (d->stream) {
		ret = stream_input(d, &meta);
		if (ret <= 0)
			return ret;
	} else {
		ret = unpack(d);
		if (ret)
			return ret;
	}
	ret = command(d, DEC_INIT, &p);
	if (ret)
		return ret;
	d->instance = p.vsi;
	offset = (le64_to_cpu(p.vsi) & GENMASK(27, 0)) -
		 ((HFRP_SHM + DEC_BASE) & GENMASK(27, 0));
	if (!IS_ALIGNED(offset, 8) || offset < 80 || offset > DEC_SIZE - sizeof(*d->vsi))
		return -ERANGE;
	d->vsi = link->shared + offset;
	pr_info("VSI offset=%x driven=%u async=%u low=%u\n", offset,
		d->vsi->driven, d->vsi->async, d->vsi->low_power);
	d->vsi->blocked = 0;
	if (d->level > 1) {
		p = (struct packet){};
		p.args[0] = cpu_to_le32(COMPRESSED_MODE);
		p.args[2] = cpu_to_le32(COMPRESSED_OFF);
		ret = command(d, DEC_PARAM, &p);
		if (!ret)
			ret = start(d, true, 0, &meta);
		if (!ret)
			ret = prepare_frames(d);
		if (!ret && d->stream)
			ret = d->stream->format(d->stream, &d->format, false);
		if (ret)
			goto deinit;
	}
	if (d->level == 3) {
		do {
			ret = decode_batch(d, &meta);
		} while (!ret && !d->res_change && d->stream && d->stream->drained(d->stream));
	}
deinit:
	if (ret == -ETIMEDOUT)
		return ret;
	p = (struct packet){};
	return command(d, DEC_DEINIT, &p) ?: ret;
}

static void vmm_status(void __iomem *hwv, const char *when)
{
	pr_info("VMM %s en=%x st=%x dbg=%x done=%x set=%x clr=%x pd=%x pd_done=%x\n",
		when, readl(hwv + 0x1440), readl(hwv + 0x1444), readl(hwv + 0x1448),
		readl(hwv + 0x144c), readl(hwv + 0x148c), readl(hwv + 0x1490),
		readl(hwv + 0x1414), readl(hwv + 0x141c));
}

static int decode(struct vdec_link *link, void *data)
{
	void __iomem *hwv = ioremap(0x31b00000, 0x2000);
	u32 status;
	int ret;

	if (!hwv)
		return -ENOMEM;
	vmm_status(hwv, "start");
	ret = decode_units(link, data);
	vmm_status(hwv, "end");
	ret = readl_poll_timeout(hwv + 0x1440, status,
			 !(status & BIT(1)) && !(readl(hwv + 0x1414) & GENMASK(9, 7)),
			 500, 100000) ?: ret;
	vmm_status(hwv, "settled");
	iounmap(hwv);
	return ret;
}

static DEFINE_MUTEX(test_lock);

int mt6991_decode_stream(struct vdec_stream *stream)
{
	struct decoder *d;
	int ret;

	d = kzalloc(sizeof(*d), GFP_KERNEL);
	if (!d)
		return -ENOMEM;
	d->stream = stream;
	d->level = 3;
	d->codec_id = stream->fourcc == V4L2_PIX_FMT_HEVC ? CODEC_HEVC : CODEC_H264;
	ret = mt6991_vcp_decode(decode, d);
	pr_info("stream codec=%p4cc result=%d sw=%u hw=%u returned_bs=%u displayed=%u/%u bytes=%zu header=%u res_change=%u\n",
		&stream->fourcc, ret, d->sw_used, d->hw_used, d->returned_bs,
		d->display, d->nunits, d->length, d->header_returned, d->res_change);
	kfree(d);
	return ret;
}

static ssize_t decode_write(struct file *f, const char __user *buf, size_t size, loff_t *pos)
{
	struct decoder *d;
	int ret;

	if (!size || size > BS_BYTES || step < 1 || step > 3 ||
	    (codec != CODEC_H264 && codec != CODEC_HEVC))
		return -EINVAL;
	guard(mutex)(&test_lock);
	if (f->private_data)
		return -EBUSY;
	d = kzalloc(sizeof(*d), GFP_KERNEL);
	if (!d)
		return -ENOMEM;
	d->input = vmemdup_user(buf, size);
	if (IS_ERR(d->input)) {
		ret = PTR_ERR(d->input);
		kfree(d);
		return ret;
	}
	d->bytes = size;
	d->level = step;
	d->codec_id = codec;
	ret = mt6991_vcp_decode(decode, d);
	kvfree(d->input);
	pr_info("step=%u result=%d sw=%u hw=%u returned_bs=%u header=%u displayed=%u/%u bytes=%zu\n",
		step, ret, d->sw_used, d->hw_used, d->returned_bs, d->header_returned,
		d->display, d->nunits, d->length);
	if (ret) {
		kvfree(d->output);
		kfree(d);
		return ret;
	}
	f->private_data = d;
	return size;
}

static ssize_t decode_read(struct file *f, char __user *buf, size_t size, loff_t *pos)
{
	struct decoder *d;

	guard(mutex)(&test_lock);
	d = f->private_data;
	return d ? simple_read_from_buffer(buf, size, pos, d->output, d->length) : -ENODATA;
}

static int decode_open(struct inode *inode, struct file *f)
{
	f->private_data = NULL;
	return nonseekable_open(inode, f);
}

static int decode_close(struct inode *inode, struct file *f)
{
	struct decoder *d = f->private_data;

	if (d) {
		kvfree(d->output);
		kfree(d);
	}
	return 0;
}

static const struct file_operations decode_fops = {
	.owner = THIS_MODULE,
	.open = decode_open,
	.release = decode_close,
	.read = decode_read,
	.write = decode_write,
};

static struct miscdevice decode_dev = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "mt6991-vdec",
	.fops = &decode_fops,
	.mode = 0600,
};

static int __init vdec_init(void)
{
	return diagnostic ? misc_register(&decode_dev) : mt6991_video_register();
}
module_init(vdec_init);

static void __exit vdec_exit(void)
{
	if (diagnostic)
		misc_deregister(&decode_dev);
	else
		mt6991_video_unregister();
}
module_exit(vdec_exit);

MODULE_DESCRIPTION("MT6991 VCP stateful H.264/HEVC decoder");
MODULE_LICENSE("GPL");
