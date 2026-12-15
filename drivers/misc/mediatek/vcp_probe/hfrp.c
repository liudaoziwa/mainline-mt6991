// SPDX-License-Identifier: GPL-2.0
/* Static HFRP and VDEC translation contexts for the RMX6688 probe. */
#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt
#include <linux/arm-smccc.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/io-pgtable.h>
#include <linux/iopoll.h>
#include <linux/mmu_notifier.h>
#include <linux/of_address.h>
#include <linux/of_reserved_mem.h>
#include <linux/platform_device.h>
#include <linux/soc/mediatek/mtk_sip_svc.h>
#include "arm-smmu-v3.h"
#include "hfrp.h"

#define SID_HFRP	0xa0
#define SID_CODEC	0xb0
#define STE_BITS	8
#define CD_OFF		SZ_16K
#define CMD_BITS	14
#define CMD_OFF		SZ_256K
#define EVT_OFF		SZ_64K
#define EVT_BITS	11
#define TABLE_BYTES	SZ_512K
#define EVT_PROD	(SZ_64K + ARM_SMMU_EVTQ_PROD)
#define EVT_CONS	(SZ_64K + ARM_SMMU_EVTQ_CONS)
#define MM_SMMU_SEC_INIT BIT(11) /* sec=1, MM_SMMU=0, SMMU_SECURE_INIT=0 */

/* The firmware publishes its Linux log ring in a mapped reserved-memory node. */
void hfrp_log(void)
{
	struct device_node *np;
	struct reserved_mem *rmem;
	const struct {
		u32 alloc, put, size;
		char data[];
	} *log;
	char line[192];
	u32 pos, end, size, used = 0, lines = 0;

	np = of_find_compatible_node(NULL, NULL, "mediatek,gz-log");
	if (!np)
		return;
	rmem = of_property_read_bool(np, "no-map") ? NULL : of_reserved_mem_lookup(np);
	of_node_put(np);
	if (!rmem || rmem->base != 0x37fe00000ULL || rmem->size != 0x50000)
		return;
	log = phys_to_virt(rmem->base);
	size = READ_ONCE(log->size);
	end = READ_ONCE(log->put);
	pr_info("GZ log size=%x put=%x\n", size, end);
	if (!is_power_of_2(size) || size > rmem->size - sizeof(*log))
		return;
	smp_rmb();
	for (pos = end - min(end, size); pos != end && lines < 128; pos++) {
		char c = READ_ONCE(log->data[pos & (size - 1)]);

		if (c == '\n' || !c) {
			line[used] = 0;
			if (strnstr(line, "[MM_SMMU]", used) || strnstr(line, "mtksmmu0", used) ||
			    strnstr(line, "smmu_alloc_global_ste", used)) {
				pr_info("GZ %s\n", line);
				lines++;
			}
			used = 0;
		} else if (used < sizeof(line) - 1 && c >= ' ' && c <= '~') {
			line[used++] = c;
		}
	}
}

static int map_buffer(struct io_pgtable_ops *pt, u64 va, phys_addr_t pa, size_t len)
{
	size_t done = 0;

	while (done < len) {
		size_t bytes = 0;
		int ret = pt->map_pages(pt, va + done, pa + done, SZ_4K,
					(len - done) / SZ_4K, IOMMU_READ | IOMMU_WRITE,
					GFP_KERNEL, &bytes);

		if (ret || !bytes)
			return ret ?: -EIO;
		done += bytes;
	}
	for (done = 0; done < len; done += SZ_4K)
		if (pt->iova_to_phys(pt, va + done) != pa + done)
			return -EIO;
	pr_info("mapped %#llx -> %pa length=%zx\n", va, &pa, len);
	return 0;
}

