#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Validate licenses, tracked firmware policy, README links, and CI ASCII rules."""
import pathlib
import re
import subprocess
import sys


def main() -> int:
    root = pathlib.Path(__file__).resolve().parents[2]
    errors = []

    for req in [
        "LICENSE",
        "THIRD_PARTY_LICENSES.md",
        "drivers/sunxi_gpu/firmware/LICENSE.powervr",
        "drivers/aicsemi_aic8800/firmware/LICENSE.aic",
        "tools/certs/ClassFunRootCA.cer",
    ]:
        if not (root / req).is_file():
            errors.append(f"Missing required license file: {req}")

    tracked_fw = subprocess.check_output(
        ["git", "-C", str(root), "ls-files", "*.fw", "drivers/aicsemi_aic8800/*.bin", "drivers/aicsemi_aic8800/**/*.bin"],
        text=True,
    ).strip().splitlines()
    if tracked_fw:
        errors.append(f"Firmware binaries must not be tracked in git: {tracked_fw}")

    link_re = re.compile(r"\[[^\]]+\]\(([^)#]+)(?:#[^)]*)?\)")
    for md_name in ["README.md", "README.zh.md"]:
        md = root / md_name
        if not md.is_file():
            errors.append(f"Missing {md_name}")
            continue
        text = md.read_text(encoding="utf-8")
        for target in link_re.findall(text):
            if target.startswith(("http://", "https://", "mailto:")):
                continue
            resolved = (md.parent / target).resolve()
            if not resolved.exists():
                errors.append(f"Broken link in {md_name}: {target}")

    for folder in [".github/workflows", "tools/ci"]:
        d = root / folder
        if not d.exists():
            continue
        for p in sorted(d.rglob("*")):
            if not p.is_file() or "__pycache__" in p.parts:
                continue
            data = p.read_bytes()
            for idx, b in enumerate(data):
                if b >= 128:
                    line_no = data[:idx].count(b"\n") + 1
                    rel = p.relative_to(root)
                    errors.append(f"Non-ASCII byte 0x{b:02x} in {rel}:{line_no}")
                    break

    if errors:
        for e in errors:
            print(f"::error::{e}")
        return 1

    print("Docs, license, firmware tracking, and CI ASCII checks passed.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
