// SPDX-License-Identifier: GPL-2.0
/* One-shot test for the bootloader-installed RMX6688 VCP and MMUP. */
#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/arm-smccc.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/reboot.h>
#include <linux/soc/mediatek/mtk_sip_svc.h>
#include <linux/suspend.h>

#include "codec.h"
#include "hfrp.h"

#define VCP_CONTROL	MTK_SIP_SMC_CMD(0x52c)
#define VCP_RESET	2
#define VCP_RELEASE	3
#define MMUP_RESET	5
#define MMUP_RELEASE	6
#define TCM_SIZE	0x60000
#define MMUP_OFFSET	0x2d000
#define LK_POWER	0xc200002d
#define LK_POWER_WARM	0xc200226d
#define SRAM_CLKISO	BIT(5)
#define SRAM_ISOINT_B	BIT(6)
#define SRAM_WAKE	BIT(9)
#define SRAM_ACK	BIT(13)
#define GIPC_IN_SET	0x28
#define GIPC_VCP_SHUT	BIT(14)
#define GIPC_MMUP_SHUT	BIT(10)
#define GPR_REBOOT	0x54
#define REBOOT_READY	0x34
#define READY_PIN	7
#define READY_WORD	(READY_PIN * 8)
#define SHM_BASE	0x44
#define SHM_SIZE	0x48
#define SHM_LOG		0x4c

static unsigned int stage;
module_param(stage, uint, 0400);
MODULE_PARM_DESC(stage, "0 inspect, 1 tables, 2 controls, 3 queues, advance to 4 translate then 5 MMUP or 6 query formats");

static unsigned int hw_mb = 32;
module_param(hw_mb, uint, 0400);
MODULE_PARM_DESC(hw_mb, "Codec DMA pool in MiB, 32 (default) or 64 at probe time");

struct vcp_test {
	void __iomem *sram, *power, *ready, *ap;
	void __iomem *core[2], *box[5];
	void *shm;
	dma_addr_t dma;
	u32 initial_power;
	struct hfrp map;
	bool running, reset_confirmed;
};

static struct vcp_test test;
static DEFINE_MUTEX(session_lock);
static bool suspended, stopping;

bool mt6991_vcp_stopping(void)
{
	return READ_ONCE(stopping);
}
EXPORT_SYMBOL_GPL(mt6991_vcp_stopping);

u32 mt6991_vcp_hw_bytes(void)
{
	return test.map.hw_bytes;
}
EXPORT_SYMBOL_GPL(mt6991_vcp_hw_bytes);

/* A session can wait for userspace. Keep the global transition mutex out
 * of that path, and reject suspend before the freezer stops the player.
 */
static int vcp_pm(struct notifier_block *nb, unsigned long event, void *unused)
{
	switch (event) {
	case PM_SUSPEND_PREPARE:
	case PM_HIBERNATION_PREPARE:
	case PM_RESTORE_PREPARE:
		if (!mutex_trylock(&session_lock))
			return notifier_from_errno(-EBUSY);
		suspended = true;
		mutex_unlock(&session_lock);
		break;
	case PM_POST_SUSPEND:
	case PM_POST_HIBERNATION:
	case PM_POST_RESTORE:
		mutex_lock(&session_lock);
		suspended = false;
		mutex_unlock(&session_lock);
		break;
	}
	return NOTIFY_OK;
}

static int vcp_reboot(struct notifier_block *nb, unsigned long event, void *unused)
{
	WRITE_ONCE(stopping, true);
	/* Wait for the client's flush, power release and dual-core reset. */
	guard(mutex)(&session_lock);
	return NOTIFY_DONE;
}

static struct notifier_block pm_nb = { .notifier_call = vcp_pm };
static struct notifier_block reboot_nb = { .notifier_call = vcp_reboot };

static int vcp_smc(u32 op, u32 arg)
{
	struct arm_smccc_res res;

	arm_smccc_smc(VCP_CONTROL, op, arg, 0, 0, 0, 0, 0, &res);
	pr_info("op=%u arg=%u ret=%ld\n", op, arg, res.a0);
	return res.a0 ? -EIO : 0;
}

static int vcp_reset(struct vcp_test *v)
{
	unsigned int id, attempt;
	u32 val;
	int ret;

	for (id = 0; id < ARRAY_SIZE(v->core); id++) {
		for (attempt = 0; attempt < 2; attempt++) {
			ret = vcp_smc(id ? MMUP_RESET : VCP_RESET, 1);
			if (!ret && !readl_poll_timeout(v->core[id], val,
							val == 0xff00, 10, 10000))
				break;
			usleep_range(1000, 2000);
		}
		if (attempt == 2) {
			pr_err("core%u reset failed, rst=%x\n", id, readl(v->core[id]));
			return ret ?: -ETIMEDOUT;
		}
	}
	return 0;
}