static int make_context(struct hfrp *m, struct io_pgtable_ops **pt, u32 sid, u32 asid)
{
	struct io_pgtable_cfg cfg = {
		.ias = 36, .oas = 36, .pgsize_bitmap = SZ_4K,
		.iommu_dev = m->dev,
	};
	const typeof(cfg.arm_lpae_s1_cfg.tcr) *t = &cfg.arm_lpae_s1_cfg.tcr;
	struct arm_smmu_ste *ste = m->tables;
	size_t offset = CD_OFF + (asid - 1) * SZ_4K;
	struct arm_smmu_cd *cd = m->tables + offset;

	*pt = alloc_io_pgtable_ops(ARM_64_LPAE_S1, &cfg, NULL);
	if (!*pt)
		return -ENOMEM;
	cd->data[0] = cpu_to_le64(FIELD_PREP(CTXDESC_CD_0_TCR_T0SZ, t->tsz) |
		FIELD_PREP(CTXDESC_CD_0_TCR_TG0, t->tg) |
		FIELD_PREP(CTXDESC_CD_0_TCR_IRGN0, t->irgn) |
		FIELD_PREP(CTXDESC_CD_0_TCR_ORGN0, t->orgn) |
		FIELD_PREP(CTXDESC_CD_0_TCR_SH0, t->sh) |
		FIELD_PREP(CTXDESC_CD_0_TCR_IPS, t->ips) |
		FIELD_PREP(CTXDESC_CD_0_ASID, asid) | CTXDESC_CD_0_TCR_EPD1 |
		CTXDESC_CD_0_V | CTXDESC_CD_0_AA64 | CTXDESC_CD_0_R |
		CTXDESC_CD_0_A | CTXDESC_CD_0_ASET);
	cd->data[1] = cpu_to_le64(cfg.arm_lpae_s1_cfg.ttbr);
	cd->data[3] = cpu_to_le64(cfg.arm_lpae_s1_cfg.mair);
	ste[sid].data[0] = cpu_to_le64(STRTAB_STE_0_V | (m->dma + offset) |
		FIELD_PREP(STRTAB_STE_0_CFG, STRTAB_STE_0_CFG_S1_TRANS));
	ste[sid].data[1] = cpu_to_le64(STRTAB_STE_1_S1STALLD |
		FIELD_PREP(STRTAB_STE_1_S1DSS, STRTAB_STE_1_S1DSS_SSID0));
	return 0;
}

static int hfrp_tables(struct hfrp *m, dma_addr_t dma, size_t len)
{
	struct arm_smmu_ste *ste;
	struct arm_smmu_cmd *cmd;
	int ret, i;

	m->tables = dma_alloc_coherent(m->dev, TABLE_BYTES, &m->dma, GFP_KERNEL);
	if (!m->tables)
		return -ENOMEM;
	if (!IS_ALIGNED(m->dma, SZ_256K))
		return -EINVAL;
	ste = m->tables;
	for (i = 0; i < BIT(STE_BITS); i++) {
		ste[i].data[0] = cpu_to_le64(STRTAB_STE_0_V |
			FIELD_PREP(STRTAB_STE_0_CFG, STRTAB_STE_0_CFG_BYPASS));
		ste[i].data[1] = cpu_to_le64(FIELD_PREP(STRTAB_STE_1_SHCFG,
						       STRTAB_STE_1_SHCFG_INCOMING));
	}
	ret = make_context(m, &m->pt, SID_HFRP, 1);
	if (ret)
		return ret;
	ret = make_context(m, &m->codec_pt, SID_CODEC, 2);
	if (ret)
		return ret;
	/* LK loads both images and DRAM backups in the first 10 MiB. */
	ret = map_buffer(m->pt, HFRP_CODE, HFRP_PA, 0xa00000);
	if (ret)
		return ret;
	ret = map_buffer(m->pt, HFRP_SHM, dma, len);
	if (ret)
		return ret;
	m->sw = dma_alloc_coherent(m->dev, SW_BYTES, &m->sw_dma, GFP_KERNEL);
	m->hw = dma_alloc_coherent(m->dev, m->hw_bytes, &m->hw_dma, GFP_KERNEL);
	if (!m->sw || !m->hw)
		return -ENOMEM;
	ret = map_buffer(m->pt, VCP_BS, m->sw_dma, BS_BYTES);
	if (ret)
		return ret;
	ret = map_buffer(m->pt, VCP_WORK, m->sw_dma + BS_BYTES, SW_BYTES - BS_BYTES);
	if (ret)
		return ret;
	ret = map_buffer(m->codec_pt, VDE_WORK, m->hw_dma, m->hw_bytes);
	if (ret)
		return ret;
	cmd = m->tables + CMD_OFF;
	cmd[0] = arm_smmu_make_cmd_cfgi_all();
	cmd[1] = arm_smmu_make_cmd_sync(CMDQ_SYNC_0_CS_NONE, 0);
	cmd[2] = arm_smmu_make_cmd_op(CMDQ_OP_TLBI_NSNH_ALL);
	cmd[3] = cmd[1];
	return 0;
}

