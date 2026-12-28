#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run VIN host tests and optionally compare ARM64 NEON output to scalar NV12."""
import argparse
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
CAM_DIR = ROOT / "drivers" / "sunxi_vin_camera"
BAYER = ["isp_bayer.c", "isp_bayer_neon.c"]
SUITES = [
    ("test_vin_hw", ["vin_hw.c"]),
    ("test_isp_hw", ["isp_hw.c", "vipp_hw.c", "vin_hw.c", "mipi_csi_hw.c"]),
    ("test_capture_bounds", ["capture_bounds.c"]),
    ("test_cam_ring", ["cam_ring.c"]),
    ("test_isp_bayer", [*BAYER, "isp_3a.c", "isp_nv12.c"]),
]


def build(out: Path, sources: list[str], *, arm64=False, sanitize=False, scalar=False) -> list[str]:
    cc = "aarch64-linux-gnu-gcc" if arm64 else "cc"
    flags = ["-I.", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2"]
    if arm64:
        flags.append("-static")
    if scalar:
        flags.append("-DSUNXI_ISP_DISABLE_NEON")
    if sanitize:
        flags.extend(["-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-fno-omit-frame-pointer"])
    subprocess.run([cc, *flags, *sources, "-o", str(out)], cwd=CAM_DIR, check=True)
    return ["qemu-aarch64", str(out)] if arm64 else [str(out)]


def compare(tmp: Path, sanitize: bool) -> None:
    sources = ["test_isp_compare.c", *BAYER]
    reference = subprocess.check_output(build(tmp / "scalar", sources, scalar=True, sanitize=sanitize))
    actual = subprocess.check_output(build(tmp / "neon", sources, arm64=True))
    if not reference or len(reference) != len(actual):
        raise SystemExit(f"NV12 test lengths differ ({len(reference)} vs {len(actual)})")
    if reference != actual:
        first = next(i for i, pair in enumerate(zip(reference, actual)) if pair[0] != pair[1])
        raise SystemExit(f"NV12 mismatch at {first}: scalar={reference[first]}, NEON={actual[first]}")
    print(f"PASS: {len(actual)} scalar and ARM64 NEON bytes match.")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--arm64", action="store_true", help="also run ARM64 tests with cross GCC and qemu-aarch64")
    parser.add_argument("--sanitize", action="store_true", help="use ASan and UBSan for host binaries")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        tmp_path = Path(tmp)
        for name, sources in SUITES:
            src = [f"{name}.c", *sources]
            subprocess.run(build(tmp_path / name, src, sanitize=args.sanitize), check=True)
            if args.arm64 and name == "test_isp_bayer":
                subprocess.run(build(tmp_path / "arm64", src, arm64=True), check=True)
        if args.arm64:
            compare(tmp_path, args.sanitize)
    print(f"PASS: all {len(SUITES)} sunxi_vin_camera host test suites passed.")


if __name__ == "__main__":
    main()
