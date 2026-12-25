#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run Cedar's portable register, codec, rate control and H.264 pipeline tests."""
from pathlib import Path
import struct
import subprocess
import tempfile

from driver_host import build

DRIVER = "sunxi_cedar_ve"
SUITES = [
    ("test_cedar_core.c", "cedar_core.c", "cedar_validation.c"),
    ("test_cedar_validation.c", "cedar_validation.c"),
    ("test_ve_enc_rate.c",),
    ("test_ve_hw.c", "ve_hw.c"),
    ("test_ve_hw_enc.c", "ve_hw_enc.c"),
    ("test_ve_hw_enc_hevc.c", "ve_hw_enc.c", "ve_hw_enc_hevc.c", "-lm"),
    ("test_ve_hw_enc_jpeg.c", "ve_hw_enc.c", "ve_hw_enc_jpeg.c", "-ljpeg"),
    ("test_ve_hw_hevc.c", "ve_hw.c", "ve_hw_hevc.c"),
    ("test_ve_hw_jpeg.c", "ve_hw_jpeg.c"),
    ("test_ve_hw_mpeg12.c", "ve_hw.c", "ve_hw_mpeg12.c"),
    ("test_ve_hw_mpeg4.c", "ve_hw_mpeg4.c"),
    ("test_ve_hw_vc1.c", "ve_hw_vc1.c"),
    ("test_ve_hw_vp8.c", "ve_hw.c", "ve_hw_vp8.c"),
    ("test_ve_hw_vp9.c", "ve_hw_vp9.c"),
]

# Two black Baseline streams with different dimensions for format changes.
# Generated with ffmpeg -f lavfi -i color=black:s=32x32:r=25 -frames:v 8
# -c:v libx264 -profile:v baseline -x264-params keyint=4:scenecut=0:threads=1
# -bsf:v filter_units=remove_types=6 -f h264 - (then repeated with 48x32).
# Keep the inputs inline so CI needs neither an encoder nor a download.
CLIPS = (
    bytes.fromhex(
        "000000016742c00ad9096c0440000003004000000c83c489920000000168cb83cb20000001658884"
        "0cf2628000b0bc9d75e000000001419a3819e58000000001419a5406796000000001419a6033cb00"
        "0000016742c00ad9096c0440000003004000000c83c489920000000168cb83cb2000000165888203"
        "bc98a0002fbf275d7800000001419a3817e58000000001419a5405f96000000001419a602bcb"
    ),
    bytes.fromhex(
        "000000016742c00ad90d6c0440000003004000000c83c489920000000168cb83cb20000001658884"
        "0cf2628000b0bc9c9d75d78000000001419a3819e78000000001419a540679e000000001419a6033"
        "cf000000016742c00ad90d6c0440000003004000000c83c489920000000168cb83cb200000016588"
        "8203bc98a0002fbf27275d75e000000001419a3817e78000000001419a5405f9e000000001419a60"
        "2bcf"
    ),
)


def test_h264(tmp: Path) -> None:
    decoder = ("umd/sunxi_h264_dec.c", "umd/sunxi_h264_dec_parse.c", "umd/sunxi_h264_dec_dpb.c")
    inputs = []
    for index, clip in enumerate(CLIPS):
        path = tmp / f"clip-{index}.h264"
        # Give flush/reopen and the consecutive-error tests enough access units.
        path.write_bytes(clip * 4)
        inputs.append(path)
    dec = build(tmp, DRIVER, "umd/test_h264_dec.c", *decoder)
    mft = build(tmp, DRIVER, "mft/test_h264_mft_core.c", "mft/h264_mft_core.c",
                "mft/ve_backend_fake.c", *decoder)
    for program in (dec, mft):
        subprocess.run([program, *inputs], cwd=tmp, check=True, timeout=120)


def test_timing(tmp: Path) -> None:
    program = build(tmp, DRIVER, "test_ve_enc_timing.c", "ve_hw_enc.c", "ve_hw_enc_hevc.c", "-lm")
    # The test emits (prefix size, byte budget, Annex B prefix) for two GOPs.
    # Without rate control only the two key frames carry timing headers.
    for hevc in (0, 1):
        for rate in (0, 2_000_000):
            data = subprocess.check_output([program, str(hevc), str(rate), "30000", "1001"], cwd=tmp)
            offset = budget = 0
            for _ in range(60 if rate else 2):
                size, target = struct.unpack_from("=II", data, offset)
                offset += 8
                if size < 5 or not data.startswith(b"\x00\x00\x00\x01", offset):
                    raise AssertionError(f"Bad timing prefix for hevc={hevc}, rate={rate}")
                budget += target
                offset += size
            if offset != len(data) or budget != 60 * rate * 1001 // (8 * 30000):
                raise AssertionError(f"Bad timing record size or budget for hevc={hevc}, rate={rate}")


def main() -> None:
    with tempfile.TemporaryDirectory() as directory:
        tmp = Path(directory)
        for case in SUITES:
            program = build(tmp, DRIVER, *case)
            subprocess.run([program], cwd=tmp, check=True)
        test_timing(tmp)
        test_h264(tmp)
    print(f"PASS: {len(SUITES) + 3} Cedar C tests.")


if __name__ == "__main__":
    main()
