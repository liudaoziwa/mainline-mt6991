// SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note
/*
 *
 * (C) COPYRIGHT 2015-2023 ARM Limited. All rights reserved.
 *
 * This program is free software and is provided to you under the terms of the
 * GNU General Public License version 2 as published by the Free Software
 * Foundation, and any use by you of this program is subject to the terms
 * of such GNU license.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, you can access it online at
 * http://www.gnu.org/licenses/gpl-2.0.html.
 *
 */

#include <mali_kbase.h>
#include <backend/gpu/mali_kbase_clk_rate_trace_mgr.h>
#include <linux/clk.h>
#include <linux/mutex.h>
#include <linux/soc/mediatek/mtk-mfg.h>
#include <linux/units.h>
#include <linux/workqueue.h>
#include "mali_kbase_config_platform.h"

/*
 * Both MFG clocks are read-only, CLK_GET_RATE_NOCACHE views of GPUEB
 * shared memory. CCF POST_RATE_CHANGE can report the pre-commit rate on
 * a downshift and misses firmware-only changes altogether. Use a single
 * source of notifications so a late CCF event cannot undo a readback.
 */
struct mt6991_clk_sync {
	struct kbase_device *kbdev;
	struct mutex lock; /* Serializes readback and publication across callers. */
	struct delayed_work recheck;
	struct notifier_block opp_nb;
};

static bool mt6991_active_rate(unsigned long rate)
{
	/* Allow meter variation around the 338..1612 MHz working table.
	 * Never feed the gated 26 MHz reference or invalid data to IPA.
	 */
	return rate >= 200 * HZ_PER_MHZ && rate <= 2000 * HZ_PER_MHZ;
}

static void *enumerate_gpu_clk(struct kbase_device *kbdev, unsigned int index)
{
	return index < kbdev->nr_clocks ? kbdev->clocks[index] : NULL;
}

static unsigned long get_gpu_clk_rate(struct kbase_device *kbdev, void *gpu_clk_handle)
{
	unsigned long rate = clk_get_rate(gpu_clk_handle);

	/* Probe only: seed the timer with the lowest pair if still gated. */
	return mt6991_active_rate(rate) ? rate : 338 * HZ_PER_MHZ;
}

static void mt6991_read_clks(struct mt6991_clk_sync *sync, bool transition)
{
	struct kbase_clk_rate_trace_manager *rtm = &sync->kbdev->pm.clk_rtm;
	struct kbase_clk_data *top = rtm->clks[KBASE_CLOCK_DOMAIN_TOP];
	struct kbase_clk_data *stack = rtm->clks[KBASE_CLOCK_DOMAIN_SHADER_CORES];
	unsigned long rate, stack_rate, delta, flags;

	mutex_lock(&sync->lock);
	if (!transition) {
		spin_lock_irqsave(&rtm->lock, flags);
		if (rtm->gpu_idle) {
			spin_unlock_irqrestore(&rtm->lock, flags);
			goto out;
		}
		spin_unlock_irqrestore(&rtm->lock, flags);
	}

	/* clk_get_rate() may sleep. GPU_ACTIVE and the IPA timer use TOP.
	 * Discard a pair if the stack OPP changed across the TOP read.
	 */
	stack_rate = clk_get_rate(stack->gpu_clk_handle);
	if (!mt6991_active_rate(stack_rate))
		goto out;
	rate = clk_get_rate(top->gpu_clk_handle);
	if (!mt6991_active_rate(rate) || stack_rate != clk_get_rate(stack->gpu_clk_handle))
		goto out;

	spin_lock_irqsave(&rtm->lock, flags);
	/* Ignore up to 4% TOP jitter on periodic reads at the same OPP. */
	delta = max(rate, top->clock_val) - min(rate, top->clock_val);
	if (delta && (transition || stack_rate != stack->clock_val ||
		      delta > top->clock_val / 25)) {
		top->clock_val = rate;
		if (!rtm->gpu_idle)
			kbase_clk_rate_trace_manager_notify_all(rtm, top->index, rate);
	}
	if (stack_rate != stack->clock_val) {
		stack->clock_val = stack_rate;
		if (!rtm->gpu_idle)
			kbase_clk_rate_trace_manager_notify_all(rtm, stack->index, stack_rate);
	}
	spin_unlock_irqrestore(&rtm->lock, flags);
out:
	mutex_unlock(&sync->lock);
}

