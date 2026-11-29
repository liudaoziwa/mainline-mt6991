// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2021 MediaTek Inc.
 * MT6685 timekeeping, using the MT6991 vendor register layout and sequence.
 */

#include <linux/delay.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/rtc.h>

#define MT6685_TOP_DIG_WPK		0x3a8
#define MT6685_TOP_DIG_WPK_H		0x3a9
#define MT6685_SCK_CKPDN			0x514
#define MT6685_SCK_CKPDN_SET		0x515
#define MT6685_SCK_CKPDN_CLR		0x516
#define MT6685_RTC_MCLK_PDN		BIT(4)
#define MT6685_RTC_32K_PDN		BIT(5)
#define MT6685_RTC_ACCESS_CLOCKS		(MT6685_RTC_MCLK_PDN | \
					 MT6685_RTC_32K_PDN)

#define MT6685_RTC_BBPU			0x08
#define MT6685_RTC_BBPU_KEY		0x4300
#define MT6685_RTC_BBPU_CBUSY		BIT(6)
#define MT6685_RTC_BBPU_RELOAD		BIT(5)
#define MT6685_RTC_TC_SEC			0x12
#define MT6685_RTC_WRTGR			0x42

/* Keep the stock Android calendar encoding (year 0 represents 1968). */
#define MT6685_RTC_YEAR_OFFSET		68
#define MT6685_RTC_POLL_US		10
#define MT6685_RTC_TIMEOUT_US		1000000

enum mt6685_rtc_time_index {
	MT6685_RTC_SEC,
	MT6685_RTC_MIN,
	MT6685_RTC_HOUR,
	MT6685_RTC_MDAY,
	MT6685_RTC_WDAY,
	MT6685_RTC_MONTH,
	MT6685_RTC_YEAR,
	MT6685_RTC_TIME_COUNT,
};

struct mt6685_rtc {
	struct regmap *regmap;
	struct mutex lock;
	unsigned int base;
};

static int mt6685_rtc_read16(struct mt6685_rtc *rtc, unsigned int reg,
			     unsigned int *value)
{
	__le16 raw;
	int ret;

	ret = regmap_bulk_read(rtc->regmap, reg, &raw, sizeof(raw));
	if (ret)
		return ret;

	*value = le16_to_cpu(raw);
	return 0;
}

static int mt6685_rtc_write16(struct mt6685_rtc *rtc, unsigned int reg,
			      unsigned int value)
{
	__le16 raw = cpu_to_le16(value);

	return regmap_bulk_write(rtc->regmap, reg, &raw, sizeof(raw));
}

static int mt6685_rtc_clocks_enable(struct mt6685_rtc *rtc,
				   unsigned int *restore)
{
	unsigned int value;
	int ret;

	ret = regmap_read(rtc->regmap, MT6685_SCK_CKPDN, &value);
	if (ret)
		return ret;

	*restore = value & MT6685_RTC_ACCESS_CLOCKS;
	if (!*restore)
		return 0;

	ret = regmap_write(rtc->regmap, MT6685_TOP_DIG_WPK, 0x15);
	if (ret)
		return ret;

	ret = regmap_write(rtc->regmap, MT6685_TOP_DIG_WPK_H, 0x63);
	if (ret)
		return ret;

	ret = regmap_write(rtc->regmap, MT6685_SCK_CKPDN_CLR, *restore);
	if (ret)
		return ret;

	usleep_range(1000, 1500);
	ret = regmap_read(rtc->regmap, MT6685_SCK_CKPDN, &value);
	if (ret)
		return ret;

	return value & MT6685_RTC_ACCESS_CLOCKS ? -EIO : 0;
}

static int mt6685_rtc_clocks_restore(struct mt6685_rtc *rtc,
				    unsigned int restore)
{
	int ret;

	if (!restore)
		return 0;

	ret = regmap_write(rtc->regmap, MT6685_SCK_CKPDN_SET, restore);
	if (!ret)
		usleep_range(1000, 1500);

	return ret;
}

