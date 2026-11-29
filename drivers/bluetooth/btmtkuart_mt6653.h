/* SPDX-License-Identifier: GPL-2.0 */

#define MT6653_NVRAM_SIZE 0x140c
#define MT6653_NVRAM_DIR "mediatek/mt6653/"

static int btmtkuart_6653_load_data(struct hci_dev *hdev, const char *name,
				  size_t size, bool trailer, u8 **data)
{
	struct btmtkuart_dev *bdev = hci_get_drvdata(hdev);
	const struct firmware *fw;
	int err;

	if (*data)
		return 0;
	err = request_firmware_direct(&fw, name, &bdev->serdev->dev);
	if (err == -ENOENT) {
		bt_dev_warn(hdev, "Optional calibration file %s missing", name);
		return 0;
	}
	if (err)
		return err;
	if (fw->size != size && !(trailer && fw->size == size + 2)) {
		bt_dev_err(hdev, "Invalid %s size %zu", name, fw->size);
		err = -EINVAL;
		goto out;
	}
	*data = devm_kmemdup(&bdev->serdev->dev, fw->data, size, GFP_KERNEL);
	if (!*data)
		err = -ENOMEM;
out:
	release_firmware(fw);
	return err;
}

static int btmtkuart_6653_load_nvram(struct hci_dev *hdev)
{
	struct btmtkuart_dev *bdev = hci_get_drvdata(hdev);
	int err;

	err = btmtkuart_6653_load_data(hdev, MT6653_NVRAM_DIR "BT_Addr",
				     MT6653_NVRAM_SIZE, true, &bdev->nvram);
	if (err)
		return err;
	if (bdev->nvram && !is_valid_ether_addr(bdev->nvram))
		return -EINVAL;
	err = btmtkuart_6653_load_data(hdev, MT6653_NVRAM_DIR "CONNXO",
				     27, true, &bdev->connxo);
	if (err)
		return err;
	if (bdev->connxo && get_unaligned_le16(bdev->connxo) != 25)
		return -EINVAL;
	return btmtkuart_6653_load_data(hdev,
				      MT6653_NVRAM_DIR "BT_TX_POWER_LIMIT",
				      16, false, &bdev->tx_power_limit);
}

static int btmtkuart_6653_xo(struct hci_dev *hdev)
{
	struct btmtkuart_dev *bdev = hci_get_drvdata(hdev);
	u8 payload[66] = {};
	u32 size;
	u8 *plat;
	struct btmtk_hci_wmt_params params = {
		.op = 0x19,
		.flag = 1,
		.dlen = sizeof(payload),
		.data = payload,
	};
	int err;

	if (!bdev->connxo)
		return 0;
	plat = connv3_get_plat_config(&size);
	if (!plat || size < 4)
		return -EINVAL;
	memcpy(payload + 2, bdev->connxo + 2, 25);
	memcpy(payload + 62, plat, 4);
	err = mtk_hci_wmt_sync(hdev, &params);
	if (!err)
		bt_dev_info(hdev, "CONNXO applied, platform %4ph", plat);
	return err;
}

