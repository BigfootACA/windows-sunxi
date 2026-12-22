# SPDX-License-Identifier: GPL-2.0-or-later
"""Join g1-d3d-jobtime, Sunxi, DxgKrnl and WPR IRQ events decoded by tracerpt."""
import argparse
from collections import defaultdict, Counter
import csv
from dataclasses import dataclass
from datetime import date
from pathlib import Path
import struct
import sys
import xml.etree.ElementTree as ET


@dataclass
class Event:
    time: float  # microseconds since BootTime
    cpu: int
    thread: tuple
    name: str
    opcode: int
    data: dict


def wall_ticks(value):
    # Some tracerpt builds render +07:59 for UTC+8. Only use wall-clock
    # differences from the same session's header, never its zone offset.
    day = date.fromisoformat(value[:10]).toordinal()
    h, m, s = map(int, value[11:19].split(":"))
    return (((day * 24 + h) * 60 + m) * 60 + s) * 10_000_000 + int(value[20:27])


def read(path):
    header = None
    events = []
    with path.open("rb") as f:
        stream = ET.iterparse(f, events=("start", "end"))
        _, root = next(stream)
        for phase, node in stream:
            if phase != "end" or not node.tag.endswith("}Event"):
                continue
            system = node.find("{*}System")
            provider = system.find("{*}Provider").get("Name", "")
            stamp = wall_ticks(system.find("{*}TimeCreated").get("SystemTime"))
            run = system.find("{*}Execution")
            data = {d.get("Name"): (d.text or "").strip() for d in node.findall(".//{*}Data")}
            name = node.findtext("{*}RenderingInfo/{*}Task", "")
            op = int(system.findtext("{*}Opcode"))
            root.clear()
            if header is None:
                if "StartTime" not in data or int(data["ReservedFlags"], 0) & 3 != 1:
                    raise ValueError(f"{path}: expected a QPC trace header")
                if int(data["EventsLost"]) or int(data["BuffersLost"]):
                    raise ValueError(f"{path}: ETW lost events or buffers")
                header = data
                boot = int(header["BootTime"])
                origin = int(header["StartTime"]) - boot - stamp
                continue
            if op == 36 and node.findtext("{*}ExtendedTracingInfo/{*}EventGuid", "").lower() == (
                    "{3d6fa8d1-fe05-11d0-9dda-00c04fd7ba7c}"):
                name = "CSwitch"
                # Older tracerpt releases emit the Windows 26300 v5 payload
                # as hex. The first two IDs and wait fields use the v2 layout.
                raw = node.findtext("{*}BinaryEventData")
                if raw:
                    if system.findtext("{*}Version") != "5" or len(raw) != 56:
                        raise ValueError("unknown CSwitch layout")
                    new, old, why, state = struct.unpack_from("<II4xBxB", bytes.fromhex(raw))
                else:
                    fields = {k.lower(): v for k, v in data.items() if k}
                    new, old, why, state = (int(fields[k], 0) for k in
                                            ("newthreadid", "oldthreadid", "oldthreadwaitreason", "oldthreadstate"))
                data = dict(old=old, new=new, why=why, state=state)
            elif "InitialTime" in data and op in (67, 68) and "Routine" in data:
                name = "ISR" if op == 67 else "DPC"
                data["begin"] = (int(data["InitialTime"]) - boot) / 10
            elif provider not in ("WindowsSunxi.JobTime", "Microsoft-Windows-DxgKrnl",
                                  "WindowsSunxi.Driver"):
                continue
            thread = (int(run.get("ProcessID")), int(run.get("ThreadID")))
            events.append(Event((stamp + origin) / 10, int(run.get("ProcessorID")),
                                thread, name, op, data))
    if not events or not header:
        raise ValueError(f"{path}: empty capture")
    return header, sorted(events, key=lambda e: e.time)


def align(events, freq):
    marks = [e for e in events if e.name in ("JobClock", "JobClockEnd")]
    if len(marks) != 32:
        raise ValueError("missing clock samples")
    low, high = [], []
    for first, last in zip(marks[::2], marks[1::2]):
        if int(first.data["Hz"]) != freq:
            raise ValueError("QPC frequency mismatch")
        low.append(first.time - int(last.data["After"]) * 1e6 / freq)
        high.append(first.time - int(first.data["Before"]) * 1e6 / freq)
    lo, hi = max(low) - 0.1, min(high) + 0.1
    if lo > hi:
        raise ValueError("inconsistent QPC anchors")
    return (lo + hi) / 2, (hi - lo) / 2


def profilers(events):
    stack = defaultdict(list)
    spans = defaultdict(list)
    for e in events:
        if e.name != "Profiler":
            continue
        func = int(e.data["Function"])
        if func not in (2016, 5022, 2013):
            continue
        if e.opcode == 1:
            stack[func].append(e.time)
        elif e.opcode == 2:
            if not stack[func]:
                raise ValueError(f"unpaired profiler stop {func}")
            spans[func].append((stack[func].pop(), e.time))
    if any(stack.values()):
        raise ValueError("unpaired profiler start")
    return spans


