#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Check VE2 Annex B output, actual IDR positions and optional source fidelity."""
import argparse
from contextlib import contextmanager, ExitStack
from fractions import Fraction
import hashlib
import json
import math
from pathlib import Path
import re
import subprocess


@contextmanager
def decoded(path, fmt):
    with subprocess.Popen([
            "ffmpeg", "-nostdin", "-v", "error", "-xerror", "-err_detect", "explode",
            "-i", path, "-map", "0:v:0", "-fps_mode", "passthrough",
            "-pix_fmt", fmt, "-f", "rawvideo", "-"], stdout=subprocess.PIPE) as decoder:
        try:
            yield decoder.stdout
            if decoder.stdout.read(1) or decoder.wait():
                raise ValueError(f"{path}: unexpected frame count or decoder error")
        finally:
            if decoder.poll() is None:
                decoder.kill()


def source_format(path, w, h, count):
    # Preserve the JPEG sample range. Converting yuvj420p to nv12 with
    # swscale's defaults would reduce the range before the comparison.
    info = json.loads(subprocess.check_output([
        "ffprobe", "-v", "error", "-select_streams", "v:0", "-show_entries",
        "frame=width,height,pix_fmt", "-of", "json", path]))
    frames = info["frames"]
    if len(frames) != count:
        raise ValueError(f"{path}: expected {count} source frames, got {len(frames)}")
    fmt = frames[0]["pix_fmt"]
    if fmt not in ("yuvj420p", "yuv420p") or any(
            (f["width"], f["height"], f["pix_fmt"]) != (w, h, fmt) for f in frames):
        raise ValueError(f"{path}: expected uniform {w}x{h} 8-bit 4:2:0 frames")
    return fmt


def check_vui(path, fps, hevc, frames, time_base):
    """Check non-CBR SPS timing and every decoded picture's duration."""
    count = 0
    for i, frame in enumerate(frames):
        duration = frame.get("duration", frame.get("pkt_duration"))
        if duration is None or abs(int(duration) * time_base - 1 / fps) > time_base:
            raise ValueError(f"wrong picture duration at frame {i}")
        count += int(frame["key_frame"])
    prefix = "vui_" if hevc else ""
    fields = {prefix + "num_units_in_tick": fps.denominator,
              prefix + "time_scale": fps.numerator * (1 if hevc else 2),
              prefix + "timing_info_present_flag": 1}
    if hevc:
        fields["vui_hrd_parameters_present_flag"] = 0
    else:
        fields.update(nal_hrd_parameters_present_flag=0, vcl_hrd_parameters_present_flag=0)
    # Count only in-band SPS, excluding the extradata FFmpeg traces first.
    seen = {}
    packet = -1
    def finish():
        if packet >= 0 and seen != (fields if frames[packet]["key_frame"] else {}):
            raise ValueError(f"VUI fields at frame {packet}: {seen}")
    with subprocess.Popen(["ffmpeg", "-nostdin", "-xerror", "-v", "info", "-i", path,
                           "-map", "0:v:0", "-c", "copy", "-bsf:v", "trace_headers",
                           "-f", "null", "-"], stderr=subprocess.PIPE, text=True) as proc:
        try:
            for line in proc.stderr:
                if "] Packet: " in line:
                    finish()
                    packet += 1
                    if packet >= len(frames):
                        raise ValueError("extra VUI packet")
                    seen = {}
                if packet < 0:
                    continue
                if "Filler Data" in line or "cpb_removal_delay" in line:
                    raise ValueError(f"CBR data in VUI-only packet {packet}")
                match = re.search(r"\s(\w+)\s+[01]+ = (\d+)\s*$", line)
                if match and match[1] in fields:
                    if match[1] in seen:
                        raise ValueError(f"duplicate {match[1]} in packet {packet}")
                    seen[match[1]] = int(match[2])
            finish()
            if proc.wait() or packet + 1 != len(frames):
                raise ValueError("incomplete VUI trace")
        finally:
            if proc.poll() is None:
                proc.kill()
    print(f"PASS VUI {fps} fps, {count} parameter sets without HRD or filler")


