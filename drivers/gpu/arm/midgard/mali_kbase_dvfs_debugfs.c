// SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note
/*
 *
 * (C) COPYRIGHT 2020-2023 ARM Limited. All rights reserved.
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

#include "mali_kbase_dvfs_debugfs.h"
#include <mali_kbase.h>
#include <backend/gpu/mali_kbase_clk_rate_trace_mgr.h>
#include <hw_access/mali_kbase_hw_access.h>
#include <linux/seq_file.h>

#if IS_ENABLED(CONFIG_DEBUG_FS)

#if MALI_USE_CSF && defined(CONFIG_MALI_DEVFREQ) && !defined(CONFIG_MALI_MIDGARD_DVFS)
/* No PM reference, SAMPLE command or DVFS query. The last two counters
 * are observed back-to-back; GPU_ACTIVE is latched by the IPA timer.
 */
static int dvfs_clock_snapshot_show(struct seq_file *file, void *unused)
{
	struct kbase_device *kbdev = file->private;
	struct kbase_clk_rate_trace_manager *rtm = &kbdev->pm.clk_rtm;
	struct kbasep_pm_metrics_state *m = &kbdev->pm.backend.metrics;
	struct kbase_ipa_control *ipa = &kbdev->csf.ipa_control;
	const struct kbase_ipa_control_session *session = m->ipa_control_client;
	const struct kbase_ipa_control_prfcnt *cnt;
	unsigned long flags, top = 0, stack = 0;
	u64 begin, end, window, cycles, pending, active = 0, total = 0;
	u32 rate, busy, idle, protm;
	bool rtm_idle, ready, paused, valid;

	begin = ktime_get_ns();
	spin_lock_irqsave(&rtm->lock, flags);
	if (rtm->clks[KBASE_CLOCK_DOMAIN_TOP])
		top = rtm->clks[KBASE_CLOCK_DOMAIN_TOP]->clock_val;
	if (rtm->clks[KBASE_CLOCK_DOMAIN_SHADER_CORES])
		stack = rtm->clks[KBASE_CLOCK_DOMAIN_SHADER_CORES]->clock_val;
	rtm_idle = rtm->gpu_idle;
	spin_unlock_irqrestore(&rtm->lock, flags);

	/* The metrics client is registered for the lifetime of this file. */
	if (!session || !session->active || session->num_prfcnts != 1)
		return -ENODATA;
	cnt = &session->prfcnts[0];
	if (cnt->type != KBASE_IPA_CORE_TYPE_CSHW || !cnt->gpu_norm ||
	    cnt->select_idx >= KBASE_IPA_CONTROL_NUM_BLOCK_COUNTERS)
		return -ENODATA;

	spin_lock_irqsave(&m->lock, flags);
	spin_lock(&kbdev->hwaccess_lock);
	spin_lock(&ipa->lock);
	ready = kbdev->pm.backend.gpu_ready;
	paused = ipa->sampling_paused;
	window = ktime_to_ns(m->time_period_start);
	busy = m->values.time_busy;
	idle = m->values.time_idle;
	protm = m->values.time_in_protm;
	rate = ipa->cur_gpu_rate;
	cycles = cnt->latest_raw_value;
	pending = cnt->accumulated_diff;
	valid = !rtm_idle && ready && !paused && kbdev->pm.backend.gpu_powered &&
		!kbdev->pm.backend.in_reset && !kbdev->protected_mode &&
		kbdev->pm.backend.mcu_state == KBASE_MCU_ON;
	if (valid) {
		active = kbase_reg_read64(kbdev, IPA_VALUE_CSHW_OFFSET(cnt->select_idx));
		total = kbase_backend_get_cycle_cnt(kbdev);
	}
	end = ktime_get_ns();
	spin_unlock(&ipa->lock);
	spin_unlock(&kbdev->hwaccess_lock);
	spin_unlock_irqrestore(&m->lock, flags);

	seq_printf(file, "begin_ns=%llu end_ns=%llu window_raw_ns=%llu ", begin, end, window);
	seq_printf(file, "ipa_Hz=%u top_Hz=%lu stack_Hz=%lu ", rate, top, stack);
	seq_printf(file, "cycles=%llu pending_ns=%llu busy=%u idle=%u protected=%u ",
		   cycles, pending, busy, idle, protm);
	seq_printf(file, "ready=%u rtm_idle=%u paused=%u valid=%u active=%llu total=%llu\n",
		   ready, rtm_idle, paused, valid, active, total);
	return 0;
}
DEFINE_SHOW_ATTRIBUTE(dvfs_clock_snapshot);
#endif