static void vcp_state(struct vcp_test *v, unsigned int id)
{
	void __iomem *c = v->core[id];
	void __iomem *b = v->box[id ? 4 : 2];
	void __iomem *s = v->sram + (id ? MMUP_OFFSET : 0);

	pr_info("core%u rst=%x status=%x pc=%x lr=%x sp=%x latch=%x/%x/%x\n",
		id, readl(c), readl(c + 0x70), readl(c + 0x80), readl(c + 0x84),
		readl(c + 0x88), readl(c + 0xd0), readl(c + 0xd4), readl(c + 0xd8));
	pr_info("core%u vlp=%x mbox tx=%x rx=%x word14=%x gpr=%x/%x/%x\n",
		id, readl(v->ready), readl(b + MBOX_SET), readl(b + MBOX_CLR),
		readl(b + READY_WORD), readl(c + SHM_BASE), readl(c + SHM_SIZE),
		readl(c + SHM_LOG));
	pr_info("core%u tcm=%x/%x/%x/%x/%x/%x/%x/%x\n", id,
		readl(s), readl(s + 4), readl(s + 8), readl(s + 12),
		readl(s + 16), readl(s + 20), readl(s + 24), readl(s + 28));
	pr_info("core%u header=%x/%x/%x/%x/%x/%x/%x/%x image=%x/%x\n", id,
		readl(s + 32), readl(s + 36), readl(s + 40), readl(s + 44),
		readl(s + 48), readl(s + 52), readl(s + 56), readl(s + 60),
		readl(s + 0x2000), readl(s + 0x2004));
	/* RV33_A exception handler in RMX6688 vcp_a at 0x151d8. */
	if (id && readl(s + 0x28) == 0x31ba4)
		pr_info("MMUP trap count=%x mepc=%x mtval=%x mcause=%x\n",
			readl(s + 0x2577c), readl(s + 0x25784),
			readl(s + 0x25794), readl(s + 0x2579c));
}

static int boot_core(struct vcp_test *v, unsigned int id)
{
	void __iomem *c = v->core[id];
	void __iomem *b = v->box[id ? 4 : 2];
	void __iomem *image = v->sram + (id ? MMUP_OFFSET : 0) + 0x2000;
	u32 pending, size, i;
	int ret;

	writel(pack_addr(HFRP_SHM), c + SHM_BASE);
	writel(SHM_BYTES, c + SHM_SIZE);
	writel(pack_addr(HFRP_SHM + (id ? LOG_BASE : LOG_END)), c + SHM_LOG);
	readl(c + SHM_LOG);
	ret = vcp_smc(id ? MMUP_RELEASE : VCP_RELEASE, 1);
	if (ret)
		return ret;

	for (i = 0; i < 4 && !(readl(b + MBOX_CLR) & BIT(READY_PIN)); i++) {
		pr_info("core%u sample%u pc=%x lr=%x sp=%x image=%x rx=%x\n", id, i,
			readl(c + 0x80), readl(c + 0x84), readl(c + 0x88),
			readl(image), readl(b + MBOX_CLR));
		usleep_range(100, 150);
	}
	/* Both READY pins follow TX lengths 6, 2, 3, 2 in 64-bit slots. */
	ret = readl_poll_timeout(b + MBOX_CLR, pending, pending & BIT(READY_PIN),
				 100, 500000);
	vcp_state(v, id);
	if (ret)
		return ret;
	size = readl(b + READY_WORD);
	writel(BIT(READY_PIN), b + MBOX_CLR);
	pr_info("core%u READY IPI %u tcm=%#x\n", id, id ? 26 : 5, size);
	return size == TCM_SIZE ? 0 : -EPROTO;
}

static int shutdown_core(struct vcp_test *v, unsigned int id)
{
	void __iomem *gpr = v->core[id] + GPR_REBOOT;
	u32 val;
	int ret;

	writel(id ? GIPC_MMUP_SHUT : GIPC_VCP_SHUT, v->ap + GIPC_IN_SET);
	ret = readl_poll_timeout(gpr, val, val == REBOOT_READY &&
				 (id || readl(gpr + 4) == REBOOT_READY), 10, 100000);
	pr_info("core%u shutdown gpr=%x/%x ret=%d\n", id, val, readl(gpr + 4), ret);
	udelay(10);
	return ret;
}

