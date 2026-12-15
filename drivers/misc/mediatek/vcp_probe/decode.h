/* SPDX-License-Identifier: GPL-2.0 */
#ifndef MT6991_VDEC_H
#define MT6991_VDEC_H

#include <linux/align.h>
#include <linux/videodev2.h>

#define VDEC_SLOT_SIZE SZ_128K
#define VDEC_PAYLOAD (VDEC_SLOT_SIZE - 128)

/* Match the default GStreamer NV12 layout, including the chroma offset. */
static inline u32 vdec_nv12_pitch(u32 width)
{
	return ALIGN(width, 4);
}

struct vdec_format {
	u32 coded_w, coded_h, width, height;
};

struct vdec_metadata {
	u64 timestamp;
	u32 flags;
	struct v4l2_timecode timecode;
};

struct vdec_stream {
	u32 fourcc;
	bool (*cancelled)(struct vdec_stream *stream);
	int (*next)(struct vdec_stream *stream, void **data, u32 *bytes, struct vdec_metadata *meta);
	void (*consumed)(struct vdec_stream *stream);
	int (*format)(struct vdec_stream *stream, const struct vdec_format *fmt, bool changing);
	void *(*output)(struct vdec_stream *stream, u32 size);
	void (*display)(struct vdec_stream *stream, u32 size, const struct vdec_metadata *meta);
	bool (*drained)(struct vdec_stream *stream);
};

int mt6991_decode_stream(struct vdec_stream *stream);
int mt6991_video_register(void);
void mt6991_video_unregister(void);
#endif
