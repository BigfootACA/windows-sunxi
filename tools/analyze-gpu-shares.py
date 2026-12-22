# SPDX-License-Identifier: GPL-2.0-or-later
"""Correlate one share probe per tracerpt XML file by allocation or device lifetime."""
import argparse
from collections import Counter
import csv
from dataclasses import dataclass, field
from pathlib import Path
import re
import sys
import xml.etree.ElementTree as ET

PROVIDER = "683e834b-e81c-4186-9817-3345f4de2081"
STD = re.compile(r"StdAlloc type=4 .*token=(0x[0-9a-f]+)", re.I)
RELEASE = re.compile(r"deallocate token (0x[0-9a-f]+) .*hr (0x[0-9a-f]+)", re.I)


@dataclass
class Allocation:
    token: int
    handle: int
    kind: str
    opens: list[int] = field(default_factory=list)
    pending: Counter = field(default_factory=Counter)
    devices: dict = field(default_factory=dict)
    deallocations: list[int] = field(default_factory=list)
    destroyed: str = ""
    removed: bool = False
    written: int = 0
    freed: int = 0


def events(path):
    checked = False
    with path.open("rb") as stream:
        source = ET.iterparse(stream, events=("start", "end"))
        _, root = next(source)
        for phase, node in source:
            if phase != "end" or node.tag.rsplit("}", 1)[-1] != "Event":
                continue
            system = node.find("./{*}System")
            provider = system.find("./{*}Provider").get("Guid", "").strip("{}").lower()
            fields = {item.get("Name", ""): (item.text or "").strip()
                      for item in node.findall(".//{*}Data")}
            if "EventsLost" in fields:
                if int(fields["EventsLost"]):
                    raise ValueError(f"{path}: ETW lost events")
                checked = True
            if provider == PROVIDER:
                name = node.findtext("./{*}RenderingInfo/{*}Task", "")
                pid = int(system.find("./{*}Execution").get("ProcessID"))
                yield name, pid, fields
            root.clear()
    if not checked:
        raise ValueError(f"{path}: missing ETW header")


