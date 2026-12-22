#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Compare NSI target traffic with the checked payload from g2d-ioctl-test."""
import argparse
from collections import Counter
import statistics
import xml.etree.ElementTree as ET
from datetime import datetime


def events(path, feedback=False):
    tasks = {"NsiBegin", "NsiEnd", "DmcNsi", "DmcTransition"}
    if feedback:
        tasks.add("DmcDecision")
    for _, element in ET.iterparse(path):
        if element.tag.rsplit("}", 1)[-1] != "Event":
            continue
        task = element.findtext("{*}RenderingInfo/{*}Task")
        if task in {"DmcNsiBusy", "DmcNsiLost", "VregFault"}:
            raise ValueError(task)
        if task in tasks:
            ts = element.find("{*}System/{*}TimeCreated").attrib["SystemTime"]
            fields = {v.attrib["Name"]: int(v.text.strip(), 0)
                      for v in element.findall("{*}EventData/{*}Data")}
            if task == "DmcTransition" and not fields["Verified"]:
                raise ValueError("unverified DRAM transition")
            if task != "DmcTransition" or feedback:
                yield datetime.fromisoformat(ts.replace("Z", "+00:00")).timestamp(), task, fields
        element.clear()


def analyze_feedback(records):
    """Require hardware acknowledgement before attributing an upshift."""
    pending = None
    polls, ids = Counter(), Counter()
    decisions = independent = samples = 0
    observed_idle = []
    previous = None
    enhanced = False
    for timestamp, task, data in records:
        if task == "DmcNsi":
            if data["Mode"] != 2 or data["Ms"] <= 0 or data["Unit"] <= 0:
                raise ValueError("expected feedback mode")
            if data["Bytes"] != data["Unit"] * sum(data[k] for k in ("R0", "W0", "R1", "W1")):
                raise ValueError("inconsistent counter totals")
            samples += 1
            ms = data["Ms"]
            interval = data.get("NextPollMs", ms)
            if interval not in (ms, 2*ms, 4*ms) or interval > max(100, ms):
                raise ValueError("unexpected polling interval")
            if interval > ms and (data["ActiveId"], data["ClientId"], data["BandwidthId"]) != (3, 3, 3):
                raise ValueError("backoff while busy")
            if previous and previous[1] > ms and interval == previous[1]:
                observed_idle.append((timestamp - previous[0]) * 1000)
            previous = timestamp, interval
            enhanced |= "NextPollMs" in data
            polls[interval] += 1
        elif task == "DmcDecision":
            if pending:
                raise ValueError("decision without acknowledgement")
            active, client, bandwidth, target = (data[k] for k in
                ("ActiveId", "ClientId", "BandwidthId", "NextId"))
            if not all(0 <= n < 4 for n in (active, client, bandwidth, target)):
                raise ValueError("invalid trained state ID")
            if target == active or target != min(client, bandwidth, active + 1):
                raise ValueError("inconsistent target or skipped downshift")
            if data["BandwidthLimited"] != (bandwidth < client):
                raise ValueError("inconsistent bandwidth flag")
            pending = target, bandwidth < active <= client
        elif task == "DmcTransition":
            ids[data["Id"]] += 1
            if pending:
                target, is_independent = pending
                if target != data["Id"] or data["Verified"] != 1:
                    raise ValueError("unexpected hardware acknowledgement")
                independent += is_independent
                decisions += 1
                pending = None
            elif enhanced:
                raise ValueError("transition without decision")
            previous = None
    if pending or not samples:
        raise ValueError("incomplete feedback trace")
    print(f"samples={samples} poll_ms={dict(polls)} verified={dict(ids)} "
          f"decisions={decisions} independent_upshifts={independent}")
    if observed_idle:
        print(f"steady_idle_median_ms={statistics.median(observed_idle):.2f}")
    return independent