static void mt6991_recheck_clks(struct work_struct *work)
{
	struct mt6991_clk_sync *sync = container_of(to_delayed_work(work),
						    struct mt6991_clk_sync, recheck);

	mt6991_read_clks(sync, false);
}

static void mt6991_refresh_clks(struct kbase_device *kbdev, bool transition)
{
	struct kbase_clk_data *top = kbdev->pm.clk_rtm.clks[KBASE_CLOCK_DOMAIN_TOP];
	struct mt6991_clk_sync *sync = top->plat_private;

	mt6991_read_clks(sync, transition);
	/* Firmware can publish after the power/OPP acknowledgment. Request
	 * one early recheck; devfreq covers later changes.
	 */
	if (transition)
		mod_delayed_work(system_wq, &sync->recheck, msecs_to_jiffies(4));
}

static int mt6991_opp_retried(struct notifier_block *nb, unsigned long event, void *data)
{
	struct mt6991_clk_sync *sync = container_of(nb, struct mt6991_clk_sync, opp_nb);

	if (!clk_is_match(sync->kbdev->clocks[KBASE_CLOCK_DOMAIN_TOP], data))
		return NOTIFY_DONE;

	/* Unlike a wake, an MFG retry must respect RTM idle. The firmware
	 * can publish the new pair after the mailbox reply.
	 */
	mt6991_read_clks(sync, false);
	mod_delayed_work(system_wq, &sync->recheck, msecs_to_jiffies(4));
	return NOTIFY_OK;
}

static int mt6991_clk_register(struct kbase_device *kbdev, void *handle,
			       struct notifier_block *nb)
{
	struct kbase_clk_data *clk = container_of(nb, struct kbase_clk_data, clk_rate_change_nb);
	struct mt6991_clk_sync *sync;
	int ret;

	if (kbdev->nr_clocks != 2 || !kbdev->clocks[KBASE_CLOCK_DOMAIN_SHADER_CORES])
		return -EINVAL;

	/* Register once both clocks exist. TOP owns the subscription so it
	 * is drained before either clock is freed during forward teardown.
	 */
	if (clk->index != KBASE_CLOCK_DOMAIN_SHADER_CORES)
		return 0;

	sync = kzalloc_obj(*sync);
	if (!sync)
		return -ENOMEM;
	sync->kbdev = kbdev;
	mutex_init(&sync->lock);
	INIT_DELAYED_WORK(&sync->recheck, mt6991_recheck_clks);
	sync->opp_nb.notifier_call = mt6991_opp_retried;
	ret = mtk_mfg_register_opp_notifier(&sync->opp_nb);
	if (ret) {
		kfree(sync);
		return ret;
	}
	kbdev->pm.clk_rtm.clks[KBASE_CLOCK_DOMAIN_TOP]->plat_private = sync;
	return 0;
}

static void mt6991_clk_unregister(struct kbase_device *kbdev, void *handle,
				  struct notifier_block *nb)
{
	struct kbase_clk_data *clk = container_of(nb, struct kbase_clk_data, clk_rate_change_nb);
	struct mt6991_clk_sync *sync = clk->plat_private;

	if (sync) {
		mtk_mfg_unregister_opp_notifier(&sync->opp_nb);
		cancel_delayed_work_sync(&sync->recheck);
		kfree(sync);
	}
}

struct kbase_clk_rate_trace_op_conf clk_rate_trace_ops = {
	.get_gpu_clk_rate = get_gpu_clk_rate,
	.enumerate_gpu_clk = enumerate_gpu_clk,
	.refresh_gpu_clks = mt6991_refresh_clks,
	.gpu_clk_notifier_register = mt6991_clk_register,
	.gpu_clk_notifier_unregister = mt6991_clk_unregister,
};