static int mt6685_rtc_trigger(struct mt6685_rtc *rtc)
{
	unsigned int bbpu;
	int ret, err;

	ret = mt6685_rtc_write16(rtc, rtc->base + MT6685_RTC_WRTGR, 1);
	if (ret)
		return ret;

	err = read_poll_timeout(mt6685_rtc_read16, ret,
				ret || !(bbpu & MT6685_RTC_BBPU_CBUSY),
				MT6685_RTC_POLL_US, MT6685_RTC_TIMEOUT_US,
				false, rtc, rtc->base + MT6685_RTC_BBPU, &bbpu);
	return ret ? ret : err;
}

static int mt6685_rtc_reload(struct mt6685_rtc *rtc)
{
	unsigned int bbpu;
	int ret;

	ret = mt6685_rtc_read16(rtc, rtc->base + MT6685_RTC_BBPU, &bbpu);
	if (ret)
		return ret;

	ret = mt6685_rtc_write16(rtc, rtc->base + MT6685_RTC_BBPU,
				bbpu | MT6685_RTC_BBPU_KEY |
				MT6685_RTC_BBPU_RELOAD);
	if (ret)
		return ret;

	return mt6685_rtc_trigger(rtc);
}

static int mt6685_rtc_read_time(struct device *dev, struct rtc_time *tm)
{
	struct mt6685_rtc *rtc = dev_get_drvdata(dev);
	__le16 raw[MT6685_RTC_TIME_COUNT];
	unsigned int restore = 0, sec;
	int ret, err, attempt;

	mutex_lock(&rtc->lock);
	ret = mt6685_rtc_clocks_enable(rtc, &restore);
	if (ret)
		goto out;

	/* Bound retries if the register bank rolls over during a bytewise read. */
	for (attempt = 0; attempt < 3; attempt++) {
		ret = mt6685_rtc_reload(rtc);
		if (ret)
			goto out;

		ret = regmap_bulk_read(rtc->regmap,
				       rtc->base + MT6685_RTC_TC_SEC,
				       raw, sizeof(raw));
		if (ret)
			goto out;

		ret = mt6685_rtc_read16(rtc, rtc->base + MT6685_RTC_TC_SEC,
					&sec);
		if (ret)
			goto out;

		if ((sec & 0x3f) == (le16_to_cpu(raw[MT6685_RTC_SEC]) & 0x3f))
			break;
	}
	if (attempt == 3) {
		ret = -EAGAIN;
		goto out;
	}

	tm->tm_sec = le16_to_cpu(raw[MT6685_RTC_SEC]) & 0x3f;
	tm->tm_min = le16_to_cpu(raw[MT6685_RTC_MIN]) & 0x3f;
	tm->tm_hour = le16_to_cpu(raw[MT6685_RTC_HOUR]) & 0x1f;
	tm->tm_mday = le16_to_cpu(raw[MT6685_RTC_MDAY]) & 0x1f;
	tm->tm_mon = (le16_to_cpu(raw[MT6685_RTC_MONTH]) & 0xf) - 1;
	tm->tm_year = (le16_to_cpu(raw[MT6685_RTC_YEAR]) & 0x7f) +
		      MT6685_RTC_YEAR_OFFSET;
	ret = rtc_valid_tm(tm);
	if (!ret)
		rtc_time64_to_tm(rtc_tm_to_time64(tm), tm);

out:
	err = mt6685_rtc_clocks_restore(rtc, restore);
	if (err)
		dev_err_ratelimited(dev, "Failed to restore RTC clocks: %d\n", err);
	mutex_unlock(&rtc->lock);
	return ret ? ret : err;
}

