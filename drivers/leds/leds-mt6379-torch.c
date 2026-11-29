// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2023 MediaTek Inc.
 *
 * MT6379 torch LEDs. Register definitions and current encoding from the
 * MediaTek/Richtek MT6991 vendor leds-mt6379.c.
 */

#include <linux/bits.h>
#include <linux/leds.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/workqueue.h>

#define MT6379_FLED_STAT1		0x80
#define MT6379_FLED_STAT2		0x81
#define MT6379_ITORCH(id)		(0x204 + (id) * 3)
#define MT6379_FLED_EN			0x20e
#define MT6379_TORCH_EN			BIT(4)
#define MT6379_STROBE_EN			BIT(3)
#define MT6379_CHANNEL_EN(id)		BIT(2 - (id))
#define MT6379_CHANNEL_MASK		GENMASK(2, 0)
#define MT6379_ENABLE_MASK		GENMASK(4, 0)
#define MT6379_GLOBAL_FAULT_MASK		(GENMASK(7, 5) | BIT(3))
#define MT6379_SHORT_MASK(id)		BIT(4 - (id))
#define MT6379_TORCH_MIN_UA		25000
#define MT6379_TORCH_STEP_UA		5000
#define MT6379_TORCH_MAX_UA		400000
#define MT6379_CHANNELS			3
#define MT6379_FAULT_POLL_MS		250

struct mt6379_torch;

struct mt6379_torch_led {
	struct led_classdev cdev;
	struct mt6379_torch *torch;
	u8 sources;
};

struct mt6379_torch {
	struct device *dev;
	struct regmap *regmap;
	struct mutex lock;
	struct delayed_work fault_work;
	bool suspended;
	bool stopping;
	bool disable_pending;
	u8 active;
	struct mt6379_torch_led leds[MT6379_CHANNELS];
};

static int mt6379_torch_off(struct mt6379_torch *torch)
{
	int ret;

	ret = regmap_update_bits(torch->regmap, MT6379_FLED_EN,
				 MT6379_ENABLE_MASK, 0);
	if (!ret) {
		torch->active = 0;
		torch->disable_pending = false;
	} else {
		torch->disable_pending = true;
	}
	return ret;
}

static int mt6379_torch_fault(struct mt6379_torch *torch, u8 channels)
{
	unsigned int global, shorts;
	u8 short_mask = 0;
	int i, ret;

	/* Single-byte reads also work with the MT6991 SPMI controller. */
	ret = regmap_read(torch->regmap, MT6379_FLED_STAT1, &global);
	if (ret)
		return ret;
	ret = regmap_read(torch->regmap, MT6379_FLED_STAT2, &shorts);
	if (ret)
		return ret;
	for (i = 0; i < MT6379_CHANNELS; i++)
		if (channels & MT6379_CHANNEL_EN(i))
			short_mask |= MT6379_SHORT_MASK(i);
	if ((global & MT6379_GLOBAL_FAULT_MASK) || (shorts & short_mask)) {
		dev_err_ratelimited(torch->dev, "LED fault: status=%02x/%02x\n",
				    global, shorts);
		return -EIO;
	}
	return 0;
}

static void mt6379_torch_poll(struct mt6379_torch *torch)
{
	if ((torch->active || torch->disable_pending) &&
	    !torch->suspended && !torch->stopping)
		schedule_delayed_work(&torch->fault_work,
				      msecs_to_jiffies(MT6379_FAULT_POLL_MS));
}

static void mt6379_torch_fault_work(struct work_struct *work)
{
	struct mt6379_torch *torch = container_of(to_delayed_work(work),
					struct mt6379_torch, fault_work);
	int ret;

	mutex_lock(&torch->lock);
	if (!torch->suspended && !torch->stopping &&
	    (torch->active || torch->disable_pending)) {
		ret = mt6379_torch_fault(torch, torch->active);
		if (ret || torch->disable_pending) {
			dev_err_ratelimited(torch->dev,
					    "torch fault/read error (%d), disabling LEDs\n", ret);
			ret = mt6379_torch_off(torch);
			if (ret)
				dev_err_ratelimited(torch->dev, "LED disable failed: %d\n", ret);
		}
		mt6379_torch_poll(torch);
	}
	mutex_unlock(&torch->lock);
}