def one(items, label):
    items = list(items)
    if len(items) != 1:
        raise ValueError(f"expected one {label}, got {len(items)}")
    return items[0]


def packet_key(event):
    return tuple(event.data[k] for k in ("hContext", "SubmitSequence", "pQueuePacket"))


def switches(events, tid):
    away = None
    for e in events:
        if e.name != "CSwitch":
            continue
        if e.data["new"] == tid and away:
            yield away.time, e.time, away.data["why"], away.data["state"]
            away = None
        if e.data["old"] == tid:
            away = e


def interrupt(irq, stop, kick):
    # A busy GPU can send multiple IRQs. Keep only a DPC which contains
    # this packet's stop, then find the previous handled ISR on that CPU.
    dpcs = [e for e in irq if e.name == "DPC" and e.cpu == stop.cpu and
            e.data["begin"] <= stop.time <= e.time]
    if len(dpcs) != 1:
        return {}
    dpc = dpcs[0]
    start = dpc.data["begin"]
    row = dict(dpc_us=dpc.time - start, dpc_to_stop_us=stop.time - start)
    prev = [e for e in irq if e.cpu == stop.cpu and kick < e.data["begin"] <= e.time <= start]
    if not prev:
        return row
    isr = prev[-1]
    if isr.name != "ISR" or isr.data["ReturnValue"] != "1":
        return row
    row.update(vector=int(isr.data["Vector"]), kick_to_isr_us=isr.data["begin"] - kick,
               isr_us=isr.time - isr.data["begin"], isr_to_dpc_us=start - isr.time)
    return row


