// SPDX-License-Identifier: GPL-2.0-only
#include <mali_kbase.h>
#include <mali_kbase_config.h>
#include <linux/clk.h>
#include <linux/interconnect.h>
#include <linux/kstrtox.h>
#include <linux/moduleparam.h>
#include <linux/mutex.h>
#include <linux/pm_runtime.h>
#include <linux/workqueue.h>

#include "mali_kbase_config_platform.h"

/* ICC bandwidth units are kB/s; the default matches the proven 61.4 GB/s
 * (DVFSRC SW_BW == 0x3c0) vote that was validated against the fixed-vote
 * kernel.  The two tunables below exist so the active vote and the idle
 * release delay can be swept at runtime without rebuilding the kernel.
 */
#define MT6991_GPU_ACTIVE_BW_KBPS	61400000U
#define MT6991_GPU_IDLE_RELEASE_MS	500
#define MT6991_GPU_ACTIVE_BW_MAX_KBPS	400000000U
#define MT6991_GPU_RELEASE_MS_MAX	60000U

static DEFINE_MUTEX(mt6991_emi_lock);
static struct icc_path *mt6991_emi_path;
static struct device *mt6991_emi_dev;
static bool mt6991_emi_voted;
static unsigned int mt6991_active_bw_kbps = MT6991_GPU_ACTIVE_BW_KBPS;
static unsigned int mt6991_release_ms = MT6991_GPU_IDLE_RELEASE_MS;

static int mt6991_active_bw_set(const char *val, const struct kernel_param *kp)
{
	unsigned int bw;
	int ret;

	ret = kstrtouint(val, 0, &bw);
	if (ret)
		return ret;
	if (bw > MT6991_GPU_ACTIVE_BW_MAX_KBPS)
		return -EINVAL;

	mutex_lock(&mt6991_emi_lock);
	mt6991_active_bw_kbps = bw;
	/* Re-apply immediately so a running workload sees the new vote. */
	if (mt6991_emi_path && mt6991_emi_voted)
		ret = icc_set_bw(mt6991_emi_path, bw, bw);
	mutex_unlock(&mt6991_emi_lock);

	return ret;
}

static int mt6991_active_bw_get(char *buf, const struct kernel_param *kp)
{
	return sysfs_emit(buf, "%u\n", READ_ONCE(mt6991_active_bw_kbps));
}

static const struct kernel_param_ops mt6991_active_bw_ops = {
	.set = mt6991_active_bw_set,
	.get = mt6991_active_bw_get,
};

module_param_cb(active_bw_kbps, &mt6991_active_bw_ops, &mt6991_active_bw_kbps,
		0644);
MODULE_PARM_DESC(active_bw_kbps,
		 "GPU DRAM bandwidth vote while active, in kB/s (default 61400000)");

static int mt6991_release_ms_set(const char *val, const struct kernel_param *kp)
{
	unsigned int ms;
	int ret;

	ret = kstrtouint(val, 0, &ms);
	if (ret)
		return ret;
	if (ms > MT6991_GPU_RELEASE_MS_MAX)
		return -EINVAL;

	mt6991_release_ms = ms;
	return 0;
}

static int mt6991_release_ms_get(char *buf, const struct kernel_param *kp)
{
	return sysfs_emit(buf, "%u\n", READ_ONCE(mt6991_release_ms));
}

static const struct kernel_param_ops mt6991_release_ms_ops = {
	.set = mt6991_release_ms_set,
	.get = mt6991_release_ms_get,
};

module_param_cb(release_ms, &mt6991_release_ms_ops, &mt6991_release_ms, 0644);
MODULE_PARM_DESC(release_ms,
		 "Delay before releasing the GPU DRAM vote after idle, in ms (default 500)");

static void mt6991_release_gpu_bw(struct work_struct *work)
{
	struct device *dev;
	int ret = 0;

	mutex_lock(&mt6991_emi_lock);
	dev = mt6991_emi_dev;
	if (mt6991_emi_path) {
		ret = icc_set_bw(mt6991_emi_path, 0, 0);
		if (!ret)
			mt6991_emi_voted = false;
	}
	mutex_unlock(&mt6991_emi_lock);

	if (ret && dev)
		dev_err_ratelimited(dev, "failed to release GPU DRAM vote: %d\n", ret);
}

static DECLARE_DELAYED_WORK(mt6991_gpu_bw_release_work, mt6991_release_gpu_bw);

static int mt6991_gpu_bw_vote(struct device *dev, bool active)
{
	unsigned int bw;
	int ret;

	mutex_lock(&mt6991_emi_lock);
	if (!mt6991_emi_path) {
		ret = -ENODEV;
	} else if (active) {
		bw = mt6991_active_bw_kbps;
		ret = icc_set_bw(mt6991_emi_path, bw, bw);
		if (!ret)
			mt6991_emi_voted = true;
	} else {
		ret = icc_set_bw(mt6991_emi_path, 0, 0);
		if (!ret)
			mt6991_emi_voted = false;
	}
	mutex_unlock(&mt6991_emi_lock);

	if (ret)
		dev_err_ratelimited(dev, "failed to %s GPU DRAM vote: %d\n",
				    active ? "raise" : "release", ret);

	return ret;
}