static int mt6379_torch_brightness_set(struct led_classdev *cdev,
				      enum led_brightness brightness)
{
	struct mt6379_torch_led *led = container_of(cdev,
					struct mt6379_torch_led, cdev);
	struct mt6379_torch *torch = led->torch;
	unsigned int enable;
	int i, ret;

	mutex_lock(&torch->lock);
	if (brightness && (torch->suspended || torch->stopping)) {
		ret = -EBUSY;
		goto out;
	}
	if (torch->disable_pending) {
		ret = mt6379_torch_off(torch);
		if (ret)
			goto out;
	}
	ret = regmap_read(torch->regmap, MT6379_FLED_EN, &enable);
	if (ret)
		goto disable;
	if (brightness) {
		if (enable & MT6379_STROBE_EN) {
			ret = -EBUSY;
			goto out;
		}
		ret = mt6379_torch_fault(torch, led->sources);
		if (ret)
			goto disable;
		for (i = 0; i < MT6379_CHANNELS; i++) {
			if (!(led->sources & MT6379_CHANNEL_EN(i)))
				continue;
			ret = regmap_write(torch->regmap, MT6379_ITORCH(i), brightness - 1);
			if (ret)
				goto disable;
		}
		/* RMX6688 needs outputs 0 and 2 enabled in the same write. */
		enable |= MT6379_TORCH_EN | led->sources;
	} else {
		enable &= ~led->sources;
		if (!(enable & MT6379_CHANNEL_MASK))
			enable &= ~MT6379_TORCH_EN;
	}
	ret = regmap_update_bits(torch->regmap, MT6379_FLED_EN,
				 MT6379_ENABLE_MASK, enable);
	if (ret)
		goto disable;
	torch->active = enable & MT6379_CHANNEL_MASK;
	goto out;

disable:
	/* Retain a retry if a bus error also prevents the emergency off. */
	if (mt6379_torch_off(torch))
		torch->active = MT6379_CHANNEL_MASK;
out:
	mt6379_torch_poll(torch);
	mutex_unlock(&torch->lock);
	return ret;
}

static enum led_brightness mt6379_torch_brightness_get(struct led_classdev *cdev)
{
	struct mt6379_torch_led *led = container_of(cdev,
					struct mt6379_torch_led, cdev);
	struct mt6379_torch *torch = led->torch;
	unsigned int enable, selector, brightness = LED_OFF;
	int i, ret;

	mutex_lock(&torch->lock);
	ret = regmap_read(torch->regmap, MT6379_FLED_EN, &enable);
	if (!ret && (enable & MT6379_TORCH_EN) &&
	    (enable & led->sources) == led->sources) {
		for (i = 0; i < MT6379_CHANNELS; i++) {
			if (!(led->sources & MT6379_CHANNEL_EN(i)))
				continue;
			ret = regmap_read(torch->regmap, MT6379_ITORCH(i), &selector);
			if (!ret)
				brightness = min(selector + 1, cdev->max_brightness);
			break;
		}
	}
	mutex_unlock(&torch->lock);
	if (ret)
		dev_err_ratelimited(torch->dev, "LED readback failed: %d\n", ret);
	return brightness;
}

static void mt6379_torch_stop(void *arg)
{
	struct mt6379_torch *torch = arg;
	int ret;

	mutex_lock(&torch->lock);
	torch->stopping = true;
	mutex_unlock(&torch->lock);
	cancel_delayed_work_sync(&torch->fault_work);
	mutex_lock(&torch->lock);
	ret = mt6379_torch_off(torch);
	mutex_unlock(&torch->lock);
	if (ret)
		dev_err(torch->dev, "failed to switch LEDs off: %d\n", ret);
}

static int mt6379_torch_suspend(struct device *dev)
{
	struct mt6379_torch *torch = dev_get_drvdata(dev);
	int ret;

	mutex_lock(&torch->lock);
	torch->suspended = true;
	mutex_unlock(&torch->lock);
	cancel_delayed_work_sync(&torch->fault_work);
	mutex_lock(&torch->lock);
	ret = mt6379_torch_off(torch);
	if (ret) {
		torch->suspended = false;
		mt6379_torch_poll(torch);
	}
	mutex_unlock(&torch->lock);
	return ret;
}

