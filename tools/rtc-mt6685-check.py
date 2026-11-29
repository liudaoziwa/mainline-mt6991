#!/usr/bin/env python3
"""Check MT6685 RTC timekeeping; writing requires a synchronized system clock."""

import argparse
import datetime
import fcntl
import json
import os
import struct
import subprocess
import time


RTC_RD_TIME = 0x80247009
RTC_SET_TIME = 0x4024700A
RTC_TIME = struct.Struct("=9i")


def read_time(fd):
    raw = bytearray(RTC_TIME.size)
    fcntl.ioctl(fd, RTC_RD_TIME, raw)
    sec, minute, hour, day, month, year, *_ = RTC_TIME.unpack(raw)
    return datetime.datetime(year + 1900, month + 1, day, hour, minute, sec,
                             tzinfo=datetime.timezone.utc)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--device", default="/dev/rtc0")
    parser.add_argument("--seconds", type=int, default=5,
                        help="awake interval used to check RTC ticking")
    parser.add_argument("--write-system", action="store_true",
                        help="write NTP-synchronized UTC system time to RTC")
    args = parser.parse_args()
    if not 2 <= args.seconds <= 60:
        parser.error("--seconds must be between 2 and 60")

    if args.write_system:
        sync = subprocess.run(
            ["timedatectl", "show", "--property=NTPSynchronized", "--value"],
            check=True, capture_output=True, text=True)
        if sync.stdout.strip() != "yes":
            raise SystemExit("Refusing to write: system clock is not NTP synchronized")

    fd = os.open(args.device, os.O_RDWR if args.write_system else os.O_RDONLY)
    try:
        if args.write_system:
            now = datetime.datetime.now(datetime.timezone.utc)
            raw = RTC_TIME.pack(now.second, now.minute, now.hour, now.day,
                                now.month - 1, now.year - 1900,
                                (now.weekday() + 1) % 7, 0, 0)
            fcntl.ioctl(fd, RTC_SET_TIME, raw)
            readback = read_time(fd)
            if abs((readback - now).total_seconds()) > 2:
                raise SystemExit("FAIL: RTC write/readback differs by more than 2 seconds")
            print("UTC write/readback: PASS")

        start_mono = time.monotonic()
        start = read_time(fd)
        time.sleep(args.seconds)
        end = read_time(fd)
        elapsed = time.monotonic() - start_mono
        rtc_elapsed = (end - start).total_seconds()
        with open("/proc/sys/kernel/random/boot_id", encoding="ascii") as stream:
            boot_id = stream.read().strip()
        with open("/proc/sys/kernel/osrelease", encoding="ascii") as stream:
            kernel = stream.read().strip()
        now = datetime.datetime.now(datetime.timezone.utc)
        print(json.dumps({
            "kernel": kernel,
            "boot_id": boot_id,
            "device": args.device,
            "rtc_start_utc": start.isoformat(),
            "rtc_end_utc": end.isoformat(),
            "system_utc": now.isoformat(),
            "rtc_elapsed_seconds": rtc_elapsed,
            "monotonic_elapsed_seconds": elapsed,
            "rtc_minus_system_seconds": (end - now).total_seconds(),
        }, indent=2))
        if abs(rtc_elapsed - elapsed) > 2:
            raise SystemExit("FAIL: RTC did not advance with elapsed awake time")
        print("RTC ticking: PASS (this does not verify reboot retention or wakeup)")
    finally:
        os.close(fd)


if __name__ == "__main__":
    main()
