// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (c) 2021 MediaTek Inc.
 * MT6685 SPMI register map and RTC child.
 */

#include <linux/ioport.h>
#include <linux/mfd/core.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/regmap.h>
#include <linux/spmi.h>

static const struct resource mt6685_rtc_resources[] = {
	DEFINE_RES_MEM(0x580, 0x46),
};

static const struct mfd_cell mt6685_cells[] = {
	{
		.name = "mt6685-rtc",
		.of_compatible = "mediatek,mt6685-rtc",
		.resources = mt6685_rtc_resources,
		.num_resources = ARRAY_SIZE(mt6685_rtc_resources),
	},
};

static const struct regmap_config mt6685_regmap_config = {
	.reg_bits = 16,
	.val_bits = 8,
	.max_register = 0x1fff,
	.use_single_read = true,
	.use_single_write = true,
};

static int mt6685_probe(struct spmi_device *sdev)
{
	struct regmap *regmap;

	regmap = devm_regmap_init_spmi_ext(sdev, &mt6685_regmap_config);
	if (IS_ERR(regmap))
		return dev_err_probe(&sdev->dev, PTR_ERR(regmap),
				     "Failed to create register map\n");

	return devm_mfd_add_devices(&sdev->dev, PLATFORM_DEVID_AUTO,
				   mt6685_cells, ARRAY_SIZE(mt6685_cells),
				   NULL, 0, NULL);
}

static const struct of_device_id mt6685_of_match[] = {
	{ .compatible = "mediatek,mt6685" },
	{ }
};
MODULE_DEVICE_TABLE(of, mt6685_of_match);

static struct spmi_driver mt6685_driver = {
	.probe = mt6685_probe,
	.driver = {
		.name = "mt6685",
		.of_match_table = mt6685_of_match,
	},
};
module_spmi_driver(mt6685_driver);

MODULE_DESCRIPTION("MediaTek MT6685 SPMI core driver");
MODULE_LICENSE("GPL");
