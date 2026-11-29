// SPDX-License-Identifier: GPL-2.0-only
#include <linux/cpuidle.h>
#include <linux/init.h>
#include <linux/module.h>
#include <linux/of.h>

#include <asm/cpuidle.h>

static int mt6991_enter_wfi(struct cpuidle_device *dev,
			    struct cpuidle_driver *drv, int index)
{
	cpu_do_idle();
	return index;
}

static struct cpuidle_driver mt6991_idle_driver = {
	.name = "mt6991_wfi",
	.owner = THIS_MODULE,
	.states = {
		{
			.enter = mt6991_enter_wfi,
			.exit_latency = 1,
			.target_residency = 1,
			.name = "WFI",
			.desc = "ARM WFI",
		},
		/* The s2idle core requires a state above index 0 to freeze ticks. */
		{
			.enter = mt6991_enter_wfi,
			.enter_s2idle = mt6991_enter_wfi,
			.exit_latency = 1,
			.target_residency = 1,
			.name = "WFI-S2IDLE",
			.desc = "WFI with frozen timekeeping",
		},
	},
	.safe_state_index = 0,
	.state_count = 2,
};

static int __init mt6991_cpuidle_init(void)
{
	if (!of_machine_is_compatible("mediatek,mt6991"))
		return -ENODEV;

	return cpuidle_register(&mt6991_idle_driver, NULL);
}
device_initcall(mt6991_cpuidle_init);
