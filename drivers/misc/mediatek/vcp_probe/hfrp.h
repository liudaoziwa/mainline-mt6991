/* SPDX-License-Identifier: GPL-2.0 */
#ifndef MT6991_VCP_HFRP_H
#define MT6991_VCP_HFRP_H

#define HFRP_CODE 0x106c00000ULL
#define HFRP_SHM  0x150000000ULL
#define HFRP_PA   0xbd200000ULL
#define VCP_BS    0x148000000ULL
#define VCP_WORK  0x154000000ULL
#define VDE_WORK  0x20000000ULL
#define BS_BYTES  SZ_1M
#define SW_BYTES  SZ_8M

struct hfrp {
	struct device *dev;
	void __iomem *mm;
	struct io_pgtable_ops *pt, *codec_pt;
	void *sw, *hw;
	u32 hw_bytes;
	dma_addr_t sw_dma, hw_dma;
	void *tables;
	dma_addr_t dma;
	u32 cr1, cr2;
	bool installed;
};

void hfrp_log(void);
int hfrp_check(void __iomem *mm);
int hfrp_start(struct hfrp *map, dma_addr_t dma, size_t bytes, unsigned int stage);
int hfrp_report(struct hfrp *map);
int hfrp_enable(struct hfrp *map);
void hfrp_free(struct hfrp *map);

#endif
