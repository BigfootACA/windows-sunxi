#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Check one dedicated VE2 MAP_PAIR trace exported by tracerpt -of XML -lr.

Map-only mode expects ve-enc-test -test-map-only. Hardware mode expects
one DMA session, including the final return to bypass. Verify the bitstream
separately against an encode using the same settings and contiguous memory.
"""
import argparse
import sys
import xml.etree.ElementTree as ET


def require(condition, message):
    if not condition:
        raise ValueError(message)


def events(path):
    for _, event in ET.iterparse(path, events=("end",)):
        if event.tag.split("}")[-1] != "Event":
            continue
        name = event.findtext("{*}RenderingInfo/{*}Task")
        data = {item.get("Name"): (item.text or "").strip()
                for item in event.findall("{*}EventData/{*}Data")}
        provider = event.find("{*}System/{*}Provider")
        guid = provider.get("Guid", "").lower() if provider is not None else ""
        event.clear()
        if guid == "{9e814aad-3204-11d2-9a82-006008a86939}":
            require(not any(int(data.get(k, "0"), 0) for k in ("EventsLost", "BuffersLost")),
                    "incomplete ETW capture")
        if name and guid == "{683e834b-e81c-4186-9817-3345f4de2081}":
            yield name, data


def diagnose(records):
    """Report all evidence before the normal strict checker rejects a fault."""
    slots = {}
    allocation_status = {0xC000009A: "STATUS_INSUFFICIENT_RESOURCES",
                         0xC00000A3: "STATUS_DEVICE_NOT_READY"}

    def locate(address):
        for slot, (start, end) in slots.items():
            if start <= address < end:
                return f"slot={slot} offset={address-start:#x}"
            if end <= address < end + 4096:
                return f"guard after slot={slot}"
        return "outside session mappings"

    for task, data in records:
        if task == "CedarVeAllocFailed":
            status = int(data["Status"], 0) & 0xffffffff
            print(f"allocation slot={data['Slot']} bytes={data['AllocationBytes']} "
                  f"status={status:#010x} {allocation_status.get(status, '')}".rstrip())
        elif task == "CedarVeEncFallback":
            print(f"retry with scattered pages {data['Width']}x{data['Height']} "
                  f"texture={data['Texture']}")
            slots.clear()
        elif task == "SunxiIommuTranslation" and int(data["Master"], 0) == 3:
            print(f"VE2 translate={data['Translate']} status={data['Status']} "
                  f"mask={data['TranslatedMasters']}")
            if int(data["Translate"], 0) == 0 and int(data["Status"], 0) == 0:
                slots.clear()
        elif task == "CedarVeEncScatter":
            slot, start = int(data["Slot"], 0), int(data["Iova"], 0)
            if slot == 0:
                slots.clear()
            slots[slot] = start, start + 4096 * int(data["Pages"], 0)
        elif task == "SunxiIommuFault":
            addr = int(data["Address"], 0)
            print(f"master={data['Master']} fault={data['Status']} address={addr:#x} {locate(addr)}")
            if int(data.get("PortSampled", "0"), 0):
                port = int(data["PortAddress"], 0)
                print(f"MIC snapshot status={data['PortStatus']} address={port:#x} {locate(port)}")
        elif task == "CedarVeEncAvcFault":
            print(f"AVC ME={data['MePara']} MV info writeback disabled={data['MvInfoDisabled']}")
        elif task == "CedarVeEncDmaFault":
            reg = int(data["Register"], 0)
            shift = int(data["AddressShift"], 0)
            require(shift in (0, 8), "invalid register units")
            want = int(data["Expected"], 0) << shift
            got = int(data["Actual"], 0) << shift
            state = "match" if want == got else "MISMATCH"
            if not int(data["Programmed"], 0):
                state = "unused"
            print(f"register={reg:#x} {state} expected={want:#x} read={got:#x} {locate(got)}")
        elif task == "CedarVeEncPicture" and int(data["Status"], 0) not in (0, 0xC00000A3):
            print(f"submit={data['Status']} irq={data['Irq']} bits={data['LenBits']} us={data['ElapsedUs']}")


def check(records, sessions, frames, fallback=False, texture=False, jpeg_quality=None, jpeg_only=False,
          source_iova=False):
    hardware = frames is not None
    require(hardware or not (texture or fallback), "expected --hardware-frames")
    require(not source_iova or texture, "expected --texture with --source-iova")
    require(jpeg_quality is None or (texture and 1 <= jpeg_quality <= 100),
            "use --texture with --jpeg-quality 1..100")
    base_slots = set(range(8)) - ({0, 6} if texture else set())
    if jpeg_only:
        require(hardware, "JPEG-only sessions require --hardware-frames")
        base_slots &= {0, 5, 6, 7}
    payload_bytes = 0
    slots = {}
    first_layout = None
    same = 0
    picture_count = 0
    complete = 0
    initial = "contiguous" if fallback else "allocate"
    stage = initial
    width = height = 0
    max_pages = 0
    for task, data in records:
        def val(key):
            return int(data[key], 0)

        if fallback and task == "CedarVeAllocFailed":
            require(stage == "contiguous" and val("Status") == 0xC000009A and
                    val("Slot") in (base_slots if jpeg_only else base_slots | {15}) and val("AllocationBytes") > 0,
                    f"unexpected allocation failure at {stage}: {data}")
            stage = "retry"
            continue
        if task == "CedarVeEncFallback":
            require(stage == "retry" and val("Texture") == texture and val("Status") == 0xC000009A,
                    "unexpected scatter fallback")
            width, height = val("Width"), val("Height")
            stage = "allocate"
            continue
        if task in ("CedarVeAllocFailed", "CedarVeGuardFailure", "CedarVeMapFailed", "SunxiIommuFault",
                    "SunxiIommuInstance0StoppedTranslating",
                    "CedarVeEncAvcFault", "CedarVeEncDmaFault", "CedarVeEncRollback"):
            raise ValueError(f"{task} {data}")
        if task == "CedarVeEncScatter":
            slot, start, pages = val("Slot"), val("Iova"), val("Pages")
            require(stage in ("allocate", "mapped", "active"), "allocation after completion")
            require(slot not in slots and 0 <= slot <= 16, "duplicate or invalid slot")
            require(not texture or slot not in (0, 6), "direct texture allocated a source buffer")
            require(not jpeg_only or slot in base_slots, "unexpected JPEG scratch buffer")
            if slot == 16:
                require(stage == "active" and pages >= 2 + (((width + 63) // 64) * 32 *
                        ((height + 15) // 16) + 4095) // 4096, "invalid AVC statistics buffer")
            end = start + pages * 4096
            require(start >= 0x100000 and start % 4096 == 0 and pages > 0 and end <= 0x40000000,
                    f"bad IOVA range for slot {slot}")
            for lo, hi in slots.values():
                require(end + 4096 <= lo or start >= hi + 4096, f"missing IOVA guard near slot {slot}")
            slots[slot] = start, end
            max_pages = max(max_pages, sum((hi - lo) // 4096 for lo, hi in slots.values()))
        elif task == "CedarVeMapBuffers":
            require(stage == "allocate" and val("Count") == 2 and val("Texture") == texture, "wrong mapping type")
            if fallback:
                require((width, height) == (val("Width"), val("Height")), "fallback dimensions changed")
            width, height = val("Width"), val("Height")
            require(16 <= width <= 3840 and 16 <= height <= 2160 and (width | height) % 2 == 0,
                    "invalid dimensions")
            required = base_slots.copy()
            require(int(data.get("JpegOnly", "0"), 0) == jpeg_only, "wrong JPEG pool type")
            if not jpeg_only and (width > 1920 or height > 1088):
                required.add(15)
            require(required == slots.keys(), "incomplete or unexpected set of initial buffers")
            source_bytes = ((width + 15) & ~15) * ((height + 15) & ~15) * 3 // 2
            stream_bytes = val("StreamBytes")
            payloads = [(5, stream_bytes), (7, stream_bytes)]
            # The first source belongs to the reusable HD pool. The
            # alternate source is sized for this session's padded NV12.
            if texture:
                require(val("SourceBytes") == 0, "unexpected input mapping")
            else:
                require(val("SourceBytes") >= source_bytes, "undersized NV12 source")
                payloads.extend([(0, val("SourceBytes")), (6, source_bytes)])
            for slot, size in payloads:
                lo, hi = slots[slot]
                require(size > 0 and size + 8192 <= hi - lo, f"invalid payload for slot {slot}")
            if not hardware:
                require((width, height) == (3840, 2160), "expected UHD mapping test")
            layout = tuple(sorted(slots.items()))
            if first_layout is None:
                first_layout = layout
            same += int(first_layout == layout)
            stage = "mapped"
        elif task == "SunxiIommuTranslation" and val("Master") < 6:
            require(hardware and val("Master") == 3 and val("Status") == 0, "unexpected instance-0 change")
            enabled = val("Translate")
            require(enabled in (0, 1), "invalid translation state")
            require(val("Instance0Enabled") == enabled and (val("TranslatedMasters") & 63) == 8 * enabled,
                    "unexpected instance-0 translation mask")
            if enabled == 1:
                require(stage == "mapped", "unexpected translation enable")
                stage = "enabled"
            else:
                require(stage == "active" and picture_count == frames, "incomplete hardware session")
                complete += 1
                slots.clear()
                stage = initial
                picture_count = 0
        elif task == "CedarVeEncTranslate":
            require(hardware and stage == "enabled" and val("Status") == 0, "translation unavailable")
            stage = "active"
        elif task == "CedarVeGpuInput":
            require(texture and stage == "active" and val("OutputOnly") == 1 and val("Status") == 0,
                    "unexpected or failed GPU submission")
            if source_iova:
                require(int(data.get("SourceIova", "0"), 0) == 1,
                        "GPU input lacks a confirmed shared IOVA")
            require((val("Width"), val("Height")) == (width, height) and
                    (val("TextureWidth"), val("TextureHeight")) == ((width + 15) & ~15, (height + 15) & ~15),
                    "wrong GPU picture or texture dimensions")
            require(val("TextureWidth") <= val("Pitch") <= 8192 and val("Pitch") % 16 == 0,
                    "bad GPU texture pitch")
            require(0 < val("Bytes") <= stream_bytes, "bad GPU output length")
            if jpeg_quality is not None:
                require(val("JpegQuality") == jpeg_quality and val("Bytes") > 625, "wrong JPEG output")
            if jpeg_only:
                require(1 <= val("JpegQuality") <= 100, "missing texture quality")
            picture_count += 1
            payload_bytes += val("Bytes")
        elif task == "CedarVeEncPicture":
            require(not texture, "CPU submission in direct texture session")
            if jpeg_only:
                require(val("Jpeg") == 1 and val("LenBits") > 623 * 8, "not a JPEG submission")
            require(val("Mapped") == 1 and (val("Width"), val("Height")) == (width, height), "wrong picture")
            picture_count += 1
            if hardware:
                require(stage == "active" and val("Status") == 0 and val("Irq") & 7 == 1 and val("LenBits") > 0,
                        "missing translated completion")
            else:
                require(stage == "mapped" and val("Status") == 0xC00000A3 and val("Irq") == val("LenBits") == 0,
                        "map-only request was not blocked before DMA")
                if picture_count == 2:
                    complete += 1
                    slots.clear()
                    stage = "allocate"
                    picture_count = 0
    require(stage == initial and not slots and complete == sessions, "truncated or unexpected session count")
    result = f"sessions={complete} first_layout_matches={same} max_pages={max_pages} translated={hardware}"
    return result + (f" texture_bytes={payload_bytes}" if texture else "")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("trace")
    parser.add_argument("--diagnose", action="store_true", help="include fault and DMA readback details")
    parser.add_argument("--fallback", action="store_true", help="require a failed WDF allocation before each translated session")
    parser.add_argument("--texture", action="store_true", help="require output-only mapping and direct GPU submissions")
    parser.add_argument("--source-iova", action="store_true",
                        help="require VE 97+ to confirm a shared GPU IOVA on every direct submission")
    parser.add_argument("--jpeg-quality", type=int, help="check JPEG_STREAM quality on every direct GPU submission")
    parser.add_argument("--jpeg-only", action="store_true", help="require the ABI 16 JPEG pool without video scratch buffers")
    parser.add_argument("--sessions", type=int, default=1)
    parser.add_argument("--hardware-frames", type=int, help="require this many encoded frames per session")
    args = parser.parse_args()
    if args.fallback and args.hardware_frames is None:
        parser.error("--fallback requires --hardware-frames")
    if args.sessions < 1 or (args.hardware_frames is not None and args.hardware_frames < 1):
        parser.error("counts must be positive")
    try:
        if args.diagnose:
            diagnose(events(args.trace))
        print(check(events(args.trace), args.sessions, args.hardware_frames, args.fallback,
                    args.texture, args.jpeg_quality, args.jpeg_only, args.source_iova))
    except (ET.ParseError, ValueError, KeyError, OSError) as exc:
        sys.exit(f"FAIL {exc}")
