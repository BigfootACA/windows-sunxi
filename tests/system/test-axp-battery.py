#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Build and run sunxi_axp_battery portable telemetry and state-machine host tests."""
from pathlib import Path
import subprocess
import tempfile

from driver_host import build

DRIVER = "sunxi_axp_battery"
SUITES = [
    ("test_telemetry.c", "telemetry.c"),
    ("test_battery_state.c", "battery_state.c", "telemetry.c"),
]


def main() -> None:
    with tempfile.TemporaryDirectory() as directory:
        tmp = Path(directory)
        for case in SUITES:
            program = build(tmp, DRIVER, *case)
            subprocess.run([program], cwd=tmp, check=True)
    print(f"PASS: all {len(SUITES)} sunxi_axp_battery host test suites passed.")


if __name__ == "__main__":
    main()