/* Follow scpsys_sram_enable/disable without cycling the parent MTCMOS. */
static int vcp_sram(struct vcp_test *v, bool wake)
{
	void __iomem *p = v->power;
	u32 val = readl(p);
	int ret;

	if (wake) {
		writel(val | SRAM_WAKE, p);
		ret = readl_poll_timeout(p, val, val & SRAM_ACK, 5, 10000);
		if (ret)
			return ret;
		writel(val | SRAM_ISOINT_B, p);
		udelay(1);
		writel((val | SRAM_ISOINT_B) & ~SRAM_CLKISO, p);
		return readl(p) == ((LK_POWER | SRAM_WAKE | SRAM_ACK |
				      SRAM_ISOINT_B) & ~SRAM_CLKISO) ? 0 : -EIO;
	}
	writel(val | SRAM_CLKISO, p);
	if (v->initial_power == LK_POWER_WARM)
		goto check;
	val = (val | SRAM_CLKISO) & ~SRAM_ISOINT_B;
	writel(val, p);
	udelay(1);
	writel(val & ~SRAM_WAKE, p);
check:
	ret = readl_poll_timeout(p, val, val == v->initial_power, 5, 10000);
	pr_info("restored power=%x\n", val);
	return ret;
}

static int vcp_check_region(struct vcp_test *v)
{
	static const u32 offset[][4] = {
		{ 0, 0x2000, 0x200000, 0x3d9000 },
		{ MMUP_OFFSET, MMUP_OFFSET + 0x2000, 0x600000, 0x623000 },
	};
	unsigned int id, i;

	for (id = 0; id < ARRAY_SIZE(offset); id++) {
		void __iomem *s = v->sram + offset[id][0];

		if (readl(s + 0x48) != HFRP_PA + offset[id][0])
			return -EINVAL;
		for (i = 0; i < ARRAY_SIZE(offset[id]); i++) {
			void __iomem *reg = s + 4 + i * 8;
			u32 addr = pack_addr(HFRP_CODE + offset[id][i]);

			if (readl(reg) != addr) {
				pr_err("core%u region%u read %x expected %x\n", id, i, readl(reg), addr);
				return -EIO;
			}
		}
	}
	return 0;
}

static int run_firmware(struct vcp_test *v, unsigned int target, vdec_client_t client, void *data)
{
	struct vdec_link link = {
		.box = v->box[0], .shared = v->shm + DEC_BASE,
		.sw = v->map.sw, .hw = v->map.hw,
	};
	bool ready[2] = {};
	unsigned int i;
	int ret;

	/* A second MMUP RESET without an intervening RELEASE returns -1. */
	if (!v->reset_confirmed) {
		ret = vcp_reset(v);
		if (ret)
			return ret;
	} else if (readl(v->core[0]) != 0xff00 || readl(v->core[1]) != 0xff00) {
		return -EBUSY;
	}
	v->reset_confirmed = false;
	memset(v->shm, 0, SHM_BYTES);
	if (client)
		strscpy(v->shm + DEC_PROP, "vendor.mtk.vdec.frame.layout.mode 0", 0x400);
	for (i = 0; i < ARRAY_SIZE(v->box); i++) {
		u32 pending = readl(v->box[i] + MBOX_CLR);

		if (pending) {
			pr_info("box%u stale=%x\n", i, pending);
			writel(pending, v->box[i] + MBOX_CLR);
		}
	}
	v->running = true;
	ret = boot_core(v, 1);
	ready[1] = !ret;
	if (!ret && target >= 6) {
		ret = boot_core(v, 0);
		ready[0] = !ret;
		if (!ret)
			ret = codec_query(v->box, v->shm);
		if (!ret && client)
			ret = client(&link, data);
		if (ret)
			vcp_state(v, 0);
	}
	for (i = 0; i < ARRAY_SIZE(v->box); i++)
		pr_info("box%u tx=%x rx=%x\n", i, readl(v->box[i] + MBOX_SET),
			readl(v->box[i] + MBOX_CLR));
	if (hfrp_report(&v->map) && !ret)
		ret = -EIO;
	pr_info("firmware result=%d ready=%d/%d\n", ret, ready[1], ready[0]);
	for (i = 0; i < ARRAY_SIZE(ready); i++)
		if (ready[i] && shutdown_core(v, i) && !ret)
			ret = -ETIMEDOUT;
	if (vcp_reset(v)) {
		pr_err("shutdown not confirmed, retaining DMA and power until reboot\n");
		return -EBUSY;
	}
	v->running = false;
	v->reset_confirmed = true;
	for (i = 0; i < ARRAY_SIZE(v->core); i++) {
		writel(0, v->core[i] + SHM_BASE);
		writel(0, v->core[i] + SHM_SIZE);
		writel(0, v->core[i] + SHM_LOG);
	}
	return ret;
}

