#!/usr/bin/env python3
"""Stage this handset's MT6653 records without adding them to the firmware repo."""

import argparse
import hashlib
from pathlib import Path
import re


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("nvram_dir", type=Path, help="APCFG/APRDEB directory")
    parser.add_argument("firmware_dir", type=Path, help="initramfs/firmware directory")
    parser.add_argument("--bt-fw-config", type=Path, required=True)
    args = parser.parse_args()

    nv = (args.nvram_dir / "BT_Addr").read_bytes()
    xo = (args.nvram_dir / "CONNXO").read_bytes()
    if len(nv) not in (0x140C, 0x140E):
        parser.error(f"unsupported MT6653 BT_Addr length: {len(nv)}")
    address = nv[:6]
    if address[0] & 1 or address in (bytes(6), bytes.fromhex("000046000001")):
        parser.error("BT_Addr does not contain a valid handset address")
    if len(xo) not in (27, 29) or int.from_bytes(xo[:2], "little") != 25:
        parser.error("CONNXO must contain a 25-byte MT6991 calibration record")

    limits = {}
    for line in args.bt_fw_config.read_text().splitlines():
        match = re.fullmatch(
            r"\s*TX_power_upper_lmt\s+(\d+)\s*:\s*(reserved|[-+]?\d+)\s*",
            line,
        )
        if not match:
            continue
        index = int(match[1])
        value = 127 if match[2] == "reserved" else int(match[2])
        if index in limits or not 0 <= index < 16 or not -128 <= value <= 127:
            parser.error("invalid or duplicate TX_power_upper_lmt entry")
        limits[index] = value & 255
    if set(limits) != set(range(16)):
        parser.error("BT_FW.cfg must define all 16 TX_power_upper_lmt entries")

    dest = args.firmware_dir / "mediatek/mt6653"
    dest.mkdir(parents=True, exist_ok=True)
    for name, data in (
        ("BT_Addr", nv),
        ("CONNXO", xo),
        ("BT_TX_POWER_LIMIT", bytes(limits[i] for i in range(16))),
    ):
        path = dest / name
        path.write_bytes(data)
        path.chmod(0o600)
        print(f"{name}: {len(data)} bytes, sha256 {hashlib.sha256(data).hexdigest()}")
    print("Address:", ":".join(f"{byte:02X}" for byte in address))


if __name__ == "__main__":
    main()