def analyze(records):
    phases = {}
    samples = []
    unit = period = None
    for timestamp, task, data in records:
        if task == "DmcNsi":
            if data["Mode"] != 1 or min(data["Ms"], data["Unit"]) <= 0:
                raise ValueError("need positive integration period, unit and measurement mode")
            if unit is not None and (unit, period) != (data["Unit"], data["Ms"]):
                raise ValueError("NSI configuration changed")
            unit, period = data["Unit"], data["Ms"]
            ports = [data[name] for name in ("R0", "W0", "R1", "W1")]
            if sum(ports) * unit != data["Bytes"]:
                raise ValueError("inconsistent counter totals")
            samples.append((timestamp, ports, data["ActiveId"]))
        else:
            phase = phases.setdefault(data["Phase"], {})
            if task in phase:
                raise ValueError("duplicate phase marker")
            phase[task] = timestamp, data
    if not samples or sorted(phases) != list(range(5)):
        raise ValueError("missing counters or markers")
    samples.sort()
    means = []
    rates = []
    previous_end = float("-inf")
    active = None
    for index in range(5):
        if set(phases[index]) != {"NsiBegin", "NsiEnd"}:
            raise ValueError(f"phase {index} has incomplete markers")
        start, _ = phases[index]["NsiBegin"]
        end, result = phases[index]["NsiEnd"]
        duration = result["ElapsedUs"] / 1e6
        if start < previous_end or duration <= 0 or abs(end-start-duration) > 0.05:
            raise ValueError("inconsistent phase timing")
        previous_end = end
        # Ignore samples touching a workload boundary. A counter value is
        # one hardware period, even if Windows scheduled the worker late.
        window = period / 1000
        points = [(t, row, state) for t, row, state in samples if start+2*window <= t <= end-window]
        if len(points) < 10:
            raise ValueError(f"phase {index} has only {len(points)} samples")
        if active is None:
            active = points[0][2]
        if any(state != active for _, _, state in points):
            raise ValueError(f"DRAM state changed in or before phase {index}, repeat at steady load")
        times = [start+window] + [t for t, _, _ in points] + [end]
        gaps = [b-a for a, b in zip(times, times[1:])]
        if max(gaps) > 5*window:
            raise ValueError("excessive sample gap")
        port_rates = [statistics.mean(c) * unit / window for c in zip(*(r for _, r, _ in points))]
        means.append((sum(port_rates[::2]), sum(port_rates[1::2])))
        rates.append(result["Copies"] * result["CopyBytes"] / duration)
        if bool(index % 2) != bool(rates[-1]):
            raise ValueError("unexpected copy count")
        print(f"phase={index} dram_id={active} samples={len(points)} gap_ms={statistics.median(gaps)*1000:.2f} "
              f"expected_each_MiB_s={rates[-1]/2**20:.2f} "
              f"R0 W0 R1 W1 MiB/s=" + " ".join(f"{x/2**20:.2f}" for x in port_rates))
    ratios = []
    for index in (1, 3):
        pair = []
        for direction in range(2):
            background = (means[index-1][direction]+means[index+1][direction])/2
            pair.append((means[index][direction]-background) / rates[index])
        drift = max(abs(a-b) for a, b in zip(means[index-1], means[index+1])) / rates[index]
        print(f"phase={index} net_read/expected={pair[0]:.3f} net_write/expected={pair[1]:.3f} "
              f"baseline_drift/expected={drift:.3f}")
        if drift >= 1:
            raise ValueError("baseline changed by at least the entire expected copy rate")
        ratios.extend(pair)
    return ratios


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("xml")
    parser.add_argument("--feedback", action="store_true", help="audit mode 2 transitions and sampling")
    parser.add_argument("--require-rise", action="store_true", help="require an NSI-only upshift")
    args = parser.parse_args()
    try:
        if args.feedback or args.require_rise:
            rises = analyze_feedback(events(args.xml, feedback=True))
            if args.require_rise and not rises:
                raise ValueError("no independently verified bandwidth upshift")
            raise SystemExit(0)
        ratios = analyze(events(args.xml))
    except (KeyError, ValueError, ET.ParseError) as exc:
        parser.error(f"unusable trace ({exc})")
    if min(ratios) <= 0:
        parser.error("no positive read/write traffic above baseline")
    print("Inspect both ratios and background variation before enabling feedback.")