int hfrp_check(void __iomem *mm)
{
	struct device_node *np;
	struct resource fw;
	int ret;

	np = of_find_compatible_node(NULL, NULL, "mediatek,me_vcp_reserved");
	if (!np)
		return -ENODEV;
	ret = of_address_to_resource(np, 0, &fw);
	if (!of_property_read_bool(np, "no-map"))
		ret = -EINVAL;
	of_node_put(np);
	if (ret || fw.start != HFRP_PA || resource_size(&fw) != 0xe00000)
		return -EINVAL;
	if (readl(mm + ARM_SMMU_IDR0) != 0x080f363f ||
	    readl(mm + ARM_SMMU_IDR1) != 0x0dd39d08 ||
	    readl(mm + ARM_SMMU_IDR5) != 0x01000471)
		return -ENODEV;
	if (readl(mm + ARM_SMMU_CR0) || readl(mm + ARM_SMMU_CR0ACK) ||
	    readl(mm + ARM_SMMU_GBPA) || readq(mm + ARM_SMMU_STRTAB_BASE) ||
	    readl(mm + ARM_SMMU_STRTAB_BASE_CFG) || readq(mm + ARM_SMMU_CMDQ_BASE) ||
	    readq(mm + ARM_SMMU_EVTQ_BASE) || readl(mm + ARM_SMMU_IRQ_CTRL) ||
	    readl(mm + ARM_SMMU_CMDQ_CONS) || readl(mm + ARM_SMMU_CMDQ_PROD) ||
	    readl(mm + EVT_PROD) || readl(mm + EVT_CONS) ||
	    readl(mm + ARM_SMMU_GERROR) != readl(mm + ARM_SMMU_GERRORN))
		return -EBUSY;
	return 0;
}

static int set_cr0(void __iomem *mm, u32 flags)
{
	u32 ack;
	int ret;

	writel(flags, mm + ARM_SMMU_CR0);
	ret = readl_poll_timeout(mm + ARM_SMMU_CR0ACK, ack, ack == flags, 10, 100000);
	pr_info("SMMU cr0=%x ack=%x\n", flags, ack);
	return ret;
}

int hfrp_report(struct hfrp *m)
{
	void __iomem *mm = m->mm;
	u32 err = readl(mm + ARM_SMMU_GERROR) ^ readl(mm + ARM_SMMU_GERRORN);
	u32 prod = readl(mm + EVT_PROD);
	unsigned int i;

	pr_info("SMMU cmd=%x/%x gerror=%x events=%x\n", readl(mm + ARM_SMMU_CMDQ_PROD),
		readl(mm + ARM_SMMU_CMDQ_CONS), err, prod);
	for (i = 0; i < min(prod & GENMASK(EVT_BITS, 0), 6UL); i++) {
		__le64 *ev = m->tables + EVT_OFF + (i << EVTQ_ENT_SZ_SHIFT);

		pr_info("event %u %llx/%llx/%llx/%llx\n", i, le64_to_cpu(ev[0]),
			le64_to_cpu(ev[1]), le64_to_cpu(ev[2]), le64_to_cpu(ev[3]));
	}
	return (err || prod) ? -EIO : 0;
}

static int start_queues(struct hfrp *m)
{
	void __iomem *mm = m->mm;
	u32 cons;
	int ret;

	/* The EL2 implementation can retain the guest bases after CR0 is cleared. */
	pr_info("register stream table %pad\n", &m->dma);
	msleep(100);
	m->installed = true;
	writeq(m->dma | STRTAB_BASE_RA, mm + ARM_SMMU_STRTAB_BASE);
	pr_info("stream base=%llx\n", readq(mm + ARM_SMMU_STRTAB_BASE));
	msleep(100);
	writel(STE_BITS, mm + ARM_SMMU_STRTAB_BASE_CFG);
	pr_info("stream cfg=%x\n", readl(mm + ARM_SMMU_STRTAB_BASE_CFG));
	msleep(100);
	writeq((m->dma + CMD_OFF) | CMD_BITS | Q_BASE_RWA, mm + ARM_SMMU_CMDQ_BASE);
	pr_info("cmdq base=%llx\n", readq(mm + ARM_SMMU_CMDQ_BASE));
	msleep(100);
	writeq((m->dma + EVT_OFF) | EVT_BITS | Q_BASE_RWA, mm + ARM_SMMU_EVTQ_BASE);
	pr_info("SMMU bases=%llx/%llx/%llx cfg=%x\n", readq(mm + ARM_SMMU_STRTAB_BASE),
		readq(mm + ARM_SMMU_CMDQ_BASE), readq(mm + ARM_SMMU_EVTQ_BASE),
		readl(mm + ARM_SMMU_STRTAB_BASE_CFG));
	if ((readq(mm + ARM_SMMU_STRTAB_BASE) & STRTAB_BASE_ADDR_MASK) != m->dma ||
	    (readq(mm + ARM_SMMU_CMDQ_BASE) & ~Q_BASE_RWA) != ((m->dma + CMD_OFF) | CMD_BITS) ||
	    (readq(mm + ARM_SMMU_EVTQ_BASE) & ~Q_BASE_RWA) != ((m->dma + EVT_OFF) | EVT_BITS) ||
	    readl(mm + ARM_SMMU_STRTAB_BASE_CFG) != STE_BITS)
		return -EIO;
	msleep(100);
	ret = set_cr0(mm, CR0_CMDQEN);
	if (ret)
		return ret;
	msleep(100);
	writel(4, mm + ARM_SMMU_CMDQ_PROD);
	ret = readl_poll_timeout(mm + ARM_SMMU_CMDQ_CONS, cons, cons == 4, 10, 100000);
	if (ret || hfrp_report(m))
		return ret ?: -EIO;
	return set_cr0(mm, CR0_CMDQEN | CR0_EVTQEN);
}