static int btmtkuart_6653_fem(struct hci_dev *hdev)
{
	static const struct {
		enum connfem_subsys subsys;
		const char *name;
	} flags[] = {
		{ CONNFEM_SUBSYS_BT, "efem-mode" },
		{ CONNFEM_SUBSYS_BT, "rx-mode" },
		{ CONNFEM_SUBSYS_NONE, "fe-ant-cnt" },
		{ CONNFEM_SUBSYS_NONE, "fe-conn-dpdt-sp3t" },
		{ CONNFEM_SUBSYS_NONE, "fe-conn-spdt" },
		{ CONNFEM_SUBSYS_NONE, "fe-bt-wf-usage" },
		{ CONNFEM_SUBSYS_NONE, "fe-conn-spdt-2" },
	};
	const struct connfem_sku *sku;
	struct btmtk_hci_wmt_params params = {
		.op = 0x55,
		.flag = 1,
	};
	size_t len;
	u8 *buf, *p;
	unsigned int i, j;
	int err;

	if (!connfem_is_available(CONNFEM_TYPE_SKU)) {
		bt_dev_warn(hdev, "No connfem SKU, retaining firmware FEM defaults");
		return 0;
	}
	err = connfem_sku_data(&sku);
	if (err || !sku)
		return err ?: -EINVAL;
	if (!sku->fem_count || sku->fem_count > ARRAY_SIZE(sku->fem) ||
	    sku->layout_count > ARRAY_SIZE(sku->layout) ||
	    sku->spdt.pin_count > ARRAY_SIZE(sku->spdt.pinmap))
		return -EINVAL;
	len = 1 + ARRAY_SIZE(flags) + 1 + 3 * sku->spdt.pin_count + 1 +
		10 * sku->fem_count + 4 + 1 + 4 * sku->layout_count;
	for (i = 0; i < sku->fem_count; i++) {
		const struct connfem_sku_fem *fem = &sku->fem[i];

		if (fem->ctrl_pin.count > ARRAY_SIZE(fem->ctrl_pin.id) ||
		    fem->tt.logic_count > ARRAY_SIZE(fem->tt.logic))
			return -EINVAL;
		for (j = 0; j < fem->tt.logic_count; j++)
			if (fem->tt.logic[j].op > U8_MAX ||
			    fem->tt.logic[j].binary > U8_MAX)
				return -EINVAL;
		len += fem->ctrl_pin.count + 2 * fem->tt.logic_count;
	}
	for (i = 0; i < sku->layout_count; i++) {
		if (sku->layout[i].pin_count > ARRAY_SIZE(sku->layout[i].pinmap) ||
		    sku->layout[i].fem_idx >= sku->fem_count)
			return -EINVAL;
		len += 3 * sku->layout[i].pin_count;
	}
	if (len > 1983 - sizeof(struct btmtk_wmt_hdr))
		return -EMSGSIZE;
	buf = kzalloc(len, GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	p = buf + 1;
	for (i = 0; i < ARRAY_SIZE(flags); i++) {
		err = connfem_sku_flag_u8(flags[i].subsys, flags[i].name, p++);
		if (err)
			goto out;
	}
	*p++ = sku->spdt.pin_count;
	for (i = 0; i < sku->spdt.pin_count; i++) {
		*p++ = sku->spdt.pinmap[i].pin1;
		*p++ = sku->spdt.pinmap[i].pin2;
		*p++ = sku->spdt.pinmap[i].flag;
	}
	*p++ = sku->fem_count;
	for (i = 0; i < sku->fem_count; i++) {
		const struct connfem_sku_fem *fem = &sku->fem[i];

		put_unaligned_le32((u32)fem->info.vid << 16 | fem->info.pid, p);
		p += 4;
		put_unaligned_le32(fem->info.flag, p);
		p += 4;
		*p++ = fem->ctrl_pin.count;
		*p++ = fem->tt.logic_count;
	}
	for (i = 0; i < sku->fem_count; i++)
		for (j = 0; j < sku->fem[i].ctrl_pin.count; j++)
			*p++ = sku->fem[i].ctrl_pin.id[j];
	for (i = 0; i < sku->fem_count; i++)
		for (j = 0; j < sku->fem[i].tt.logic_count; j++) {
			*p++ = sku->fem[i].tt.logic[j].op;
			*p++ = sku->fem[i].tt.logic[j].binary;
		}
	put_unaligned_le32(sku->layout_flag, p);
	p += 4;
	*p++ = sku->layout_count;
	for (i = 0; i < sku->layout_count; i++) {
		*p++ = sku->layout[i].bandpath[CONNFEM_SUBSYS_WIFI];
		*p++ = sku->layout[i].bandpath[CONNFEM_SUBSYS_BT];
		*p++ = sku->layout[i].fem_idx;
		*p++ = sku->layout[i].pin_count;
	}
	for (i = 0; i < sku->layout_count; i++)
		for (j = 0; j < sku->layout[i].pin_count; j++) {
			*p++ = sku->layout[i].pinmap[j].pin1;
			*p++ = sku->layout[i].pinmap[j].pin2;
			*p++ = sku->layout[i].pinmap[j].flag;
		}
	params.data = buf;
	params.dlen = len;
	err = mtk_hci_wmt_sync(hdev, &params);
	if (!err)
		bt_dev_info(hdev, "FEM applied: %u FEMs, %u layouts, %zu bytes",
			    sku->fem_count, sku->layout_count, len);
out:
	kfree(buf);
	return err;
}

static int btmtkuart_6653_cmd(struct hci_dev *hdev, u16 opcode,
			    const u8 *data, u8 len, bool subcommand)
{
	struct sk_buff *skb;
	int err = 0;

	skb = __hci_cmd_sync(hdev, opcode, len, data, HCI_INIT_TIMEOUT);
	if (IS_ERR(skb))
		return PTR_ERR(skb);
	if (skb->len < (subcommand ? 2 : 1) || skb->data[0] ||
	    (subcommand && skb->data[1] != data[0]))
		err = -EIO;
	if (err)
		bt_dev_err(hdev, "NVRAM command %04x/%02x rejected", opcode, data[0]);
	kfree_skb(skb);
	return err;
}

static int btmtkuart_6653_apply_nvram(struct hci_dev *hdev)
{
	static const struct {
		u16 opcode;
		u16 offset;
		u8 subcommand;
		u8 len;
	} slices[] = {
		{ 0xfc2d, 0x1b6, 0x03, 52 },
		{ 0xfc2d, 0x0b8, 0x00, 254 },
		{ 0xfc2d, 0x96e, 0x0c, 254 },
	};
	struct btmtkuart_dev *bdev = hci_get_drvdata(hdev);
	const u8 *nv = bdev->nvram;
	u8 cmd[255];
	bdaddr_t addr;
	unsigned int i;
	int err;

	if (!nv)
		return 0;
	for (i = 0; i < sizeof(addr.b); i++)
		addr.b[i] = nv[sizeof(addr.b) - 1 - i];
	err = btmtkuart_6653_cmd(hdev, 0xfc1a, addr.b, sizeof(addr.b), false);
	if (err)
		return err;
	bt_dev_info(hdev, "NVRAM address %pMR", &addr);
	for (i = 0; i < ARRAY_SIZE(slices); i++) {
		unsigned int len = slices[i].len;

		if (slices[i].subcommand == 3 && !(nv[0x1b6] & BIT(7)))
			len = 22;
		cmd[0] = slices[i].subcommand;
		memcpy(cmd + 1, nv + slices[i].offset, len);
		err = btmtkuart_6653_cmd(hdev, slices[i].opcode, cmd, len + 1, true);
		if (err)
			return err;
	}
	for (i = 0; i < 2; i++) {
		cmd[0] = 4;
		cmd[1] = i;
		memcpy(cmd + 2, nv + 0x1ea + i * 240, 240);
		err = btmtkuart_6653_cmd(hdev, 0xfc2d, cmd, 242, true);
		if (err)
			return err;
	}
	for (i = 0; i < 2; i++) {
		if (!(nv[0x1b5] & (i ? 0x30 : 0x03)))
			continue;
		cmd[0] = 5;
		cmd[1] = i;
		memcpy(cmd + 2, nv + 0x3ca + i * 0x180, 96);
		memcpy(cmd + 98, nv + 0x66a + i * 24, 6);
		memcpy(cmd + 104, nv + 0x42a + i * 0x180, 96);
		memcpy(cmd + 200, nv + 0x670 + i * 24, 6);
		err = btmtkuart_6653_cmd(hdev, 0xfc2d, cmd, 206, true);
		if (err)
			return err;
	}
	cmd[0] = 0x14;
	memcpy(cmd + 1, nv + 0xb08, 254);
	err = btmtkuart_6653_cmd(hdev, 0xfd72, cmd, 255, true);
	if (err)
		return err;
	cmd[0] = 0x15;
	memcpy(cmd + 1, nv + 0xa6c, 156);
	err = btmtkuart_6653_cmd(hdev, 0xfd72, cmd, 157, true);
	if (err)
		return err;
	cmd[0] = 0x16;
	cmd[1] = 0;
	memcpy(cmd + 2, nv + 0xd04, 30);
	memcpy(cmd + 32, nv + 0xd40, 30);
	memcpy(cmd + 62, nv + 0xd7c, 30);
	err = btmtkuart_6653_cmd(hdev, 0xfd72, cmd, 92, true);
	if (err)
		return err;
	if (bdev->tx_power_limit) {
		cmd[0] = 0x25;
		memcpy(cmd + 1, bdev->tx_power_limit, 16);
		err = btmtkuart_6653_cmd(hdev, 0xfc2d, cmd, 17, true);
		if (err)
			return err;
	}
	bt_dev_info(hdev, "NVRAM RF power, channel compensation and RSSI applied");
	return 0;
}