def verify(args):
    info = json.loads(subprocess.check_output([
        "ffprobe", "-v", "error", "-select_streams", "v:0", "-show_entries",
        "stream=codec_name,width,height,time_base:frame=pict_type,key_frame,pkt_pos,pkt_size,width,height,duration,pkt_duration",
        "-of", "json", args.stream]))
    stream, = info["streams"]
    codec = stream["codec_name"]
    w, h = args.size
    if codec != args.codec or stream["width"] != w or stream["height"] != h:
        raise ValueError(f"stream mismatch {stream}")
    frames = info["frames"]
    if len(frames) != args.frames:
        raise ValueError(f"got {len(frames)} of {args.frames} frames")
    hevc = codec == "hevc"
    if args.vui_fps:
        check_vui(args.stream, args.vui_fps, hevc, frames, Fraction(stream["time_base"]))
    digest = hashlib.sha256()
    with args.stream.open("rb") as src:
        start = 0
        spacing = args.gop
        for i, frame in enumerate(frames):
            if args.gop_at and i == args.gop_at[0] and spacing != args.gop_at[1]:
                spacing = args.gop_at[1]
                start = i
            if i in args.idr:
                start = i
            key = (i - start) % spacing == 0
            if (frame["pict_type"] != ("I" if key else "P") or frame["key_frame"] != int(key)
                    or frame["width"] != w or frame["height"] != h):
                raise ValueError(f"unexpected frame {i}: {frame}")
            if int(frame["pkt_pos"]) != src.tell():
                raise ValueError(f"missing or reordered packet {i}")
            packet = src.read(int(frame["pkt_size"]))
            digest.update(packet)
            headers = re.findall(rb"\x00\x00\x01(.)", packet, re.S)
            types = [(b[0] >> 1) & 63 if hevc else b[0] & 31 for b in headers]
            vcl = [t for t in types if (t <= 31 if hevc else 1 <= t <= 5)]
            expected = ({19, 20} if hevc else {5}) if key else ({0, 1} if hevc else {1})
            params = {32, 33, 34} if hevc else {7, 8}
            if not vcl or not set(vcl) <= expected or (key and not params <= set(types)):
                raise ValueError(f"unexpected NALs at frame {i}: {types}")
        if src.read(1):
            raise ValueError("trailing bytes")
    if args.reference:
        with args.reference.open("rb") as ref:
            other = hashlib.sha256()
            for block in iter(lambda: ref.read(1 << 20), b""):
                other.update(block)
            if digest.digest() != other.digest():
                raise ValueError("bitstream differs from reference")
    n = w * h
    if args.nv12 or args.source_video:
        import numpy as np
    if args.nv12:
        ref_size = args.nv12.stat().st_size
        if ref_size != n * 3 // 2 * args.frames:
            raise ValueError(f"wrong source size {ref_size}")
    worst = [math.inf] * 3
    bottom = [math.inf] * 3
    pixels = hashlib.sha256()
    with ExitStack() as stack:
        source = None
        if args.nv12:
            source = stack.enter_context(args.nv12.open("rb"))
        elif args.source_video:
            fmt = source_format(args.source_video, w, h, args.frames)
            source = stack.enter_context(decoded(args.source_video, fmt))
        decoder = stack.enter_context(decoded(args.stream, "nv12"))
        for i in range(args.frames):
            data = decoder.read(n * 3 // 2)
            if len(data) != n * 3 // 2:
                raise ValueError(f"short decode at frame {i}")
            pixels.update(data)
            if source:
                raw = source.read(len(data))
                if len(raw) != len(data):
                    raise ValueError(f"short source at frame {i}")
                src = np.frombuffer(raw, np.uint8)
                dst = np.frombuffer(data, np.uint8)
                uv = (src[n:n+n//4], src[n+n//4:]) if args.source_video else (src[n::2], src[n+1::2])
                for p, (a, b) in enumerate(zip((dst[:n], dst[n::2], dst[n+1::2]), (src[:n], *uv))):
                    plane = a.astype(np.float32) - b
                    mse = float(np.mean(plane * plane, dtype=np.float64))
                    if mse:
                        worst[p] = min(worst[p], 10 * math.log10(255 ** 2 / mse))
                    if args.bottom_rows:
                        samples = args.bottom_rows * w // (4 if p else 1)
                        last = plane[-samples:]
                        mse = float(np.mean(last * last, dtype=np.float64))
                        if mse:
                            bottom[p] = min(bottom[p], 10 * math.log10(255 ** 2 / mse))
    if args.nv12 or args.source_video:
        print("minimum per-frame PSNR (dB)", *(f"{p}={s:.2f}" for p, s in zip("YUV", worst)))
        if args.bottom_rows:
            print(f"last {args.bottom_rows} rows PSNR (dB)", *(f"{p}={s:.2f}" for p, s in zip("YUV", bottom)))
        if min(worst + bottom) < args.min_psnr:
            raise ValueError("source fidelity below threshold")
    print(f"PASS {codec} {w}x{h} frames={len(frames)}", "".join(f["pict_type"] for f in frames[:64]))
    print("stream", digest.hexdigest(), "NV12", pixels.hexdigest())


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("stream", type=Path)
    parser.add_argument("--size", nargs=2, type=int, required=True, metavar=("W", "H"))
    parser.add_argument("--codec", required=True, choices=("h264", "hevc"))
    parser.add_argument("--frames", type=int, required=True)
    parser.add_argument("--vui-fps", type=Fraction, help="require non-CBR SPS timing at N/D fps")
    parser.add_argument("--gop", type=int, default=1)
    parser.add_argument("--gop-at", type=int, nargs=2, metavar=("INDEX", "FRAMES"))
    parser.add_argument("--idr", type=int, action="append", default=[], help="extra zero-based IDR index")
    parser.add_argument("--reference", type=Path, help="matching Annex B bitstream")
    source = parser.add_mutually_exclusive_group()
    source.add_argument("--nv12", type=Path, help="tightly packed source for per-plane PSNR")
    source.add_argument("--source-video", type=Path, help="original compressed 4:2:0 input for transcode PSNR")
    parser.add_argument("--min-psnr", type=float, default=0)
    parser.add_argument("--bottom-rows", type=int, default=0, help="check visible bottom rows separately")
    opts = parser.parse_args()
    if (opts.frames < 1 or opts.gop < 1 or any(v <= 0 or v & 1 for v in opts.size)
            or (opts.vui_fps is not None and opts.vui_fps <= 0)
            or (opts.gop_at and (not 0 < opts.gop_at[0] < opts.frames or opts.gop_at[1] < 1))
            or any(i < 0 or i >= opts.frames for i in opts.idr)
            or not 0 <= opts.bottom_rows <= opts.size[1] or opts.bottom_rows % 2
            or not math.isfinite(opts.min_psnr) or opts.min_psnr < 0
            or ((opts.min_psnr or opts.bottom_rows) and not (opts.nv12 or opts.source_video))):
        parser.error("invalid dimensions, count, GOP, IDR index or PSNR options")
    try:
        verify(opts)
    except (OSError, ValueError, KeyError, subprocess.CalledProcessError) as exc:
        raise SystemExit(f"FAIL {exc}")
