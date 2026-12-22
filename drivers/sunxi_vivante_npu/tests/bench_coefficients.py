# SPDX-License-Identifier: GPL-2.0-or-later
"""Compare two local Vip83PrepareCached implementations on the host CPU."""
import argparse
import filecmp
import hashlib
import os
from pathlib import Path
import platform
import statistics
import subprocess
import tempfile


def build(compiler, src, output):
    flags = ["-std=c11", "-O3", "-Wall", "-Wextra", "-Wconversion", "-Werror"]
    subprocess.run([compiler, *flags, "-I", src, src/"vip_v83.c", src/"npu_hw.c",
                    Path(__file__).with_suffix(".c"), "-o", output], check=True)


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("baseline", type=Path, help="Unmodified prior driver source directory")
    args = cli.parse_args()
    compiler = os.environ.get("CC", "cc")
    root = Path(__file__).resolve().parents[1]
    old = args.baseline.resolve(strict=True)
    if (root/"vip_v83.c").read_bytes() == (old/"vip_v83.c").read_bytes():
        cli.error("Reference and current encoder sources are identical")
    with tempfile.TemporaryDirectory() as work:
        programs = [Path(work)/f"impl{i}" for i in range(2)]
        dumps = []
        for exe, src in zip(programs, (old, root)):
            build(compiler, src, exe)
            dump = exe.with_suffix(".bin")
            with dump.open("wb") as stream:
                subprocess.run([exe, "dump"], stdout=stream, check=True)
            dumps.append(dump)
        if dumps[0].stat().st_size != 160*64*4*4096 or not filecmp.cmp(*dumps, shallow=False):
            raise AssertionError("Coefficient pages differ")
        with dumps[0].open("rb") as stream:
            digest = hashlib.sha256()
            for block in iter(lambda: stream.read(1 << 20), b""):
                digest.update(block)
        print("PASS 40960 coefficient pages, 167772160 bytes identical, SHA256", digest.hexdigest())
        print("Host", platform.machine(), subprocess.check_output([compiler, "--version"], text=True).splitlines()[0])
        print("Vip83PrepareCached CPU ns per call, median of 7 interleaved runs, 3x3 input")
        print("depth pattern cache iterations baseline current")
        for depth, pattern, iterations, mode in [(1, 2, 120000, 0), (16, 1, 24000, 0),
                                                  (64, 0, 6000, 0), (160, 0, 3000, 0),
                                                  (160, 0, 120000, 1), (160, 0, 3000, 2), (160, 0, 3000, 3)]:
            timings = [[], []]
            for n in range(7):
                for index in (n%2, 1-n%2):
                    args = [str(v) for v in (depth, pattern, iterations, mode)]
                    timings[index].append(float(subprocess.check_output([programs[index], *args], text=True)))
            print(depth, ("full","small","sparse")[pattern], ("miss","hit","bias","zero")[mode],
                  iterations, *[statistics.median(s) for s in timings])


if __name__ == "__main__":
    main()
