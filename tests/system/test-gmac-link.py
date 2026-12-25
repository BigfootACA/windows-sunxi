#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise the GMAC miniport's actual poll/restart path with fake NDIS and MDIO."""
from pathlib import Path
import os
import shlex
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
GMAC = ROOT / "drivers" / "sunxi_gmac"


def section(text, start, end=None):
    first = text.index(start)
    return text[first:text.index(end, first) if end else None]


def main():
    adapter = (GMAC / "gmac_adapter.c").read_text()
    platform = (GMAC / "gmac_platform.c").read_text()
    datapath = (GMAC / "gmac_datapath.c").read_text()
    # Keep the production transitions, MMIO sequencing and OID indications.
    # Only OS callbacks, register I/O and packet allocation are simulated.
    types = section((GMAC / "gmac_adapter.h").read_text(), "typedef struct {", "// Consumes")
    types += section((GMAC / "gmac_internal.h").read_text(), "#define GMAC_TAG", "/* gmac_datapath.c */")
    pieces = [
        section(platform, "#define EQOS_MAC_CONFIGURATION", "static BOOLEAN EqosFence"),
        section(datapath, "void GmacCompleteOne(", "static void ReapTx("),
        section(datapath, "void GmacCancelTx(", "static BOOLEAN ReceiveFilter("),
        section(adapter, "static void PublishBarrier(", "static NDIS_IO_WORKITEM_FUNCTION ResetWorker;"),
        section(adapter, "static NDIS_IO_WORKITEM_FUNCTION LinkPollWorker;", "static void ReleaseAdapter("),
        section(adapter, "NDIS_STATUS GmacAttach("),
    ]
    with tempfile.TemporaryDirectory() as directory:
        tmp = Path(directory)
        (tmp / "gmac-types.inc").write_text(types)
        (tmp / "gmac-link.inc").write_text("\n".join(pieces))
        out = tmp / "gmac-link"
        cc = shlex.split(os.environ.get("CC") or "cc")
        subprocess.run([
            *cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-UNDEBUG",
            "-I", str(GMAC), "-I", str(tmp), str(Path(__file__).with_name("gmac-link.c")),
            str(GMAC / "gmac_core.c"), "-o", str(out),
        ], check=True)
        subprocess.run([out], check=True, timeout=30)


if __name__ == "__main__":
    main()
