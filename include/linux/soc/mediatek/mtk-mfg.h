/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef __SOC_MEDIATEK_MTK_MFG_H
#define __SOC_MEDIATEK_MTK_MFG_H

#include <linux/kconfig.h>

struct notifier_block;

/* A blocking notification after an asynchronous OPP retry. The data is
 * the provider's core clk, valid only during the callback. Read back the
 * actual clocks: an IPI reply alone doesn't imply that a rate was applied.
 */
#if IS_ENABLED(CONFIG_MTK_MFG_PM_DOMAIN)
int mtk_mfg_register_opp_notifier(struct notifier_block *nb);
void mtk_mfg_unregister_opp_notifier(struct notifier_block *nb);
#else
static inline int mtk_mfg_register_opp_notifier(struct notifier_block *nb)
{
	return 0;
}

static inline void mtk_mfg_unregister_opp_notifier(struct notifier_block *nb) {}
#endif

#endif