static int vcp_run(struct device *dev, struct vcp_test *v)
{
	void __iomem *mm;
	int ret;

	pr_info("power=%x vlp=%x stage=%u\n", readl(v->power), readl(v->ready), stage);
	vcp_state(v, 1);
	vcp_state(v, 0);
	mm = devm_platform_ioremap_resource(to_platform_device(dev), 8);
	if (IS_ERR(mm))
		return PTR_ERR(mm);
	pr_info("MM SMMU idr=%x/%x/%x cr0=%x ack=%x gbpa=%x gerror=%x\n",
		readl(mm), readl(mm + 4), readl(mm + 0x14), readl(mm + 0x20),
		readl(mm + 0x24), readl(mm + 0x44), readl(mm + 0x60));
	pr_info("MM SMMU strtab=%llx cfg=%x cmdq=%llx evtq=%llx\n",
		readq(mm + 0x80), readl(mm + 0x88), readq(mm + 0x90), readq(mm + 0xa0));
	if (!stage) {
		hfrp_log();
		return 0;
	}
	if (readl(v->core[0]) != 0xff00 || readl(v->core[1]) != 0xff00 ||
	    readl(v->sram + 0x28) != 0x280a0 || readl(v->sram + MMUP_OFFSET + 0x28) != 0x31ba4 ||
	    vcp_check_region(v))
		return -EBUSY;
	ret = hfrp_check(mm);
	if (ret)
		return ret;

	v->shm = dma_alloc_coherent(dev, SHM_BYTES, &v->dma, GFP_KERNEL);
	if (!v->shm)
		return -ENOMEM;
	pr_info("DMA=%pad size=%#x\n", &v->dma, SHM_BYTES);
	v->map.mm = mm;
	v->map.dev = dev;
	v->map.hw_bytes = hw_mb * SZ_1M;
	ret = hfrp_start(&v->map, v->dma, SHM_BYTES, stage);
	if (v->map.installed) {
		if (hfrp_report(&v->map) && !ret)
			ret = -EIO;
		hfrp_log();
		return ret;
	}
	hfrp_free(&v->map);
	dma_free_coherent(dev, SHM_BYTES, v->shm, v->dma);
	return ret;
}

static int advance(unsigned int target, vdec_client_t client, void *data)
{
	struct vcp_test *v = &test;
	int ret = -EINVAL;

	if (!mutex_trylock(&session_lock))
		return -EBUSY;
	if (suspended || mt6991_vcp_stopping()) {
		ret = -EBUSY;
		goto out;
	}
	if (target < 4 || target > 6 || !v->map.installed || v->running ||
	    (target == 4 ? stage != 3 : stage < 4))
		goto out;
	if (readl(v->power) != v->initial_power) {
		ret = -EHOSTDOWN;
		goto out;
	}
	ret = vcp_sram(v, true);
	if (!ret && target == 4)
		ret = hfrp_enable(&v->map);
	else if (!ret && readl(v->map.mm + 0x24) == 0xd && !hfrp_report(&v->map))
		ret = run_firmware(v, target, client, data);
	else if (!ret)
		ret = -EIO;
	if (!v->running && vcp_sram(v, false))
		ret = -EIO;
out:
	if (!ret)
		stage = target;
	pr_info("stage=%u result=%d\n", target, ret);
	mutex_unlock(&session_lock);
	return ret;
}

int mt6991_vcp_decode(vdec_client_t client, void *data)
{
	return client ? advance(6, client, data) : -EINVAL;
}
EXPORT_SYMBOL_GPL(mt6991_vcp_decode);

static int advance_set(const char *val, const struct kernel_param *kp)
{
	unsigned int target;
	int ret = kstrtouint(val, 0, &target);

	return ret ?: advance(target, NULL, NULL);
}

static const struct kernel_param_ops advance_ops = { .set = advance_set };
module_param_cb(advance, &advance_ops, NULL, 0200);

