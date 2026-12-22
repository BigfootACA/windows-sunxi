#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Validate VE2 JFIF or concatenated MJPEG with libjpeg and FFmpeg.

With --nv12, compare decoded samples to the original tightly packed source
without converting the JPEG sample range to TV range. --frames is the total
output count. --repeat requires identical frames at the same
cycle position and quality, and one cycle of NV12. --quality-at uses a
zero-based absolute frame index, including across cycle boundaries.
"""
import argparse
import io
import math
import mmap
import re
import subprocess
from pathlib import Path

from PIL import Image


def jfif_header(width, height, quality):
    template = io.BytesIO()
    Image.new("RGB", (width, height)).save(template, "JPEG", quality=quality, subsampling=2)
    header = template.getvalue()[:623]
    if len(header) != 623 or header[-14:-12] != b"\xff\xda":
        raise ValueError("unexpected libjpeg baseline header")
    return header


def check_layout(path, width, height, quality, frames, repeat=1, reference=None, quality_at=None):
    if repeat < 1 or frames < 1 or frames % repeat:
        raise ValueError("expected a whole number of frames per cycle")
    cycle = frames // repeat
    switch, target = quality_at or (frames, quality)
    if quality_at and not (1 <= switch < frames and 1 <= target <= 100):
        raise ValueError("quality change requires an interior frame and quality 1..100")
    headers = {q: jfif_header(width, height, q) for q in {quality, target}}
    if quality != target and headers[quality] == headers[target]:
        raise ValueError("these qualities have identical quantization tables")
    sizes = []
    offsets = {}
    compare = []
    marker = re.compile(b"\xff[^\x00]")
    with path.open("rb") as src, mmap.mmap(src.fileno(), 0, access=mmap.ACCESS_READ) as data:
        start = 0
        for i in range(frames):
            q = target if i >= switch else quality
            header = headers[q]
            if data[start:start+len(header)] != header:
                raise ValueError(f"frame {i}: quality {q} header mismatch or missing frame at offset {start}")
            scan = start + len(header)
            end = marker.search(data, scan)
            if not end or end.group() != b"\xff\xd9" or end.start() == scan:
                raise ValueError(f"frame {i}: malformed scan or missing EOI")
            if reference and (quality_at or i < cycle):
                compare.append((start, end.end()))
            key = (i % cycle, q)
            if key not in offsets:
                offsets[key] = (start, end.end())
            else:
                left, right = offsets[key]
                if right-left != end.end()-start or data[left:right] != data[start:end.end()]:
                    raise ValueError(f"frame {i}: differs from earlier frame {i % cycle} at quality {q}")
            sizes.append(end.end()-start)
            start = end.end()
        if start != len(data):
            raise ValueError(f"unexpected {len(data)-start} trailing bytes")
        if reference:
            with reference.open("rb") as ref:
                for i, (left, right) in enumerate(compare):
                    if ref.read(right-left) != data[left:right]:
                        raise ValueError(f"frame {i}: differs from reference")
                if ref.read(1):
                    raise ValueError("trailing bytes in reference")
    return sizes


def decode(path, width, height, frames, source, repeat=1):
    cmd = ["ffmpeg", "-nostdin", "-v", "error", "-xerror", "-err_detect", "explode",
           "-f", "mjpeg", "-i", str(path), "-pix_fmt", "yuvj420p", "-f", "rawvideo", "-"]
    if source:
        import numpy as np
        expected = source.open("rb")
    n = width * height
    size = n * 3 // 2
    cycle = frames // repeat
    worst = [math.inf] * 3
    try:
        with subprocess.Popen(cmd, stdout=subprocess.PIPE) as proc:
            try:
                for i in range(frames):
                    frame = proc.stdout.read(size)
                    if len(frame) != size:
                        raise ValueError(f"frame {i}: short decoder output")
                    if source:
                        if i and i % cycle == 0:
                            if expected.read(1):
                                raise ValueError("NV12 source longer than one cycle")
                            expected.seek(0)
                        raw = expected.read(size)
                        if len(raw) != size:
                            raise ValueError(f"frame {i}: short NV12 source")
                        src = np.frombuffer(raw, dtype=np.uint8)
                        dst = np.frombuffer(frame, dtype=np.uint8)
                        for plane, (a, b) in enumerate(((src[:n], dst[:n]),
                                                       (src[n::2], dst[n:n+n//4]),
                                                       (src[n+1::2], dst[n+n//4:]))):
                            diff = a.astype(np.float32) - b
                            mse = float(np.mean(diff*diff, dtype=np.float64))
                            if mse:
                                worst[plane] = min(worst[plane], 10*math.log10(255**2/mse))
                if proc.stdout.read(1) or (source and expected.read(1)):
                    raise ValueError("unexpected extra frames in decoder output or source")
                if proc.wait():
                    raise ValueError("strict FFmpeg decode failed")
            finally:
                if proc.poll() is None:
                    proc.kill()
    finally:
        if source:
            expected.close()
    return worst


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("stream", type=Path)
    for key in ("width", "height", "quality", "frames"):
        parser.add_argument("--"+key, required=True, type=int)
    parser.add_argument("--nv12", type=Path)
    parser.add_argument("--repeat", type=int, default=1, help="number of times the encoder read the source")
    parser.add_argument("--quality-at", type=int, nargs=2, metavar=("INDEX", "Q"))
    parser.add_argument("--reference", type=Path, help="single cycle, or the full stream with --quality-at")
    args = parser.parse_args()
    if not (16 <= args.width <= 3840 and 16 <= args.height <= 2160 and
            not (args.width | args.height) & 1 and 1 <= args.quality <= 100 and args.frames >= 1):
        parser.error("expected even VE2 dimensions, quality 1..100 and positive frame count")
    try:
        sizes = check_layout(args.stream, args.width, args.height, args.quality, args.frames,
                             args.repeat, args.reference, args.quality_at)
        scores = decode(args.stream, args.width, args.height, args.frames, args.nv12, args.repeat)
    except (ValueError, OSError) as exc:
        raise SystemExit(f"FAIL {exc}")
    print(f"frames={len(sizes)} bytes={sum(sizes)} min={min(sizes)} max={max(sizes)}")
    if args.repeat > 1 or args.reference:
        print(f"cycles={args.repeat} frames_per_cycle={args.frames // args.repeat} reference={args.reference}")
    if args.nv12:
        print("minimum PSNR (dB) " + " ".join(f"{p}={s:.2f}" for p, s in zip("YUV", scores)))
