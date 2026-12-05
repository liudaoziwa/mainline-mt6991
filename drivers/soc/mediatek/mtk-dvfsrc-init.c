// SPDX-License-Identifier: GPL-2.0
/*
 * Minimal DVFSRC bring-up initialisation for MediaTek SoCs whose secure
 * firmware only programs the DVFSRC OPP tables when the OS asks for it.
 *
 * On MT6991 the DVFSRC register block reads back an empty OPP table (and
 * all software requests are ignored) until MTK_SIP_DVFSRC_INIT is issued.
 * START then enables dynamic level transitions.  Mainline currently has no
 * DVFSRC bandwidth clients, so after START the collector settles on the
 * lowest DRAM level and the whole SoC runs at roughly half of the
 * available memory bandwidth.  This driver performs both calls and places
 * a standing software bandwidth vote so DRAM stays at the highest level.
 *
 * This is a bring-up stopgap: a full DVFSRC/interconnect integration would
 * replace the fixed vote with per-client requests.
 */
#include <linux/module.h>
#include <linux/moduleparam.h>
#include <linux/platform_device.h>
#include <linux/io.h>
#include <linux/delay.h>
#include <linux/arm-smccc.h>
#include <linux/soc/mediatek/mtk_sip_svc.h>

/* Secure monitor call sub-commands for MTK_SIP_DVFSRC_VCOREFS_CONTROL */
#define MTK_SIP_DVFSRC_INIT			0x0
#define MTK_SIP_DVFSRC_START			0x1

/* Register offsets, as used by the vendor MT6991 DVFSRC driver */
#define DVFSRC_SW_BW				0x1e8
#define DVFSRC_SW_PEAK_BW			0x1f4
#define DVFSRC_SW_HRT_BW			0x20c
#define DVFSRC_LEVEL				0x5f0

/* Hardware request units: 64 Mbps for average/peak, 30 Mbps for hard RT */
#define DVFSRC_AVG_UNIT_KBPS			64000
#define DVFSRC_HRT_UNIT_KBPS			30000

/* mt6991 opp0 peak bandwidth (61400000 kbps) */
static unsigned long vote_kbps = 61400000;
module_param(vote_kbps, ulong, 0644);
MODULE_PARM_DESC(vote_kbps, "DRAM bandwidth vote in kbps (0 disables the vote)");

struct mtk_dvfsrc_init {
	void __iomem *regs;
};

static u32 dvfsrc_bw_to_hw(unsigned long kbps, unsigned int unit_kbps)
{
	u64 units = div_u64(kbps + unit_kbps - 1, unit_kbps);

	return (u32)min_t(u64, units, U32_MAX);
}

static int mtk_dvfsrc_init_call(struct device *dev, void __iomem *regs)
{
	struct arm_smccc_res ares;

	arm_smccc_smc(MTK_SIP_DVFSRC_VCOREFS_CONTROL, MTK_SIP_DVFSRC_INIT,
		      0, 0, 0, 0, 0, 0, &ares);
	if (ares.a0)
		return dev_err_probe(dev, -EIO,
				     "DVFSRC init failed: %lu\n", ares.a0);

	arm_smccc_smc(MTK_SIP_DVFSRC_VCOREFS_CONTROL, MTK_SIP_DVFSRC_START,
		      0, 0, 0, 0, 0, 0, &ares);
	if (ares.a0 & BIT(0))
		return dev_err_probe(dev, -EIO,
				     "DVFSRC start failed: %lu\n", ares.a0);

	if (vote_kbps) {
		writel(dvfsrc_bw_to_hw(vote_kbps, DVFSRC_AVG_UNIT_KBPS),
		       regs + DVFSRC_SW_BW);
		writel(dvfsrc_bw_to_hw(vote_kbps, DVFSRC_AVG_UNIT_KBPS),
		       regs + DVFSRC_SW_PEAK_BW);
		writel(dvfsrc_bw_to_hw(vote_kbps, DVFSRC_HRT_UNIT_KBPS),
		       regs + DVFSRC_SW_HRT_BW);
		wmb();
		usleep_range(1000, 2000);
	}

	dev_info(dev, "initialised, %lu kbps vote, level=%08x\n", vote_kbps,
		 readl(regs + DVFSRC_LEVEL));
	return 0;
}

static int mtk_dvfsrc_init_probe(struct platform_device *pdev)
{
	struct mtk_dvfsrc_init *priv;

	priv = devm_kzalloc(&pdev->dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->regs = devm_platform_ioremap_resource(pdev, 0);
	if (IS_ERR(priv->regs))
		return PTR_ERR(priv->regs);

	platform_set_drvdata(pdev, priv);

	return mtk_dvfsrc_init_call(&pdev->dev, priv->regs);
}

static int mtk_dvfsrc_init_resume(struct device *dev)
{
	struct mtk_dvfsrc_init *priv = dev_get_drvdata(dev);

	return mtk_dvfsrc_init_call(dev, priv->regs);
}

static DEFINE_SIMPLE_DEV_PM_OPS(mtk_dvfsrc_init_pm, NULL,
				mtk_dvfsrc_init_resume);

static const struct of_device_id mtk_dvfsrc_init_of_match[] = {
	{ .compatible = "mediatek,mt6991-dvfsrc-init" },
	{ /* sentinel */ }
};
MODULE_DEVICE_TABLE(of, mtk_dvfsrc_init_of_match);

static struct platform_driver mtk_dvfsrc_init_driver = {
	.probe = mtk_dvfsrc_init_probe,
	.driver = {
		.name = "mtk-dvfsrc-init",
		.of_match_table = mtk_dvfsrc_init_of_match,
		.pm = pm_sleep_ptr(&mtk_dvfsrc_init_pm),
	},
};
module_platform_driver(mtk_dvfsrc_init_driver);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Minimal MediaTek DVFSRC initialisation");