static int mt6379_torch_resume(struct device *dev)
{
	struct mt6379_torch *torch = dev_get_drvdata(dev);

	mutex_lock(&torch->lock);
	torch->suspended = false;
	mutex_unlock(&torch->lock);
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(mt6379_torch_pm_ops,
			       mt6379_torch_suspend, mt6379_torch_resume);

static int mt6379_torch_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct mt6379_torch *torch;
	struct fwnode_handle *child;
	u8 used = 0, used_ids = 0;
	int i, count, ret;

	if (!device_get_child_node_count(dev) ||
	    device_get_child_node_count(dev) > MT6379_CHANNELS)
		return -EINVAL;
	torch = devm_kzalloc(dev, sizeof(*torch), GFP_KERNEL);
	if (!torch)
		return -ENOMEM;
	torch->dev = dev;
	torch->regmap = dev_get_regmap(dev->parent, NULL);
	if (!torch->regmap)
		return dev_err_probe(dev, -ENODEV, "missing parent regmap\n");
	mutex_init(&torch->lock);
	INIT_DELAYED_WORK(&torch->fault_work, mt6379_torch_fault_work);
	platform_set_drvdata(pdev, torch);
	ret = mt6379_torch_off(torch);
	if (ret)
		return dev_err_probe(dev, ret, "failed to disable LEDs\n");
	ret = devm_add_action_or_reset(dev, mt6379_torch_stop, torch);
	if (ret)
		return ret;
	device_for_each_child_node(dev, child) {
		struct led_init_data init = { .fwnode = child };
		struct mt6379_torch_led *led;
		u32 id, max_ua, sources[MT6379_CHANNELS];
		u8 mask = 0;

		ret = fwnode_property_read_u32(child, "reg", &id);
		if (ret || id >= MT6379_CHANNELS || (used_ids & BIT(id))) {
			ret = -EINVAL;
			goto put_child;
		}
		count = fwnode_property_count_u32(child, "led-sources");
		if (count < 1 || count > MT6379_CHANNELS) {
			ret = -EINVAL;
			goto put_child;
		}
		ret = fwnode_property_read_u32_array(child, "led-sources", sources, count);
		if (ret)
			goto put_child;
		for (i = 0; i < count; i++) {
			if (sources[i] >= MT6379_CHANNELS ||
			    (mask & MT6379_CHANNEL_EN(sources[i]))) {
				ret = -EINVAL;
				goto put_child;
			}
			mask |= MT6379_CHANNEL_EN(sources[i]);
		}
		if (used & mask) {
			ret = -EINVAL;
			goto put_child;
		}
		ret = fwnode_property_read_u32(child, "led-max-microamp", &max_ua);
		if (ret)
			goto put_child;
		max_ua /= count;
		if (max_ua < MT6379_TORCH_MIN_UA || max_ua > MT6379_TORCH_MAX_UA) {
			ret = -EINVAL;
			goto put_child;
		}
		used |= mask;
		used_ids |= BIT(id);
		led = &torch->leds[id];
		led->sources = mask;
		led->torch = torch;
		led->cdev.max_brightness =
			(max_ua - MT6379_TORCH_MIN_UA) / MT6379_TORCH_STEP_UA + 1;
		led->cdev.brightness_set_blocking = mt6379_torch_brightness_set;
		led->cdev.brightness_get = mt6379_torch_brightness_get;
		ret = devm_led_classdev_register_ext(dev, &led->cdev, &init);
		if (ret)
			goto put_child;
	}
	dev_info(dev, "torch LEDs registered, fault polling while enabled\n");
	return 0;

put_child:
	fwnode_handle_put(child);
	return dev_err_probe(dev, ret, "invalid or unavailable torch LED\n");
}

static void mt6379_torch_shutdown(struct platform_device *pdev)
{
	mt6379_torch_stop(platform_get_drvdata(pdev));
}

static const struct of_device_id mt6379_torch_of_match[] = {
	{ .compatible = "mediatek,mt6379-torch" },
	{ }
};
MODULE_DEVICE_TABLE(of, mt6379_torch_of_match);

static struct platform_driver mt6379_torch_driver = {
	.probe = mt6379_torch_probe,
	.shutdown = mt6379_torch_shutdown,
	.driver = {
		.name = "mt6379-torch",
		.of_match_table = mt6379_torch_of_match,
		.pm = pm_sleep_ptr(&mt6379_torch_pm_ops),
	},
};
module_platform_driver(mt6379_torch_driver);

MODULE_DESCRIPTION("MT6379 torch LED driver");
MODULE_LICENSE("GPL");