int hfrp_start(struct hfrp *m, dma_addr_t dma, size_t bytes, unsigned int stage)
{
	void __iomem *mm = m->mm;
	u32 cr1 = FIELD_PREP(CR1_TABLE_SH, ARM_SMMU_SH_ISH) |
		  FIELD_PREP(CR1_QUEUE_SH, ARM_SMMU_SH_ISH);
	u32 cr2 = CR2_PTM | CR2_RECINVSID;
	int ret;

	ret = hfrp_tables(m, dma, bytes);
	if (ret || stage == 1)
		return ret;
	m->cr1 = readl(mm + ARM_SMMU_CR1);
	m->cr2 = readl(mm + ARM_SMMU_CR2);
	pr_info("configure SMMU tables=%pad cr1=%x cr2=%x\n", &m->dma, m->cr1, m->cr2);
	msleep(100);
	writel(cr1, mm + ARM_SMMU_CR1);
	pr_info("readback cr1=%x\n", readl(mm + ARM_SMMU_CR1));
	msleep(100);
	writel(cr2, mm + ARM_SMMU_CR2);
	pr_info("readback cr2=%x\n", readl(mm + ARM_SMMU_CR2));
	ret = (readl(mm + ARM_SMMU_CR1) == cr1 && readl(mm + ARM_SMMU_CR2) == cr2) ? 0 : -EIO;
	if (!ret && stage >= 3)
		return start_queues(m);
	writel(m->cr1, mm + ARM_SMMU_CR1);
	writel(m->cr2, mm + ARM_SMMU_CR2);
	if (readl(mm + ARM_SMMU_CR1) != m->cr1 || readl(mm + ARM_SMMU_CR2) != m->cr2)
		return -EIO;
	pr_info("restored SMMU controls\n");
	return ret;
}

int hfrp_enable(struct hfrp *m)
{
	void __iomem *mm = m->mm;
	struct arm_smccc_res res;
	int ret;

	if (readl(mm + ARM_SMMU_CR0ACK) != (CR0_CMDQEN | CR0_EVTQEN))
		return -EBUSY;
	msleep(100);
	ret = set_cr0(mm, CR0_CMDQEN | CR0_EVTQEN | CR0_SMMUEN);
	if (ret)
		return ret;
	/* Match mtk_smmu_hw_sec_init() after arm_smmu_device_reset(). */
	arm_smccc_smc(MTK_SIP_KERNEL_IOMMU_CONTROL, MM_SMMU_SEC_INIT,
		      0, 0, 0, 0, 0, 0, &res);
	pr_info("MM SMMU secure init ret=%ld\n", res.a0);
	if (res.a0)
		return -EIO;
	usleep_range(20000, 25000);
	return hfrp_report(m);
}

void hfrp_free(struct hfrp *m)
{
	if (WARN_ON(m->installed))
		return;
	if (m->tables)
		dma_free_coherent(m->dev, TABLE_BYTES, m->tables, m->dma);
	if (m->pt)
		free_io_pgtable_ops(m->pt);
	if (m->codec_pt)
		free_io_pgtable_ops(m->codec_pt);
	if (m->sw)
		dma_free_coherent(m->dev, SW_BYTES, m->sw, m->sw_dma);
	if (m->hw)
		dma_free_coherent(m->dev, m->hw_bytes, m->hw, m->hw_dma);
}
