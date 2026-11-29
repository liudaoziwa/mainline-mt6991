#!/usr/bin/env python3
"""Control RMX6688 MT6379 torch LEDs through the Linux LED class."""

import argparse
from pathlib import Path
import sys
import time


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("command", choices=("status", "on", "off", "pulse"))
    parser.add_argument("--level", type=int, default=1,
                        help="total programmed current: 1 = 50 mA, each extra step = 10 mA")
    parser.add_argument("--seconds", type=float, default=2,
                        help="pulse duration in seconds (0.1..60)")
    args = parser.parse_args()
    if not 0.1 <= args.seconds <= 60:
        parser.error("--seconds must be between 0.1 and 60")
    leds = [Path("/sys/class/leds/white:torch")]
    for led in leds:
        if not led.is_dir() or "mt6379-torch" not in (
                led / "device/driver").resolve().name:
            parser.error(f"MT6379 torch LED unavailable: {led}")
        maximum = int((led / "max_brightness").read_text())
        if args.command in ("on", "pulse") and not 1 <= args.level <= maximum:
            parser.error(f"--level must be between 1 and {maximum}")

    def set_level(level):
        for led in leds:
            (led / "brightness").write_text(str(level))
        time.sleep(0.1)
        for led in leds:
            actual = int((led / "brightness").read_text())
            if actual != level:
                raise RuntimeError(f"{led.name}: requested {level}, read back {actual}")

    def status():
        for led in leds:
            level = int((led / "brightness").read_text())
            maximum = int((led / "max_brightness").read_text())
            current_ma = 0 if level == 0 else 50 + (level - 1) * 10
            print(f"{led.name}: level={level}/{maximum}, programmed={current_ma} mA")

    try:
        if args.command == "status":
            status()
        elif args.command == "off":
            set_level(0)
            status()
        elif args.command == "on":
            set_level(args.level)
            status()
        else:
            try:
                set_level(args.level)
                status()
                time.sleep(args.seconds)
            finally:
                set_level(0)
            status()
    except (OSError, RuntimeError, KeyboardInterrupt) as error:
        for led in leds:
            try:
                (led / "brightness").write_text("0")
            except OSError:
                pass
        print(f"Torch operation stopped: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