def analyze(capture, probe_pid, followup=None, devices=False):
    by_token, by_handle, standards = {}, {}, set()
    # SxOpen and SxClose describe the calling context. A window allocation
    # can be opened on a device that predates the probe. Track only observed
    # device lifetimes and keep separate records when an address is reused.
    live_devices = {}
    device_number = 0
    for path in [capture] + ([followup] if followup else []):
        for event, pid, data in events(path):
            if devices and event in ("SxDeviceNew", "SxDeviceDestroy"):
                dev = int(data["Device"], 0)
                if event == "SxDeviceNew":
                    if dev in live_devices:
                        raise ValueError(f"{path}: ambiguous lifetime for device {dev:#x}")
                    device_number += 1
                    live_devices[dev] = Device(dev, device_number, int(data["Pid"], 0))
                else:
                    device = live_devices.pop(dev, None)
                    if device:
                        device.destroy_trace = path.stem
                        device.destroy_pid = int(data["Pid"], 0)
                continue
            msg = data.get("Message") or data.get("", "")
            if pid == probe_pid and (match := STD.search(msg)):
                standards.add(int(match[1], 16))
            token = int(data.get("Token", "0"), 0)
            handle = int(data.get("Allocation", "0"), 0)
            if event == "SxAllocNew":
                if handle in by_handle or token in by_token:
                    # A pointer may be reused after destruction. Never count an
                    # unrelated open or close against the previous allocation.
                    old = by_handle.get(handle)
                    if old and old.destroyed:
                        by_handle.pop(handle)
                    if handle in by_handle or (token in by_token and not by_token[token].destroyed):
                        raise ValueError(f"{path}: ambiguous allocation lifetime")
                if path == capture and pid == probe_pid:
                    if token in by_token:
                        raise ValueError(f"{path}: duplicate token {token:#x}")
                    row = Allocation(token, handle, "type4" if token in standards else "app")
                    by_token[token] = by_handle[handle] = row
                continue
            if event in ("SxOpen", "SxClose") and handle in by_handle:
                row = by_handle[handle]
                dev = int(data["Device"], 0)
                if devices:
                    if dev not in live_devices:
                        device_number += 1
                        live_devices[dev] = Device(dev, device_number)
                    device = live_devices[dev]
                    use = row.devices.setdefault(device.number, DeviceUse(device))
                    if event == "SxOpen":
                        use.opens.append(int(data["Pid"], 0))
                    else:
                        if len(use.closes) >= len(use.opens):
                            raise ValueError(f"{path}: close outside device lifetime {dev:#x}")
                        use.closes.append(int(data["Pid"], 0))
                        use.last_close_trace = path.stem
                if event == "SxOpen":
                    row.pending[dev] += 1
                    row.opens.append(int(data["Pid"], 0))
                else:
                    # System workers can close another process's handle.
                    if not row.pending[dev]:
                        raise ValueError(f"{path}: unexpected close for {handle:#x}")
                    row.pending[dev] -= 1
            if match := RELEASE.search(msg):
                released = int(match[1], 16)
                if released in by_token:
                    by_token[released].deallocations.append(int(match[2], 16))
            if token not in by_token:
                continue
            row = by_token[token]
            if event == "SxAllocDestroy":
                if handle != row.handle or row.destroyed:
                    raise ValueError(f"{path}: mismatched destroy for {token:#x}")
                row.destroyed = path.stem
            elif event == "SxShareRemove":
                row.removed = True
            elif event == "SxShareNew":
                row.written += int(data["Bytes"])
            elif event == "SxShareFree":
                row.freed += int(data["Bytes"])
    if not any(a.kind == "type4" for a in by_token.values()) or len(by_token) < 2:
        raise ValueError(f"{capture}: incomplete probe for PID {probe_pid}")
    for row in by_token.values():
        if devices:
            for use in row.devices.values():
                device = use.device
                yield (capture.stem, probe_pid, row.kind, hex(row.token), hex(row.handle),
                       hex(device.address), device.number, device.create_pid,
                       "+".join(map(str, use.opens)), "+".join(map(str, use.closes)),
                       len(use.opens) - len(use.closes), use.last_close_trace,
                       device.destroy_trace, device.destroy_pid, row.destroyed)
            continue
        yield (capture.stem, probe_pid, row.kind, hex(row.token), hex(row.handle),
               "+".join(map(str, row.opens)), sum(row.pending.values()),
               "+".join(map(hex, row.deallocations)), row.destroyed,
               int(row.removed), row.written, row.freed)


@dataclass
class Device:
    address: int
    number: int
    create_pid: int | None = None
    destroy_trace: str = ""
    destroy_pid: int | None = None


@dataclass
class DeviceUse:
    device: Device
    opens: list[int] = field(default_factory=list)
    closes: list[int] = field(default_factory=list)
    last_close_trace: str = ""


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("capture", type=Path)
    parser.add_argument("--pid", type=int, required=True, help="probe PID from the UMD CreateAlloc event")
    parser.add_argument("--followup", type=Path, help="later stop trace of the same adapter lifetime")
    parser.add_argument("--devices", action="store_true", help="group opens and closes by device lifetime")
    args = parser.parse_args()
    rows = list(analyze(args.capture, args.pid, args.followup, args.devices))
    writer = csv.writer(sys.stdout)
    if args.devices:
        writer.writerow("capture pid kind token handle device lifetime device_create_pid opener_pids closer_pids "
                        "unmatched_opens last_close_trace device_destroy_trace device_destroy_pid destroy_trace".split())
    else:
        writer.writerow("capture pid kind token handle opener_pids unmatched_opens dealloc_hr "
                        "destroy_trace share_removed published_bytes freed_bytes".split())
    writer.writerows(rows)


if __name__ == "__main__":
    main()
