// SPDX-License-Identifier: GPL-2.0
/* MT6991 stateful codec boot handshake and format query. */
#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt
#include <linux/dma-mapping.h>
#include <linux/iopoll.h>
#include <linux/ktime.h>
#include "codec.h"
#include "hfrp.h"

#define IPI_VDEC_COMMON		1
#define IPI_VENC_COMMON		3
#define MEM_TYPE_FOR_SHM	8
#define DEC_MEM_ALLOC		0xc005
#define DEC_MEM_ALLOC_DONE	0xd005
#define ENC_MEM_ALLOC		0x3003
#define ENC_MEM_ALLOC_DONE	0x4003
#define DEC_QUERY_CAP		0xa100
#define DEC_QUERY_CAP_DONE	0xb100
#define CAP_FORMATS		8
#define MAX_FORMATS		128

/* The firmware echoes both AP cookies. Neither is an address on this host. */
#define INSTANCE_COOKIE		0xdec001ULL
#define FORMATS_COOKIE		0xdec002ULL

struct msg_header {
	__le32 id, context;
	__le64 instance;
	__le32 status, reserved;
};

struct codec_mem {
	struct msg_header hdr;
	__le32 type, len;
	__le64 iova, pa, va;
	__le32 property, log;
};

struct query {
	struct msg_header hdr;
	__le64 cookie;
	__le32 id, pad;
};

struct query_ack {
	struct msg_header hdr;
	__le64 cookie, data;
	__le32 id, pad;
};

struct share_obj {
	__le32 service, len;
	union {
		struct msg_header hdr;
		struct codec_mem mem;
		struct query query;
		struct query_ack ack;
	};
};

struct video_format {
	__le32 fourcc, type, planes, reserved;
};

static_assert(sizeof(struct share_obj) == 72);
static_assert(offsetof(struct codec_mem, type) == 24);
static_assert(sizeof(struct query) == 40);
static_assert(sizeof(struct query_ack) == 48);

struct channel {
	u8 tx, rx, service;
	u32 alloc, done, base, bytes, property, log;
};

/* Pins count 64-bit slots, including MMQOS, HW voter and MMDVFS on box1. */
static const struct channel channels[] = {
	{ 0, 9, IPI_VDEC_COMMON, DEC_MEM_ALLOC, DEC_MEM_ALLOC_DONE,
	  DEC_BASE, DEC_SIZE, DEC_PROP, DEC_LOG },
	{ 5, 20, IPI_VENC_COMMON, ENC_MEM_ALLOC, ENC_MEM_ALLOC_DONE,
	  ENC_BASE, ENC_SIZE, ENC_PROP, ENC_LOG },
};

static int send(void __iomem *box, const struct channel *ch, const struct share_obj *obj)
{
	u32 busy;
	int ret;

	ret = readl_poll_timeout(box + MBOX_SET, busy, !(busy & BIT(ch->tx)), 20, 50000);
	if (ret)
		return ret;
	__iowrite32_copy(box + 8 * ch->tx, obj, sizeof(*obj) / 4);
	writel(BIT(ch->tx), box + MBOX_SET);
	ret = readl_poll_timeout(box + MBOX_SET, busy, !(busy & BIT(ch->tx)), 20, 50000);
	pr_info("codec tx service=%u id=%x len=%u busy=%x\n", ch->service,
		le32_to_cpu(obj->hdr.id), le32_to_cpu(obj->len), busy);
	return ret;
}

static int respond(void __iomem *box, const struct channel *ch, struct share_obj *obj,
		   void *shm)
{
	struct codec_mem *mem = &obj->mem;

	if (le32_to_cpu(obj->len) != sizeof(*mem) || le32_to_cpu(mem->type) != MEM_TYPE_FOR_SHM)
		return -EPROTO;
	mem->hdr.id = cpu_to_le32(ch->done);
	mem->hdr.status = 0;
	mem->len = cpu_to_le32(ch->bytes);
	mem->iova = cpu_to_le64(HFRP_SHM + ch->base);
	mem->pa = mem->iova;
	mem->va = cpu_to_le64(ch->base);
	mem->property = cpu_to_le32(pack_addr(HFRP_SHM + ch->property));
	mem->log = cpu_to_le32(pack_addr(HFRP_SHM + ch->log));
	if (ch->service == IPI_VDEC_COMMON)
		/* vdec_common_vsi.vp_mode_info.enable_smmu follows mtk_tf_info. */
		*((u8 *)shm + DEC_BASE + 24) = 1;
	return send(box, ch, obj);
}

