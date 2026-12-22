# SPDX-License-Identifier: GPL-2.0-or-later
"""Summarize Measure-GpuRestart.ps1 captures using Python 3.10 or later."""
import argparse
import csv
import re
from pathlib import Path
from statistics import median


TAGS = ("SDoD", "SXHp", "SxGu", "SxWr", "SxSh", "Sxgf", "SxFl", "SxVe", "PvFw")


def pool(path):
    rows = {}
    for line in path.read_text(errors="replace").splitlines():
        # The four-character tag can contain leading and embedded spaces.
        fields = [line[1:5], *line[5:].split()]
        if len(fields) < 7 or fields[1] not in ("Nonp", "Paged"):
            continue
        key = (fields[0], fields[1])
        # Some distinct tags have the same printable representation.
        count, size = rows.get(key, (0, 0))
        rows[key] = (count + int(fields[4]), size + int(fields[5]))
    if ("SDoD", "Nonp") not in rows:
        raise ValueError(f"Missing adapter pool tag in {path}")
    return rows


def sample(directory, index, log, deltas, previous):
    tag = log.stem
    text = log.read_text().strip()
    if not text.endswith("PASS") or "adapter=PowerVR" not in text:
        raise ValueError(f"Incomplete or non-PowerVR run {log}")
    if index > 0 and not (directory / f"{tag}-pnp.txt").stat().st_size:
        raise ValueError(f"Missing PnP restart evidence for {tag}")
    values = dict(mode=text.splitlines()[0].split("=")[1], restart=max(0, index), run=tag)
    for stage in ("start", "window", "offscreen", "finish"):
        entry = next(x for x in text.splitlines() if x.startswith(stage+" "))
        for name, value in re.findall(r"(\w+)=([\d.]+)", entry):
            values[f"{stage}_{name}"] = float(value) if "." in value else int(value)
    with (directory / f"{tag}-dwm.csv").open(encoding="utf-8-sig") as stream:
        dwm = list(csv.DictReader(stream))
    for field in ("Handles", "WorkingSet64", "PrivateMemorySize64"):
        values[f"dwm_{field}"] = sum(int(x[field]) for x in dwm)
    values["dwm_ids"] = "+".join(x["Id"] for x in dwm)
    before = pool(directory / f"{tag}-before.pool")
    after = pool(directory / f"{tag}-after.pool")
    for key in sorted(set(before) | set(after) | set(previous)):
        a = before.get(key, (0, 0))
        b = after.get(key, (0, 0))
        p = previous.get(key, (0, 0))
        deltas.writerow((tag, *key, *a, *b, b[0]-a[0], b[1]-a[1],
                         b[0]-p[0] if previous else "", b[1]-p[1] if previous else ""))
    for name in TAGS:
        for column, value in enumerate(("live", "bytes")):
            values[f"{name}_{value}"] = sum(data[column] for (k, _), data in after.items() if k == name)
    return values, after


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("series", type=Path)
    parser.add_argument("--restarts", type=int, required=True)
    args = parser.parse_args()
    directory = args.series
    runs = sorted(directory.glob("pre*.txt"), key=lambda p: -int(p.stem[3:]))
    first = -len(runs)
    runs += [directory / f"{i:02d}.txt" for i in range(args.restarts+1)]
    rows, prev = [], {}
    with (directory / "pool-deltas.csv").open("w", newline="") as stream:
        writer = csv.writer(stream)
        writer.writerow("run tag kind before_count before_bytes after_count after_bytes "
                        "workload_count workload_bytes change_count change_bytes".split())
        for i, path in enumerate(runs, first):
            row, prev = sample(directory, i, path, writer, prev)
            if rows and row["mode"] != rows[0]["mode"]:
                raise ValueError(f"Mixed swap effects at {path}")
            rows.append(row)
    with (directory / "summary.csv").open("w", newline="") as stream:
        writer = csv.DictWriter(stream, fieldnames=list(rows[0]))
        writer.writeheader()
        writer.writerows(rows)
    print(len(rows), "validated samples,", args.restarts, "restarts")
    print("metric baseline_median final_three_median min max")
    for field in ("window_fps", "offscreen_fps", "window_dpc", "window_isr",
                  "start_handles", "dwm_Handles", "start_nonpaged", "start_paged",
                  "dwm_PrivateMemorySize64", *(f"{tag}_bytes" for tag in TAGS)):
        values = [r[field] for r in rows]
        print(field, median(values[:1-first]), median(values[-3:]), min(values), max(values))


if __name__ == "__main__":
    main()
