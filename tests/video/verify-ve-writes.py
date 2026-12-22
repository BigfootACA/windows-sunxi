#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Check --write-details offsets against the VE2 bitstream and summarize latency."""
import argparse
from fractions import Fraction
import json
import math
from pathlib import Path
import re
import subprocess


def writes(path, sizes):
    text = path.read_text(encoding="utf-8-sig", errors="replace")
    if "RESULT PASS" not in text:
        raise ValueError(f"{path}: no passing transcode result")
    summary = re.findall(r"direct transcode: (\d+) frames, ([\d.]+) ms total,", text)
    output = re.findall(r"VE2 output bytes=(\d+) allocated-before=(\d+) "
                        r"reserve-ms=([\d.]+) flush=([01]) flush-ms=([\d.]+)", text)
    init = re.findall(r"^VE2 initialized bytes=(\d+) init-ms=([\d.]+) trim-ms=([\d.]+)\s*$", text, re.M)
    if text.count("VE2 initialized") != len(init) or len(init) > 1:
        raise ValueError(f"{path}: invalid initialization record")
    packets = re.findall(r"^WritePacket frame=(\d+) offset=(\d+) bytes=(\d+) "
                         r"queue=([\d.]+) write=([\d.]+) wait=([\d.]+)\s*$", text, re.M)
    if len(summary) != 1 or len(output) != 1 or len(packets) != len(sizes):
        raise ValueError(f"{path}: incomplete or concatenated packet log")
    frames, elapsed = summary[0]
    length, allocated, reserve_ms, flush, flush_ms = output[0]
    if int(frames) != len(sizes) or int(length) != sum(sizes) or float(elapsed) <= 0:
        raise ValueError(f"{path}: frame count, byte count or duration mismatch")
    initialized, init_ms, trim_ms = (0, 0.0, 0.0)
    if init:
        initialized = int(init[0][0])
        init_ms, trim_ms = map(float, init[0][1:])
        if (not initialized or int(allocated) or not math.isfinite(init_ms + trim_ms)
                or init_ms + trim_ms + float(flush_ms) > float(elapsed) + 0.1):
            raise ValueError(f"{path}: incorrect initialization size or timing")
    times = []
    pos = 0
    for i, packet in enumerate(packets):
        if tuple(map(int, packet[:3])) != (i, pos, sizes[i]):
            raise ValueError(f"{path}: incorrect packet at frame {i}, offset {pos}")
        times.append(tuple(map(float, packet[3:])))
        pos += sizes[i]
    if not all(math.isfinite(v) for row in times for v in row):
        raise ValueError(f"{path}: invalid packet time")
    return int(allocated), float(reserve_ms), int(flush), float(flush_ms), float(elapsed), times, initialized, init_ms, trim_ms


def describe(name, values):
    ordered = sorted(values)
    i = len(values) - 1 - len(values) // 20
    return (f"{name} p95={ordered[i]:.3f} max={ordered[-1]:.3f} "
            f"frame={values.index(ordered[-1])}")


def pacing(text, count, fps, require_on_time=False):
    summary = re.findall(r"^VE2 pacing fps=(\d+)/(\d+) inputs=(\d+) missed=(\d+) max-input-lag=(\d+) "
                         r"writes-after-two=(\d+) writes-after-three=(\d+) max-write-lag=(\d+)\s*$", text, re.M)
    rows = re.findall(r"^PacedFrame frame=(\d+) due=(\d+) accepted=(\d+) written=(\d+)\s*$", text, re.M)
    if (len(summary) != 1 or len(rows) != count or text.count("PacedFrame ") != count
            or text.count("VE2 pacing ") != 1 or not count):
        raise ValueError("missing or malformed pacing records")
    n, d, samples, *reported = map(int, summary[0])
    if not n or not d or Fraction(n, d) != fps or samples != count:
        raise ValueError("wrong pacing rate or input count")

    def target(i):
        return i * 10_000_000 * d // n

    previous = last_write = missed = two = three = 0
    input_lag, write_lag = [], []
    for index, row in enumerate(rows):
        i, due, accepted, written = map(int, row)
        if (i != index or due != target(index) or accepted < max(due, previous)
                or written < max(accepted, last_write)):
            raise ValueError(f"invalid timing at frame {index}")
        missed += accepted >= target(i + 1)
        two += written > target(i + 2)
        three += written > target(i + 3)
        input_lag.append((accepted - due))
        write_lag.append((written - due))
        previous, last_write = accepted, written
    if reported != [missed, max(input_lag), two, three, max(write_lag)]:
        raise ValueError("pacing summary disagrees with frame records")
    if require_on_time and missed:
        raise ValueError(f"{missed} inputs missed a full frame period")
    print(f"  cadence={fps} inputs={samples} missed={missed} writes-after-two={two} writes-after-three={three}")
    print(" ", describe("input-lag-ms", [v / 10000 for v in input_lag]))
    print(" ", describe("write-lag-ms", [v / 10000 for v in write_lag]))


def check(stream, logs, expected_initial=None, fps=None, require_on_time=False):
    info = json.loads(subprocess.check_output([
        "ffprobe", "-v", "error", "-select_streams", "v:0",
        "-show_entries", "packet=size", "-of", "json", stream]))
    sizes = [int(p["size"]) for p in info["packets"]]
    if not sizes or sum(sizes) != stream.stat().st_size:
        raise ValueError("expected a nonempty elementary stream")
    for path in logs:
        allocation, reserve, flushed, flush, elapsed, times, initial, setup, trim = writes(path, sizes)
        if expected_initial is not None and initial != expected_initial:
            raise ValueError(f"{path}: expected initial length {expected_initial}, got {initial}")
        print(f"{path.name} frames={len(sizes)} fps={1000*len(sizes)/elapsed:.2f} "
              f"reserved={allocation} reserve-ms={reserve:.3f} "
              f"initialized={initial} init-ms={setup:.3f} trim-ms={trim:.3f} "
              f"flush-ms={flush if flushed else 'off'}")
        for name, values in zip(("queue", "write", "wait"), zip(*times)):
            print(" ", describe(name, values))
        if fps is not None:
            pacing(path.read_text(encoding="utf-8-sig", errors="replace"), len(sizes), fps, require_on_time)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("stream", type=Path, help="reference raw AVC or HEVC from this workload")
    parser.add_argument("logs", type=Path, nargs="+", help="one --write-details log per run")
    parser.add_argument("--initial-length", type=int, help="expected --initialize-output size, zero for ordinary writes")
    parser.add_argument("--pace-fps", type=Fraction, help="recompute all --pace-input deadlines at N/D fps")
    parser.add_argument("--require-on-time", action="store_true", help="reject a full frame of input lateness")
    args = parser.parse_args()
    if args.require_on_time and not args.pace_fps:
        parser.error("--require-on-time requires --pace-fps")
    try:
        check(args.stream, args.logs, args.initial_length, args.pace_fps, args.require_on_time)
    except (ValueError, KeyError, OSError, subprocess.CalledProcessError) as error:
        raise SystemExit(f"FAIL {error}")