static int mt6685_rtc_set_time(struct device *dev, struct rtc_time *tm)
{
	struct mt6685_rtc *rtc = dev_get_drvdata(dev);
	__le16 raw[MT6685_RTC_TIME_COUNT];
	unsigned int restore = 0;
	int ret, err;

	ret = rtc_valid_tm(tm);
	if (ret)
		return ret;
	if (tm->tm_year < MT6685_RTC_YEAR_OFFSET ||
	    tm->tm_year > MT6685_RTC_YEAR_OFFSET + 127)
		return -ERANGE;

	mutex_lock(&rtc->lock);
	ret = mt6685_rtc_clocks_enable(rtc, &restore);
	if (ret)
		goto out;

	/* Preserve DOW: the vendor time setter leaves this field untouched. */
	ret = mt6685_rtc_reload(rtc);
	if (ret)
		goto out;
	ret = regmap_bulk_read(rtc->regmap, rtc->base + MT6685_RTC_TC_SEC,
			       raw, sizeof(raw));
	if (ret)
		goto out;

	raw[MT6685_RTC_SEC] = cpu_to_le16(tm->tm_sec);
	raw[MT6685_RTC_MIN] = cpu_to_le16(tm->tm_min);
	raw[MT6685_RTC_HOUR] = cpu_to_le16(tm->tm_hour);
	raw[MT6685_RTC_MDAY] = cpu_to_le16(tm->tm_mday);
	raw[MT6685_RTC_MONTH] = cpu_to_le16(tm->tm_mon + 1);
	raw[MT6685_RTC_YEAR] = cpu_to_le16(tm->tm_year - MT6685_RTC_YEAR_OFFSET);
	ret = regmap_bulk_write(rtc->regmap, rtc->base + MT6685_RTC_TC_SEC,
				raw, sizeof(raw));
	if (!ret)
		ret = mt6685_rtc_trigger(rtc);

out:
	err = mt6685_rtc_clocks_restore(rtc, restore);
	if (err)
		dev_err_ratelimited(dev, "Failed to restore RTC clocks: %d\n", err);
	mutex_unlock(&rtc->lock);
	return ret ? ret : err;
}

static const struct rtc_class_ops mt6685_rtc_ops = {
	.read_time = mt6685_rtc_read_time,
	.set_time = mt6685_rtc_set_time,
};

static int mt6685_rtc_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct mt6685_rtc *rtc;
	struct rtc_device *rtc_dev;
	struct resource *res;
	unsigned int value;
	int ret;

	rtc = devm_kzalloc(dev, sizeof(*rtc), GFP_KERNEL);
	if (!rtc)
		return -ENOMEM;

	rtc->regmap = dev_get_regmap(dev->parent, NULL);
	if (!rtc->regmap)
		return -ENODEV;

	res = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!res)
		return -EINVAL;
	rtc->base = res->start;
	mutex_init(&rtc->lock);
	platform_set_drvdata(pdev, rtc);

	ret = regmap_read(rtc->regmap, MT6685_SCK_CKPDN, &value);
	if (ret)
		return dev_err_probe(dev, ret, "Cannot read MT6685 clock state\n");

	rtc_dev = devm_rtc_allocate_device(dev);
	if (IS_ERR(rtc_dev))
		return PTR_ERR(rtc_dev);

	rtc_dev->ops = &mt6685_rtc_ops;
	rtc_dev->range_min = 0;
	rtc_dev->range_max = mktime64(2095, 12, 31, 23, 59, 59);
	clear_bit(RTC_FEATURE_ALARM, rtc_dev->features);
	clear_bit(RTC_FEATURE_UPDATE_INTERRUPT, rtc_dev->features);

	return devm_rtc_register_device(rtc_dev);
}

static const struct of_device_id mt6685_rtc_of_match[] = {
	{ .compatible = "mediatek,mt6685-rtc" },
	{ }
};
MODULE_DEVICE_TABLE(of, mt6685_rtc_of_match);

static struct platform_driver mt6685_rtc_driver = {
	.probe = mt6685_rtc_probe,
	.driver = {
		.name = "mt6685-rtc",
		.of_match_table = mt6685_rtc_of_match,
	},
};
module_platform_driver(mt6685_rtc_driver);

MODULE_DESCRIPTION("MediaTek MT6685 RTC timekeeping driver");
MODULE_LICENSE("GPL");
