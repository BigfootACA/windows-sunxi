# SPDX-License-Identifier: GPL-2.0-or-later
"""Build the portable C tests against their driver sources, outside the tree."""
import os
from pathlib import Path
import shlex
import subprocess

DRIVERS = Path(__file__).resolve().parents[2] / "drivers"


def build(tmp: Path, driver: str, test: str, *sources: str) -> Path:
    """Compile one test. Extra arguments may include per-test linker flags."""
    print(f"Building {driver}/{test}", flush=True)
    out = tmp / (driver.replace("/", "-") + "-" + Path(test).stem)
    cc = shlex.split(os.environ.get("CC") or "cc")
    subprocess.run(
        [*cc, "-std=c11", "-Wall", "-Wextra", "-Werror", "-UNDEBUG",
         "-I.", test, *sources, "-o", str(out)],
        cwd=DRIVERS / driver, check=True,
    )
    return out