static int mt6991_dvfsrc_icc_init(struct kbase_device *kbdev)
{
	struct icc_path *path;

	path = devm_of_icc_get(kbdev->dev, "dram");
	if (IS_ERR(path))
		return dev_err_probe(kbdev->dev, PTR_ERR(path),
				     "failed to get DVFSRC EMI path\n");
	if (!path)
		return dev_err_probe(kbdev->dev, -ENODEV,
				     "DVFSRC EMI interconnect is unavailable\n");

	mutex_lock(&mt6991_emi_lock);
	mt6991_emi_path = path;
	mt6991_emi_dev = kbdev->dev;
	mutex_unlock(&mt6991_emi_lock);

	dev_info(kbdev->dev,
		 "DVFSRC EMI path ready; GPU vote is active-only with %u ms idle release (active %u kB/s)\n",
		 mt6991_release_ms, mt6991_active_bw_kbps);
	return 0;
}

static void mt6991_dvfsrc_icc_term(struct kbase_device *kbdev)
{
	int ret = 0;

	cancel_delayed_work_sync(&mt6991_gpu_bw_release_work);

	mutex_lock(&mt6991_emi_lock);
	if (mt6991_emi_path)
		ret = icc_set_bw(mt6991_emi_path, 0, 0);
	mt6991_emi_path = NULL;
	mt6991_emi_dev = NULL;
	mt6991_emi_voted = false;
	mutex_unlock(&mt6991_emi_lock);

	if (ret)
		dev_warn(kbdev->dev, "failed to clear GPU DRAM vote: %d\n", ret);
}

static int mt6991_runtime_init(struct kbase_device *kbdev)
{
	unsigned int i;
	int ret;

	if (!kbdev->dev->pm_domain || kbdev->nr_clocks != 2)
		return dev_err_probe(kbdev->dev, -EINVAL,
				     "MFG power domain and core/stacks clocks required\n");

	ret = mt6991_dvfsrc_icc_init(kbdev);
	if (ret)
		return ret;

	ret = pm_runtime_set_active(kbdev->dev);
	if (ret) {
		mt6991_dvfsrc_icc_term(kbdev);
		return ret;
	}
	pm_runtime_enable(kbdev->dev);
	ret = pm_runtime_resume_and_get(kbdev->dev);
	if (ret < 0)
		goto disable_pm;

	for (i = 0; i < kbdev->nr_clocks; i++) {
		ret = clk_prepare_enable(kbdev->clocks[i]);
		if (ret)
			goto disable_clocks;
	}

	/* Keep the existing genpd/GPUEB owner powered during initial bring-up.
	 * Runtime power cycling and devfreq are separate validation steps.
	 */
	dev_info(kbdev->dev, "MT6991 KBase bring-up: MFG runtime reference pinned\n");
	return 0;

disable_clocks:
	while (i--)
		clk_disable_unprepare(kbdev->clocks[i]);
	pm_runtime_put_noidle(kbdev->dev);
disable_pm:
	pm_runtime_disable(kbdev->dev);
	mt6991_dvfsrc_icc_term(kbdev);
	return ret;
}

static void mt6991_runtime_term(struct kbase_device *kbdev)
{
	unsigned int i = kbdev->nr_clocks;

	mt6991_dvfsrc_icc_term(kbdev);

	while (i--)
		clk_disable_unprepare(kbdev->clocks[i]);
	pm_runtime_put_noidle(kbdev->dev);
	pm_runtime_disable(kbdev->dev);
}

static int mt6991_power_on(struct kbase_device *kbdev)
{
	return 1;
}

static void mt6991_power_off(struct kbase_device *kbdev)
{
}

static int mt6991_runtime_on(struct kbase_device *kbdev)
{
	return 0;
}

static void mt6991_gpu_active(struct kbase_device *kbdev)
{
	cancel_delayed_work_sync(&mt6991_gpu_bw_release_work);
	mt6991_gpu_bw_vote(kbdev->dev, true);
	kbdev->pm.runtime_active = true;
}

static void mt6991_gpu_idle(struct kbase_device *kbdev)
{
	kbdev->pm.runtime_active = false;
	mod_delayed_work(system_wq, &mt6991_gpu_bw_release_work,
			 msecs_to_jiffies(READ_ONCE(mt6991_release_ms)));
}

struct kbase_pm_callback_conf pm_callbacks = {
	.power_on_callback = mt6991_power_on,
	.power_off_callback = mt6991_power_off,
	.power_runtime_init_callback = mt6991_runtime_init,
	.power_runtime_term_callback = mt6991_runtime_term,
	.power_runtime_on_callback = mt6991_runtime_on,
	.power_runtime_off_callback = mt6991_power_off,
	.power_runtime_gpu_active_callback = mt6991_gpu_active,
	.power_runtime_gpu_idle_callback = mt6991_gpu_idle,
};
