// SPDX-License-Identifier: GPL-2.0-only
#include <mali_kbase.h>
#include <mali_kbase_config.h>
#include <linux/clk.h>
#include <linux/pm_runtime.h>

#include "mali_kbase_config_platform.h"

static int mt6991_runtime_init(struct kbase_device *kbdev)
{
	unsigned int i;
	int ret;

	if (!kbdev->dev->pm_domain || kbdev->nr_clocks != 2)
		return dev_err_probe(kbdev->dev, -EINVAL,
				     "MFG power domain and core/stacks clocks required\n");

	ret = pm_runtime_set_active(kbdev->dev);
	if (ret)
		return ret;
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
	return ret;
}

static void mt6991_runtime_term(struct kbase_device *kbdev)
{
	unsigned int i = kbdev->nr_clocks;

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
	kbdev->pm.runtime_active = true;
}

static void mt6991_gpu_idle(struct kbase_device *kbdev)
{
	kbdev->pm.runtime_active = false;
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