def analyze(job, interrupts):
    header, events = read(job)
    kernel, irq = read(interrupts)
    if any(header[k] != kernel[k] for k in ("BootTime", "PerfFreq", "ProviderVersion")):
        raise ValueError("mismatched trace headers")
    if not any(e.name == "ISR" for e in irq):
        raise ValueError("no ISR events")
    thread = one({e.thread for e in events if e.name == "JobFrame"}, "benchmark thread")
    local = [e for e in events if e.thread == thread]
    freq = int(header["PerfFreq"])
    offset, error = align(local, freq)
    frames = [e.data for e in local if e.name == "JobFrame"]
    kicks = [e for e in local if e.name == "GpuSubmit" and e.data.get("Step") == "CombinedKick"]
    packets = [e for e in local if e.name == "QueuePacket" and e.opcode == 1
               and e.data.get("DmaBufferSize") == "16"]
    if len(kicks) != len(frames) + 3 or len(packets) != len(kicks):
        raise ValueError("expected one combined kick and tracking packet per frame plus three warm-ups")
    one({e.data["CtxHandle"] for e in kicks}, "GPU context")
    one({e.data["hContext"] for e in packets}, "queue context")
    if any(int(b.data["SignalFence"]) <= int(a.data["SignalFence"]) for a, b in zip(kicks, kicks[1:])):
        raise ValueError("non-increasing signal fence")
    print(f"{job.stem} {frames[0]['Mode']} PID {thread[0]}, QPC uncertainty ±{error:.2f} us",
          file=sys.stderr)
    stops = defaultdict(list)
    for e in events:
        if e.name == "QueuePacket" and e.opcode == 2:
            stops[packet_key(e)].append(e)
    spans = profilers(local)
    offcpu = list(switches(irq, thread[1]))
    irq = [e for e in irq if e.name in ("ISR", "DPC")]
    timed = [e for e in local if e.name == "GpuMmuWait"]
    flushes = [e for e in local if e.data.get("Step") == "MmuFlush"]
    for i, (f, k, packet) in enumerate(zip(frames, kicks[3:], packets[3:])):
        start, draw, end, flush, done = (int(f[key]) * 1e6 / freq + offset
                                        for key in ("Start", "Draw", "EndQuery", "Flush", "Done"))
        if int(f["Frame"]) != i or not start <= draw <= end <= flush <= done:
            raise ValueError(f"frame {i}: invalid QPC samples")
        if int(k.data["Status"], 0) or not start - error <= k.time < packet.time <= done + error:
            raise ValueError(f"frame {i}: submission outside frame or failed")
        stop = one(stops[packet_key(packet)], f"queue stop for frame {i}")
        if stop.time < packet.time or any(stop.data[x] != "false" for x in ("bPreempted", "bTimeouted")):
            raise ValueError(f"frame {i}: invalid queue completion")
        row = dict(frame=i, mode=f["Mode"], fence=int(k.data["SignalFence"]),
                   frame_us=done - start, draw_us=draw - start, end_us=end - draw,
                   flush_us=flush - end, poll_us=done - flush, retries=int(f["Retries"]),
                   start_to_kick_us=k.time - start, lock_us=int(k.data["LockUs"]),
                   kick_us=int(k.data["KickUs"]), kick_to_return_us=done - k.time,
                   kick_to_queue_us=packet.time - k.time, kick_to_stop_us=stop.time - k.time,
                   stop_to_return_us=done - stop.time)
        mmu = [e for e in flushes if start <= e.time <= k.time]
        row["mmu"] = len(mmu)
        if mmu:
            row["mmu_to_kick_us"] = k.time - mmu[-1].time
        if timed:
            waits = [e for e in timed if start <= e.time <= k.time]
            if any(e.data["Slot"] not in {m.data["Slot"] for m in mmu} for e in waits):
                raise ValueError(f"frame {i}: unexpected MMU wait slot")
            for key in ("ExtraSpins", "TimerWaits", "Fallbacks"):
                row[key] = sum(int(e.data[key]) for e in waits)
            row["ring_full"] = sum(e.data["RingFull"] == "true" for e in waits)
        if offcpu:
            delays = [(a, b) for a, b, why, state in offcpu
                      if start <= a < b <= k.time and why == 4 and state == 5]
            row["delay_us"] = sum(b - a for a, b in delays)
            if mmu and delays:
                row["resume_to_mmu_us"] = mmu[-1].time - delays[-1][1]
        updating = int(f.get("UpdateStart", 0)) != 0
        if updating:
            u, mapped, v = (int(f[key]) * 1e6 / freq + offset
                            for key in ("UpdateStart", "Mapped", "UpdateEnd"))
            if not flush <= u <= v <= done:
                raise ValueError(f"frame {i}: invalid update interval")
            stalled = [(a, b) for a, b, why, state in offcpu if u <= a < b <= v and state == 5]
            row.update(idle=i % 2, update_us=v - u, sleeps=len(stalled),
                       asleep_us=sum(b - a for a, b in stalled), poll_us=(u - flush) + (done - v))
            if int(f["Mapped"]):
                row["map_us"] = mapped - u
            if spans:
                calls = [(a, b) for a, b in spans[2016] if u - error <= a <= b <= v + error]
                row.update(update_calls=len(calls), update_calls_us=sum(b - a for a, b in calls),
                           longest_call_us=max((b - a for a, b in calls), default=0),
                           blocking_calls=sum(any(a <= x <= y <= b for x, y in stalled)
                                              for a, b in calls))
        if spans:
            outer, leave = one(((a, b) for a, b in spans[2016] if a <= k.time <= b), "outer call")
            inner, ret = one(((a, b) for a, b in spans[5022] if a <= k.time <= b), "inner call")
            render, submitted = one(((a, b) for a, b in spans[2013] if a <= packet.time <= b), "render")
            if not outer <= inner <= ret <= leave <= render:
                raise ValueError(f"frame {i}: profiler events out of order")
            if mmu:
                row["inner_to_mmu_us"] = mmu[-1].time - inner
            if offcpu and delays:
                row["inner_to_delay_us"] = delays[0][0] - inner
            polls = [(a, b) for a, b in spans[2016] if flush - error <= a <= b <= done + error
                     and (not updating or b < u or a > v)]
            row.update(draw_to_escape_us=outer - draw, outer_us=leave - outer, inner_us=ret - inner,
                       inner_to_kick_us=k.time - inner, overhead_us=leave - outer - (ret - inner),
                       render_us=submitted - render, poll_calls=len(polls),
                       poll_calls_us=sum(b - a for a, b in polls))
        row.update(interrupt(irq, stop, k.time))
        if "kick_to_isr_us" in row:
            row["isr_to_return_us"] = done - k.time - row["kick_to_isr_us"]
        yield row


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("jobs", type=Path)
    parser.add_argument("interrupts", type=Path)
    args = parser.parse_args()
    rows = list(analyze(args.jobs, args.interrupts))
    keys = list(dict.fromkeys(k for r in rows for k in r))
    writer = csv.DictWriter(sys.stdout, fieldnames=keys)
    writer.writeheader()
    for row in rows:
        writer.writerow({k: round(v, 3) if isinstance(v, float) else v for k, v in row.items()})
    print("IRQ vectors", Counter(r.get("vector") for r in rows), file=sys.stderr)
    print(f"{'metric':24} {'n':>4} {'p50':>8} {'p90':>8} {'max':>9}", file=sys.stderr)
    for k in keys:
        if k.endswith("_us") or k in ("retries", "poll_calls"):
            values = sorted(r[k] for r in rows if k in r)
            n = len(values)
            print(f"{k:24} {n:4} {values[n//2]:8.1f} {values[9*n//10]:8.1f} {values[-1]:9.1f}",
                  file=sys.stderr)


if __name__ == "__main__":
    main()
