#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Check VE2 CBR headers and removal timing with FFmpeg's independent parser."""
import argparse
from fractions import Fraction
import json
from pathlib import Path
import re
import shutil
import subprocess
import tempfile


def verify(path, fps, bps, gop, frames, check_budget=True, force_idr=None, rate_at=None, gop_at=None):
    if min(fps, bps, gop, frames) <= 0:
        raise ValueError("expected positive fps, bps, GOP and frame count")
    if force_idr is not None and not 0 <= force_idr < frames:
        raise ValueError("forced IDR outside the clip")
    if rate_at and (not 0 < rate_at[0] < frames or rate_at[1] <= 0):
        raise ValueError("invalid rate change")
    if gop_at and (not 0 < gop_at[0] < frames or gop_at[1] <= 0):
        raise ValueError("invalid GOP change")
    change = rate_at[0] if rate_at and rate_at[1] != bps else None
    info = json.loads(subprocess.check_output([
        "ffprobe", "-v", "error", "-select_streams", "v:0", "-show_entries",
        "stream=codec_name,time_base:packet=size,duration_time,flags,pts,dts", "-of", "json", path]))
    stream, = info["streams"]
    codec = stream["codec_name"]
    if codec not in ("h264", "hevc") or len(info["packets"]) != frames:
        raise ValueError("wrong codec or packet count")
    hevc = codec == "hevc"
    trace = subprocess.run([
        "ffmpeg", "-nostdin", "-v", "info", "-xerror", "-i", path, "-map", "0:v:0",
        "-c", "copy", "-bsf:v", "trace_headers", "-f", "null", "-"
    ], stderr=subprocess.PIPE, check=True, text=True).stderr

    def values(name, block=trace):
        return [int(v) for v in re.findall(
            r"\s" + name + r"(?:\[0\])?\s+[01]+ = (\d+)", block)]

    def same(name, value, count=None):
        actual = values(name)
        if not actual or set(actual) != {value} or (count is not None and len(actual) != count):
            raise ValueError(f"{name} expected {value}, got {actual[:6]} ({len(actual)} values)")

    prefix = "vui_" if hevc else ""
    same(prefix + "num_units_in_tick", fps.denominator)
    same(prefix + "time_scale", fps.numerator * (1 if hevc else 2))
    same("nal_hrd_parameters_present_flag", 1)
    same("vcl_hrd_parameters_present_flag", 0)
    same("bit_rate_scale", 0)
    same("cpb_size_scale", 0)
    if change is None:
        same("bit_rate_value_minus1", (bps - 1) // 64)
        same("cpb_size_value_minus1", ((bps + 63) // 64) * 4 - 1)
    same("cbr_flag", 1)
    # FFmpeg prints the initial extradata before the first packet. Only the
    # in-band SPS can prove that a rate change took effect on the right frame.
    packets = trace.split("] Packet: ")[1:]
    if change is not None and len(packets) != frames:
        raise ValueError("cannot locate individual packet headers")
    keys = set()
    last = 0
    for i in range(frames):
        restart = gop_at and i == gop_at[0] and gop_at[1] != gop
        if restart:
            gop = gop_at[1]
        if not i or i == force_idr or i == change or restart or i - last == gop:
            keys.add(i)
            last = i
    groups = len(keys)
    same("nal_initial_cpb_removal_delay" if hevc else "initial_cpb_removal_delay", 45000, groups)
    same("nal_initial_cpb_removal_offset" if hevc else "initial_cpb_removal_delay_offset", 45000, groups)
    same("pic_dpb_output_delay" if hevc else "dpb_output_delay", 0, frames)
    delays = values("au_cpb_removal_delay_minus1" if hevc else "cpb_removal_delay")
    if len(delays) != frames:
        raise ValueError("missing picture timing")
    tick = Fraction(stream["time_base"])
    timed = any("pts" in p or "dts" in p for p in info["packets"])
    total = start = last = 0
    for i, packet in enumerate(info["packets"]):
        if i == change:
            bps = rate_at[1]
            start = last = i
            total = 0
        distance = i - last
        expected = max(0, distance - 1) if hevc else 2 * distance
        if delays[i] != expected or ("K" in packet["flags"]) != (i in keys):
            raise ValueError(f"picture timing or keyframe at {i}")
        if i in keys:
            last = i
        if change is not None:
            units = (bps + 63) // 64
            for name, value in (("bit_rate_value_minus1", units-1), ("cpb_size_value_minus1", 4*units-1)):
                actual = values(name, packets[i])
                if (i in keys or actual) and actual != [value]:
                    raise ValueError(f"wrong {name} at {i}: {actual}")
        if abs(float(packet["duration_time"]) - float(1 / fps)) > 1e-6:
            raise ValueError(f"incorrect packet duration at {i}")
        if timed:
            for field in ("pts", "dts"):
                if field not in packet or abs(int(packet[field])*tick - i/fps) > tick:
                    raise ValueError(f"incorrect {field} at {i}")
        total += int(packet["size"])
        if check_budget and total != int((i + 1 - start) * bps / (8 * fps)):
            raise ValueError(f"CBR budget at {i}: {total} bytes")
    subprocess.run(["ffmpeg", "-nostdin", "-xerror", "-err_detect", "explode", "-v", "error", "-i", path,
                    "-map", "0:v:0", "-f", "null", "-"], check=True)
    print(f"PASS {path} {frames} frames {groups} buffering periods {fps} fps budget={check_budget}")


def verify_switch(path, fps, bps, gop, frames, index, target):
    """Verify a single mode transition in a raw stream at constant target bitrate."""
    if not 0 < index < frames or target not in ("cbr", "vbr"):
        raise ValueError("expected a mode change inside the clip to cbr or vbr")
    info = json.loads(subprocess.check_output([
        "ffprobe", "-v", "error", "-select_streams", "v:0", "-show_entries",
        "stream=codec_name:packet=pos,size,flags", "-of", "json", path]))
    stream, = info["streams"]
    codec = stream["codec_name"]
    packets = info["packets"]
    if codec not in ("h264", "hevc") or len(packets) != frames:
        raise ValueError("wrong codec or packet count")
    if "K" not in packets[index]["flags"]:
        raise ValueError("mode switch did not start with a keyframe")
    # Split at the new SPS/VPS. FFmpeg can infer a single frame rate for
    # the whole file even though only its CBR section carries HRD timing.
    offset = int(packets[index]["pos"])
    with tempfile.TemporaryDirectory() as directory, open(path, "rb") as source:
        first = Path(directory) / f"first.{codec}"
        second = Path(directory) / f"second.{codec}"
        with first.open("wb") as dst:
            while source.tell() < offset:
                chunk = source.read(min(1 << 20, offset - source.tell()))
                if not chunk:
                    raise ValueError("short packet data")
                dst.write(chunk)
        with second.open("wb") as dst:
            shutil.copyfileobj(source, dst)
        cbr, vbr = (second, first) if target == "cbr" else (first, second)
        verify(str(cbr), fps, bps, gop, frames-index if target == "cbr" else index)
        trace = subprocess.run([
            "ffmpeg", "-nostdin", "-v", "info", "-xerror", "-i", str(vbr), "-map", "0:v:0",
            "-c", "copy", "-bsf:v", "trace_headers", "-f", "null", "-"
        ], stderr=subprocess.PIPE, check=True, text=True).stderr
        if "Sequence Parameter Set" not in trace or re.search(
                r"nal_hrd_parameters_present_flag\s+1 = 1|cpb_removal_delay|Filler Data", trace):
            raise ValueError("VBR parameter sets missing or CBR timing/padding still active")
        subprocess.run(["ffmpeg", "-nostdin", "-xerror", "-err_detect", "explode", "-v", "error",
                        "-i", str(vbr), "-map", "0:v:0", "-f", "null", "-"], check=True)
    print(f"PASS {path} {frames} frames switched to {target} at {index}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("path")
    parser.add_argument("--fps", type=Fraction, required=True)
    parser.add_argument("--bps", type=int, required=True)
    parser.add_argument("--gop", type=int, required=True)
    parser.add_argument("--gop-at", type=int, nargs=2, metavar=("INDEX", "FRAMES"))
    parser.add_argument("--frames", type=int, required=True)
    parser.add_argument("--force-idr", type=int, metavar="INDEX")
    parser.add_argument("--rate-at", type=int, nargs=2, metavar=("INDEX", "BPS"))
    parser.add_argument("--mode-at", nargs=2, metavar=("INDEX", "MODE"),
                        help="one raw CBR/VBR switch, without additional changes in the CBR section")
    parser.add_argument("--headers-only", action="store_true",
                        help="skip Annex B byte budgets for remuxed or repacked pictures")
    args = parser.parse_args()
    if args.mode_at:
        if args.headers_only or args.rate_at or args.gop_at or args.force_idr is not None:
            parser.error("--mode-at requires raw output and a fixed CBR section")
        verify_switch(args.path, args.fps, args.bps, args.gop, args.frames,
                      int(args.mode_at[0]), args.mode_at[1])
    else:
        verify(args.path, args.fps, args.bps, args.gop, args.frames, not args.headers_only,
               args.force_idr, args.rate_at, args.gop_at)
