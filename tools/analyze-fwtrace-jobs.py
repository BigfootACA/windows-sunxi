#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Put the firmware trace written by "g1-jobbench trace-null|trace-cdm" on the
host clock and show where each job's time goes.

    analyze-fwtrace-jobs.py pvr_rogue_fwif_sf.h fwtrace.txt [-v]

The firmware timestamps are taken to be CR_TIMER values (the escape reads
CR_TIMER between two QPC samples at the start and at the end). The script
checks that the trace timestamps fall between the two readings and derives
the CR_TIMER rate from them. Each event is printed as microseconds after the
job's submit call started (t0); the host's submit return (t1) and signalled
fence (t2) are on the same scale. Without -v only the summary is printed: for
each event (by format string and its occurrence within the job), the median
offset over all jobs.
"""

import importlib.util
import os
import re
import statistics
import sys

here = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location(
    "dec", os.path.join(here, "pvr-fwtrace-decode.py")
)
dec = importlib.util.module_from_spec(spec)
spec.loader.exec_module(dec)


def parse(path):
    syncs, jobs, tb, pointer, size = [], [], {}, None, None
    for line in open(path, encoding="utf-8", errors="replace"):
        p = line.split()
        if not p:
            continue
        if p[0] == "logtype":
            size = int(p[3])
        elif p[0] == "sync":
            qb, qa, timer, qpf = map(int, p[1:5])
            syncs.append(((qb + qa) / 2.0, timer, qpf, qa - qb))
        elif p[0] == "job":
            jobs.append((int(p[2]), int(p[3]), int(p[4]), int(p[5])))
        elif p[0] == "pointer":
            pointer = int(p[1])
        elif p[0] == "tb":
            base = int(p[1])
            for i, w in enumerate(p[2:]):
                tb[base + i] = int(w, 16)
    words = [tb.get(i, 0) for i in range(size)]
    # oldest first: the firmware writes at pointer next
    words = words[pointer:] + words[:pointer]
    return syncs, jobs, words


def events(words, table):
    out = []
    i = 0
    while i < len(words):
        w = words[i]
        if (w & 0xFFF00000) != 0x70000000:
            i += 1
            continue
        num, grp, nparams = w & 0xFFF, (w >> 12) & 0xF, (w >> 16) & 0xF
        if i + 3 + nparams > len(words):
            break
        ts = ((words[i + 1] << 32) | words[i + 2]) & 0x0000FFFFFFFFFFFF
        args = words[i + 3 : i + 3 + nparams]
        entry = table.get((num, grp))
        fmt = entry[2] if entry else "id %d group %s" % (num, dec.GROUPS[grp])
        text = dec.c_format(fmt, args) if entry else "%s params %s" % (fmt, args)
        out.append((ts, dec.GROUPS[grp], fmt, text))
        i += 3 + nparams
    return out


def main():
    table = dec.load_table(sys.argv[1])
    syncs, jobs, words = parse(sys.argv[2])
    verbose = "-v" in sys.argv[3:]
    ev = events(words, table)
    (q0, c0, qpf, w0), (q1, c1, _, w1) = syncs[0], syncs[-1]
    rate = (c1 - c0) / ((q1 - q0) / qpf) / 1e6  # timer ticks per microsecond
    print(
        "CR_TIMER %.4f ticks/us over %.1f ms (QPC bracket %d/%d ticks); %d trace events"
        % (rate, (q1 - q0) * 1e3 / qpf, w0, w1, len(ev))
    )
    inside = [e for e in ev if c0 <= e[0] <= c1]
    print("events inside the two timer readings: %d of %d" % (len(inside), len(ev)))
    if not inside:
        ts = [e[0] for e in ev]
        if ts:
            print(
                "trace timestamps %d..%d, timer %d..%d: not CR_TIMER, no host alignment"
                % (min(ts), max(ts), c0, c1)
            )
        for e in ev[-60:]:
            print("[%14d] %-7s %s" % (e[0], e[1], e[3]))
        return

    def host_us(ts):  # firmware timestamp -> microseconds on the QPC scale
        return ((ts - c0) / rate) + (q0 * 1e6 / qpf)

    if not jobs:
        # trace-on / trace-dump around another program: the event list with gaps
        prev = None
        for ts, grp, fmt, text in inside[-int(os.environ.get("FWTRACE_LAST", "400")) :]:
            h = host_us(ts)
            print(
                "%12.1f %+8.1f  %-6s %s"
                % (h, 0.0 if prev is None else h - prev, grp, text)
            )
            prev = h
        return

    per_key = {}
    spans = {"t1": [], "t2": []}
    for idx, (fence, t0, t1, t2) in enumerate(jobs):
        h0 = t0 * 1e6 / qpf
        spans["t1"].append((t1 - t0) * 1e6 / qpf)
        spans["t2"].append((t2 - t0) * 1e6 / qpf)
        nxt = jobs[idx + 1][1] * 1e6 / qpf if idx + 1 < len(jobs) else h0 + 1e6
        seen = {}
        if verbose:
            print(
                "job %d fence %d: t1 %+.1f us, t2 %+.1f us"
                % (idx, fence, (t1 - t0) * 1e6 / qpf, (t2 - t0) * 1e6 / qpf)
            )
        for ts, grp, fmt, text in inside:
            h = host_us(ts)
            if h < h0 - 20.0 or h >= nxt - 20.0:
                continue
            k = seen.get(fmt, 0)
            seen[fmt] = k + 1
            per_key.setdefault((fmt, k), []).append(h - h0)
            if verbose:
                print("   %+9.1f  %-6s %s" % (h - h0, grp, text))
    print(
        "host: submit returned at median %.1f us, fence seen signalled at median %.1f us (%d jobs)"
        % (statistics.median(spans["t1"]), statistics.median(spans["t2"]), len(jobs))
    )
    rows = [(statistics.median(v), len(v), fmt, k) for (fmt, k), v in per_key.items()]
    for med, cnt, fmt, k in sorted(rows):
        print(
            "  %+9.1f us  n=%3d  %s%s"
            % (med, cnt, fmt.replace("\n", " ")[:110], "  (#%d)" % (k + 1) if k else "")
        )


if __name__ == "__main__":
    main()
