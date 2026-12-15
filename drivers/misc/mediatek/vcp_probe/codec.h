/* SPDX-License-Identifier: GPL-2.0 */
#ifndef MT6991_VCP_CODEC_H
#define MT6991_VCP_CODEC_H

#define MBOX_SET	0x100
#define MBOX_CLR	0x10c

/* MT6991 vcp-mem-tbl in vcp_reserve_mblock_remap order. */
#define DEC_PROP	0x2000
#define ENC_PROP	0x2400
#define DEC_LOG		0x2800
#define ENC_LOG		0x2c00
#define DEC_BASE	0x3000
#define DEC_SIZE	0x78000
#define ENC_BASE	(DEC_BASE + DEC_SIZE)
#define ENC_SIZE	0x12000
#define LOG_BASE	(ENC_BASE + ENC_SIZE)
#define LOG_END		(LOG_BASE + 0x180000)
#define SHM_BYTES	(LOG_END + 0x1000)

static inline u32 pack_addr(u64 addr)
{
	return lower_32_bits(addr) | upper_32_bits(addr);
}

int codec_query(void __iomem **box, void *shm);

struct vdec_link {
	void __iomem *box;
	void *shared, *sw, *hw;
};

typedef int (*vdec_client_t)(struct vdec_link *link, void *data);
bool mt6991_vcp_stopping(void);
u32 mt6991_vcp_hw_bytes(void);
int mt6991_vcp_decode(vdec_client_t client, void *data);

#endif
