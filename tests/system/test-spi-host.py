#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise the SpbCx controller's actual target, PIO and completion paths."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile


def main():
    root = Path(__file__).resolve().parents[2] / "drivers" / "sunxi_spi"
    driver = (root / "driver.c").read_text()
    header = (root / "spi.h").read_text()
    spi = (root / "spi.c").read_text()
    sections = [
        header[header.index("#define SPI_MIN_CLOCK"):header.index("WDF_DECLARE_CONTEXT")],
        driver[driver.index("#define SPI_MAX_BYTES"):driver.index("DRIVER_INITIALIZE")],
        driver[driver.index("NTSTATUS\nSpiValidateRequest("):],
        spi[spi.index("enum { Global"):],
    ]
    with tempfile.TemporaryDirectory() as directory:
        tmp = Path(directory)
        (tmp / "spi-driver.inc").write_text("\n".join(sections))
        binary = tmp / "spi"
        cc = shlex.split(os.environ.get("CC") or "cc")
        subprocess.run([*cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-UNDEBUG",
                        "-I", str(tmp), str(Path(__file__).with_name("spi-host.c")),
                        "-o", str(binary)], check=True)
        subprocess.run([binary], check=True, timeout=20)


if __name__ == "__main__":
    main()
