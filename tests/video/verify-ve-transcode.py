#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Verify a dedicated DXVA to VE2 trace exported with tracerpt -of XML -lr.

Pass the raw output files in capture order. A byte-identical repeat of the
captured run can be used to check the packet lengths if the trace run only
retained the ETL. This check covers NV12 transfer, not the compressed input.
"""
from collections import defaultdict
import argparse
import json
import re
import subprocess
import xml.etree.ElementTree as ET


def require(ok, message):
    if not ok:
        raise ValueError(message)


def sessions(path, check_clocks=False):
    groups = defaultdict(lambda: defaultdict(list))
    complete = False
    initial, current = {}, {}
    samples = [0, 0]
    for _, event in ET.iterparse(path):
        if not event.tag.endswith("}Event"):
            continue
        provider = event.find("{*}System/{*}Provider")
        guid = provider.get("Guid", "").lower() if provider is not None else ""
        if guid == "{9e814aad-3204-11d2-9a82-006008a86939}":
            data = {t.get("Name"): t.text for t in event.findall("{*}EventData/{*}Data")}
            if "EventsLost" in data and "BuffersLost" in data:
                require(not int(data["EventsLost"], 0) and not int(data["BuffersLost"], 0),
                        "lost ETW events or buffers")
                complete = True
        if guid == "{683e834b-e81c-4186-9817-3345f4de2081}":
            task = event.findtext("{*}RenderingInfo/{*}Task")
            pid = event.find("{*}System/{*}Execution").get("ProcessID")
            if task in ("CedarVeGpuInput", "CedarVeMetadata", "CedarVeMapBuffers",
                        "CedarVeDecodeClock", "PepVeLevel"):
                fields = {t.get("Name"): int(t.text, 0) for t in event.findall("{*}EventData/{*}Data")}
                if task != "PepVeLevel":
                    groups[pid][task].append(fields)
                if check_clocks and task == "PepVeLevel":
                    engine = fields["Decoder"]
                    before, after = fields["BeforeHz"], fields["AfterHz"]
                    require(engine in (0, 1) and before > 0 and after > 0 and before != after,
                            "invalid PEP level event")
                    initial.setdefault(engine, before)
                    require(current.get(engine, before) == before, "missing PEP transition")
                    current[engine] = after
                if check_clocks and task in ("CedarVeDecodeClock", "CedarVeGpuInput"):
                    engine = int(task == "CedarVeDecodeClock")
                    require(engine in current and current[engine] > initial[engine],
                            f"{task}: no active clock increase above initial level")
                    if engine:
                        require(fields["FrameMHz"] == current[engine] // 1000000 and
                                fields["ClockErrors"] == fields["Status"] == 0 and fields["ElapsedUs"] > 0,
                                f"decoder timing or readback mismatch: {fields}")
                    samples[engine] += 1
            msg = event.findtext("{*}Data", "")
            if msg.startswith(("sunxi_dxva_", "SUNXI_UMD", "SUNXI_NATIVE")):
                groups[pid]["messages"].append(msg)
            require(task not in ("SunxiIommuFault", "CedarVeGuardFailure", "CedarVePoolGuardFailure",
                                 "CedarVePictureFault", "CedarVeEncPicture"), f"unexpected task {task}")
        event.clear()
    require(complete, "missing ETW loss counters")
    if check_clocks:
        require(samples[0] and samples[1] and current == initial,
                f"incomplete clock capture: jobs={samples} initial={initial} final={current}")
        print(f"PEP captured {samples[0]} encodes and {samples[1]} decode jobs, both returned to idle")
    return {pid: g for pid, g in groups.items() if g.get("CedarVeGpuInput")}


def verify_queue(prefix, mapping, pictures, held=0):
    require(mapping["StreamBytes"] == 8 * 1024 * 1024, f"{prefix} missing queued banks")
    require(0 <= held <= min(96, len(pictures)), f"{prefix} invalid held count {held}")
    ends = [0, 0]
    used = [0, 0]
    appends = 0
    for i, picture in enumerate(pictures):
        bank, offset = picture["Bank"], picture["StreamOffset"]
        require(bank in (0, 1) and 0 <= offset <= 4 * 1024 * 1024 and not offset % 4096,
                f"{prefix} invalid bank or offset at {i}")
        if i < held:
            # All prior references are deliberately live until the first
            # write. Rewinding even an apparently valid bank would corrupt it.
            starts = [((end+4095)//4096+1)*4096 if end else 0 for end in ends]
            expected = 0 if starts[0] <= 4 * 1024 * 1024 else 1
            require(bank == expected and offset == starts[bank],
                    f"{prefix} held packet overwritten or misplaced at {i}")
        if offset:
            require(ends[bank] > 0 and offset == ((ends[bank]+4095)//4096+1)*4096,
                    f"{prefix} missing guard or wrong append offset at {i}")
            appends += 1
        ends[bank] = offset + picture["Bytes"]
        require(picture["Bytes"] > 0 and ends[bank] <= mapping["StreamBytes"],
                f"{prefix} invalid output length at {i}")
        used[bank] += 1
    print(f"{prefix} queue banks={used} appended={appends} held={held}")


def verify(pid, group, path, check_clocks=False, check_queue=False, held=0, jpeg_quality=None):
    info = json.loads(subprocess.check_output([
        "ffprobe", "-v", "error", "-select_streams", "v:0", "-show_entries",
        "stream=codec_name,width,height:packet=size", "-of", "json", path]))
    stream, = info["streams"]
    w, h = stream["width"], stream["height"]
    sizes = [int(p["size"]) for p in info["packets"]]
    if jpeg_quality is None:
        require(stream["codec_name"] in ("h264", "hevc") and sizes, "expected AVC or HEVC output")
    else:
        require(stream["codec_name"] == "mjpeg" and sizes and not (check_queue or held),
                "expected double-buffered MJPEG output")
    prefix = f"pid={pid} {path} {w}x{h}"
    messages = "".join(group["messages"])
    decoder = re.search(rf"sunxi_dxva_(mjpeg|mpeg4): decoder {w}x{h}\b", messages)
    require(decoder, f"{prefix} missing decoder trace")
    require(not re.search(r"copy mode|linear copy|decode failed|refused the texture", messages, re.I),
            f"{prefix} driver fallback or decode error")
    slices = re.findall(r"VideoDecoderBeginFrame: .*?\(slice (\d+), NV12 1, (\d+) slices\)", messages)
    require(slices, f"{prefix} missing decoder views")
    texture_height = (h + 15) & ~15
    if check_clocks:
        jobs = group["CedarVeDecodeClock"]
        codec = 6 if decoder[1] == "mjpeg" else 5
        require(len(jobs) == len(sizes) and all(
            job["Codec"] == codec and job["Width"] == w and job["Height"] == texture_height for job in jobs),
            f"{prefix} expected one matching decoder job per picture")
        rates = sorted({job["FrameMHz"] for job in jobs})
        print(f"{prefix} decoder MHz={rates} mean job={sum(job['ElapsedUs'] for job in jobs)/len(jobs):.1f} us")
    even_only = bool(texture_height & 31)
    layers = int(slices[0][1])
    allowed = {11 if even_only else 8}
    if decoder[1] == "mjpeg":
        allowed.add(5 if even_only else 3)
    require(layers in allowed, f"{prefix} unexpected array size {layers}")
    for index, count in slices:
        require(int(count) == layers and int(index) < layers and (not even_only or int(index) % 2 == 0),
                f"{prefix} invalid DPB view {index}/{count}")
    mapping, = group["CedarVeMapBuffers"]
    require((mapping["Width"], mapping["Height"], mapping["SourceBytes"], mapping["Texture"],
             mapping["Count"]) == (w, h, 0, 1, 2), f"{prefix} expected output-only mapping")
    pictures = group["CedarVeGpuInput"]
    require([p["Bytes"] for p in pictures] == sizes, f"{prefix} packet size or count mismatch")
    for i, p in enumerate(pictures):
        require((p["Width"], p["Height"], p["TextureWidth"], p["TextureHeight"]) == (w, h, w, texture_height)
                and p["Pitch"] >= w and not p["Pitch"] % 16 and p["OutputOnly"] == 1
                and not p["Status"], f"{prefix} invalid texture submission {i}")
    if check_queue or held:
        verify_queue(prefix, mapping, pictures, held)
    guards = group["CedarVeMetadata"]
    if jpeg_quality is not None:
        # JPEG has no inter-prediction metadata allocation.
        require(mapping["JpegOnly"] == 1 and not guards and
                [p["JpegQuality"] for p in pictures] == jpeg_quality,
                f"{prefix} JPEG mapping or quality sequence mismatch")
    else:
        require(len(guards) == len(sizes) and all(g["Intact"] == g["Checked"] > 0 for g in guards),
                f"{prefix} metadata guard failure or missing checks")
    print(f"PASS {prefix} frames={len(sizes)} bytes={sum(sizes)} "
          f"pitch={pictures[0]['Pitch']} SourceIova={pictures[0]['SourceIova']} observed={slices}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("trace")
    parser.add_argument("streams", nargs="+")
    parser.add_argument("--held-prefix", type=int, default=0,
                        help="check that the first N packets stay live in --test-queue-hold")
    parser.add_argument("--check-queue", action="store_true",
                        help="check VE 105 output bank, capacity and page gaps in each GPU job")
    parser.add_argument("--check-clocks", action="store_true",
                        help="require idle-to-idle PEP 736 + VE 103 trace of single-job HD pictures")
    args = parser.parse_args()
    try:
        runs = sessions(args.trace, args.check_clocks)
        require(len(runs) == len(args.streams), f"found {len(runs)} encoder processes")
        for (pid, group), path in zip(runs.items(), args.streams):
            verify(pid, group, path, args.check_clocks, args.check_queue, args.held_prefix)
    except (OSError, ValueError, KeyError, ET.ParseError, subprocess.CalledProcessError) as exc:
        raise SystemExit(f"FAIL {exc}")