static int formats(const struct share_obj *obj, void *shm)
{
	const struct query_ack *ack = &obj->ack;
	const struct video_format *fmt;
	u32 offset, count = 0, i;

	if (le32_to_cpu(obj->len) != sizeof(*ack) || ack->hdr.status ||
	    le64_to_cpu(ack->hdr.instance) != INSTANCE_COOKIE ||
	    le64_to_cpu(ack->cookie) != FORMATS_COOKIE || le32_to_cpu(ack->id) != CAP_FORMATS)
		return -EPROTO;
	/* RV55 uses its own top nibble for the DRAM window. */
	offset = (le64_to_cpu(ack->data) & GENMASK(27, 0)) -
		 ((HFRP_SHM + DEC_BASE) & GENMASK(27, 0));
	if (!IS_ALIGNED(offset, 4) || offset > DEC_SIZE - MAX_FORMATS * sizeof(*fmt))
		return -ERANGE;
	fmt = shm + DEC_BASE + offset;
	dma_rmb();
	for (i = 0; i < MAX_FORMATS; i++) {
		if (!fmt[i].fourcc)
			continue;
		pr_info("format %u %p4cc type=%u planes=%u\n", i, &fmt[i].fourcc,
			le32_to_cpu(fmt[i].type), le32_to_cpu(fmt[i].planes));
		count++;
	}
	pr_info("VDEC formats=%u offset=%x\n", count, offset);
	return count ? 0 : -ENODATA;
}

int codec_query(void __iomem **box, void *shm)
{
	struct share_obj request = {
		.service = cpu_to_le32(IPI_VDEC_COMMON),
		.len = cpu_to_le32(sizeof(struct query)),
		.query = {
			.hdr.id = cpu_to_le32(DEC_QUERY_CAP),
			.hdr.instance = cpu_to_le64(INSTANCE_COOKIE),
			.cookie = cpu_to_le64(FORMATS_COOKIE),
			.id = cpu_to_le32(CAP_FORMATS),
		},
	};
	ktime_t start = ktime_get();
	bool sent = false;
	unsigned int i, supplied = 0;
	int ret;

	while (ktime_ms_delta(ktime_get(), start) < 500) {
		for (i = 0; i < ARRAY_SIZE(channels); i++) {
			const struct channel *ch = &channels[i];
			struct share_obj obj;
			u32 id;

			if (!(readl(box[i] + MBOX_CLR) & BIT(ch->rx)))
				continue;
			__ioread32_copy(&obj, box[i] + 8 * ch->rx, sizeof(obj) / 4);
			writel(BIT(ch->rx), box[i] + MBOX_CLR);
			id = le32_to_cpu(obj.hdr.id);
			pr_info("codec rx box%u service=%u id=%x len=%u status=%d type=%x\n",
				i, le32_to_cpu(obj.service), id, le32_to_cpu(obj.len),
				le32_to_cpu(obj.hdr.status), le32_to_cpu(obj.mem.type));
			if (le32_to_cpu(obj.service) != ch->service)
				return -EPROTO;
			if (id == DEC_QUERY_CAP_DONE && !i && sent && (supplied & BIT(0)))
				return formats(&obj, shm);
			if (id != ch->alloc || (supplied & BIT(i)))
				return -EPROTO;
			ret = respond(box[i], ch, &obj, shm);
			if (ret)
				return ret;
			supplied |= BIT(i);
		}
		if (!sent && ((supplied & BIT(0)) || ktime_ms_delta(ktime_get(), start) >= 10)) {
			ret = send(box[0], &channels[0], &request);
			if (ret)
				return ret;
			sent = true;
		}
		usleep_range(40, 80);
	}
	return -ETIMEDOUT;
}
