#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run the actual translation, mapping and invalidation paths against fake MMIO."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile

DRIVER = Path(__file__).resolve().parents[2] / "drivers" / "sunxi_iommu"


def section(text, first, after):
    start = text.index(first)
    return text[start:text.index(after, start)]


def main():
    source = (DRIVER / "driver.c").read_text()
    interface = (DRIVER / "sunxi_iommu_interface.h").read_text()
    definitions = [
        section(interface, "#define SUNXI_IOMMU_MASTER_USB", "/*\n * Maps PageCount"),
        section(source, "#define IOMMU_INSTANCES", "typedef struct _IOMMU_FAULT"),
    ]
    functions = [
        section(source, "static VOID WrUsed", "static PVOID AllocUncached"),
        section(source, "static volatile ULONG *L2For", "/* ---- instance 0"),
        section(source, "static BOOLEAN Instance0UpLocked", "/* ---- faults"),
        section(source, "static VOID IommuStop(", "static VOID IommuFreeTables"),
    ]
    with tempfile.TemporaryDirectory() as directory:
        tmp = Path(directory)
        (tmp / "iommu-defs.inc").write_text("\n".join(definitions))
        (tmp / "iommu-driver.inc").write_text("\n".join(functions))
        cc = shlex.split(os.environ.get("CC") or "cc")
        binary = tmp / "iommu-masters"
        subprocess.run([
            *cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-UNDEBUG", "-pthread",
            "-I", str(tmp), str(Path(__file__).with_name("iommu-masters.c")), "-o", str(binary),
        ], check=True)
        subprocess.run([binary], check=True, timeout=30)


if __name__ == "__main__":
    main()
