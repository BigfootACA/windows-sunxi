#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Build and run all sunxi_audio host unit tests (DW-HDMI, I2S, DMIC, SPDIF, readiness)."""
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
AUDIO_DIR = ROOT / "drivers" / "sunxi_audio"

SUITES = [
    ("test_dw_hdmi_audio", ["test_dw_hdmi_audio.c", "dw_hdmi_audio.c"]),
    ("test_i2s_hw", ["test_i2s_hw.c", "i2s_hw.c"]),
    ("test_i2s_render", ["test_i2s_render.c", "i2s_render.c", "i2s_stream.c"]),
    ("test_i2s_stream", ["test_i2s_stream.c", "i2s_stream.c"]),
    ("test_dmic_format", ["test_dmic_format.c", "dmic_format.c"]),
    ("test_pcm_validate", ["test_pcm_validate.c", "pcm_validate.c"]),
    ("test_readiness", ["test_readiness.c", "readiness.c"]),
]


def main() -> None:
    with tempfile.TemporaryDirectory() as tmp:
        tmp_path = Path(tmp)
        for name, srcs in SUITES:
            out_bin = tmp_path / name
            cmd = [
                "cc",
                "-std=c11",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-I",
                str(AUDIO_DIR),
                *[str(AUDIO_DIR / s) for s in srcs],
                "-o",
                str(out_bin),
            ]
            subprocess.run(cmd, check=True)
            subprocess.run([str(out_bin)], check=True)
    print(f"PASS: all {len(SUITES)} sunxi_audio host test suites passed.")


if __name__ == "__main__":
    main()
