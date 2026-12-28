#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host unit tests and static invariants for sunxi_usb_typec (ACPI\\RADXA310)."""
from pathlib import Path
import re
import subprocess
import tempfile

from driver_host import DRIVERS, build


def check_static_invariants() -> None:
    drv = DRIVERS / "sunxi_usb_typec"

    inf = (drv / "sunxi_usb_typec.inf").read_text(encoding="utf-8")
    assert "ACPI\\RADXA310" in inf, "INF must bind ACPI\\RADXA310"
    m = re.search(r"^DriverVer=(\d{2}/\d{2}/\d{4}),(\d+\.\d+\.\d+\.\d+)$", inf, re.M)
    assert m is not None, "INF must contain a well-formed DriverVer"

    vcxproj = (drv / "sunxi_usb_typec.vcxproj").read_text(encoding="utf-8")
    for src in ("tcpci_logic.c", "dp_alt_logic.c"):
        assert src in vcxproj, f"vcxproj must compile {src}"

    alert_cpp = (drv / "Alert.cpp").read_text(encoding="utf-8")
    assert "OnInterruptEnable" in alert_cpp and "OnInterruptDisable" in alert_cpp, (
        "Alert.cpp must gate ALERT_MASK via EvtInterruptEnable/EvtInterruptDisable"
    )
    assert "TcpciPatchPowerStatus" in alert_cpp, (
        "Alert.cpp must patch POWER_STATUS.SourcingVbus for external VBUS switch"
    )

    i2c_cpp = (drv / "I2C.cpp").read_text(encoding="utf-8")
    assert "WdfDeviceFailedNoRestart" not in i2c_cpp, (
        "I2C.cpp must not permanently brick the port on transient I2C errors"
    )
    assert "EvtInterruptEnable = OnInterruptEnable" in i2c_cpp, (
        "I2CInitialize must wire OnInterruptEnable"
    )
    assert "EvtInterruptDisable = OnInterruptDisable" in i2c_cpp, (
        "I2CInitialize must wire OnInterruptDisable"
    )

    vbus_cpp = (drv / "Vbus.cpp").read_text(encoding="utf-8")
    assert "TcpciExecuteVbusCommand" in vbus_cpp, (
        "Vbus.cpp must execute VBUS commands with rollback on I2C failure"
    )


def main() -> None:
    check_static_invariants()
    with tempfile.TemporaryDirectory() as directory:
        tmp = Path(directory)
        binary = build(
            tmp,
            "sunxi_usb_typec",
            "test_usb_typec.c",
            "tcpci_logic.c",
            "dp_alt_logic.c",
        )
        subprocess.run([binary], cwd=tmp, check=True)


if __name__ == "__main__":
    main()