static int vcp_map(struct device *dev, struct vcp_test *v)
{
	unsigned int i;

	v->power = devm_ioremap(dev, 0x1c004e60, 4);
	v->ready = devm_ioremap(dev, 0x1c00091c, 4);
	v->ap = devm_platform_ioremap_resource(to_platform_device(dev), 9);
	if (IS_ERR(v->ap))
		return PTR_ERR(v->ap);
	if (!v->power || !v->ready)
		return -ENOMEM;
	v->sram = devm_platform_ioremap_resource(to_platform_device(dev), 0);
	if (IS_ERR(v->sram))
		return PTR_ERR(v->sram);
	for (i = 0; i < ARRAY_SIZE(v->core); i++) {
		v->core[i] = devm_platform_ioremap_resource(to_platform_device(dev), 1 + i);
		if (IS_ERR(v->core[i]))
			return PTR_ERR(v->core[i]);
	}
	for (i = 0; i < ARRAY_SIZE(v->box); i++) {
		v->box[i] = devm_platform_ioremap_resource(to_platform_device(dev), 3 + i);
		if (IS_ERR(v->box[i]))
			return PTR_ERR(v->box[i]);
	}
	return 0;
}

static int __init vcp_probe_init(void)
{
	static const struct resource regs[] = {
		DEFINE_RES_MEM(0x31800000, TCM_SIZE),
		DEFINE_RES_MEM(0x31a0a000, 0x1000),
		DEFINE_RES_MEM(0x31a0d000, 0x1000),
		DEFINE_RES_MEM(0x31b80000, 0x110),
		DEFINE_RES_MEM(0x31b90000, 0x110),
		DEFINE_RES_MEM(0x31ba0000, 0x110),
		DEFINE_RES_MEM(0x31bb0000, 0x110),
		DEFINE_RES_MEM(0x31bc0000, 0x110),
		DEFINE_RES_MEM(0x30800000, 0x11000),
		DEFINE_RES_MEM(0x31bd0000, 0x1000),
	};
	const struct platform_device_info info = {
		.name = KBUILD_MODNAME,
		.id = PLATFORM_DEVID_NONE,
		.res = regs,
		.num_res = ARRAY_SIZE(regs),
		.dma_mask = DMA_BIT_MASK(36),
	};
	struct vcp_test *v = &test;
	struct platform_device *pdev;
	struct device *dev;
	unsigned int flags;
	int ret;

	if (!of_machine_is_compatible("realme,rmx6688") || stage > 3 ||
	    (hw_mb != 32 && hw_mb != 64))
		return -EINVAL;
	pdev = platform_device_register_full(&info);
	if (IS_ERR(pdev))
		return PTR_ERR(pdev);
	dev = &pdev->dev;
	ret = dma_set_coherent_mask(dev, DMA_BIT_MASK(32));
	if (ret) {
		platform_device_unregister(pdev);
		return ret;
	}
	flags = lock_system_sleep();
	mutex_lock(&session_lock);
	ret = vcp_map(dev, v);
	if (ret)
		goto out;
	/* LK keeps the display's parent on. genpd on #17 assumes it is off. */
	v->initial_power = readl(v->power);
	if (v->initial_power != LK_POWER && v->initial_power != LK_POWER_WARM) {
		pr_err("unexpected MM power=%x\n", v->initial_power);
		ret = -EHOSTDOWN;
		goto out;
	}
	if (stage == 3) {
		ret = devm_register_reboot_notifier(dev, &reboot_nb);
		if (ret)
			goto out;
		ret = register_pm_notifier(&pm_nb);
		if (ret)
			goto out;
	}
	ret = vcp_sram(v, true);
	if (!ret)
		ret = vcp_run(dev, v);
	if (vcp_sram(v, false))
		ret = -EIO;
	if (v->map.installed) {
		pr_info("stage=%u result=%d retaining SMMU tables until reboot\n", stage, ret);
		if (ret)
			stage = 0;
		__module_get(THIS_MODULE);
		mutex_unlock(&session_lock);
		unlock_system_sleep(flags);
		return 0;
	}
	if (stage == 3)
		unregister_pm_notifier(&pm_nb);
out:
	mutex_unlock(&session_lock);
	platform_device_unregister(pdev);
	unlock_system_sleep(flags);
	pr_info("stage=%u result=%d\n", stage, ret);
	return ret;
}
module_init(vcp_probe_init);

static void __exit vcp_probe_exit(void) {}
module_exit(vcp_probe_exit);

MODULE_DESCRIPTION("RMX6688 VCP mailbox and codec bring-up probe");
MODULE_LICENSE("GPL");