/**
 * kbasep_dvfs_utilization_debugfs_show() - Print the DVFS utilization info
 *
 * @file: The seq_file for printing to
 * @data: The debugfs dentry private data, a pointer to kbase_context
 *
 * Return: Negative error code or 0 on success.
 */
static int kbasep_dvfs_utilization_debugfs_show(struct seq_file *file, void *data)
{
	struct kbase_device *kbdev = file->private;

	CSTD_UNUSED(data);
#if MALI_USE_CSF
#if IS_ENABLED(CONFIG_MALI_MIDGARD_DVFS) && \
	IS_ENABLED(CONFIG_MALI_MTK_DVFS_POLICY)
	seq_printf(file, "busy_time: %u idle_time: %u protm_time: %u\n",
			kbdev->pm.backend.metrics.values.time_busy[0],
			kbdev->pm.backend.metrics.values.time_idle[0],
			kbdev->pm.backend.metrics.values.time_in_protm);
#else
	seq_printf(file, "busy_time: %u idle_time: %u protm_time: %u\n",
		   kbdev->pm.backend.metrics.values.time_busy,
		   kbdev->pm.backend.metrics.values.time_idle,
		   kbdev->pm.backend.metrics.values.time_in_protm);
#endif /* CONFIG_MALI_MIDGARD_DVFS && CONFIG_MALI_MTK_DVFS_POLICY */
#else
	seq_printf(file, "busy_time: %u idle_time: %u\n",
		   kbdev->pm.backend.metrics.values.time_busy,
		   kbdev->pm.backend.metrics.values.time_idle);
#endif

	return 0;
}

static int kbasep_dvfs_utilization_debugfs_open(struct inode *in, struct file *file)
{
	return single_open(file, kbasep_dvfs_utilization_debugfs_show, in->i_private);
}

static const struct file_operations kbasep_dvfs_utilization_debugfs_fops = {
	.open = kbasep_dvfs_utilization_debugfs_open,
	.read = seq_read,
	.llseek = seq_lseek,
	.release = single_release,
};

void kbase_dvfs_status_debugfs_init(struct kbase_device *kbdev)
{
	struct dentry *file;
	const mode_t mode = 0444;

	if (WARN_ON(!kbdev || IS_ERR_OR_NULL(kbdev->mali_debugfs_directory)))
		return;

	file = debugfs_create_file("dvfs_utilization", mode, kbdev->mali_debugfs_directory, kbdev,
				   &kbasep_dvfs_utilization_debugfs_fops);

	if (IS_ERR_OR_NULL(file)) {
		dev_warn(kbdev->dev, "Unable to create dvfs debugfs entry");
	}

#if MALI_USE_CSF && defined(CONFIG_MALI_DEVFREQ) && !defined(CONFIG_MALI_MIDGARD_DVFS)
	debugfs_create_file("dvfs_clock_snapshot", 0400, kbdev->mali_debugfs_directory,
			    kbdev, &dvfs_clock_snapshot_fops);
#endif
}

#else
/*
 * Stub functions for when debugfs is disabled
 */
void kbase_dvfs_status_debugfs_init(struct kbase_device *kbdev)
{
}

#endif /* CONFIG_DEBUG_FS */
