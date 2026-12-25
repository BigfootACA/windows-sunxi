#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Build and run all sunxi_vin_camera host unit tests (VIN HW, bounds, ring, ISP/3A)."""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
CAM_DIR = ROOT / "drivers" / "sunxi_vin_camera"

SUITES = [
    ("test_vin_hw", ["test_vin_hw.c", "vin_hw.c"], []),
    ("test_isp_hw", ["test_isp_hw.c", "isp_hw.c", "vipp_hw.c", "vin_hw.c", "mipi_csi_hw.c"], []),
    ("test_capture_bounds", ["test_capture_bounds.c", "capture_bounds.c"], []),
    ("test_cam_ring", ["test_cam_ring.c", "cam_ring.c"], []),
    ("test_isp_bayer", ["test_isp_bayer.c", "isp_bayer.c", "isp_bayer_neon.c", "isp_3a.c"], ["-O2"]),
]


def main() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        tmp_path = Path(tmp)
        for name, srcs, extra_flags in SUITES:
            out_bin = tmp_path / name
            cmd = [
                "cc",
                "-std=c11",
                "-Wall",
                "-Wextra",
                "-Werror",
                *extra_flags,
                "-I",
                str(CAM_DIR),
                *[str(CAM_DIR / s) for s in srcs],
                "-o",
                str(out_bin),
            ]
            subprocess.run(cmd, check=True)
            subprocess.run([str(out_bin)], check=True)
    print(f"PASS: all {len(SUITES)} sunxi_vin_camera host test suites passed.")


if __name__ == "__main__":
    main()
